#define _GNU_SOURCE 1

// Clean, self-contained UPnP AV MediaRenderer:1 daemon (dmrd) for Sonix Player.
//
// Drop-in replacement for the stock HiBy dmrd binary:
//   * Same CLI contract with sys_server: `dmrd -f "<friendly_name>"`, writing
//     `dlna_success_init` or `dlna_fail_init` to /data/dlna_result.txt.
//   * Same UNIX socket protocol with sonix-player:
//       -> /data/dmr_streamer  (commands to player, optional reply)
//       <- /data/dmr_control   (state & position updates from player)
//   * Fixes all six UPnP/DLNA interoperability defects reported with strict
//     controllers such as Music Assistant (async_upnp_client) and BubbleUPnP:
//       1) Strictly valid namespace-clean XML in description.xml and SCPDs
//          (no unbound qq: QPlay prefix).
//       2) Persistent, strictly valid RFC 4122 v4 UUID in /data/dlna_uuid
//          (replacing any malformed legacy HiByMusic-... UDN).
//       3) Advertises only formats Sonix decodes (FLAC/MP3 first, no headerless
//          audio/L16), working with chunked/unknown-length HTTP streams.
//       4) Stable fixed UPnP HTTP port (49152 with SO_REUSEADDR).
//       5) Truthful TransportState machine (TRANSITIONING until sonix-player
//          confirms audio started; STOPPED on fetch/decode failure; Pause
//          accepted in PLAYING and TRANSITIONING without bogus 501 errors;
//          RelTime does not advance while stopped/transitioning).
//       6) Full SSDP discovery + GENA SUBSCRIBE/NOTIFY LastChange eventing +
//          SetNextAVTransportURI support.

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define DMRD_DEFAULT_PORT 49152
#define DMRD_PORT_TRIES 9
#define DMRD_SERVER_HDR "Linux/4.4 UPnP/1.0 SonixDMR/1.0"
#define DMRD_MAX_SUBS 16
#define DMRD_URI_MAX 2048
#define DMRD_META_MAX 8192
#define DMRD_HTTP_REQ_MAX (64 * 1024)
#define DMRD_NOTIFY_TIMEOUT_MS 2000

// ---------------------------------------------------------------------------
// Configuration & paths (overridable via env for host self-testing)
// ---------------------------------------------------------------------------

static const char *cfg_streamer_sock = "/data/dmr_streamer";
static const char *cfg_control_sock = "/data/dmr_control";
static const char *cfg_uuid_path = "/data/dlna_uuid";
static const char *cfg_result_path = "/data/dlna_result.txt";
static char cfg_friendly_name[128] = "Sonix MediaRenderer";
static int cfg_port = DMRD_DEFAULT_PORT;
static bool cfg_no_ssdp = false; // host self-test option

static char g_uuid[40]; // 36-char RFC 4122 lowercase UUID
static int g_http_port;
static volatile sig_atomic_t g_stopping;

static void handle_signal(int sig) {
	(void)sig;
	g_stopping = 1;
}

static long long now_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

// ---------------------------------------------------------------------------
// RFC 4122 v4 UUID
// ---------------------------------------------------------------------------

static bool is_hex(char c) {
	return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

static bool is_valid_rfc4122_uuid(const char *s) {
	if (!s || strlen(s) != 36) {
		return false;
	}
	for (int i = 0; i < 36; i++) {
		if (i == 8 || i == 13 || i == 18 || i == 23) {
			if (s[i] != '-') {
				return false;
			}
		} else if (!is_hex(s[i])) {
			return false;
		}
	}
	char ver = (char)tolower((unsigned char)s[14]);
	char var = (char)tolower((unsigned char)s[19]);
	if (ver < '1' || ver > '5') {
		return false;
	}
	if (var != '8' && var != '9' && var != 'a' && var != 'b') {
		return false;
	}
	return true;
}

static void generate_uuid_v4(char out[40]) {
	FILE *f = fopen("/proc/sys/kernel/random/uuid", "r");
	if (f) {
		char buf[64] = {0};
		if (fgets(buf, sizeof(buf), f)) {
			buf[strcspn(buf, "\r\n \t")] = '\0';
			if (is_valid_rfc4122_uuid(buf)) {
				for (int i = 0; buf[i]; i++) {
					out[i] = (char)tolower((unsigned char)buf[i]);
				}
				out[36] = '\0';
				fclose(f);
				return;
			}
		}
		fclose(f);
	}

	uint8_t b[16];
	int fd = open("/dev/urandom", O_RDONLY);
	bool got = false;
	if (fd >= 0) {
		got = read(fd, b, sizeof(b)) == (ssize_t)sizeof(b);
		close(fd);
	}
	if (!got) {
		struct timespec ts;
		clock_gettime(CLOCK_REALTIME, &ts);
		uint32_t seed = (uint32_t)(ts.tv_sec ^ ts.tv_nsec ^ (long)getpid());
		for (int i = 0; i < 16; i++) {
			seed = seed * 1664525u + 1013904223u;
			b[i] = (uint8_t)(seed >> 24);
		}
	}
	b[6] = (uint8_t)((b[6] & 0x0Fu) | 0x40u); // version 4
	b[8] = (uint8_t)((b[8] & 0x3Fu) | 0x80u); // variant RFC 4122
	snprintf(out, 40,
			 "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
			 b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7],
			 b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
}

static void load_or_create_uuid(void) {
	FILE *f = fopen(cfg_uuid_path, "r");
	if (f) {
		char buf[64] = {0};
		if (fgets(buf, sizeof(buf), f)) {
			buf[strcspn(buf, "\r\n \t")] = '\0';
			const char *p = buf;
			if (strncasecmp(p, "uuid:", 5) == 0) {
				p += 5;
			}
			if (is_valid_rfc4122_uuid(p)) {
				for (int i = 0; i < 36; i++) {
					g_uuid[i] = (char)tolower((unsigned char)p[i]);
				}
				g_uuid[36] = '\0';
				fclose(f);
				return;
			}
		}
		fclose(f);
	}

	generate_uuid_v4(g_uuid);
	f = fopen(cfg_uuid_path, "w");
	if (f) {
		fprintf(f, "%s\n", g_uuid);
		fclose(f);
	}
}

static void write_result_file(const char *status) {
	if (!cfg_result_path || !cfg_result_path[0]) {
		return;
	}
	FILE *f = fopen(cfg_result_path, "w");
	if (f) {
		fprintf(f, "%s\n", status);
		fclose(f);
	}
}

// ---------------------------------------------------------------------------
// LAN IPv4 address helper
// ---------------------------------------------------------------------------

static void get_lan_ip(char out[INET_ADDRSTRLEN]) {
	snprintf(out, INET_ADDRSTRLEN, "127.0.0.1");
	struct ifaddrs *ifas = NULL;
	if (getifaddrs(&ifas) != 0) {
		return;
	}
	char fallback[INET_ADDRSTRLEN] = "";
	for (struct ifaddrs *ifa = ifas; ifa; ifa = ifa->ifa_next) {
		if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET) {
			continue;
		}
		if (!(ifa->ifa_flags & IFF_UP) || (ifa->ifa_flags & IFF_LOOPBACK)) {
			continue;
		}
		struct sockaddr_in *sin = (struct sockaddr_in *)ifa->ifa_addr;
		char addr[INET_ADDRSTRLEN];
		if (!inet_ntop(AF_INET, &sin->sin_addr, addr, sizeof(addr))) {
			continue;
		}
		if (strncmp(ifa->ifa_name, "wlan", 4) == 0 || strncmp(ifa->ifa_name, "eth", 3) == 0) {
			snprintf(out, INET_ADDRSTRLEN, "%s", addr);
			freeifaddrs(ifas);
			return;
		}
		if (!fallback[0]) {
			snprintf(fallback, sizeof(fallback), "%s", addr);
		}
	}
	if (fallback[0]) {
		snprintf(out, INET_ADDRSTRLEN, "%s", fallback);
	}
	freeifaddrs(ifas);
}

// ---------------------------------------------------------------------------
// Growable string buffer & XML escape/unescape
// ---------------------------------------------------------------------------

typedef struct {
	char *data;
	size_t len;
	size_t cap;
} sbuf_t;

static void sbuf_init(sbuf_t *b) {
	b->data = NULL;
	b->len = 0;
	b->cap = 0;
}

static void sbuf_free(sbuf_t *b) {
	free(b->data);
	b->data = NULL;
	b->len = b->cap = 0;
}

static bool sbuf_reserve(sbuf_t *b, size_t extra) {
	if (b->len + extra + 1 <= b->cap) {
		return true;
	}
	size_t want = b->cap ? b->cap * 2 : 1024;
	while (want < b->len + extra + 1) {
		want *= 2;
	}
	char *p = realloc(b->data, want);
	if (!p) {
		return false;
	}
	b->data = p;
	b->cap = want;
	return true;
}

static bool sbuf_append_n(sbuf_t *b, const char *s, size_t n) {
	if (!sbuf_reserve(b, n)) {
		return false;
	}
	memcpy(b->data + b->len, s, n);
	b->len += n;
	b->data[b->len] = '\0';
	return true;
}

static bool sbuf_append(sbuf_t *b, const char *s) {
	return s ? sbuf_append_n(b, s, strlen(s)) : true;
}

static bool sbuf_append_xml(sbuf_t *b, const char *s) {
	if (!s) {
		return true;
	}
	for (const char *p = s; *p; p++) {
		switch (*p) {
		case '&': if (!sbuf_append(b, "&amp;")) return false; break;
		case '<': if (!sbuf_append(b, "&lt;")) return false; break;
		case '>': if (!sbuf_append(b, "&gt;")) return false; break;
		case '"': if (!sbuf_append(b, "&quot;")) return false; break;
		case '\'': if (!sbuf_append(b, "&apos;")) return false; break;
		default:
			if ((unsigned char)*p >= 0x20 || *p == '\t' || *p == '\n' || *p == '\r') {
				if (!sbuf_append_n(b, p, 1)) return false;
			}
			break;
		}
	}
	return true;
}

static void xml_unescape(const char *src, char *dst, size_t dst_size) {
	if (!dst || dst_size == 0) {
		return;
	}
	size_t o = 0;
	for (size_t i = 0; src && src[i] && o + 1 < dst_size; ) {
		if (src[i] == '&') {
			if (strncmp(src + i, "&amp;", 5) == 0) { dst[o++] = '&'; i += 5; continue; }
			if (strncmp(src + i, "&lt;", 4) == 0) { dst[o++] = '<'; i += 4; continue; }
			if (strncmp(src + i, "&gt;", 4) == 0) { dst[o++] = '>'; i += 4; continue; }
			if (strncmp(src + i, "&quot;", 6) == 0) { dst[o++] = '"'; i += 6; continue; }
			if (strncmp(src + i, "&apos;", 6) == 0) { dst[o++] = '\''; i += 6; continue; }
			if (src[i + 1] == '#') {
				const char *semi = strchr(src + i + 2, ';');
				if (semi && semi - (src + i + 2) <= 8) {
					unsigned long cp = 0;
					if (src[i + 2] == 'x' || src[i + 2] == 'X') {
						cp = strtoul(src + i + 3, NULL, 16);
					} else {
						cp = strtoul(src + i + 2, NULL, 10);
					}
					if (cp > 0 && cp < 0x80) {
						dst[o++] = (char)cp;
						i = (size_t)(semi - src) + 1;
						continue;
					} else if (cp >= 0x80 && cp < 0x800 && o + 2 < dst_size) {
						dst[o++] = (char)(0xC0 | (cp >> 6));
						dst[o++] = (char)(0x80 | (cp & 0x3F));
						i = (size_t)(semi - src) + 1;
						continue;
					} else if (cp >= 0x800 && cp < 0x10000 && o + 3 < dst_size) {
						dst[o++] = (char)(0xE0 | (cp >> 12));
						dst[o++] = (char)(0x80 | ((cp >> 6) & 0x3F));
						dst[o++] = (char)(0x80 | (cp & 0x3F));
						i = (size_t)(semi - src) + 1;
						continue;
					}
				}
			}
		}
		dst[o++] = src[i++];
	}
	dst[o] = '\0';
}

