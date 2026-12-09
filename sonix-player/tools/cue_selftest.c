// Host self-check for CUE sheets (src/system/library/cue.c, charset.c).
//
// The report behind it: "an album with a single audio file with .cue sitting
// right beside, stock firmware splits it into songs, Sonix does not". Each
// case below is a way a real sheet failed to be followed:
//   - written in UTF-16 (LE/BE, with or without a mark), Windows-1251 or
//     Windows-1252, so FILE never matched the UTF-8 name on the card;
//   - lines ending in a bare CR (old Mac rippers);
//   - FILE naming a file that was renamed or converted afterwards, when the
//     sheet's own name or the only audio file beside it is the obvious one;
//   - a mixed-mode disc, whose audio is in the second FILE;
//   - INDEX 1, minutes past 99, a track with only an INDEX 00;
//   - unquoted names with spaces, typographic quotes, odd type words;
//   - track numbers that are not 1..N (disc 2 of a set, mixed mode), which
//     the decoder and the tags looked up by position.
// And the claims: the path a sheet resolves to is the card's own spelling, in
// the sheet's folder, which is what the library and the browser compare
// against when they hide the big file behind the sheet's tracks.
//
//   make test, or: build_test/cue_selftest dir

#include "src/system/library/charset.h"
#include "src/system/library/cue.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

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

static char root[512];
static int case_number;

// A fresh folder per case, holding the named (empty) audio files.
static void make_dir(char *dir, size_t size, const char *const *audio) {
	snprintf(dir, size, "%s/cue_case_%02d", root, ++case_number);
	char cmd[700];
	snprintf(cmd, sizeof(cmd), "rm -rf '%s'", dir);
	if (system(cmd) != 0) {
		printf("cannot clear %s\n", dir);
	}
	mkdir(dir, 0755);
	for (int i = 0; audio && audio[i]; i++) {
		char path[1024];
		snprintf(path, sizeof(path), "%s/%s", dir, audio[i]);
		FILE *f = fopen(path, "wb");
		fputs("RIFF", f);
		fclose(f);
	}
}

static void write_bytes(const char *path, const void *data, size_t len) {
	FILE *f = fopen(path, "wb");
	fwrite(data, 1, len, f);
	fclose(f);
}

static void write_sheet(const char *dir, const char *name, const char *text, char *path, size_t size) {
	snprintf(path, size, "%s/%s", dir, name);
	write_bytes(path, text, strlen(text));
}

// UTF-8 text to UTF-16, with or without a mark.
static size_t to_utf16(const char *text, bool big_endian, bool bom, unsigned char *out) {
	size_t o = 0;
	if (bom) {
		out[o++] = big_endian ? 0xFE : 0xFF;
		out[o++] = big_endian ? 0xFF : 0xFE;
	}
	const unsigned char *s = (const unsigned char *)text;
	while (*s) {
		uint32_t cp;
		if (*s < 0x80) {
			cp = *s++;
		} else if ((*s & 0xE0) == 0xC0) {
			cp = ((uint32_t)(s[0] & 0x1F) << 6) | (s[1] & 0x3F);
			s += 2;
		} else {
			cp = ((uint32_t)(s[0] & 0x0F) << 12) | ((uint32_t)(s[1] & 0x3F) << 6) | (s[2] & 0x3F);
			s += 3;
		}
		out[o++] = big_endian ? (unsigned char)(cp >> 8) : (unsigned char)cp;
		out[o++] = big_endian ? (unsigned char)cp : (unsigned char)(cp >> 8);
	}
	return o;
}

static const char *base(const char *path) {
	const char *s = strrchr(path, '/');
	return s ? s + 1 : path;
}

static cue_sheet_t sheet;

static bool parse(const char *path) { return cue_parse(path, &sheet); }

static const char *ALBUM = "PERFORMER \"Кино\"\n"
						   "TITLE \"Группа крови\"\n"
						   "FILE \"Кино - Группа крови.flac\" WAVE\n"
						   "  TRACK 01 AUDIO\n"
						   "    TITLE \"Группа крови\"\n"
						   "    INDEX 01 00:00:00\n"
						   "  TRACK 02 AUDIO\n"
						   "    TITLE \"Закрой за мной дверь\"\n"
						   "    INDEX 00 04:40:10\n"
						   "    INDEX 01 04:42:00\n";

