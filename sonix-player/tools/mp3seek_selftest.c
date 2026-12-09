// Host self-check for MP3 seeking (src/system/decode/decode.c).
//
// The bug behind it: an hour-long MP3 whose first frame sits behind 1044 bytes
// of zeros. dr_mp3 puts the start of the audio at byte 0, every helper that
// read a header "at the start" found none, the quick seek gave up and the
// background index was never started, so every seek was dr_mp3's brute force:
// half a minute decoding in the real-time playback thread, the interface
// frozen and the kernel throttling RT.
//
// Built from silent frames written here, so it needs nothing else:
//   - CBR behind zeros, and behind garbage holding a lone fake header: the
//     audio start is found, the bitrate is read, every seek lands exactly;
//   - VBR behind zeros: a quick point at once, the index in the background,
//     exact once it is in;
//   - an ID3v2 tag in the middle bigger than any resync window: the index
//     steps over it and covers the whole file;
//   - a stretch of garbage with no frame in it: no seek ever leaves more than
//     MP3_BRUTE_MAX_SECONDS to decode;
//   - a CUE track over a long VBR file starts on the sample.
// With `lame` on the PATH, a real VBR encode behind zeros is checked sample by
// sample against a straight decode. With a second argument, that file (the
// one from the report, which is not in git) is too, at the points the user
// seeked to.
//
//   make test                          (the command line is in the Makefile)
//   make test MP3_REPRO=/path/to/the/report.mp3
//   build_test/mp3seek_selftest dir [file.mp3]
//
// MP3_ASYNC_BYTES is lowered on the command line so that files of a few
// megabytes take the long-file path.

#include "src/system/decode/decode.c"

#include <strings.h>
#include <time.h>

bool has_extension(const char *name, const char *ext) {
	size_t a = strlen(name), b = strlen(ext);
	return a >= b && strcasecmp(name + a - b, ext) == 0;
}
void thread_be_background(const char *name) { (void)name; }

static int failures;
#define CHECK(cond, ...)                                                                                               \
	do {                                                                                                               \
		if (!(cond)) {                                                                                                 \
			printf("FAIL %s:%d: ", __FILE__, __LINE__);                                                                \
			printf(__VA_ARGS__);                                                                                       \
			printf("\n");                                                                                              \
			failures++;                                                                                                \
		}                                                                                                              \
	} while (0)

#define RATE 44100
#define SPF 1152

static const int KBPS[] = {0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320};