// Extracts the text inside `<tag ...>...</tag>` (matching local name, with or
// without a namespace prefix such as `u:CurrentURI` or `dc:title`).
static bool xml_extract_tag(const char *xml, const char *local_name, char *out, size_t out_size) {
	if (!xml || !local_name || !out || out_size == 0) {
		return false;
	}
	out[0] = '\0';
	size_t nlen = strlen(local_name);
	const char *p = xml;
	while ((p = strchr(p, '<')) != NULL) {
		p++;
		if (*p == '/' || *p == '?' || *p == '!') {
			continue;
		}
		const char *name_start = p;
		while (*p && *p != '>' && *p != '/' && !isspace((unsigned char)*p)) {
			p++;
		}
		const char *name_end = p;
		const char *colon = memchr(name_start, ':', (size_t)(name_end - name_start));
		const char *local = colon ? colon + 1 : name_start;
		size_t llen = (size_t)(name_end - local);
		if (llen != nlen || strncasecmp(local, local_name, nlen) != 0) {
			continue;
		}
		const char *gt = strchr(p, '>');
		if (!gt) {
			return false;
		}
		if (gt > name_end && *(gt - 1) == '/') {
			return true; // self-closing empty element
		}
		const char *val_start = gt + 1;
		// Find matching closing tag `</...local_name>`
		const char *q = val_start;
		while ((q = strstr(q, "</")) != NULL) {
			const char *cn = q + 2;
			const char *ce = cn;
			while (*ce && *ce != '>' && !isspace((unsigned char)*ce)) {
				ce++;
			}
			const char *cc = memchr(cn, ':', (size_t)(ce - cn));
			const char *cl = cc ? cc + 1 : cn;
			if ((size_t)(ce - cl) == nlen && strncasecmp(cl, local_name, nlen) == 0) {
				size_t raw_len = (size_t)(q - val_start);
				char *raw = malloc(raw_len + 1);
				if (!raw) {
					return false;
				}
				memcpy(raw, val_start, raw_len);
				raw[raw_len] = '\0';
				xml_unescape(raw, out, out_size);
				free(raw);
				return true;
			}
			q += 2;
		}
		return false;
	}
	return false;
}

// ---------------------------------------------------------------------------
// Communication with sonix-player (/data/dmr_streamer)
// ---------------------------------------------------------------------------

static bool streamer_send(const char *msg, char *reply_buf, size_t reply_size) {
	if (reply_buf && reply_size > 0) {
		reply_buf[0] = '\0';
	}
	int fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0) {
		return false;
	}
	struct sockaddr_un addr;
	memset(&addr, 0, sizeof(addr));
	addr.sun_family = AF_UNIX;
	snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", cfg_streamer_sock);

	struct timeval tv = {.tv_sec = 2, .tv_usec = 0};
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

	if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
		close(fd);
		return false;
	}
	ssize_t sent = send(fd, msg, strlen(msg) + 1, MSG_NOSIGNAL);
	bool ok = sent > 0;
	if (ok && reply_buf && reply_size > 1) {
		ssize_t got = recv(fd, reply_buf, reply_size - 1, 0);
		if (got > 0) {
			reply_buf[got] = '\0';
		} else {
			ok = false;
		}
	}
	close(fd);
	return ok;
}

static void send_didl_meta(const char *didl) {
	if (!didl || !didl[0]) {
		return;
	}
	static const struct {
		const char *tag;
		const char *key;
	} FIELDS[] = {
		{"title", "title"},
		{"artist", "artist"},
		{"creator", "creator"},
		{"album", "album"},
	};
	for (size_t i = 0; i < sizeof(FIELDS) / sizeof(FIELDS[0]); i++) {
		char val[256];
		if (xml_extract_tag(didl, FIELDS[i].tag, val, sizeof(val)) && val[0]) {
			char cmd[320];
			snprintf(cmd, sizeof(cmd), "set_meta:%s:%s", FIELDS[i].key, val);
			streamer_send(cmd, NULL, 0);
		}
	}
}

// ---------------------------------------------------------------------------
// Renderer state
// ---------------------------------------------------------------------------

typedef enum {
	ST_NO_MEDIA = 0,
	ST_STOPPED,
	ST_TRANSITIONING,
	ST_PLAYING,
	ST_PAUSED,
} transport_state_t;

static const char *state_name(transport_state_t st) {
	switch (st) {
	case ST_NO_MEDIA: return "NO_MEDIA_PRESENT";
	case ST_STOPPED: return "STOPPED";
	case ST_TRANSITIONING: return "TRANSITIONING";
	case ST_PLAYING: return "PLAYING";
	case ST_PAUSED: return "PAUSED_PLAYBACK";
	}
	return "STOPPED";
}

static const char *state_actions(transport_state_t st) {
	switch (st) {
	case ST_NO_MEDIA: return "";
	case ST_STOPPED: return "Play,Stop";
	case ST_TRANSITIONING: return "Play,Stop,Pause,Seek";
	case ST_PLAYING: return "Stop,Pause,Seek,Next,Previous";
	case ST_PAUSED: return "Play,Stop,Seek,Next,Previous";
	}
	return "Play,Stop";
}

static pthread_mutex_t g_state_lock = PTHREAD_MUTEX_INITIALIZER;
static transport_state_t g_tstate = ST_NO_MEDIA;
static char g_cur_uri[DMRD_URI_MAX];
static char g_cur_meta[DMRD_META_MAX];
static char g_next_uri[DMRD_URI_MAX];
static char g_next_meta[DMRD_META_MAX];
static bool g_uri_pending;
static int g_pos_secs;
static int g_dur_secs;
static int g_volume = 50;
static bool g_muted;
static int g_unmuted_volume = 50;

static void format_hms(int secs, char out[16]) {
	if (secs < 0) {
		secs = 0;
	}
	int h = secs / 3600;
	int m = (secs % 3600) / 60;
	int s = secs % 60;
	snprintf(out, 16, "%02d:%02d:%02d", h, m, s);
}

static int parse_hms(const char *s) {
	if (!s) {
		return 0;
	}
	int a = 0, b = 0, c = 0;
	int n = sscanf(s, "%d:%d:%d", &a, &b, &c);
	if (n == 3) {
		return a * 3600 + b * 60 + c;
	}
	if (n == 2) {
		return a * 60 + b;
	}
	if (n == 1) {
		return a;
	}
	return 0;
}

// ---------------------------------------------------------------------------
// GENA event subscriptions & LastChange notifications
// ---------------------------------------------------------------------------

typedef enum { SVC_AVT = 0, SVC_RCS = 1, SVC_CM = 2 } svc_kind_t;

typedef struct {
	bool active;
	svc_kind_t svc;
	char sid[48]; // "uuid:..."
	char host[128];
	int port;
	char path[512];
	uint32_t seq;
	long long expires_ms;
} gena_sub_t;

static pthread_mutex_t g_sub_lock = PTHREAD_MUTEX_INITIALIZER;
static gena_sub_t g_subs[DMRD_MAX_SUBS];

typedef struct {
	char host[128];
	int port;
	char path[512];
	char sid[48];
	uint32_t seq;
	char *body;
} notify_job_t;

static bool parse_callback_url(const char *hdr, char *host, size_t host_sz, int *port, char *path, size_t path_sz) {
	if (!hdr) {
		return false;
	}
	const char *lt = strchr(hdr, '<');
	const char *p = lt ? lt + 1 : hdr;
	while (*p == ' ' || *p == '\t') {
		p++;
	}
	if (strncasecmp(p, "http://", 7) != 0) {
		return false;
	}
	p += 7;
	const char *gt = strchr(p, '>');
	const char *end = gt ? gt : p + strlen(p);
	const char *slash = memchr(p, '/', (size_t)(end - p));
	const char *hend = slash ? slash : end;
	const char *colon = memchr(p, ':', (size_t)(hend - p));
	size_t hlen = (size_t)((colon ? colon : hend) - p);
	if (hlen == 0 || hlen >= host_sz) {
		return false;
	}
	memcpy(host, p, hlen);
	host[hlen] = '\0';
	*port = colon ? atoi(colon + 1) : 80;
	if (*port <= 0 || *port > 65535) {
		return false;
	}
	if (slash) {
		size_t plen = (size_t)(end - slash);
		if (plen >= path_sz) {
			plen = path_sz - 1;
		}
		memcpy(path, slash, plen);
		path[plen] = '\0';
	} else {
		snprintf(path, path_sz, "/");
	}
	return true;
}

static bool send_all(int fd, const char *buf, size_t len) {
	size_t sent = 0;
	while (sent < len) {
		ssize_t n = send(fd, buf + sent, len - sent, MSG_NOSIGNAL);
		if (n <= 0) {
			if (n < 0 && errno == EINTR) {
				continue;
			}
			return false;
		}
		sent += (size_t)n;
	}
	return true;
}

static int connect_tcp_timeout(const char *host, int port, int timeout_ms) {
	char pstr[16];
	snprintf(pstr, sizeof(pstr), "%d", port);
	struct addrinfo hints;
	memset(&hints, 0, sizeof(hints));
	hints.ai_family = AF_INET;
	hints.ai_socktype = SOCK_STREAM;
	struct addrinfo *res = NULL;
	if (getaddrinfo(host, pstr, &hints, &res) != 0 || !res) {
		return -1;
	}
	int fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
	if (fd < 0) {
		freeaddrinfo(res);
		return -1;
	}
	int flags = fcntl(fd, F_GETFL, 0);
	if (flags >= 0) {
		fcntl(fd, F_SETFL, flags | O_NONBLOCK);
	}
	int rc = connect(fd, res->ai_addr, res->ai_addrlen);
	freeaddrinfo(res);
	if (rc < 0 && errno == EINPROGRESS) {
		struct pollfd pfd = {.fd = fd, .events = POLLOUT};
		rc = poll(&pfd, 1, timeout_ms);
		int err = 0;
		socklen_t elen = sizeof(err);
		if (rc <= 0 || getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &elen) < 0 || err != 0) {
			close(fd);
			return -1;
		}
	} else if (rc < 0) {
		close(fd);
		return -1;
	}
	if (flags >= 0) {
		fcntl(fd, F_SETFL, flags);
	}
	struct timeval tv = {.tv_sec = timeout_ms / 1000, .tv_usec = (timeout_ms % 1000) * 1000};
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	return fd;
}

static void *notify_worker(void *arg) {
	notify_job_t *job = arg;
	int fd = connect_tcp_timeout(job->host, job->port, DMRD_NOTIFY_TIMEOUT_MS);
	if (fd >= 0) {
		size_t blen = strlen(job->body);
		char hdr[1024];
		int hlen = snprintf(hdr, sizeof(hdr),
							"NOTIFY %s HTTP/1.1\r\n"
							"HOST: %s:%d\r\n"
							"CONTENT-TYPE: text/xml; charset=\"utf-8\"\r\n"
							"CONTENT-LENGTH: %zu\r\n"
							"NT: upnp:event\r\n"
							"NTS: upnp:propchange\r\n"
							"SID: %s\r\n"
							"SEQ: %u\r\n"
							"CONNECTION: close\r\n"
							"\r\n",
							job->path, job->host, job->port, blen, job->sid, job->seq);
		if (hlen > 0 && (size_t)hlen < sizeof(hdr)) {
			if (send_all(fd, hdr, (size_t)hlen) && send_all(fd, job->body, blen)) {
				char drain[256];
				ssize_t ignored = recv(fd, drain, sizeof(drain), 0);
				(void)ignored;
			}
		}
		close(fd);
	}
	free(job->body);
	free(job);
	return NULL;
}