static void check_album(const char *what) {
	CHECK(sheet.track_count == 2, "%s: %d tracks", what, sheet.track_count);
	CHECK(strcmp(sheet.album, "Группа крови") == 0, "%s: album '%s'", what, sheet.album);
	CHECK(strcmp(sheet.tracks[1].title, "Закрой за мной дверь") == 0, "%s: title '%s'", what, sheet.tracks[1].title);
	CHECK(strcmp(sheet.tracks[1].performer, "Кино") == 0, "%s: performer '%s'", what, sheet.tracks[1].performer);
	CHECK(sheet.tracks[1].begin_ms == 4 * 60000 + 42000, "%s: begin %llu", what,
		  (unsigned long long)sheet.tracks[1].begin_ms);
	CHECK(sheet.tracks[0].end_ms == sheet.tracks[1].begin_ms, "%s: end of track 1", what);
	CHECK(strcmp(base(sheet.audio_path), "Кино - Группа крови.flac") == 0, "%s: audio '%s'", what, sheet.audio_path);
}

static void test_encodings(void) {
	const char *audio[] = {"Кино - Группа крови.flac", NULL};
	char dir[600], path[1024];
	unsigned char buf[8192];

	make_dir(dir, sizeof(dir), audio);
	write_sheet(dir, "a.cue", ALBUM, path, sizeof(path));
	CHECK(parse(path), "utf-8: refused");
	check_album("utf-8");

	make_dir(dir, sizeof(dir), audio);
	snprintf(path, sizeof(path), "%s/a.cue", dir);
	buf[0] = 0xEF, buf[1] = 0xBB, buf[2] = 0xBF;
	memcpy(buf + 3, ALBUM, strlen(ALBUM));
	write_bytes(path, buf, strlen(ALBUM) + 3);
	CHECK(parse(path), "utf-8 bom: refused");
	check_album("utf-8 bom");

	struct {
		const char *name;
		bool be, bom;
	} utf16[] = {{"utf-16le bom", false, true}, {"utf-16be bom", true, true}, {"utf-16le no bom", false, false}};
	for (int i = 0; i < 3; i++) {
		make_dir(dir, sizeof(dir), audio);
		snprintf(path, sizeof(path), "%s/a.cue", dir);
		write_bytes(path, buf, to_utf16(ALBUM, utf16[i].be, utf16[i].bom, buf));
		CHECK(parse(path), "%s: refused", utf16[i].name);
		check_album(utf16[i].name);
	}

	// Windows-1251: the same sheet, a byte per letter.
	make_dir(dir, sizeof(dir), audio);
	snprintf(path, sizeof(path), "%s/a.cue", dir);
	size_t n = 0;
	for (const unsigned char *s = (const unsigned char *)ALBUM; *s;) {
		if (*s < 0x80) {
			buf[n++] = *s++;
			continue;
		}
		uint32_t cp = ((uint32_t)(s[0] & 0x1F) << 6) | (s[1] & 0x3F);
		s += 2;
		buf[n++] = cp == 0x401 ? 0xA8 : cp == 0x451 ? 0xB8 : (unsigned char)(cp >= 0x430 ? 0xE0 + (cp - 0x430) : 0xC0 + (cp - 0x410));
	}
	write_bytes(path, buf, n);
	CHECK(parse(path), "cp1251: refused");
	check_album("cp1251");

	// Windows-1252: accents and curly quotes.
	const char *latin[] = {"Café del Mar – Vol 1.flac", NULL};
	make_dir(dir, sizeof(dir), latin);
	snprintf(path, sizeof(path), "%s/b.cue", dir);
	const char cp1252[] = "TITLE \x93" "Caf\xE9 del Mar\x94\r\nFILE \"Caf\xE9 del Mar \x96 Vol 1.flac\" WAVE\r\n"
						  "TRACK 01 AUDIO\r\nTITLE \"M\xFC" "ller\"\r\nINDEX 01 00:00:00\r\n";
	write_bytes(path, cp1252, sizeof(cp1252) - 1);
	CHECK(parse(path), "cp1252: refused");
	CHECK(strcmp(sheet.album, "Café del Mar") == 0, "cp1252: album '%s'", sheet.album);
	CHECK(strcmp(sheet.tracks[0].title, "Müller") == 0, "cp1252: title '%s'", sheet.tracks[0].title);
	CHECK(strcmp(base(sheet.audio_path), latin[0]) == 0, "cp1252: audio '%s'", sheet.audio_path);
}

static void test_line_endings(void) {
	const char *audio[] = {"album.wav", NULL};
	char dir[600], path[1024];
	make_dir(dir, sizeof(dir), audio);
	write_sheet(dir, "cr.cue",
				"TITLE \"Old Mac\"\rFILE \"album.wav\" WAVE\r  TRACK 01 AUDIO\r    INDEX 01 00:00:00\r"
				"  TRACK 02 AUDIO\r    INDEX 01 03:00:00\r",
				path, sizeof(path));
	CHECK(parse(path) && sheet.track_count == 2 && strcmp(sheet.album, "Old Mac") == 0, "bare CR: %d tracks",
		  sheet.track_count);

	make_dir(dir, sizeof(dir), audio);
	write_sheet(dir, "crlf.cue",
				"\t FILE \"album.wav\" WAVE  \r\n\tTRACK 01 AUDIO\r\n\t\tINDEX 01 00:00:00\r\n"
				"TRACK 02 AUDIO\r\nINDEX 01 03:00:00",
				path, sizeof(path));
	CHECK(parse(path) && sheet.track_count == 2, "crlf, tabs, no final newline: %d tracks", sheet.track_count);
}

