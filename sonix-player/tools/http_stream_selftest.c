// Minimal host harness for http_stream_open() / http_stream_read() used by
// tools/dlna_selftest.py to verify chunked, unknown-length and ICY HTTP streams.

#include "src/system/net/http.h"

#include <stdio.h>
#include <stdlib.h>

// Stubs for symbols http.c references that are unused in plain http:// tests.
const char *tr(const char *k) { return k; }
void *tls_client(int fd, const char *host, char *err, size_t err_size) {
	(void)fd, (void)host, (void)err, (void)err_size;
	return NULL;
}
int tls_read(void *c, void *buf, int len) { (void)c, (void)buf, (void)len; return -1; }
int tls_write(void *c, const void *buf, int len) { (void)c, (void)buf, (void)len; return -1; }
void tls_free(void *c) { (void)c; }

int main(int argc, char **argv) {
	if (argc != 3) {
		fprintf(stderr, "usage: %s <url> <out_file>\n", argv[0]);
		return 2;
	}
	http_stream_t st;
	if (!http_stream_open(&st, argv[1], 5)) {
		fprintf(stderr, "http_stream_open failed\n");
		return 1;
	}
	FILE *out = fopen(argv[2], "wb");
	if (!out) {
		http_stream_close(&st);
		return 1;
	}
	char buf[4096];
	int n;
	while ((n = http_stream_read(&st, buf, sizeof(buf))) > 0) {
		if (fwrite(buf, 1, (size_t)n, out) != (size_t)n) {
			fclose(out);
			http_stream_close(&st);
			return 1;
		}
	}
	fclose(out);
	http_stream_close(&st);
	if (n < 0) {
		fprintf(stderr, "http_stream_read returned error\n");
		return 1;
	}
	printf("chunked=%d content_length=%ld content_type=%s\n", st.chunked ? 1 : 0, st.content_length, st.content_type);
	printf("icy_metaint=%d\n", st.icy_metaint);
	if (st.stream_title[0]) {
		printf("stream_title=%s\n", st.stream_title);
	}
	return 0;
}