static char *build_event_body(svc_kind_t svc) {
	sbuf_t lc, body;
	sbuf_init(&lc);
	sbuf_init(&body);

	if (svc == SVC_AVT) {
		pthread_mutex_lock(&g_state_lock);
		transport_state_t st = g_tstate;
		char uri[DMRD_URI_MAX], meta[DMRD_META_MAX], nuri[DMRD_URI_MAX], nmeta[DMRD_META_MAX];
		snprintf(uri, sizeof(uri), "%s", g_cur_uri);
		snprintf(meta, sizeof(meta), "%s", g_cur_meta);
		snprintf(nuri, sizeof(nuri), "%s", g_next_uri);
		snprintf(nmeta, sizeof(nmeta), "%s", g_next_meta);
		int dur = g_dur_secs;
		pthread_mutex_unlock(&g_state_lock);

		char dur_str[16];
		format_hms(dur, dur_str);
		const char *nr = uri[0] ? "1" : "0";

		sbuf_append(&lc, "<Event xmlns=\"urn:schemas-upnp-org:metadata-1-0/AVT/\"><InstanceID val=\"0\">");
		sbuf_append(&lc, "<TransportState val=\""); sbuf_append(&lc, state_name(st)); sbuf_append(&lc, "\"/>");
		sbuf_append(&lc, "<TransportStatus val=\"OK\"/>");
		sbuf_append(&lc, "<TransportPlaySpeed val=\"1\"/>");
		sbuf_append(&lc, "<NumberOfTracks val=\""); sbuf_append(&lc, nr); sbuf_append(&lc, "\"/>");
		sbuf_append(&lc, "<CurrentTrack val=\""); sbuf_append(&lc, nr); sbuf_append(&lc, "\"/>");
		sbuf_append(&lc, "<CurrentTrackDuration val=\""); sbuf_append(&lc, dur_str); sbuf_append(&lc, "\"/>");
		sbuf_append(&lc, "<CurrentMediaDuration val=\""); sbuf_append(&lc, dur_str); sbuf_append(&lc, "\"/>");
		sbuf_append(&lc, "<AVTransportURI val=\""); sbuf_append_xml(&lc, uri); sbuf_append(&lc, "\"/>");
		sbuf_append(&lc, "<AVTransportURIMetaData val=\""); sbuf_append_xml(&lc, meta); sbuf_append(&lc, "\"/>");
		sbuf_append(&lc, "<CurrentTrackURI val=\""); sbuf_append_xml(&lc, uri); sbuf_append(&lc, "\"/>");
		sbuf_append(&lc, "<CurrentTrackMetaData val=\""); sbuf_append_xml(&lc, meta); sbuf_append(&lc, "\"/>");
		sbuf_append(&lc, "<NextAVTransportURI val=\""); sbuf_append_xml(&lc, nuri); sbuf_append(&lc, "\"/>");
		sbuf_append(&lc, "<NextAVTransportURIMetaData val=\""); sbuf_append_xml(&lc, nmeta); sbuf_append(&lc, "\"/>");
		sbuf_append(&lc, "<CurrentTransportActions val=\""); sbuf_append(&lc, state_actions(st)); sbuf_append(&lc, "\"/>");
		sbuf_append(&lc, "</InstanceID></Event>");

		sbuf_append(&body,
					"<?xml version=\"1.0\" encoding=\"utf-8\"?>"
					"<e:propertyset xmlns:e=\"urn:schemas-upnp-org:event-1-0\">"
					"<e:property><LastChange>");
		sbuf_append_xml(&body, lc.data ? lc.data : "");
		sbuf_append(&body, "</LastChange></e:property></e:propertyset>");
	} else if (svc == SVC_RCS) {
		pthread_mutex_lock(&g_state_lock);
		int vol = g_volume;
		bool muted = g_muted;
		pthread_mutex_unlock(&g_state_lock);

		char vbuf[16];
		snprintf(vbuf, sizeof(vbuf), "%d", vol);
		sbuf_append(&lc, "<Event xmlns=\"urn:schemas-upnp-org:metadata-1-0/RCS/\"><InstanceID val=\"0\">");
		sbuf_append(&lc, "<Volume channel=\"Master\" val=\""); sbuf_append(&lc, vbuf); sbuf_append(&lc, "\"/>");
		sbuf_append(&lc, "<Mute channel=\"Master\" val=\""); sbuf_append(&lc, muted ? "1" : "0"); sbuf_append(&lc, "\"/>");
		sbuf_append(&lc, "</InstanceID></Event>");

		sbuf_append(&body,
					"<?xml version=\"1.0\" encoding=\"utf-8\"?>"
					"<e:propertyset xmlns:e=\"urn:schemas-upnp-org:event-1-0\">"
					"<e:property><LastChange>");
		sbuf_append_xml(&body, lc.data ? lc.data : "");
		sbuf_append(&body, "</LastChange></e:property></e:propertyset>");
	} else {
		sbuf_append(&body,
					"<?xml version=\"1.0\" encoding=\"utf-8\"?>"
					"<e:propertyset xmlns:e=\"urn:schemas-upnp-org:event-1-0\">"
					"<e:property><SourceProtocolInfo></SourceProtocolInfo></e:property>"
					"<e:property><CurrentConnectionIDs>0</CurrentConnectionIDs></e:property>"
					"</e:propertyset>");
	}

	sbuf_free(&lc);
	return body.data;
}

static void dispatch_notify(const gena_sub_t *s, uint32_t seq, const char *body_xml) {
	if (!body_xml) {
		return;
	}
	notify_job_t *job = calloc(1, sizeof(*job));
	if (!job) {
		return;
	}
	snprintf(job->host, sizeof(job->host), "%s", s->host);
	job->port = s->port;
	snprintf(job->path, sizeof(job->path), "%s", s->path);
	snprintf(job->sid, sizeof(job->sid), "%s", s->sid);
	job->seq = seq;
	job->body = strdup(body_xml);
	if (!job->body) {
		free(job);
		return;
	}
	pthread_t t;
	if (pthread_create(&t, NULL, notify_worker, job) == 0) {
		pthread_detach(t);
	} else {
		free(job->body);
		free(job);
	}
}

static void gena_notify_all(svc_kind_t svc) {
	char *body = build_event_body(svc);
	if (!body) {
		return;
	}
	long long now = now_ms();
	pthread_mutex_lock(&g_sub_lock);
	for (int i = 0; i < DMRD_MAX_SUBS; i++) {
		if (!g_subs[i].active || g_subs[i].svc != svc) {
			continue;
		}
		if (g_subs[i].expires_ms <= now) {
			g_subs[i].active = false;
			continue;
		}
		uint32_t seq = g_subs[i].seq++;
		if (g_subs[i].seq == 0) {
			g_subs[i].seq = 1; // UPnP: wrap skips 0
		}
		dispatch_notify(&g_subs[i], seq, body);
	}
	pthread_mutex_unlock(&g_sub_lock);
	free(body);
}

// ---------------------------------------------------------------------------
// Static XML documents (strictly valid UPnP 1.0 XML)
// ---------------------------------------------------------------------------

// Formats Sonix Player actually decodes (FLAC and MP3 first so Music Assistant
// chooses a lossless/streamable format with growfile support; no raw L16 PCM).
static const char PROTOCOL_SINK[] =
	"http-get:*:audio/flac:*,"
	"http-get:*:audio/x-flac:*,"
	"http-get:*:audio/mpeg:*,"
	"http-get:*:audio/mp3:*,"
	"http-get:*:audio/wav:*,"
	"http-get:*:audio/x-wav:*,"
	"http-get:*:audio/ogg:*,"
	"http-get:*:audio/opus:*,"
	"http-get:*:audio/mp4:*,"
	"http-get:*:audio/x-m4a:*,"
	"http-get:*:audio/aiff:*,"
	"http-get:*:audio/x-aiff:*,"
	"http-get:*:audio/x-dsf:*,"
	"http-get:*:audio/x-dff:*";

static char *build_description_xml(void) {
	sbuf_t b;
	sbuf_init(&b);
	sbuf_append(&b,
				"<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
				"<root xmlns=\"urn:schemas-upnp-org:device-1-0\">\n"
				"  <specVersion><major>1</major><minor>0</minor></specVersion>\n"
				"  <device>\n"
				"    <deviceType>urn:schemas-upnp-org:device:MediaRenderer:1</deviceType>\n"
				"    <friendlyName>");
	sbuf_append_xml(&b, cfg_friendly_name);
	sbuf_append(&b,
				"</friendlyName>\n"
				"    <manufacturer>Sonix</manufacturer>\n"
				"    <modelName>Sonix MediaRenderer</modelName>\n"
				"    <modelNumber>1.0</modelNumber>\n"
				"    <UDN>uuid:");
	sbuf_append(&b, g_uuid);
	sbuf_append(&b,
				"</UDN>\n"
				"    <serviceList>\n"
				"      <service>\n"
				"        <serviceType>urn:schemas-upnp-org:service:AVTransport:1</serviceType>\n"
				"        <serviceId>urn:upnp-org:serviceId:AVTransport</serviceId>\n"
				"        <SCPDURL>/upnp/scpd/avtransport.xml</SCPDURL>\n"
				"        <controlURL>/upnp/control/avtransport</controlURL>\n"
				"        <eventSubURL>/upnp/event/avtransport</eventSubURL>\n"
				"      </service>\n"
				"      <service>\n"
				"        <serviceType>urn:schemas-upnp-org:service:RenderingControl:1</serviceType>\n"
				"        <serviceId>urn:upnp-org:serviceId:RenderingControl</serviceId>\n"
				"        <SCPDURL>/upnp/scpd/renderingcontrol.xml</SCPDURL>\n"
				"        <controlURL>/upnp/control/renderingcontrol</controlURL>\n"
				"        <eventSubURL>/upnp/event/renderingcontrol</eventSubURL>\n"
				"      </service>\n"
				"      <service>\n"
				"        <serviceType>urn:schemas-upnp-org:service:ConnectionManager:1</serviceType>\n"
				"        <serviceId>urn:upnp-org:serviceId:ConnectionManager</serviceId>\n"
				"        <SCPDURL>/upnp/scpd/connectionmanager.xml</SCPDURL>\n"
				"        <controlURL>/upnp/control/connectionmanager</controlURL>\n"
				"        <eventSubURL>/upnp/event/connectionmanager</eventSubURL>\n"
				"      </service>\n"
				"    </serviceList>\n"
				"  </device>\n"
				"</root>\n");
	return b.data;
}