static void test_resolution(void) {
	char dir[600], path[1024];

	// Renamed: FILE says CDImage.wav, the folder has one FLAC.
	const char *renamed[] = {"01 - Artist - Album.flac", "cover.jpg", NULL};
	make_dir(dir, sizeof(dir), renamed);
	write_sheet(dir, "Album.cue", "FILE \"CDImage.wav\" WAVE\nTRACK 01 AUDIO\nINDEX 01 00:00:00\n", path, sizeof(path));
	CHECK(parse(path) && strcmp(base(sheet.audio_path), renamed[0]) == 0, "lone audio: '%s'", sheet.audio_path);

	// The sheet's own name wins over a second, unrelated file.
	const char *stem[] = {"Album.flac", "bonus.mp3", NULL};
	make_dir(dir, sizeof(dir), stem);
	write_sheet(dir, "Album.cue", "FILE \"CDImage.wav\" WAVE\nTRACK 01 AUDIO\nINDEX 01 00:00:00\n", path, sizeof(path));
	CHECK(parse(path) && strcmp(base(sheet.audio_path), "Album.flac") == 0, "sheet stem: '%s'", sheet.audio_path);

	// foobar2000's "Album.flac.cue".
	make_dir(dir, sizeof(dir), stem);
	write_sheet(dir, "Album.flac.cue", "FILE \"x.wav\" WAVE\nTRACK 01 AUDIO\nINDEX 01 00:00:00\n", path, sizeof(path));
	CHECK(parse(path) && strcmp(base(sheet.audio_path), "Album.flac") == 0, "x.flac.cue: '%s'", sheet.audio_path);

	// Two candidates and nothing to choose between them: refused, no guess.
	const char *two[] = {"one.flac", "two.flac", NULL};
	make_dir(dir, sizeof(dir), two);
	write_sheet(dir, "Album.cue", "FILE \"CDImage.wav\" WAVE\nTRACK 01 AUDIO\nINDEX 01 00:00:00\n", path, sizeof(path));
	CHECK(!parse(path), "two audio files: guessed '%s'", sheet.audio_path);

	// Same name, other format, including ones the old list missed.
	const char *other[] = {"Album.aifc", NULL};
	make_dir(dir, sizeof(dir), other);
	write_sheet(dir, "x.cue", "FILE \"Album.wav\" WAVE\nTRACK 01 AUDIO\nINDEX 01 00:00:00\n", path, sizeof(path));
	CHECK(parse(path) && strcmp(base(sheet.audio_path), "Album.aifc") == 0, "other extension: '%s'", sheet.audio_path);

	// Case: the card's spelling comes back, which is what claims compare.
	const char *lower[] = {"album.flac", NULL};
	make_dir(dir, sizeof(dir), lower);
	write_sheet(dir, "a.cue", "FILE \"ALBUM.FLAC\" WAVE\nTRACK 01 AUDIO\nINDEX 01 00:00:00\n", path, sizeof(path));
	char want[1024];
	snprintf(want, sizeof(want), "%s/album.flac", dir);
	CHECK(parse(path) && strcmp(sheet.audio_path, want) == 0, "case: '%s', want '%s'", sheet.audio_path, want);

	// A Windows path, unquoted with spaces and a type word.
	const char *spaced[] = {"My Album.wav", NULL};
	make_dir(dir, sizeof(dir), spaced);
	write_sheet(dir, "a.cue", "FILE D:\\rips\\My Album.wav WAV\nTRACK 01 AUDIO\nINDEX 01 00:00:00\n", path, sizeof(path));
	CHECK(parse(path) && strcmp(base(sheet.audio_path), "My Album.wav") == 0, "windows path: '%s'", sheet.audio_path);

	// Nothing at all: refused.
	make_dir(dir, sizeof(dir), NULL);
	write_sheet(dir, "a.cue", "FILE \"gone.wav\" WAVE\nTRACK 01 AUDIO\nINDEX 01 00:00:00\n", path, sizeof(path));
	CHECK(!parse(path), "no audio: accepted '%s'", sheet.audio_path);
}