static double now(void) {
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

static uint32_t rng = 12345;
static uint32_t rnd(void) {
	rng = rng * 1664525u + 1013904223u;
	return rng >> 8;
}

// One silent MPEG-1 Layer III frame, 44.1 kHz joint stereo: header, side info
// all zero (main_data_begin 0, nothing coded), zeros after.
static size_t put_frame(FILE *f, int bri, int pad) {
	unsigned char fr[1500] = {0};
	size_t size = (size_t)(144000 * KBPS[bri] / RATE + pad);
	fr[0] = 0xff;
	fr[1] = 0xfb;
	fr[2] = (unsigned char)((bri << 4) | (pad << 1));
	fr[3] = 0x40;
	fwrite(fr, 1, size, f);
	return size;
}

// `frames` frames at `bri` (CBR, padded the way encoders pad), or at a random
// bitrate each when bri is 0.
static void put_frames(FILE *f, int frames, int bri) {
	for (int n = 0; n < frames; n++) {
		int b = bri ? bri : 5 + (int)(rnd() % 10);
		long long step = 144000LL * KBPS[b];
		int pad = (int)(((long long)(n + 1) * step / RATE - (long long)n * step / RATE) - step / RATE);
		put_frame(f, b, bri ? pad : 0);
	}
}

static void put_id3v2(FILE *f, long body) {
	unsigned char h[10] = {'I', 'D', '3', 3, 0, 0};
	h[6] = (unsigned char)((body >> 21) & 0x7f);
	h[7] = (unsigned char)((body >> 14) & 0x7f);
	h[8] = (unsigned char)((body >> 7) & 0x7f);
	h[9] = (unsigned char)(body & 0x7f);
	fwrite(h, 1, 10, f);
	for (long i = 0; i < body; i++) {
		// Cover-art-like bytes, sync words included.
		fputc((i % 97) == 0 ? 0xff : (int)(rnd() & 0xff), f);
	}
}

static void put_garbage(FILE *f, long bytes, bool fake_header) {
	for (long i = 0; i < bytes; i++) {
		int c = (int)(rnd() & 0xff);
		fputc(c == 0xff ? 0x7f : c, f); // no sync bytes...
	}
	if (fake_header) {
		static const unsigned char h[4] = {0xff, 0xfb, 0x90, 0x00}; // ...but one lone header
		fseek(f, -(long)(bytes / 2), SEEK_CUR);
		fwrite(h, 1, 4, f);
		fseek(f, 0, SEEK_END);
	}
}

static uint64_t read_to_end(decoder_t *dec) {
	static short buf[8192 * 2];
	uint64_t total = 0, got;
	while ((got = decoder_read_pcm_frames_s16(dec, 8192, buf)) > 0) {
		total += got;
	}
	return total;
}

// How many frames a straight decode of the whole file gives: the ground truth
// a seek is measured against (minimp3 drops the frame before a tag in the
// middle, for one).
static uint64_t straight_total(const char *path) {
	decoder_t *dec = decoder_open(path, DECODE_FORMAT_MP3);
	uint64_t total = dec ? read_to_end(dec) : 0;
	decoder_close(dec);
	return total;
}

// Whether what is bound leaves at most `limit` frames to decode to `target`:
// the property that keeps the playback thread from stalling.
static bool bounded(decoder_t *dec, uint64_t target, uint64_t before, uint64_t limit) {
	drmp3 *m = dec->impl.mp3;
	if (m->pSeekPoints && m->seekPointCount) {
		uint64_t from = 0;
		for (drmp3_uint32 i = 0; i < m->seekPointCount && m->pSeekPoints[i].pcmFrameIndex <= target; i++) {
			from = m->pSeekPoints[i].pcmFrameIndex;
		}
		return target - from <= limit;
	}
	return target == 0 || (target >= before && target - before <= limit);
}

static uint64_t brute_limit(decoder_t *dec) {
	uint64_t limit = (uint64_t)RATE * MP3_BRUTE_MAX_SECONDS;
	uint64_t spaced = 2 * mp3_spacing(RATE, dec->total_pcm_frames);
	return spaced > limit ? spaced : limit;
}

// Seeks, checks the seek was cheap and, with `exact`, that it landed on the
// frame asked for: what is left to read is exactly the rest of the file.
static void seek_and_check(const char *name, const char *path, decoder_t *dec, uint64_t total, uint64_t target,
						   bool exact) {
	uint64_t before = dec->impl.mp3->currentPCMFrame;
	int ok = decoder_seek_to_frame(dec, target);
	CHECK(ok, "%s: seek to %.1f s failed", name, (double)target / RATE);
	CHECK(bounded(dec, target, before, brute_limit(dec)), "%s: seek to %.1f s left a long brute-force decode", name,
		  (double)target / RATE);
	if (exact && ok) {
		decoder_t *probe = decoder_open(path, DECODE_FORMAT_MP3);
		decoder_seek_to_frame(probe, target);
		uint64_t rest = read_to_end(probe);
		CHECK(rest == total - target, "%s: seek to %.1f s landed %lld frames off", name, (double)target / RATE,
			  (long long)(total - target) - (long long)rest);
		decoder_close(probe);
	}
}

static bool wait_index(decoder_t *dec) {
	mp3_index_t *ix = &dec->mp3_index;
	for (int i = 0; i < 500 && ix->thread_started; i++) {
		pthread_mutex_lock(&ix->lock);
		bool done = ix->done;
		pthread_mutex_unlock(&ix->lock);
		if (done) {
			return mp3_index_take(dec);
		}
		usleep(10 * 1000);
	}
	return ix->count > 0;
}

static void reset_kept(void) {
	pthread_mutex_lock(&mp3_kept_lock);
	free(mp3_kept.points);
	memset(&mp3_kept, 0, sizeof(mp3_kept));
	pthread_mutex_unlock(&mp3_kept_lock);
}

// CBR behind a prefix of junk, longer than MP3_ASYNC_BYTES.
static void test_cbr_behind_junk(const char *dir, bool garbage) {
	const char *name = garbage ? "cbr behind garbage" : "cbr behind zeros";
	char path[512];
	snprintf(path, sizeof(path), "%s/mp3seek_cbr_%s.mp3", dir, garbage ? "garbage" : "zeros");
	FILE *f = fopen(path, "wb");
	long junk = garbage ? 3000 : 1044;
	if (garbage) {
		put_garbage(f, junk, true);
	} else {
		for (long i = 0; i < junk; i++) {
			fputc(0, f);
		}
	}
	int frames = 6000; // 157 s, 6 MB at 320 kbps
	put_frames(f, frames, 14);
	fclose(f);
	reset_kept();

	uint64_t total = (uint64_t)frames * SPF;
	CHECK(straight_total(path) == total, "%s: a straight decode gives %llu frames", name,
		  (unsigned long long)straight_total(path));
	decoder_t *dec = decoder_open(path, DECODE_FORMAT_MP3);
	CHECK(dec != NULL, "%s: open", name);
	if (!dec) {
		return;
	}
	CHECK(decoder_bitrate_kbps(dec) == 320, "%s: bitrate %d, want 320", name, decoder_bitrate_kbps(dec));
	long at = -1;
	CHECK(mp3_audio_start(dec, NULL, mp3_available_bytes(dec), &at, NULL) && at == junk,
		  "%s: audio start %ld, want %ld", name, at, junk);
	uint64_t targets[] = {(uint64_t)(120.5 * RATE), (uint64_t)(140.2 * RATE), (uint64_t)(30.0 * RATE),
						  (uint64_t)(95.7 * RATE), 0, (uint64_t)(150 * RATE)};
	for (size_t i = 0; i < sizeof(targets) / sizeof(targets[0]); i++) {
		seek_and_check(name, path, dec, total, targets[i], true);
	}
	CHECK(dec->mp3_index.cbr == 1, "%s: not seen as constant bitrate", name);
	decoder_close(dec);
}

// VBR behind zeros, long: a quick point first, then exact on the index.
static void test_vbr_behind_zeros(const char *dir) {
	const char *name = "vbr behind zeros";
	char path[512];
	snprintf(path, sizeof(path), "%s/mp3seek_vbr.mp3", dir);
	FILE *f = fopen(path, "wb");
	for (int i = 0; i < 1044; i++) {
		fputc(0, f);
	}
	int frames = 8000; // 209 s
	put_frames(f, frames, 0);
	fclose(f);
	reset_kept();

	uint64_t total = (uint64_t)frames * SPF;
	CHECK(straight_total(path) == total, "%s: a straight decode gives %llu frames", name,
		  (unsigned long long)straight_total(path));
	decoder_t *dec = decoder_open(path, DECODE_FORMAT_MP3);
	CHECK(dec != NULL, "%s: open", name);
	if (!dec) {
		return;
	}
	CHECK(decoder_total_pcm_frames(dec) == total, "%s: %llu frames, want %llu", name,
		  (unsigned long long)decoder_total_pcm_frames(dec), (unsigned long long)total);
	seek_and_check(name, path, dec, total, (uint64_t)(180.0 * RATE), false); // quick: near, not exact
	CHECK(dec->mp3_index.cbr == 0, "%s: not seen as variable bitrate", name);
	CHECK(dec->mp3_index.async_tried, "%s: background index never started", name);
	CHECK(wait_index(dec), "%s: background index not built", name);
	CHECK(dec->mp3_index.count > 50, "%s: index has %u points", name, (unsigned)dec->mp3_index.count);
	seek_and_check(name, path, dec, total, (uint64_t)(150.3 * RATE), true);
	seek_and_check(name, path, dec, total, (uint64_t)(12.7 * RATE), true);
	decoder_close(dec);

	// And a CUE track over it, which has to start on the sample.
	char cue[512];
	snprintf(cue, sizeof(cue), "%s/mp3seek_vbr.cue", dir);
	f = fopen(cue, "w");
	fprintf(f, "FILE \"mp3seek_vbr.mp3\" MP3\n  TRACK 01 AUDIO\n    INDEX 01 00:00:00\n"
			   "  TRACK 02 AUDIO\n    INDEX 01 02:30:00\n");
	fclose(f);
	reset_kept();
	char track[600];
	snprintf(track, sizeof(track), "%s?track=2", cue);
	dec = decoder_open(track, DECODE_FORMAT_MP3);
	CHECK(dec != NULL, "cue over vbr: open");
	if (dec) {
		uint64_t rest = read_to_end(dec);
		CHECK(rest == total - 150 * RATE, "cue over vbr: track 2 is %llu frames, want %llu", (unsigned long long)rest,
			  (unsigned long long)(total - 150 * RATE));
		decoder_close(dec);
	}

	// The same through a sheet that numbers its tracks 13 and 14, after a
	// data track in a FILE of its own: the decoder finds track 14 by its
	// number, not as the fourteenth entry.
	f = fopen(cue, "w");
	fprintf(f, "FILE \"game.bin\" BINARY\n  TRACK 12 MODE1/2352\n    INDEX 01 00:00:00\n"
			   "FILE \"mp3seek_vbr.mp3\" MP3\n  TRACK 13 AUDIO\n    INDEX 01 00:00:00\n"
			   "  TRACK 14 AUDIO\n    INDEX 01 02:30:00\n");
	fclose(f);
	snprintf(track, sizeof(track), "%s?track=14", cue);
	dec = decoder_open(track, DECODE_FORMAT_MP3);
	CHECK(dec != NULL, "cue numbered 13-14: track 14 does not open");
	if (dec) {
		uint64_t rest = read_to_end(dec);
		CHECK(rest == total - 150 * RATE, "cue numbered 13-14: track 14 is %llu frames", (unsigned long long)rest);
		decoder_close(dec);
	}
}

// A CBR file with a big ID3v2 in the middle, as in a mix glued from several.
static void test_tag_in_the_middle(const char *dir) {
	const char *name = "tag in the middle";
	char path[512];
	snprintf(path, sizeof(path), "%s/mp3seek_midtag.mp3", dir);
	FILE *f = fopen(path, "wb");
	put_frames(f, 1500, 9);
	put_id3v2(f, 100 * 1024);
	put_frames(f, 1500, 9);
	fclose(f);
	reset_kept();

	uint64_t total = straight_total(path);
	CHECK(total == 2999ULL * SPF, "%s: a straight decode gives %llu frames", name, (unsigned long long)total);
	decoder_t *dec = decoder_open(path, DECODE_FORMAT_MP3);
	CHECK(dec != NULL, "%s: open", name);
	if (!dec) {
		return;
	}
	// The frames after the tag are not where a constant bitrate puts them:
	// not taken for CBR, so the index is built and every seek is exact.
	seek_and_check(name, path, dec, total, (uint64_t)(70.0 * RATE), false);
	CHECK(dec->mp3_index.cbr == 0, "%s: taken for constant bitrate", name);
	CHECK(wait_index(dec), "%s: background index not built", name);
	seek_and_check(name, path, dec, total, (uint64_t)(70.0 * RATE), true);
	seek_and_check(name, path, dec, total, (uint64_t)(10.0 * RATE), true);
	mp3_index_t *ix = &dec->mp3_index;
	CHECK(ix->count > 0 && ix->points[ix->count - 1].pcmFrameIndex > total - 4 * RATE,
		  "%s: the index stops at %.1f s of %.1f", name,
		  ix->count ? (double)ix->points[ix->count - 1].pcmFrameIndex / RATE : 0.0, (double)total / RATE);
	decoder_close(dec);
}

// A long VBR file with a stretch of garbage no resync gets across: seeks past
// it are cheap or refused, never a long decode.
static void test_damaged(const char *dir) {
	const char *name = "damaged";
	char path[512];
	snprintf(path, sizeof(path), "%s/mp3seek_damaged.mp3", dir);
	FILE *f = fopen(path, "wb");
	put_frames(f, 3000, 0);
	put_garbage(f, 300 * 1024, false);
	put_frames(f, 3000, 0);
	fclose(f);
	reset_kept();

	decoder_t *dec = decoder_open(path, DECODE_FORMAT_MP3);
	CHECK(dec != NULL, "%s: open", name);
	if (!dec) {
		return;
	}
	uint64_t targets[] = {(uint64_t)(140.0 * RATE), (uint64_t)(20.0 * RATE), (uint64_t)(100.0 * RATE)};
	for (size_t i = 0; i < sizeof(targets) / sizeof(targets[0]); i++) {
		uint64_t before = dec->impl.mp3->currentPCMFrame;
		double t0 = now();
		int ok = decoder_seek_to_frame(dec, targets[i]);
		double took = now() - t0;
		CHECK(!ok || bounded(dec, targets[i], before, brute_limit(dec)), "%s: seek to %.0f s decoded far", name,
			  (double)targets[i] / RATE);
		printf("  %s: seek to %.0f s %s in %.1f ms\n", name, (double)targets[i] / RATE, ok ? "done" : "refused",
			   took * 1000);
	}
	decoder_close(dec);

	// Mostly garbage: the point asked for falls in it, no quick point is to be
	// had and the only way there is decoding from the start. Refused, and the
	// decoder is left where it was.
	snprintf(path, sizeof(path), "%s/mp3seek_garbage.mp3", dir);
	f = fopen(path, "wb");
	put_frames(f, 1000, 0);
	put_garbage(f, 2 * 1024 * 1024, false);
	put_frames(f, 1000, 0);
	fclose(f);
	reset_kept();
	dec = decoder_open(path, DECODE_FORMAT_MP3);
	CHECK(dec != NULL, "%s: open", name);
	if (!dec) {
		return;
	}
	short buf[4096 * 2];
	decoder_read_pcm_frames_s16(dec, 4096, buf);
	uint64_t before = dec->impl.mp3->currentPCMFrame;
	uint64_t target = decoder_total_pcm_frames(dec) / 2;
	int ok = decoder_seek_to_frame(dec, target);
	CHECK(!ok || bounded(dec, target, before, brute_limit(dec)), "%s: seek into garbage decoded far", name);
	if (!ok) {
		CHECK(dec->impl.mp3->currentPCMFrame == before, "%s: a refused seek moved the decoder", name);
		CHECK(decoder_read_pcm_frames_s16(dec, 4096, buf) == 4096, "%s: no audio after a refused seek", name);
	}
	printf("  %s: seek into the garbage %s\n", name, ok ? "landed nearby" : "refused, playback carries on");
	decoder_close(dec);
}

// A real VBR encode behind zeros, sample by sample, when lame is here.
static void write_wav(const char *path, int seconds) {
	FILE *f = fopen(path, "wb");
	uint32_t frames = (uint32_t)seconds * RATE, bytes = frames * 4;
	unsigned char h[44] = "RIFF....WAVEfmt ";
	uint32_t v[] = {36 + bytes, 16, 0x00020001, RATE, RATE * 4, 0x00100004};
	memcpy(h + 4, &v[0], 4);
	memcpy(h + 16, &v[1], 4);
	memcpy(h + 20, &v[2], 4);
	memcpy(h + 24, &v[3], 4);
	memcpy(h + 28, &v[4], 4);
	memcpy(h + 32, &v[5], 4);
	memcpy(h + 36, "data", 4);
	memcpy(h + 40, &bytes, 4);
	fwrite(h, 1, 44, f);
	for (uint32_t i = 0; i < frames; i++) {
		// A sweep with bursts of noise: quiet and busy stretches, so the
		// bitrate really varies.
		double t = (double)i / RATE;
		double s = 0.3 * sin(2 * M_PI * (200 + 40 * t) * t);
		if (((int)t % 7) < 3) {
			s += 0.3 * ((double)(rnd() & 0xffff) / 65536.0 - 0.5);
		}
		short l = (short)(s * 32767), r = (short)(-s * 32767);
		fwrite(&l, 2, 1, f);
		fwrite(&r, 2, 1, f);
	}
	fclose(f);
}

static void compare_at(const char *name, const char *path, const double *secs, int n) {
	enum { N = 8192 };
	static short a[N * 2], b[N * 2], skip[65536 * 2];
	for (int i = 0; i < n; i++) {
		uint64_t t = (uint64_t)(secs[i] * RATE);
		decoder_t *s = decoder_open(path, DECODE_FORMAT_MP3);
		double t0 = now();
		decoder_seek_to_frame(s, t);
		double took = now() - t0;
		uint64_t got_s = decoder_read_pcm_frames_s16(s, N, a);
		decoder_t *r = decoder_open(path, DECODE_FORMAT_MP3);
		for (uint64_t left = t; left > 0;) {
			uint64_t g = decoder_read_pcm_frames_s16(r, left > 65536 ? 65536 : left, skip);
			if (!g) {
				break;
			}
			left -= g;
		}
		uint64_t got_r = decoder_read_pcm_frames_s16(r, N, b);
		CHECK(got_s == got_r && memcmp(a, b, sizeof(a)) == 0, "%s: at %.2f s the seek does not match a straight decode",
			  name, secs[i]);
		printf("  %s: seek to %.2f s in %.1f ms, %s\n", name, secs[i], took * 1000,
			   got_s == got_r && memcmp(a, b, sizeof(a)) == 0 ? "sample-exact" : "WRONG");
		decoder_close(s);
		decoder_close(r);
	}
}

static void test_lame_vbr(const char *dir) {
	if (system("command -v lame >/dev/null 2>&1") != 0) {
		printf("  lame not found: real VBR encode skipped\n");
		return;
	}
	char wav[512], raw[512], path[512], cmd[1700];
	snprintf(wav, sizeof(wav), "%s/mp3seek_lame.wav", dir);
	snprintf(raw, sizeof(raw), "%s/mp3seek_lame_raw.mp3", dir);
	snprintf(path, sizeof(path), "%s/mp3seek_lame.mp3", dir);
	write_wav(wav, 90);
	// -t: no Xing/Info frame, as in the report.
	snprintf(cmd, sizeof(cmd), "lame --quiet -t -V 2 '%s' '%s'", wav, raw);
	CHECK(system(cmd) == 0, "lame failed");
	FILE *in = fopen(raw, "rb"), *out = fopen(path, "wb");
	if (!in || !out) {
		CHECK(0, "lame output missing");
		return;
	}
	for (int i = 0; i < 1044; i++) {
		fputc(0, out);
	}
	char buf[65536];
	size_t got;
	while ((got = fread(buf, 1, sizeof(buf), in)) > 0) {
		fwrite(buf, 1, got, out);
	}
	fclose(in);
	fclose(out);
	reset_kept();

	// The index first (as playback has it once the background build is in),
	// then every point checked against a straight decode.
	decoder_t *dec = decoder_open(path, DECODE_FORMAT_MP3);
	decoder_seek_to_frame(dec, 60 * RATE);
	CHECK(wait_index(dec), "lame vbr: no index");
	decoder_close(dec);
	double secs[] = {75.3, 2.2, 47.9, 31.0, 88.4};
	compare_at("lame vbr", path, secs, 5);

	// Two encodes glued with a tag between them, as a mix is: past the tag the
	// decoder restarts with an empty reservoir, and the index has to count
	// that the way a straight decode does.
	char glued[512];
	snprintf(glued, sizeof(glued), "%s/mp3seek_lame_glued.mp3", dir);
	out = fopen(glued, "wb");
	for (int copy = 0; copy < 2; copy++) {
		if (copy) {
			put_id3v2(out, 80 * 1024);
		}
		in = fopen(raw, "rb");
		while ((got = fread(buf, 1, sizeof(buf), in)) > 0) {
			fwrite(buf, 1, got, out);
		}
		fclose(in);
	}
	fclose(out);
	reset_kept();
	dec = decoder_open(glued, DECODE_FORMAT_MP3);
	decoder_seek_to_frame(dec, 100 * RATE);
	CHECK(wait_index(dec), "lame glued: no index");
	decoder_close(dec);
	double glued_secs[] = {95.0, 170.2, 89.9, 120.4, 30.5};
	compare_at("lame glued", glued, glued_secs, 5);
}

int main(int argc, char **argv) {
	const char *dir = argc > 1 ? argv[1] : "/tmp";
	test_cbr_behind_junk(dir, false);
	test_cbr_behind_junk(dir, true);
	test_vbr_behind_zeros(dir);
	test_tag_in_the_middle(dir);
	test_damaged(dir);
	test_lame_vbr(dir);
	if (argc > 2) {
		// The report's own file: where the user seeked to.
		double secs[] = {1964.69, 2759.84, 2011.07, 2451.72};
		reset_kept();
		compare_at("repro", argv[2], secs, 4);
	}
	if (failures) {
		printf("mp3seek_selftest: %d failure(s)\n", failures);
		return 1;
	}
	printf("mp3seek_selftest: all checks passed\n");
	return 0;
}