static const char SCPD_AVTRANSPORT[] =
	"<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
	"<scpd xmlns=\"urn:schemas-upnp-org:service-1-0\">\n"
	"  <specVersion><major>1</major><minor>0</minor></specVersion>\n"
	"  <actionList>\n"
	"    <action><name>SetAVTransportURI</name><argumentList>\n"
	"      <argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>\n"
	"      <argument><name>CurrentURI</name><direction>in</direction><relatedStateVariable>AVTransportURI</relatedStateVariable></argument>\n"
	"      <argument><name>CurrentURIMetaData</name><direction>in</direction><relatedStateVariable>AVTransportURIMetaData</relatedStateVariable></argument>\n"
	"    </argumentList></action>\n"
	"    <action><name>SetNextAVTransportURI</name><argumentList>\n"
	"      <argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>\n"
	"      <argument><name>NextURI</name><direction>in</direction><relatedStateVariable>NextAVTransportURI</relatedStateVariable></argument>\n"
	"      <argument><name>NextURIMetaData</name><direction>in</direction><relatedStateVariable>NextAVTransportURIMetaData</relatedStateVariable></argument>\n"
	"    </argumentList></action>\n"
	"    <action><name>GetMediaInfo</name><argumentList>\n"
	"      <argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>\n"
	"      <argument><name>NrTracks</name><direction>out</direction><relatedStateVariable>NumberOfTracks</relatedStateVariable></argument>\n"
	"      <argument><name>MediaDuration</name><direction>out</direction><relatedStateVariable>CurrentMediaDuration</relatedStateVariable></argument>\n"
	"      <argument><name>CurrentURI</name><direction>out</direction><relatedStateVariable>AVTransportURI</relatedStateVariable></argument>\n"
	"      <argument><name>CurrentURIMetaData</name><direction>out</direction><relatedStateVariable>AVTransportURIMetaData</relatedStateVariable></argument>\n"
	"      <argument><name>NextURI</name><direction>out</direction><relatedStateVariable>NextAVTransportURI</relatedStateVariable></argument>\n"
	"      <argument><name>NextURIMetaData</name><direction>out</direction><relatedStateVariable>NextAVTransportURIMetaData</relatedStateVariable></argument>\n"
	"      <argument><name>PlayMedium</name><direction>out</direction><relatedStateVariable>PlaybackStorageMedium</relatedStateVariable></argument>\n"
	"      <argument><name>RecordMedium</name><direction>out</direction><relatedStateVariable>RecordStorageMedium</relatedStateVariable></argument>\n"
	"      <argument><name>WriteStatus</name><direction>out</direction><relatedStateVariable>RecordMediumWriteStatus</relatedStateVariable></argument>\n"
	"    </argumentList></action>\n"
	"    <action><name>GetTransportInfo</name><argumentList>\n"
	"      <argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>\n"
	"      <argument><name>CurrentTransportState</name><direction>out</direction><relatedStateVariable>TransportState</relatedStateVariable></argument>\n"
	"      <argument><name>CurrentTransportStatus</name><direction>out</direction><relatedStateVariable>TransportStatus</relatedStateVariable></argument>\n"
	"      <argument><name>CurrentSpeed</name><direction>out</direction><relatedStateVariable>TransportPlaySpeed</relatedStateVariable></argument>\n"
	"    </argumentList></action>\n"
	"    <action><name>GetPositionInfo</name><argumentList>\n"
	"      <argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>\n"
	"      <argument><name>Track</name><direction>out</direction><relatedStateVariable>CurrentTrack</relatedStateVariable></argument>\n"
	"      <argument><name>TrackDuration</name><direction>out</direction><relatedStateVariable>CurrentTrackDuration</relatedStateVariable></argument>\n"
	"      <argument><name>TrackMetaData</name><direction>out</direction><relatedStateVariable>CurrentTrackMetaData</relatedStateVariable></argument>\n"
	"      <argument><name>TrackURI</name><direction>out</direction><relatedStateVariable>CurrentTrackURI</relatedStateVariable></argument>\n"
	"      <argument><name>RelTime</name><direction>out</direction><relatedStateVariable>RelativeTimePosition</relatedStateVariable></argument>\n"
	"      <argument><name>AbsTime</name><direction>out</direction><relatedStateVariable>AbsoluteTimePosition</relatedStateVariable></argument>\n"
	"      <argument><name>RelCount</name><direction>out</direction><relatedStateVariable>RelativeCounterPosition</relatedStateVariable></argument>\n"
	"      <argument><name>AbsCount</name><direction>out</direction><relatedStateVariable>AbsoluteCounterPosition</relatedStateVariable></argument>\n"
	"    </argumentList></action>\n"
	"    <action><name>GetDeviceCapabilities</name><argumentList>\n"
	"      <argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>\n"
	"      <argument><name>PlayMedia</name><direction>out</direction><relatedStateVariable>PossiblePlaybackStorageMedia</relatedStateVariable></argument>\n"
	"      <argument><name>RecMedia</name><direction>out</direction><relatedStateVariable>PossibleRecordStorageMedia</relatedStateVariable></argument>\n"
	"      <argument><name>RecQualityModes</name><direction>out</direction><relatedStateVariable>PossibleRecordQualityModes</relatedStateVariable></argument>\n"
	"    </argumentList></action>\n"
	"    <action><name>GetTransportSettings</name><argumentList>\n"
	"      <argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>\n"
	"      <argument><name>PlayMode</name><direction>out</direction><relatedStateVariable>CurrentPlayMode</relatedStateVariable></argument>\n"
	"      <argument><name>RecQualityMode</name><direction>out</direction><relatedStateVariable>CurrentRecordQualityMode</relatedStateVariable></argument>\n"
	"    </argumentList></action>\n"
	"    <action><name>Stop</name><argumentList>\n"
	"      <argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>\n"
	"    </argumentList></action>\n"
	"    <action><name>Play</name><argumentList>\n"
	"      <argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>\n"
	"      <argument><name>Speed</name><direction>in</direction><relatedStateVariable>TransportPlaySpeed</relatedStateVariable></argument>\n"
	"    </argumentList></action>\n"
	"    <action><name>Pause</name><argumentList>\n"
	"      <argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>\n"
	"    </argumentList></action>\n"
	"    <action><name>Seek</name><argumentList>\n"
	"      <argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>\n"
	"      <argument><name>Unit</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_SeekMode</relatedStateVariable></argument>\n"
	"      <argument><name>Target</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_SeekTarget</relatedStateVariable></argument>\n"
	"    </argumentList></action>\n"
	"    <action><name>Next</name><argumentList>\n"
	"      <argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>\n"
	"    </argumentList></action>\n"
	"    <action><name>Previous</name><argumentList>\n"
	"      <argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>\n"
	"    </argumentList></action>\n"
	"    <action><name>GetCurrentTransportActions</name><argumentList>\n"
	"      <argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>\n"
	"      <argument><name>Actions</name><direction>out</direction><relatedStateVariable>CurrentTransportActions</relatedStateVariable></argument>\n"
	"    </argumentList></action>\n"
	"  </actionList>\n"
	"  <serviceStateTable>\n"
	"    <stateVariable sendEvents=\"yes\"><name>LastChange</name><dataType>string</dataType></stateVariable>\n"
	"    <stateVariable sendEvents=\"no\"><name>TransportState</name><dataType>string</dataType><allowedValueList><allowedValue>STOPPED</allowedValue><allowedValue>PLAYING</allowedValue><allowedValue>TRANSITIONING</allowedValue><allowedValue>PAUSED_PLAYBACK</allowedValue><allowedValue>NO_MEDIA_PRESENT</allowedValue></allowedValueList></stateVariable>\n"
	"    <stateVariable sendEvents=\"no\"><name>TransportStatus</name><dataType>string</dataType><allowedValueList><allowedValue>OK</allowedValue><allowedValue>ERROR_OCCURRED</allowedValue></allowedValueList></stateVariable>\n"
	"    <stateVariable sendEvents=\"no\"><name>TransportPlaySpeed</name><dataType>string</dataType><allowedValueList><allowedValue>1</allowedValue></allowedValueList></stateVariable>\n"
	"    <stateVariable sendEvents=\"no\"><name>PlaybackStorageMedium</name><dataType>string</dataType></stateVariable>\n"
	"    <stateVariable sendEvents=\"no\"><name>RecordStorageMedium</name><dataType>string</dataType></stateVariable>\n"
	"    <stateVariable sendEvents=\"no\"><name>PossiblePlaybackStorageMedia</name><dataType>string</dataType></stateVariable>\n"
	"    <stateVariable sendEvents=\"no\"><name>PossibleRecordStorageMedia</name><dataType>string</dataType></stateVariable>\n"
	"    <stateVariable sendEvents=\"no\"><name>CurrentPlayMode</name><dataType>string</dataType><allowedValueList><allowedValue>NORMAL</allowedValue></allowedValueList><defaultValue>NORMAL</defaultValue></stateVariable>\n"
	"    <stateVariable sendEvents=\"no\"><name>RecordMediumWriteStatus</name><dataType>string</dataType></stateVariable>\n"
	"    <stateVariable sendEvents=\"no\"><name>CurrentRecordQualityMode</name><dataType>string</dataType></stateVariable>\n"
	"    <stateVariable sendEvents=\"no\"><name>PossibleRecordQualityModes</name><dataType>string</dataType></stateVariable>\n"
	"    <stateVariable sendEvents=\"no\"><name>NumberOfTracks</name><dataType>ui4</dataType><allowedValueRange><minimum>0</minimum><maximum>1</maximum></allowedValueRange></stateVariable>\n"
	"    <stateVariable sendEvents=\"no\"><name>CurrentTrack</name><dataType>ui4</dataType><allowedValueRange><minimum>0</minimum><maximum>1</maximum><step>1</step></allowedValueRange></stateVariable>\n"
	"    <stateVariable sendEvents=\"no\"><name>CurrentTrackDuration</name><dataType>string</dataType></stateVariable>\n"
	"    <stateVariable sendEvents=\"no\"><name>CurrentMediaDuration</name><dataType>string</dataType></stateVariable>\n"
	"    <stateVariable sendEvents=\"no\"><name>CurrentTrackMetaData</name><dataType>string</dataType></stateVariable>\n"
	"    <stateVariable sendEvents=\"no\"><name>CurrentTrackURI</name><dataType>string</dataType></stateVariable>\n"
	"    <stateVariable sendEvents=\"no\"><name>AVTransportURI</name><dataType>string</dataType></stateVariable>\n"
	"    <stateVariable sendEvents=\"no\"><name>AVTransportURIMetaData</name><dataType>string</dataType></stateVariable>\n"
	"    <stateVariable sendEvents=\"no\"><name>NextAVTransportURI</name><dataType>string</dataType></stateVariable>\n"
	"    <stateVariable sendEvents=\"no\"><name>NextAVTransportURIMetaData</name><dataType>string</dataType></stateVariable>\n"
	"    <stateVariable sendEvents=\"no\"><name>RelativeTimePosition</name><dataType>string</dataType></stateVariable>\n"
	"    <stateVariable sendEvents=\"no\"><name>AbsoluteTimePosition</name><dataType>string</dataType></stateVariable>\n"
	"    <stateVariable sendEvents=\"no\"><name>RelativeCounterPosition</name><dataType>i4</dataType></stateVariable>\n"
	"    <stateVariable sendEvents=\"no\"><name>AbsoluteCounterPosition</name><dataType>i4</dataType></stateVariable>\n"
	"    <stateVariable sendEvents=\"no\"><name>CurrentTransportActions</name><dataType>string</dataType></stateVariable>\n"
	"    <stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_SeekMode</name><dataType>string</dataType><allowedValueList><allowedValue>REL_TIME</allowedValue><allowedValue>ABS_TIME</allowedValue></allowedValueList></stateVariable>\n"
	"    <stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_SeekTarget</name><dataType>string</dataType></stateVariable>\n"
	"    <stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_InstanceID</name><dataType>ui4</dataType></stateVariable>\n"
	"  </serviceStateTable>\n"
	"</scpd>\n";

static const char SCPD_RENDERINGCONTROL[] =
	"<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
	"<scpd xmlns=\"urn:schemas-upnp-org:service-1-0\">\n"
	"  <specVersion><major>1</major><minor>0</minor></specVersion>\n"
	"  <actionList>\n"
	"    <action><name>ListPresets</name><argumentList>\n"
	"      <argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>\n"
	"      <argument><name>CurrentPresetNameList</name><direction>out</direction><relatedStateVariable>PresetNameList</relatedStateVariable></argument>\n"
	"    </argumentList></action>\n"
	"    <action><name>SelectPreset</name><argumentList>\n"
	"      <argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>\n"
	"      <argument><name>PresetName</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_PresetName</relatedStateVariable></argument>\n"
	"    </argumentList></action>\n"
	"    <action><name>GetMute</name><argumentList>\n"
	"      <argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>\n"
	"      <argument><name>Channel</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_Channel</relatedStateVariable></argument>\n"
	"      <argument><name>CurrentMute</name><direction>out</direction><relatedStateVariable>Mute</relatedStateVariable></argument>\n"
	"    </argumentList></action>\n"
	"    <action><name>SetMute</name><argumentList>\n"
	"      <argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>\n"
	"      <argument><name>Channel</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_Channel</relatedStateVariable></argument>\n"
	"      <argument><name>DesiredMute</name><direction>in</direction><relatedStateVariable>Mute</relatedStateVariable></argument>\n"
	"    </argumentList></action>\n"
	"    <action><name>GetVolume</name><argumentList>\n"
	"      <argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>\n"
	"      <argument><name>Channel</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_Channel</relatedStateVariable></argument>\n"
	"      <argument><name>CurrentVolume</name><direction>out</direction><relatedStateVariable>Volume</relatedStateVariable></argument>\n"
	"    </argumentList></action>\n"
	"    <action><name>SetVolume</name><argumentList>\n"
	"      <argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>\n"
	"      <argument><name>Channel</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_Channel</relatedStateVariable></argument>\n"
	"      <argument><name>DesiredVolume</name><direction>in</direction><relatedStateVariable>Volume</relatedStateVariable></argument>\n"
	"    </argumentList></action>\n"
	"  </actionList>\n"
	"  <serviceStateTable>\n"
	"    <stateVariable sendEvents=\"yes\"><name>LastChange</name><dataType>string</dataType></stateVariable>\n"
	"    <stateVariable sendEvents=\"no\"><name>PresetNameList</name><dataType>string</dataType></stateVariable>\n"
	"    <stateVariable sendEvents=\"no\"><name>Mute</name><dataType>boolean</dataType></stateVariable>\n"
	"    <stateVariable sendEvents=\"no\"><name>Volume</name><dataType>ui2</dataType><allowedValueRange><minimum>0</minimum><maximum>100</maximum><step>1</step></allowedValueRange></stateVariable>\n"
	"    <stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_Channel</name><dataType>string</dataType><allowedValueList><allowedValue>Master</allowedValue></allowedValueList></stateVariable>\n"
	"    <stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_InstanceID</name><dataType>ui4</dataType></stateVariable>\n"
	"    <stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_PresetName</name><dataType>string</dataType><allowedValueList><allowedValue>FactoryDefaults</allowedValue></allowedValueList></stateVariable>\n"
	"  </serviceStateTable>\n"
	"</scpd>\n";