static void test_structure(void) {
	char dir[600], path[1024];
	const char *audio[] = {"audio.flac", NULL};

	// Mixed mode: a data track in its own FILE first.
	make_dir(dir, sizeof(dir), audio);
	write_sheet(dir, "a.cue",
				"FILE \"game.bin\" BINARY\n  TRACK 01 MODE1/2352\n    INDEX 01 00:00:00\n"
				"FILE \"audio.flac\" WAVE\n  TRACK 02 AUDIO\n    TITLE \"Two\"\n    INDEX 01 00:00:00\n"
				"  TRACK 03 AUDIO\n    TITLE \"Three\"\n    INDEX 01 02:00:00\n",
				path, sizeof(path));
	CHECK(parse(path) && sheet.track_count == 2 && !sheet.split, "mixed mode: %d tracks", sheet.track_count);
	CHECK(strcmp(base(sheet.audio_path), "audio.flac") == 0, "mixed mode: audio '%s'", sheet.audio_path);
	int at = cue_track_index(&sheet, 3);
	CHECK(at == 1 && strcmp(sheet.tracks[at].title, "Three") == 0, "mixed mode: track 3 at %d", at);
	CHECK(cue_track_index(&sheet, 1) == -1, "mixed mode: the data track is a track");

	// Disc 2 numbered on from disc 1.
	make_dir(dir, sizeof(dir), audio);
	write_sheet(dir, "a.cue",
				"FILE \"audio.flac\" WAVE\nTRACK 13 AUDIO\nINDEX 01 00:00:00\nTRACK 14 AUDIO\nINDEX 01 01:00:00\n", path,
				sizeof(path));
	CHECK(parse(path) && cue_track_index(&sheet, 14) == 1 && sheet.tracks[1].begin_ms == 60000, "numbered on: %d",
		  cue_track_index(&sheet, 14));

	// INDEX 1, minutes past 99, and a track with only INDEX 00.
	make_dir(dir, sizeof(dir), audio);
	write_sheet(dir, "a.cue",
				"FILE \"audio.flac\" WAVE\nTRACK 01 AUDIO\nINDEX 00 00:00:00\n"
				"TRACK 02 AUDIO\nINDEX 1 120:30:15\n",
				path, sizeof(path));
	CHECK(parse(path) && sheet.track_count == 2, "index variants: %d tracks", sheet.track_count);
	CHECK(sheet.tracks[1].begin_ms == (120 * 60 + 30) * 1000ull + 200, "index variants: begin %llu",
		  (unsigned long long)sheet.tracks[1].begin_ms);

	// One file per track: still a split sheet, left alone.
	const char *split[] = {"01.flac", "02.flac", NULL};
	make_dir(dir, sizeof(dir), split);
	write_sheet(dir, "a.cue",
				"FILE \"01.flac\" WAVE\nTRACK 01 AUDIO\nINDEX 01 00:00:00\n"
				"FILE \"02.flac\" WAVE\nTRACK 02 AUDIO\nINDEX 01 00:00:00\n",
				path, sizeof(path));
	CHECK(parse(path) && sheet.split, "split sheet not seen as split");

	// No TRACK with an INDEX: refused.
	make_dir(dir, sizeof(dir), audio);
	write_sheet(dir, "a.cue", "FILE \"audio.flac\" WAVE\nTRACK 01 AUDIO\nTITLE \"x\"\n", path, sizeof(path));
	CHECK(!parse(path), "no index: accepted");
}

static void test_charset(void) {
	char out[64];
	const unsigned char cyr[] = {0xCA, 0xE8, 0xED, 0xEE, 0}; // Кино
	CHECK(charset_looks_cp1251(cyr, 4), "Кино not seen as 1251");
	charset_cp1251_to_utf8(cyr, 4, out, sizeof(out));
	CHECK(strcmp(out, "Кино") == 0, "cp1251: '%s'", out);
	const unsigned char latin[] = "M\xFCller Caf\xE9";
	CHECK(!charset_looks_cp1251(latin, sizeof(latin) - 1), "Latin-1 seen as 1251");
	charset_cp1252_to_utf8((const unsigned char *)"\x93q\x94 \x80", 5, out, sizeof(out));
	CHECK(strcmp(out, "“q” €") == 0, "cp1252: '%s'", out);
	charset_cp1251_to_utf8(cyr, 4, out, 5); // truncated, never a half letter
	CHECK(strcmp(out, "Ки") == 0, "cp1251 truncated: '%s'", out);
}

int main(int argc, char **argv) {
	snprintf(root, sizeof(root), "%s", argc > 1 ? argv[1] : "/tmp");
	test_charset();
	test_encodings();
	test_line_endings();
	test_resolution();
	test_structure();
	if (failures) {
		printf("cue_selftest: %d failure(s)\n", failures);
		return 1;
	}
	printf("cue_selftest: all checks passed\n");
	return 0;
}