static const char SCPD_CONNECTIONMANAGER[] =
	"<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
	"<scpd xmlns=\"urn:schemas-upnp-org:service-1-0\">\n"
	"  <specVersion><major>1</major><minor>0</minor></specVersion>\n"
	"  <actionList>\n"
	"    <action><name>GetProtocolInfo</name><argumentList>\n"
	"      <argument><name>Source</name><direction>out</direction><relatedStateVariable>SourceProtocolInfo</relatedStateVariable></argument>\n"
	"      <argument><name>Sink</name><direction>out</direction><relatedStateVariable>SinkProtocolInfo</relatedStateVariable></argument>\n"
	"    </argumentList></action>\n"
	"    <action><name>GetCurrentConnectionIDs</name><argumentList>\n"
	"      <argument><name>ConnectionIDs</name><direction>out</direction><relatedStateVariable>CurrentConnectionIDs</relatedStateVariable></argument>\n"
	"    </argumentList></action>\n"
	"    <action><name>GetCurrentConnectionInfo</name><argumentList>\n"
	"      <argument><name>ConnectionID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_ConnectionID</relatedStateVariable></argument>\n"
	"      <argument><name>RcsID</name><direction>out</direction><relatedStateVariable>A_ARG_TYPE_RcsID</relatedStateVariable></argument>\n"
	"      <argument><name>AVTransportID</name><direction>out</direction><relatedStateVariable>A_ARG_TYPE_AVTransportID</relatedStateVariable></argument>\n"
	"      <argument><name>ProtocolInfo</name><direction>out</direction><relatedStateVariable>A_ARG_TYPE_ProtocolInfo</relatedStateVariable></argument>\n"
	"      <argument><name>PeerConnectionManager</name><direction>out</direction><relatedStateVariable>A_ARG_TYPE_ConnectionManager</relatedStateVariable></argument>\n"
	"      <argument><name>PeerConnectionID</name><direction>out</direction><relatedStateVariable>A_ARG_TYPE_ConnectionID</relatedStateVariable></argument>\n"
	"      <argument><name>Direction</name><direction>out</direction><relatedStateVariable>A_ARG_TYPE_Direction</relatedStateVariable></argument>\n"
	"      <argument><name>Status</name><direction>out</direction><relatedStateVariable>A_ARG_TYPE_ConnectionStatus</relatedStateVariable></argument>\n"
	"    </argumentList></action>\n"
	"  </actionList>\n"
	"  <serviceStateTable>\n"
	"    <stateVariable sendEvents=\"yes\"><name>SourceProtocolInfo</name><dataType>string</dataType></stateVariable>\n"
	"    <stateVariable sendEvents=\"yes\"><name>SinkProtocolInfo</name><dataType>string</dataType></stateVariable>\n"
	"    <stateVariable sendEvents=\"yes\"><name>CurrentConnectionIDs</name><dataType>string</dataType></stateVariable>\n"
	"    <stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_ConnectionStatus</name><dataType>string</dataType><allowedValueList><allowedValue>OK</allowedValue><allowedValue>ContentFormatMismatch</allowedValue><allowedValue>InsufficientBandwidth</allowedValue><allowedValue>UnreliableChannel</allowedValue><allowedValue>Unknown</allowedValue></allowedValueList></stateVariable>\n"
	"    <stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_ConnectionManager</name><dataType>string</dataType></stateVariable>\n"
	"    <stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_Direction</name><dataType>string</dataType><allowedValueList><allowedValue>Input</allowedValue><allowedValue>Output</allowedValue></allowedValueList></stateVariable>\n"
	"    <stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_ProtocolInfo</name><dataType>string</dataType></stateVariable>\n"
	"    <stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_ConnectionID</name><dataType>i4</dataType></stateVariable>\n"
	"    <stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_AVTransportID</name><dataType>i4</dataType></stateVariable>\n"
	"    <stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_RcsID</name><dataType>i4</dataType></stateVariable>\n"
	"  </serviceStateTable>\n"
	"</scpd>\n";

// ---------------------------------------------------------------------------
// HTTP response helpers & SOAP dispatch
// ---------------------------------------------------------------------------

static void http_send(int fd, const char *status, const char *content_type, const char *extra_hdrs,
					  const char *body, size_t body_len) {
	char hdr[1024];
	int hlen = snprintf(hdr, sizeof(hdr),
						"HTTP/1.1 %s\r\n"
						"SERVER: " DMRD_SERVER_HDR "\r\n"
						"%s%s%s"
						"CONTENT-LENGTH: %zu\r\n"
						"%s"
						"CONNECTION: close\r\n"
						"\r\n",
						status,
						content_type ? "CONTENT-TYPE: " : "",
						content_type ? content_type : "",
						content_type ? "\r\n" : "",
						body_len,
						extra_hdrs ? extra_hdrs : "");
	if (hlen > 0 && (size_t)hlen < sizeof(hdr)) {
		send_all(fd, hdr, (size_t)hlen);
		if (body && body_len > 0) {
			send_all(fd, body, body_len);
		}
	}
}

static void soap_reply(int fd, const char *svc_type, const char *action, const char *inner_xml) {
	sbuf_t b;
	sbuf_init(&b);
	sbuf_append(&b,
				"<?xml version=\"1.0\" encoding=\"utf-8\"?>"
				"<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
				"s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\">"
				"<s:Body><u:");
	sbuf_append(&b, action);
	sbuf_append(&b, "Response xmlns:u=\"");
	sbuf_append(&b, svc_type);
	sbuf_append(&b, "\">");
	if (inner_xml) {
		sbuf_append(&b, inner_xml);
	}
	sbuf_append(&b, "</u:");
	sbuf_append(&b, action);
	sbuf_append(&b, "Response></s:Body></s:Envelope>");
	if (b.data) {
		http_send(fd, "200 OK", "text/xml; charset=\"utf-8\"", "EXT:\r\n", b.data, b.len);
	}
	sbuf_free(&b);
}

static void soap_fault(int fd, int code, const char *desc) {
	char body[768];
	int len = snprintf(body, sizeof(body),
					   "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
					   "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
					   "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\">"
					   "<s:Body><s:Fault>"
					   "<faultcode>s:Client</faultcode>"
					   "<faultstring>UPnPError</faultstring>"
					   "<detail><UPnPError xmlns=\"urn:schemas-upnp-org:control-1-0\">"
					   "<errorCode>%d</errorCode><errorDescription>%s</errorDescription>"
					   "</UPnPError></detail></s:Fault></s:Body></s:Envelope>",
					   code, desc);
	if (len > 0 && (size_t)len < sizeof(body)) {
		http_send(fd, "500 Internal Server Error", "text/xml; charset=\"utf-8\"", "EXT:\r\n", body, (size_t)len);
	}
}

static void handle_avtransport(int fd, const char *action, const char *body) {
	static const char SVC[] = "urn:schemas-upnp-org:service:AVTransport:1";

	if (strcmp(action, "SetAVTransportURI") == 0) {
		char uri[DMRD_URI_MAX] = "";
		char meta[DMRD_META_MAX] = "";
		xml_extract_tag(body, "CurrentURI", uri, sizeof(uri));
		xml_extract_tag(body, "CurrentURIMetaData", meta, sizeof(meta));

		pthread_mutex_lock(&g_state_lock);
		snprintf(g_cur_uri, sizeof(g_cur_uri), "%s", uri);
		snprintf(g_cur_meta, sizeof(g_cur_meta), "%s", meta);
		g_pos_secs = 0;
		g_dur_secs = 0;
		g_uri_pending = uri[0] != '\0';
		if (!uri[0]) {
			g_tstate = ST_NO_MEDIA;
		} else if (g_tstate == ST_NO_MEDIA) {
			g_tstate = ST_STOPPED;
		}
		pthread_mutex_unlock(&g_state_lock);

		if (uri[0]) {
			char cmd[DMRD_URI_MAX + 16];
			snprintf(cmd, sizeof(cmd), "set_uri:%s", uri);
			streamer_send(cmd, NULL, 0);
			send_didl_meta(meta);
		} else {
			streamer_send("stop", NULL, 0);
		}
		soap_reply(fd, SVC, action, "");
		gena_notify_all(SVC_AVT);
		return;
	}

	if (strcmp(action, "SetNextAVTransportURI") == 0) {
		char uri[DMRD_URI_MAX] = "";
		char meta[DMRD_META_MAX] = "";
		xml_extract_tag(body, "NextURI", uri, sizeof(uri));
		xml_extract_tag(body, "NextURIMetaData", meta, sizeof(meta));

		pthread_mutex_lock(&g_state_lock);
		snprintf(g_next_uri, sizeof(g_next_uri), "%s", uri);
		snprintf(g_next_meta, sizeof(g_next_meta), "%s", meta);
		pthread_mutex_unlock(&g_state_lock);

		soap_reply(fd, SVC, action, "");
		gena_notify_all(SVC_AVT);
		return;
	}

	if (strcmp(action, "Play") == 0) {
		pthread_mutex_lock(&g_state_lock);
		bool has_uri = g_cur_uri[0] != '\0';
		bool is_new = g_uri_pending;
		transport_state_t prev = g_tstate;
		if (has_uri && (is_new || prev != ST_PLAYING)) {
			// Enter TRANSITIONING until sonix-player confirms audio actually
			// started via /data/dmr_control ("play").
			g_tstate = ST_TRANSITIONING;
			g_uri_pending = false;
			if (is_new || prev != ST_PAUSED) {
				g_pos_secs = 0;
			}
		}
		pthread_mutex_unlock(&g_state_lock);

		if (!has_uri) {
			soap_fault(fd, 716, "Resource not found");
			return;
		}
		bool resume = !is_new && prev == ST_PAUSED;
		if (!streamer_send(resume ? "play" : "play@0", NULL, 0)) {
			pthread_mutex_lock(&g_state_lock);
			g_tstate = ST_STOPPED;
			pthread_mutex_unlock(&g_state_lock);
			soap_fault(fd, 701, "Transition not available");
			gena_notify_all(SVC_AVT);
			return;
		}
		soap_reply(fd, SVC, action, "");
		gena_notify_all(SVC_AVT);
		return;
	}

	if (strcmp(action, "Pause") == 0) {
		// Accept Pause in PLAYING, TRANSITIONING, and PAUSED_PLAYBACK (never
		// return bogus 501 while a chunked stream is buffering).
		pthread_mutex_lock(&g_state_lock);
		transport_state_t prev = g_tstate;
		if (prev == ST_PLAYING || prev == ST_TRANSITIONING) {
			g_tstate = ST_PAUSED;
		}
		pthread_mutex_unlock(&g_state_lock);

		if (prev == ST_PLAYING || prev == ST_TRANSITIONING) {
			streamer_send("pause", NULL, 0);
			gena_notify_all(SVC_AVT);
		}
		soap_reply(fd, SVC, action, "");
		return;
	}

	if (strcmp(action, "Stop") == 0) {
		pthread_mutex_lock(&g_state_lock);
		if (g_tstate != ST_NO_MEDIA) {
			g_tstate = ST_STOPPED;
		}
		g_pos_secs = 0;
		pthread_mutex_unlock(&g_state_lock);

		streamer_send("stop", NULL, 0);
		soap_reply(fd, SVC, action, "");
		gena_notify_all(SVC_AVT);
		return;
	}

	if (strcmp(action, "Seek") == 0) {
		char target[64] = "";
		xml_extract_tag(body, "Target", target, sizeof(target));
		int secs = parse_hms(target);
		if (secs < 0) {
			secs = 0;
		}
		char cmd[64];
		snprintf(cmd, sizeof(cmd), "seek@%d", secs);
		streamer_send(cmd, NULL, 0);
		pthread_mutex_lock(&g_state_lock);
		g_pos_secs = secs;
		pthread_mutex_unlock(&g_state_lock);
		soap_reply(fd, SVC, action, "");
		return;
	}

	if (strcmp(action, "Next") == 0) {
		bool had_next = false;
		char nuri[DMRD_URI_MAX] = "", nmeta[DMRD_META_MAX] = "";
		pthread_mutex_lock(&g_state_lock);
		if (g_next_uri[0]) {
			had_next = true;
			snprintf(nuri, sizeof(nuri), "%s", g_next_uri);
			snprintf(nmeta, sizeof(nmeta), "%s", g_next_meta);
			snprintf(g_cur_uri, sizeof(g_cur_uri), "%s", nuri);
			snprintf(g_cur_meta, sizeof(g_cur_meta), "%s", nmeta);
			g_next_uri[0] = '\0';
			g_next_meta[0] = '\0';
			g_pos_secs = 0;
			g_dur_secs = 0;
			g_uri_pending = false;
			g_tstate = ST_TRANSITIONING;
		}
		pthread_mutex_unlock(&g_state_lock);

		if (had_next) {
			char cmd[DMRD_URI_MAX + 16];
			snprintf(cmd, sizeof(cmd), "set_uri:%s", nuri);
			streamer_send(cmd, NULL, 0);
			send_didl_meta(nmeta);
			streamer_send("play@0", NULL, 0);
			gena_notify_all(SVC_AVT);
		}
		soap_reply(fd, SVC, action, "");
		return;
	}

	if (strcmp(action, "Previous") == 0) {
		pthread_mutex_lock(&g_state_lock);
		bool has_uri = g_cur_uri[0] != '\0';
		pthread_mutex_unlock(&g_state_lock);
		if (has_uri) {
			streamer_send("seek@0", NULL, 0);
			pthread_mutex_lock(&g_state_lock);
			g_pos_secs = 0;
			pthread_mutex_unlock(&g_state_lock);
		}
		soap_reply(fd, SVC, action, "");
		return;
	}

	if (strcmp(action, "GetTransportInfo") == 0) {
		pthread_mutex_lock(&g_state_lock);
		transport_state_t st = g_tstate;
		pthread_mutex_unlock(&g_state_lock);

		char inner[256];
		snprintf(inner, sizeof(inner),
				 "<CurrentTransportState>%s</CurrentTransportState>"
				 "<CurrentTransportStatus>OK</CurrentTransportStatus>"
				 "<CurrentSpeed>1</CurrentSpeed>",
				 state_name(st));
		soap_reply(fd, SVC, action, inner);
		return;
	}

	if (strcmp(action, "GetPositionInfo") == 0) {
		pthread_mutex_lock(&g_state_lock);
		transport_state_t st = g_tstate;
		int pos = g_pos_secs;
		int dur = g_dur_secs;
		char uri[DMRD_URI_MAX], meta[DMRD_META_MAX];
		snprintf(uri, sizeof(uri), "%s", g_cur_uri);
		snprintf(meta, sizeof(meta), "%s", g_cur_meta);
		pthread_mutex_unlock(&g_state_lock);

		if (st == ST_PLAYING || st == ST_PAUSED) {
			char ans[64];
			if (streamer_send("get_position_info", ans, sizeof(ans))) {
				int p = 0, d = 0;
				if (sscanf(ans, "%d@%d", &p, &d) == 2) {
					pos = p;
					dur = d;
					pthread_mutex_lock(&g_state_lock);
					g_pos_secs = p;
					g_dur_secs = d;
					pthread_mutex_unlock(&g_state_lock);
				}
			}
		} else {
			pos = 0; // Never report advancing position when not actually playing
		}

		char rel[16], dur_str[16];
		format_hms(pos, rel);
		format_hms(dur, dur_str);
		sbuf_t inner;
		sbuf_init(&inner);
		sbuf_append(&inner, "<Track>"); sbuf_append(&inner, uri[0] ? "1" : "0"); sbuf_append(&inner, "</Track>");
		sbuf_append(&inner, "<TrackDuration>"); sbuf_append(&inner, dur_str); sbuf_append(&inner, "</TrackDuration>");
		sbuf_append(&inner, "<TrackMetaData>"); sbuf_append_xml(&inner, meta); sbuf_append(&inner, "</TrackMetaData>");
		sbuf_append(&inner, "<TrackURI>"); sbuf_append_xml(&inner, uri); sbuf_append(&inner, "</TrackURI>");
		sbuf_append(&inner, "<RelTime>"); sbuf_append(&inner, rel); sbuf_append(&inner, "</RelTime>");
		sbuf_append(&inner, "<AbsTime>"); sbuf_append(&inner, rel); sbuf_append(&inner, "</AbsTime>");
		sbuf_append(&inner, "<RelCount>2147483647</RelCount><AbsCount>2147483647</AbsCount>");
		soap_reply(fd, SVC, action, inner.data ? inner.data : "");
		sbuf_free(&inner);
		return;
	}

	if (strcmp(action, "GetMediaInfo") == 0) {
		pthread_mutex_lock(&g_state_lock);
		int dur = g_dur_secs;
		char uri[DMRD_URI_MAX], meta[DMRD_META_MAX], nuri[DMRD_URI_MAX], nmeta[DMRD_META_MAX];
		snprintf(uri, sizeof(uri), "%s", g_cur_uri);
		snprintf(meta, sizeof(meta), "%s", g_cur_meta);
		snprintf(nuri, sizeof(nuri), "%s", g_next_uri);
		snprintf(nmeta, sizeof(nmeta), "%s", g_next_meta);
		pthread_mutex_unlock(&g_state_lock);

		char dur_str[16];
		format_hms(dur, dur_str);
		sbuf_t inner;
		sbuf_init(&inner);
		sbuf_append(&inner, "<NrTracks>"); sbuf_append(&inner, uri[0] ? "1" : "0"); sbuf_append(&inner, "</NrTracks>");
		sbuf_append(&inner, "<MediaDuration>"); sbuf_append(&inner, dur_str); sbuf_append(&inner, "</MediaDuration>");
		sbuf_append(&inner, "<CurrentURI>"); sbuf_append_xml(&inner, uri); sbuf_append(&inner, "</CurrentURI>");
		sbuf_append(&inner, "<CurrentURIMetaData>"); sbuf_append_xml(&inner, meta); sbuf_append(&inner, "</CurrentURIMetaData>");
		sbuf_append(&inner, "<NextURI>"); sbuf_append_xml(&inner, nuri); sbuf_append(&inner, "</NextURI>");
		sbuf_append(&inner, "<NextURIMetaData>"); sbuf_append_xml(&inner, nmeta); sbuf_append(&inner, "</NextURIMetaData>");
		sbuf_append(&inner, "<PlayMedium>NETWORK</PlayMedium><RecordMedium>NOT_IMPLEMENTED</RecordMedium><WriteStatus>NOT_IMPLEMENTED</WriteStatus>");
		soap_reply(fd, SVC, action, inner.data ? inner.data : "");
		sbuf_free(&inner);
		return;
	}

	if (strcmp(action, "GetDeviceCapabilities") == 0) {
		soap_reply(fd, SVC, action,
				   "<PlayMedia>NETWORK</PlayMedia>"
				   "<RecMedia>NOT_IMPLEMENTED</RecMedia>"
				   "<RecQualityModes>NOT_IMPLEMENTED</RecQualityModes>");
		return;
	}

	if (strcmp(action, "GetTransportSettings") == 0) {
		soap_reply(fd, SVC, action,
				   "<PlayMode>NORMAL</PlayMode>"
				   "<RecQualityMode>NOT_IMPLEMENTED</RecQualityMode>");
		return;
	}

	if (strcmp(action, "GetCurrentTransportActions") == 0) {
		pthread_mutex_lock(&g_state_lock);
		transport_state_t st = g_tstate;
		pthread_mutex_unlock(&g_state_lock);
		char inner[128];
		snprintf(inner, sizeof(inner), "<Actions>%s</Actions>", state_actions(st));
		soap_reply(fd, SVC, action, inner);
		return;
	}

	soap_fault(fd, 401, "Invalid Action");
}

static void sync_volume_from_streamer(void) {
	char ans[32];
	if (!streamer_send("get_volume", ans, sizeof(ans)) || !ans[0]) {
		return;
	}
	int vol = atoi(ans);
	if (vol < 0) vol = 0;
	if (vol > 100) vol = 100;
	pthread_mutex_lock(&g_state_lock);
	g_volume = vol;
	g_muted = (vol == 0);
	if (vol > 0) {
		g_unmuted_volume = vol;
	}
	pthread_mutex_unlock(&g_state_lock);
}

static void handle_renderingcontrol(int fd, const char *action, const char *body) {
	static const char SVC[] = "urn:schemas-upnp-org:service:RenderingControl:1";

	if (strcmp(action, "GetVolume") == 0) {
		sync_volume_from_streamer();
		pthread_mutex_lock(&g_state_lock);
		int vol = g_volume;
		pthread_mutex_unlock(&g_state_lock);
		char inner[64];
		snprintf(inner, sizeof(inner), "<CurrentVolume>%d</CurrentVolume>", vol);
		soap_reply(fd, SVC, action, inner);
		return;
	}

	if (strcmp(action, "SetVolume") == 0) {
		char vstr[32] = "";
		xml_extract_tag(body, "DesiredVolume", vstr, sizeof(vstr));
		int vol = atoi(vstr);
		if (vol < 0) vol = 0;
		if (vol > 100) vol = 100;

		pthread_mutex_lock(&g_state_lock);
		g_volume = vol;
		if (vol > 0) {
			g_muted = false;
			g_unmuted_volume = vol;
		}
		pthread_mutex_unlock(&g_state_lock);

		char cmd[32];
		snprintf(cmd, sizeof(cmd), "set_volume@%d", vol);
		streamer_send(cmd, NULL, 0);
		soap_reply(fd, SVC, action, "");
		gena_notify_all(SVC_RCS);
		return;
	}

	if (strcmp(action, "GetMute") == 0) {
		pthread_mutex_lock(&g_state_lock);
		bool muted = g_muted;
		pthread_mutex_unlock(&g_state_lock);
		soap_reply(fd, SVC, action, muted ? "<CurrentMute>1</CurrentMute>" : "<CurrentMute>0</CurrentMute>");
		return;
	}

	if (strcmp(action, "SetMute") == 0) {
		char mstr[32] = "";
		xml_extract_tag(body, "DesiredMute", mstr, sizeof(mstr));
		bool mute = strcmp(mstr, "1") == 0 || strcasecmp(mstr, "true") == 0;
		int target_vol;
		pthread_mutex_lock(&g_state_lock);
		if (mute && !g_muted) {
			if (g_volume > 0) {
				g_unmuted_volume = g_volume;
			}
			g_muted = true;
			g_volume = 0;
			target_vol = 0;
		} else if (!mute && g_muted) {
			g_muted = false;
			g_volume = g_unmuted_volume > 0 ? g_unmuted_volume : 50;
			target_vol = g_volume;
		} else {
			target_vol = -1;
		}
		pthread_mutex_unlock(&g_state_lock);
		if (target_vol >= 0) {
			char cmd[32];
			snprintf(cmd, sizeof(cmd), "set_volume@%d", target_vol);
			streamer_send(cmd, NULL, 0);
		}
		soap_reply(fd, SVC, action, "");
		gena_notify_all(SVC_RCS);
		return;
	}

	if (strcmp(action, "ListPresets") == 0) {
		soap_reply(fd, SVC, action, "<CurrentPresetNameList>FactoryDefaults</CurrentPresetNameList>");
		return;
	}

	if (strcmp(action, "SelectPreset") == 0) {
		soap_reply(fd, SVC, action, "");
		return;
	}

	soap_fault(fd, 401, "Invalid Action");
}

static void handle_connectionmanager(int fd, const char *action) {
	static const char SVC[] = "urn:schemas-upnp-org:service:ConnectionManager:1";

	if (strcmp(action, "GetProtocolInfo") == 0) {
		sbuf_t inner;
		sbuf_init(&inner);
		sbuf_append(&inner, "<Source></Source><Sink>");
		sbuf_append_xml(&inner, PROTOCOL_SINK);
		sbuf_append(&inner, "</Sink>");
		soap_reply(fd, SVC, action, inner.data ? inner.data : "");
		sbuf_free(&inner);
		return;
	}

	if (strcmp(action, "GetCurrentConnectionIDs") == 0) {
		soap_reply(fd, SVC, action, "<ConnectionIDs>0</ConnectionIDs>");
		return;
	}

	if (strcmp(action, "GetCurrentConnectionInfo") == 0) {
		soap_reply(fd, SVC, action,
				   "<RcsID>0</RcsID><AVTransportID>0</AVTransportID>"
				   "<ProtocolInfo></ProtocolInfo><PeerConnectionManager></PeerConnectionManager>"
				   "<PeerConnectionID>-1</PeerConnectionID><Direction>Input</Direction><Status>OK</Status>");
		return;
	}

	soap_fault(fd, 401, "Invalid Action");
}

// ---------------------------------------------------------------------------
// HTTP server
// ---------------------------------------------------------------------------

static bool header_get(const char *headers, const char *name, char *out, size_t out_size) {
	size_t nlen = strlen(name);
	const char *line = headers;
	while (line && *line) {
		if (strncasecmp(line, name, nlen) == 0 && line[nlen] == ':') {
			const char *v = line + nlen + 1;
			while (*v == ' ' || *v == '\t') {
				v++;
			}
			size_t len = strcspn(v, "\r\n");
			if (len >= out_size) {
				len = out_size - 1;
			}
			memcpy(out, v, len);
			out[len] = '\0';
			return true;
		}
		line = strchr(line, '\n');
		if (line) {
			line++;
		}
	}
	return false;
}

static bool path_to_svc(const char *path, svc_kind_t *out) {
	if (strcmp(path, "/upnp/event/avtransport") == 0) { *out = SVC_AVT; return true; }
	if (strcmp(path, "/upnp/event/renderingcontrol") == 0) { *out = SVC_RCS; return true; }
	if (strcmp(path, "/upnp/event/connectionmanager") == 0) { *out = SVC_CM; return true; }
	return false;
}

static void handle_subscribe(int fd, const char *path, const char *headers) {
	svc_kind_t svc;
	if (!path_to_svc(path, &svc)) {
		http_send(fd, "404 Not Found", "text/plain", NULL, "Not Found", 9);
		return;
	}

	char sid_hdr[64] = "";
	char cb_hdr[512] = "";
	char to_hdr[64] = "";
	header_get(headers, "SID", sid_hdr, sizeof(sid_hdr));
	header_get(headers, "CALLBACK", cb_hdr, sizeof(cb_hdr));
	header_get(headers, "TIMEOUT", to_hdr, sizeof(to_hdr));

	int timeout_s = 1800;
	if (strncasecmp(to_hdr, "Second-", 7) == 0) {
		int v = atoi(to_hdr + 7);
		if (v >= 60 && v <= 86400) {
			timeout_s = v;
		}
	}

	if (sid_hdr[0]) {
		// Subscription renewal
		bool found = false;
		pthread_mutex_lock(&g_sub_lock);
		for (int i = 0; i < DMRD_MAX_SUBS; i++) {
			if (g_subs[i].active && strcmp(g_subs[i].sid, sid_hdr) == 0) {
				g_subs[i].expires_ms = now_ms() + (long long)timeout_s * 1000LL;
				found = true;
				break;
			}
		}
		pthread_mutex_unlock(&g_sub_lock);
		if (!found) {
			http_send(fd, "412 Precondition Failed", NULL, NULL, NULL, 0);
			return;
		}
		char extra[160];
		snprintf(extra, sizeof(extra), "SID: %s\r\nTIMEOUT: Second-%d\r\n", sid_hdr, timeout_s);
		http_send(fd, "200 OK", NULL, extra, NULL, 0);
		return;
	}

	char host[128], cpath[512];
	int port = 0;
	if (!parse_callback_url(cb_hdr, host, sizeof(host), &port, cpath, sizeof(cpath))) {
		http_send(fd, "412 Precondition Failed", NULL, NULL, NULL, 0);
		return;
	}

	char sub_uuid[40];
	generate_uuid_v4(sub_uuid);
	gena_sub_t snap;
	memset(&snap, 0, sizeof(snap));

	long long now = now_ms();
	int slot = -1;
	pthread_mutex_lock(&g_sub_lock);
	for (int i = 0; i < DMRD_MAX_SUBS; i++) {
		if (!g_subs[i].active || g_subs[i].expires_ms <= now) {
			slot = i;
			break;
		}
	}
	if (slot < 0) {
		slot = 0; // evict oldest slot
	}
	gena_sub_t *s = &g_subs[slot];
	memset(s, 0, sizeof(*s));
	s->active = true;
	s->svc = svc;
	snprintf(s->sid, sizeof(s->sid), "uuid:%s", sub_uuid);
	snprintf(s->host, sizeof(s->host), "%s", host);
	s->port = port;
	snprintf(s->path, sizeof(s->path), "%s", cpath);
	s->seq = 1; // 0 is sent right now
	s->expires_ms = now + (long long)timeout_s * 1000LL;
	snap = *s;
	pthread_mutex_unlock(&g_sub_lock);

	char extra[160];
	snprintf(extra, sizeof(extra), "SID: %s\r\nTIMEOUT: Second-%d\r\n", snap.sid, timeout_s);
	http_send(fd, "200 OK", NULL, extra, NULL, 0);

	if (svc == SVC_RCS) {
		sync_volume_from_streamer();
	}
	char *body = build_event_body(svc);
	if (body) {
		dispatch_notify(&snap, 0, body);
		free(body);
	}
}

static void handle_unsubscribe(int fd, const char *headers) {
	char sid_hdr[64] = "";
	header_get(headers, "SID", sid_hdr, sizeof(sid_hdr));
	bool found = false;
	pthread_mutex_lock(&g_sub_lock);
	for (int i = 0; i < DMRD_MAX_SUBS; i++) {
		if (g_subs[i].active && strcmp(g_subs[i].sid, sid_hdr) == 0) {
			g_subs[i].active = false;
			found = true;
			break;
		}
	}
	pthread_mutex_unlock(&g_sub_lock);
	http_send(fd, found ? "200 OK" : "412 Precondition Failed", NULL, NULL, NULL, 0);
}

static void handle_http_client(int fd) {
	struct timeval tv = {.tv_sec = 5, .tv_usec = 0};
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

	char *buf = malloc(DMRD_HTTP_REQ_MAX + 1);
	if (!buf) {
		close(fd);
		return;
	}
	size_t used = 0;
	char *hdr_end = NULL;
	while (used < DMRD_HTTP_REQ_MAX) {
		ssize_t n = recv(fd, buf + used, DMRD_HTTP_REQ_MAX - used, 0);
		if (n <= 0) {
			break;
		}
		used += (size_t)n;
		buf[used] = '\0';
		hdr_end = strstr(buf, "\r\n\r\n");
		if (hdr_end) {
			break;
		}
	}
	if (!hdr_end) {
		free(buf);
		close(fd);
		return;
	}
	size_t hdr_len = (size_t)(hdr_end - buf) + 4;
	*hdr_end = '\0';

	char cl_str[32] = "";
	size_t content_len = 0;
	if (header_get(buf, "Content-Length", cl_str, sizeof(cl_str))) {
		long v = strtol(cl_str, NULL, 10);
		if (v > 0) {
			content_len = (size_t)v;
			if (hdr_len + content_len > DMRD_HTTP_REQ_MAX) {
				content_len = DMRD_HTTP_REQ_MAX - hdr_len;
			}
		}
	}
	while (used < hdr_len + content_len) {
		ssize_t n = recv(fd, buf + used, (hdr_len + content_len) - used, 0);
		if (n <= 0) {
			break;
		}
		used += (size_t)n;
	}
	buf[used] = '\0';
	const char *body = buf + hdr_len;

	char method[16] = "", path[256] = "";
	if (sscanf(buf, "%15s %255s", method, path) != 2) {
		free(buf);
		close(fd);
		return;
	}
	char *q = strchr(path, '?');
	if (q) {
		*q = '\0';
	}

	if (strcmp(method, "GET") == 0 || strcmp(method, "HEAD") == 0) {
		bool head = strcmp(method, "HEAD") == 0;
		if (strcmp(path, "/description.xml") == 0 || strcmp(path, "/") == 0) {
			char *xml = build_description_xml();
			if (xml) {
				http_send(fd, "200 OK", "text/xml; charset=\"utf-8\"", NULL, head ? NULL : xml, strlen(xml));
				free(xml);
			}
		} else if (strcmp(path, "/upnp/scpd/avtransport.xml") == 0) {
			http_send(fd, "200 OK", "text/xml; charset=\"utf-8\"", NULL, head ? NULL : SCPD_AVTRANSPORT,
					  sizeof(SCPD_AVTRANSPORT) - 1);
		} else if (strcmp(path, "/upnp/scpd/renderingcontrol.xml") == 0) {
			http_send(fd, "200 OK", "text/xml; charset=\"utf-8\"", NULL, head ? NULL : SCPD_RENDERINGCONTROL,
					  sizeof(SCPD_RENDERINGCONTROL) - 1);
		} else if (strcmp(path, "/upnp/scpd/connectionmanager.xml") == 0) {
			http_send(fd, "200 OK", "text/xml; charset=\"utf-8\"", NULL, head ? NULL : SCPD_CONNECTIONMANAGER,
					  sizeof(SCPD_CONNECTIONMANAGER) - 1);
		} else {
			http_send(fd, "404 Not Found", "text/plain", NULL, "Not Found", 9);
		}
	} else if (strcmp(method, "POST") == 0) {
		char soap_hdr[256] = "";
		char action[64] = "";
		if (header_get(buf, "SOAPACTION", soap_hdr, sizeof(soap_hdr))) {
			char *hash = strchr(soap_hdr, '#');
			if (hash) {
				hash++;
				size_t len = strcspn(hash, "\" \t\r\n");
				if (len >= sizeof(action)) {
					len = sizeof(action) - 1;
				}
				memcpy(action, hash, len);
				action[len] = '\0';
			}
		}
		if (strcmp(path, "/upnp/control/avtransport") == 0) {
			handle_avtransport(fd, action, body);
		} else if (strcmp(path, "/upnp/control/renderingcontrol") == 0) {
			handle_renderingcontrol(fd, action, body);
		} else if (strcmp(path, "/upnp/control/connectionmanager") == 0) {
			handle_connectionmanager(fd, action);
		} else {
			http_send(fd, "404 Not Found", "text/plain", NULL, "Not Found", 9);
		}
	} else if (strcmp(method, "SUBSCRIBE") == 0) {
		handle_subscribe(fd, path, buf);
	} else if (strcmp(method, "UNSUBSCRIBE") == 0) {
		handle_unsubscribe(fd, buf);
	} else {
		http_send(fd, "405 Method Not Allowed", NULL, NULL, NULL, 0);
	}

	free(buf);
	close(fd);
}

static void *http_client_thread(void *arg) {
	int fd = (int)(intptr_t)arg;
	handle_http_client(fd);
	return NULL;
}

static int start_http_listener(void) {
	for (int i = 0; i < DMRD_PORT_TRIES; i++) {
		int port = cfg_port + i;
		int fd = socket(AF_INET, SOCK_STREAM, 0);
		if (fd < 0) {
			return -1;
		}
		int one = 1;
		setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
		struct sockaddr_in sin;
		memset(&sin, 0, sizeof(sin));
		sin.sin_family = AF_INET;
		sin.sin_addr.s_addr = htonl(INADDR_ANY);
		sin.sin_port = htons((uint16_t)port);
		if (bind(fd, (struct sockaddr *)&sin, sizeof(sin)) == 0 && listen(fd, 16) == 0) {
			g_http_port = port;
			return fd;
		}
		close(fd);
	}
	return -1;
}

// ---------------------------------------------------------------------------
// SSDP multicast discovery (239.255.255.250:1900)
// ---------------------------------------------------------------------------

static const char *const SSDP_NTS[] = {
	"upnp:rootdevice",
	NULL, // placeholder for uuid:<g_uuid>
	"urn:schemas-upnp-org:device:MediaRenderer:1",
	"urn:schemas-upnp-org:service:AVTransport:1",
	"urn:schemas-upnp-org:service:RenderingControl:1",
	"urn:schemas-upnp-org:service:ConnectionManager:1",
};

static void ssdp_send_notify(int sock, const char *nts) {
	char ip[INET_ADDRSTRLEN];
	get_lan_ip(ip);

	struct sockaddr_in dst;
	memset(&dst, 0, sizeof(dst));
	dst.sin_family = AF_INET;
	dst.sin_port = htons(1900);
	dst.sin_addr.s_addr = inet_addr("239.255.255.250");

	for (size_t i = 0; i < sizeof(SSDP_NTS) / sizeof(SSDP_NTS[0]); i++) {
		char nt[96], usn[160];
		if (SSDP_NTS[i]) {
			snprintf(nt, sizeof(nt), "%s", SSDP_NTS[i]);
			snprintf(usn, sizeof(usn), "uuid:%s::%s", g_uuid, SSDP_NTS[i]);
		} else {
			snprintf(nt, sizeof(nt), "uuid:%s", g_uuid);
			snprintf(usn, sizeof(usn), "uuid:%s", g_uuid);
		}
		char pkt[512];
		int n;
		if (strcmp(nts, "ssdp:alive") == 0) {
			n = snprintf(pkt, sizeof(pkt),
						 "NOTIFY * HTTP/1.1\r\n"
						 "HOST: 239.255.255.250:1900\r\n"
						 "CACHE-CONTROL: max-age=1800\r\n"
						 "LOCATION: http://%s:%d/description.xml\r\n"
						 "NT: %s\r\n"
						 "NTS: ssdp:alive\r\n"
						 "SERVER: " DMRD_SERVER_HDR "\r\n"
						 "USN: %s\r\n"
						 "\r\n",
						 ip, g_http_port, nt, usn);
		} else {
			n = snprintf(pkt, sizeof(pkt),
						 "NOTIFY * HTTP/1.1\r\n"
						 "HOST: 239.255.255.250:1900\r\n"
						 "NT: %s\r\n"
						 "NTS: ssdp:byebye\r\n"
						 "USN: %s\r\n"
						 "\r\n",
						 nt, usn);
		}
		if (n > 0 && (size_t)n < sizeof(pkt)) {
			sendto(sock, pkt, (size_t)n, 0, (struct sockaddr *)&dst, sizeof(dst));
		}
	}
}

static void ssdp_reply_msearch(int sock, const struct sockaddr_in *from, const char *st) {
	char ip[INET_ADDRSTRLEN];
	get_lan_ip(ip);

	bool all = strcasecmp(st, "ssdp:all") == 0;
	for (size_t i = 0; i < sizeof(SSDP_NTS) / sizeof(SSDP_NTS[0]); i++) {
		char target[96], usn[160];
		if (SSDP_NTS[i]) {
			snprintf(target, sizeof(target), "%s", SSDP_NTS[i]);
			snprintf(usn, sizeof(usn), "uuid:%s::%s", g_uuid, SSDP_NTS[i]);
		} else {
			snprintf(target, sizeof(target), "uuid:%s", g_uuid);
			snprintf(usn, sizeof(usn), "uuid:%s", g_uuid);
		}
		if (!all && strcasecmp(st, target) != 0) {
			continue;
		}
		char pkt[512];
		int n = snprintf(pkt, sizeof(pkt),
						 "HTTP/1.1 200 OK\r\n"
						 "CACHE-CONTROL: max-age=1800\r\n"
						 "EXT:\r\n"
						 "LOCATION: http://%s:%d/description.xml\r\n"
						 "SERVER: " DMRD_SERVER_HDR "\r\n"
						 "ST: %s\r\n"
						 "USN: %s\r\n"
						 "\r\n",
						 ip, g_http_port, target, usn);
		if (n > 0 && (size_t)n < sizeof(pkt)) {
			sendto(sock, pkt, (size_t)n, 0, (const struct sockaddr *)from, sizeof(*from));
		}
	}
}

static int g_ssdp_tx_sock = -1;

static void *ssdp_worker(void *unused) {
	(void)unused;
	int rx = socket(AF_INET, SOCK_DGRAM, 0);
	int tx = socket(AF_INET, SOCK_DGRAM, 0);
	if (rx < 0 || tx < 0) {
		if (rx >= 0) close(rx);
		if (tx >= 0) close(tx);
		return NULL;
	}
	int one = 1;
	setsockopt(rx, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
#ifdef SO_REUSEPORT
	setsockopt(rx, SOL_SOCKET, SO_REUSEPORT, &one, sizeof(one));
#endif
	struct sockaddr_in sin;
	memset(&sin, 0, sizeof(sin));
	sin.sin_family = AF_INET;
	sin.sin_addr.s_addr = htonl(INADDR_ANY);
	sin.sin_port = htons(1900);
	if (bind(rx, (struct sockaddr *)&sin, sizeof(sin)) != 0) {
		close(rx);
		close(tx);
		return NULL;
	}

	struct ip_mreq mreq;
	memset(&mreq, 0, sizeof(mreq));
	mreq.imr_multiaddr.s_addr = inet_addr("239.255.255.250");
	mreq.imr_interface.s_addr = htonl(INADDR_ANY);
	setsockopt(rx, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq));

	unsigned char ttl = 4;
	setsockopt(tx, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl));
	g_ssdp_tx_sock = tx;

	ssdp_send_notify(tx, "ssdp:alive");
	long long next_alive = now_ms() + 60000;

	while (!g_stopping) {
		struct pollfd pfd = {.fd = rx, .events = POLLIN};
		int ready = poll(&pfd, 1, 1000);
		if (ready > 0 && (pfd.revents & POLLIN)) {
			char buf[2048];
			struct sockaddr_in from;
			socklen_t flen = sizeof(from);
			ssize_t n = recvfrom(rx, buf, sizeof(buf) - 1, 0, (struct sockaddr *)&from, &flen);
			if (n > 0) {
				buf[n] = '\0';
				if (strncasecmp(buf, "M-SEARCH ", 9) == 0) {
					char st[128] = "";
					if (header_get(buf, "ST", st, sizeof(st)) && st[0]) {
						ssdp_reply_msearch(tx, &from, st);
					}
				}
			}
		}
		if (now_ms() >= next_alive) {
			ssdp_send_notify(tx, "ssdp:alive");
			next_alive = now_ms() + 60000;
		}
	}

	ssdp_send_notify(tx, "ssdp:byebye");
	g_ssdp_tx_sock = -1;
	close(rx);
	close(tx);
	return NULL;
}

// ---------------------------------------------------------------------------
// UNIX control server (/data/dmr_control, receiving updates from sonix-player)
// ---------------------------------------------------------------------------

static void handle_control_msg(const char *msg) {
	if (strcmp(msg, "exit") == 0) {
		g_stopping = 1;
		return;
	}

	if (strcmp(msg, "play") == 0) {
		bool changed = false;
		pthread_mutex_lock(&g_state_lock);
		if (g_tstate != ST_PLAYING) {
			g_tstate = ST_PLAYING;
			changed = true;
		}
		pthread_mutex_unlock(&g_state_lock);
		if (changed) {
			gena_notify_all(SVC_AVT);
		}
		return;
	}

	if (strcmp(msg, "pause") == 0) {
		bool changed = false;
		pthread_mutex_lock(&g_state_lock);
		if (g_tstate != ST_PAUSED) {
			g_tstate = ST_PAUSED;
			changed = true;
		}
		pthread_mutex_unlock(&g_state_lock);
		if (changed) {
			gena_notify_all(SVC_AVT);
		}
		return;
	}

	if (strcmp(msg, "stop") == 0) {
		bool changed = false;
		pthread_mutex_lock(&g_state_lock);
		if (g_tstate != ST_STOPPED && g_tstate != ST_NO_MEDIA) {
			g_tstate = ST_STOPPED;
			changed = true;
		}
		g_pos_secs = 0;
		pthread_mutex_unlock(&g_state_lock);
		if (changed) {
			gena_notify_all(SVC_AVT);
		}
		return;
	}

	if (strcmp(msg, "play_finish") == 0 || strcmp(msg, "next") == 0) {
		bool is_next_btn = strcmp(msg, "next") == 0;
		char nuri[DMRD_URI_MAX] = "", nmeta[DMRD_META_MAX] = "";
		bool changed = false;
		pthread_mutex_lock(&g_state_lock);
		if (g_next_uri[0]) {
			snprintf(nuri, sizeof(nuri), "%s", g_next_uri);
			snprintf(nmeta, sizeof(nmeta), "%s", g_next_meta);
			snprintf(g_cur_uri, sizeof(g_cur_uri), "%s", nuri);
			snprintf(g_cur_meta, sizeof(g_cur_meta), "%s", nmeta);
			g_next_uri[0] = '\0';
			g_next_meta[0] = '\0';
			g_pos_secs = 0;
			g_dur_secs = 0;
			g_uri_pending = false;
			g_tstate = ST_TRANSITIONING;
			changed = true;
		} else if (!is_next_btn) {
			g_tstate = ST_STOPPED;
			g_pos_secs = 0;
			changed = true;
		}
		pthread_mutex_unlock(&g_state_lock);

		if (nuri[0]) {
			char cmd[DMRD_URI_MAX + 16];
			snprintf(cmd, sizeof(cmd), "set_uri:%s", nuri);
			streamer_send(cmd, NULL, 0);
			send_didl_meta(nmeta);
			streamer_send("play@0", NULL, 0);
		}
		if (changed) {
			gena_notify_all(SVC_AVT);
		}
		return;
	}

	if (strcmp(msg, "previous") == 0) {
		pthread_mutex_lock(&g_state_lock);
		bool has_uri = g_cur_uri[0] != '\0';
		pthread_mutex_unlock(&g_state_lock);
		if (has_uri) {
			streamer_send("seek@0", NULL, 0);
			pthread_mutex_lock(&g_state_lock);
			g_pos_secs = 0;
			pthread_mutex_unlock(&g_state_lock);
		}
		return;
	}

	if (strncmp(msg, "set_volume@", 11) == 0) {
		int vol = atoi(msg + 11);
		if (vol < 0) vol = 0;
		if (vol > 100) vol = 100;
		bool changed = false;
		pthread_mutex_lock(&g_state_lock);
		if (vol != g_volume) {
			g_volume = vol;
			g_muted = (vol == 0);
			if (vol > 0) {
				g_unmuted_volume = vol;
			}
			changed = true;
		}
		pthread_mutex_unlock(&g_state_lock);
		if (changed) {
			gena_notify_all(SVC_RCS);
		}
		return;
	}

	if (strncmp(msg, "set_position@", 13) == 0) {
		int pos = 0, dur = 0;
		if (sscanf(msg + 13, "%d@%d", &pos, &dur) == 2) {
			bool dur_changed = false;
			pthread_mutex_lock(&g_state_lock);
			g_pos_secs = pos;
			if (dur != g_dur_secs) {
				g_dur_secs = dur;
				dur_changed = true;
			}
			pthread_mutex_unlock(&g_state_lock);
			if (dur_changed) {
				gena_notify_all(SVC_AVT);
			}
		}
		return;
	}

	if (strncmp(msg, "set_duration@", 13) == 0) {
		int dur = atoi(msg + 13);
		bool dur_changed = false;
		pthread_mutex_lock(&g_state_lock);
		if (dur != g_dur_secs) {
			g_dur_secs = dur;
			dur_changed = true;
		}
		pthread_mutex_unlock(&g_state_lock);
		if (dur_changed) {
			gena_notify_all(SVC_AVT);
		}
		return;
	}
}

static void *control_worker(void *arg) {
	int lfd = (int)(intptr_t)arg;
	while (!g_stopping) {
		struct pollfd pfd = {.fd = lfd, .events = POLLIN};
		if (poll(&pfd, 1, 500) <= 0) {
			continue;
		}
		int cfd = accept(lfd, NULL, NULL);
		if (cfd < 0) {
			continue;
		}
		struct timeval tv = {.tv_sec = 2, .tv_usec = 0};
		setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
		char buf[256];
		ssize_t n = recv(cfd, buf, sizeof(buf) - 1, 0);
		close(cfd);
		if (n > 0) {
			buf[n] = '\0';
			handle_control_msg(buf);
		}
	}
	return NULL;
}

static int start_control_listener(void) {
	unlink(cfg_control_sock);
	int fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0) {
		return -1;
	}
	struct sockaddr_un addr;
	memset(&addr, 0, sizeof(addr));
	addr.sun_family = AF_UNIX;
	snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", cfg_control_sock);
	if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(fd, 16) != 0) {
		close(fd);
		return -1;
	}
	chmod(cfg_control_sock, 0666);
	return fd;
}

// ---------------------------------------------------------------------------
// Main
// ---------------------------------------------------------------------------

int main(int argc, char **argv) {
	const char *env;
	if ((env = getenv("DMRD_STREAMER_SOCKET")) && env[0]) cfg_streamer_sock = env;
	if ((env = getenv("DMRD_CONTROL_SOCKET")) && env[0]) cfg_control_sock = env;
	if ((env = getenv("DMRD_UUID_PATH")) && env[0]) cfg_uuid_path = env;
	if ((env = getenv("DMRD_RESULT_PATH")) && env[0]) cfg_result_path = env;
	if ((env = getenv("DMRD_PORT")) && env[0]) cfg_port = atoi(env);
	if ((env = getenv("DMRD_NO_SSDP")) && env[0] == '1') cfg_no_ssdp = true;

	for (int i = 1; i < argc; i++) {
		if ((strcmp(argv[i], "-f") == 0 || strcmp(argv[i], "--friendly-name") == 0) && i + 1 < argc) {
			snprintf(cfg_friendly_name, sizeof(cfg_friendly_name), "%s", argv[++i]);
		} else if ((strcmp(argv[i], "-p") == 0 || strcmp(argv[i], "--port") == 0) && i + 1 < argc) {
			cfg_port = atoi(argv[++i]);
		} else if (strcmp(argv[i], "-u") == 0 && i + 1 < argc) {
			i++; // ignore legacy uuid override; persisted RFC 4122 UUID is authoritative
		}
	}
	if (cfg_port <= 0 || cfg_port > 65535) {
		cfg_port = DMRD_DEFAULT_PORT;
	}

	signal(SIGPIPE, SIG_IGN);
	signal(SIGTERM, handle_signal);
	signal(SIGINT, handle_signal);

	load_or_create_uuid();

	int http_fd = start_http_listener();
	if (http_fd < 0) {
		fprintf(stderr, "dmrd: cannot bind HTTP listener on port %d+: %s\n", cfg_port, strerror(errno));
		write_result_file("dlna_fail_init");
		return 1;
	}

	int ctl_fd = start_control_listener();
	if (ctl_fd < 0) {
		fprintf(stderr, "dmrd: cannot bind %s: %s\n", cfg_control_sock, strerror(errno));
		close(http_fd);
		write_result_file("dlna_fail_init");
		return 1;
	}

	pthread_t ctl_thread;
	bool ctl_live = pthread_create(&ctl_thread, NULL, control_worker, (void *)(intptr_t)ctl_fd) == 0;

	pthread_t ssdp_thread;
	bool ssdp_live = false;
	if (!cfg_no_ssdp) {
		ssdp_live = pthread_create(&ssdp_thread, NULL, ssdp_worker, NULL) == 0;
	}

	sync_volume_from_streamer();
	write_result_file("dlna_success_init");
	fprintf(stderr, "dmrd: ready name=\"%s\" uuid=%s port=%d\n", cfg_friendly_name, g_uuid, g_http_port);

	while (!g_stopping) {
		struct pollfd pfd = {.fd = http_fd, .events = POLLIN};
		if (poll(&pfd, 1, 500) <= 0) {
			continue;
		}
		int cfd = accept(http_fd, NULL, NULL);
		if (cfd < 0) {
			continue;
		}
		pthread_t t;
		if (pthread_create(&t, NULL, http_client_thread, (void *)(intptr_t)cfd) == 0) {
			pthread_detach(t);
		} else {
			handle_http_client(cfd);
		}
	}

	if (ssdp_live) {
		pthread_join(ssdp_thread, NULL);
	}
	if (ctl_live) {
		pthread_join(ctl_thread, NULL);
	}
	close(ctl_fd);
	unlink(cfg_control_sock);
	close(http_fd);
	return 0;
}
