#include "charset.h"

#include <stdlib.h>
#include <string.h>

// ---------------------------------------------------------------------------
// UTF-8 where it was not declared
//
// Text in a field that says Latin-1 (an ID3v2 frame with encoding 0x00, an
// ID3v1 tag) or says nothing (RIFF INFO, the text of a .dff, a CUE sheet) is
// quite often UTF-8: taggers write what the system gives them. Read as
// Latin-1, every accented letter comes out as two wrong ones. Well-formed
// UTF-8 with at least one sequence of two or more bytes is taken as UTF-8;
// real Latin-1 almost never is, since there the byte after an accented letter
// is another letter, not a continuation.
// ---------------------------------------------------------------------------

size_t charset_utf8_sequence_length(uint8_t c) {
	if (c < 0x80) {
		return 1;
	}
	if (c >= 0xC2 && c <= 0xDF) {
		return 2;
	}
	if (c >= 0xE0 && c <= 0xEF) {
		return 3;
	}
	if (c >= 0xF0 && c <= 0xF4) {
		return 4;
	}
	return 0;
}

// A Latin-1 accent on its own is not UTF-8: a high byte has to open a sequence
// of the right length, and in Latin-1 text the byte after it is a letter.
bool charset_is_utf8(const uint8_t *p, size_t len) {
	size_t i = 0;
	while (i < len && p[i]) {
		size_t follow = charset_utf8_sequence_length(p[i]);
		if (follow == 0) {
			return false;
		}
		i++;
		for (size_t k = 1; k < follow; k++, i++) {
			if (i >= len || (p[i] & 0xC0) != 0x80) {
				return false;
			}
		}
	}
	return true;
}

bool charset_is_wide_utf8(const uint8_t *p, size_t len) {
	bool wide = false;
	for (size_t i = 0; i < len && p[i] && !wide; i++) {
		wide = p[i] >= 0x80;
	}
	return wide && charset_is_utf8(p, len);
}

// ---------------------------------------------------------------------------
// Windows-1251 in a Latin-1 field
//
// An ID3v2 frame that declares encoding 0x00 says its bytes are ISO-8859-1, and
// most taggers tell the truth. Russian ones often do not: they write
// Windows-1251 and leave the encoding byte at zero, as does every ID3v1 tag,
// which has no encoding byte at all -- and so does every CUE sheet written by
// a ripper on a Russian Windows. Read as Latin-1, "Алиса" comes out as
// "Àëèñà" -- still in the database and still sorting, but under A, in
// characters nobody is looking for.
//
// The two encodings cannot be told apart by the bytes alone, so this goes by
// how they are arranged. A Latin-1 name spends its high bytes one at a time --
// the e in "Café", the u in "Müller" -- with letters either side. Cyrillic
// written as 1251 is high bytes all the way through a word. So a run of two or
// more Cyrillic-range letters with no ASCII letter or digit touching either end
// is 1251; anything else is left as Latin-1.
// ---------------------------------------------------------------------------

// The half of the code page that is not simply А-я: punctuation, the Ukrainian
// and Belarusian letters, and the currency signs. 0 means "not in the page".
static const uint16_t CP1251_HIGH[64] = {
	0x0402, 0x0403, 0x201A, 0x0453, 0x201E, 0x2026, 0x2020, 0x2021, // 80-87
	0x20AC, 0x2030, 0x0409, 0x2039, 0x040A, 0x040C, 0x040B, 0x040F, // 88-8F
	0x0452, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014, // 90-97
	0x0000, 0x2122, 0x0459, 0x203A, 0x045A, 0x045C, 0x045B, 0x045F, // 98-9F
	0x00A0, 0x040E, 0x045E, 0x0408, 0x00A4, 0x0490, 0x00A6, 0x00A7, // A0-A7
	0x0401, 0x00A9, 0x0404, 0x00AB, 0x00AC, 0x00AD, 0x00AE, 0x0407, // A8-AF
	0x00B0, 0x00B1, 0x0406, 0x0456, 0x0491, 0x00B5, 0x00B6, 0x00B7, // B0-B7
	0x0451, 0x2116, 0x0454, 0x00BB, 0x0458, 0x0405, 0x0455, 0x0457, // B8-BF
};

// One byte of the code page as a Unicode code point.
static uint32_t cp1251_code(uint8_t c) {
	if (c < 0x80) {
		return c;
	}
	if (c >= 0xC0) {
		// А-Я then а-я, in one contiguous stretch each.
		return (c < 0xE0) ? (uint32_t)(0x0410 + (c - 0xC0)) : (uint32_t)(0x0430 + (c - 0xE0));
	}
	uint16_t mapped = CP1251_HIGH[c - 0x80];
	return mapped ? mapped : (uint32_t)c;
}

// Windows-1252 is Latin-1 with printable characters where Latin-1 has C1
// controls (0x80-0x9F): the curly quotes, the dashes, the euro sign. It is
// what "Latin-1" text written on Windows really is.
static const uint16_t CP1252_C1[32] = {
	0x20AC, 0x0081, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021, // 80-87
	0x02C6, 0x2030, 0x0160, 0x2039, 0x0152, 0x008D, 0x017D, 0x008F, // 88-8F
	0x0090, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014, // 90-97
	0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0x009D, 0x017E, 0x0178, // 98-9F
};

static uint32_t cp1252_code(uint8_t c) { return (c >= 0x80 && c < 0xA0) ? CP1252_C1[c - 0x80] : c; }

// A Cyrillic LETTER in the code page -- what a word is made of, as opposed to
// the quotes and the currency signs that share the upper half.
static bool cp1251_is_letter(uint8_t c) { return c >= 0xC0 || c == 0xA8 || c == 0xB8; }

static bool ascii_alnum(uint8_t c) {
	return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
}

// A whole word of high bytes, with no ASCII letter touching either end, is the
// tell. An accent inside a Latin word always has letters beside it -- the u in
// "Müller", the o in "Motörhead", the three umlauts in "ÄÖÜX" -- while a
// Cyrillic word written as 1251 runs from one space to the next without an
// ASCII letter in sight. Two letters is enough of a word; the high bytes that
// are punctuation in both code pages are neither evidence nor objection.
bool charset_looks_cp1251(const uint8_t *data, size_t len) {
	size_t i = 0;
	while (i < len && data[i]) {
		if (!cp1251_is_letter(data[i])) {
			i++;
			continue;
		}

		size_t start = i;
		while (i < len && data[i] && cp1251_is_letter(data[i])) {
			i++;
		}

		bool free_left = start == 0 || !ascii_alnum(data[start - 1]);
		bool free_right = i >= len || data[i] == 0 || !ascii_alnum(data[i]);
		if (i - start >= 2 && free_left && free_right) {
			return true;
		}
	}
	return false;
}

// Writes one code point; false when it does not fit.
static bool put_utf8(char *out, size_t out_size, size_t *oi, uint32_t code) {
	size_t need = code < 0x80 ? 1 : code < 0x800 ? 2 : code < 0x10000 ? 3 : 4;
	if (*oi + need >= out_size) {
		return false;
	}
	if (need == 1) {
		out[(*oi)++] = (char)code;
	} else if (need == 2) {
		out[(*oi)++] = (char)(0xC0 | (code >> 6));
		out[(*oi)++] = (char)(0x80 | (code & 0x3F));
	} else if (need == 3) {
		out[(*oi)++] = (char)(0xE0 | (code >> 12));
		out[(*oi)++] = (char)(0x80 | ((code >> 6) & 0x3F));
		out[(*oi)++] = (char)(0x80 | (code & 0x3F));
	} else {
		out[(*oi)++] = (char)(0xF0 | (code >> 18));
		out[(*oi)++] = (char)(0x80 | ((code >> 12) & 0x3F));
		out[(*oi)++] = (char)(0x80 | ((code >> 6) & 0x3F));
		out[(*oi)++] = (char)(0x80 | (code & 0x3F));
	}
	return true;
}

void charset_cp1251_to_utf8(const uint8_t *data, size_t len, char *out, size_t out_size) {
	if (out_size == 0) {
		return;
	}
	size_t oi = 0;
	for (size_t i = 0; i < len && data[i] && put_utf8(out, out_size, &oi, cp1251_code(data[i])); i++) {
	}
	out[oi] = '\0';
}

void charset_cp1252_to_utf8(const uint8_t *data, size_t len, char *out, size_t out_size) {
	if (out_size == 0) {
		return;
	}
	size_t oi = 0;
	for (size_t i = 0; i < len && data[i] && put_utf8(out, out_size, &oi, cp1252_code(data[i])); i++) {
	}
	out[oi] = '\0';
}

// Stops at a NUL code unit.
void charset_utf16_to_utf8(const uint8_t *data, size_t len, bool big_endian, char *out, size_t out_size) {
	if (out_size == 0) {
		return;
	}
	size_t oi = 0;
	size_t i = 0;
	while (i + 1 < len) {
		uint32_t unit = big_endian ? ((uint32_t)data[i] << 8 | data[i + 1]) : ((uint32_t)data[i + 1] << 8 | data[i]);
		i += 2;
		if (unit == 0) {
			break;
		}

		uint32_t cp = unit;
		if (unit >= 0xD800 && unit <= 0xDBFF && i + 1 < len) {
			uint32_t unit2 = big_endian ? ((uint32_t)data[i] << 8 | data[i + 1]) : ((uint32_t)data[i + 1] << 8 | data[i]);
			if (unit2 >= 0xDC00 && unit2 <= 0xDFFF) {
				cp = 0x10000 + ((unit - 0xD800) << 10) + (unit2 - 0xDC00);
				i += 2;
			}
		}
		if (!put_utf8(out, out_size, &oi, cp)) {
			break;
		}
	}
	out[oi] = '\0';
}

const char *charset_name(charset_t charset) {
	switch (charset) {
	case CHARSET_UTF16LE:
		return "UTF-16LE";
	case CHARSET_UTF16BE:
		return "UTF-16BE";
	case CHARSET_CP1251:
		return "Windows-1251";
	case CHARSET_CP1252:
		return "Windows-1252";
	case CHARSET_UTF8:
	default:
		return "UTF-8";
	}
}

// UTF-16 without a mark: text in it is mostly ASCII, so one byte of each pair
// is zero, always on the same side.
static charset_t utf16_by_zeros(const uint8_t *data, size_t len) {
	size_t pairs = len / 2 < 256 ? len / 2 : 256;
	size_t even = 0, odd = 0;
	for (size_t i = 0; i < pairs; i++) {
		even += data[2 * i] == 0;
		odd += data[2 * i + 1] == 0;
	}
	if (pairs >= 4 && odd * 4 >= pairs * 3 && even == 0) {
		return CHARSET_UTF16LE;
	}
	if (pairs >= 4 && even * 4 >= pairs * 3 && odd == 0) {
		return CHARSET_UTF16BE;
	}
	return CHARSET_UTF8;
}

char *charset_text_to_utf8(const uint8_t *data, size_t len, charset_t *found) {
	charset_t cs = CHARSET_UTF8;
	if (len >= 3 && data[0] == 0xEF && data[1] == 0xBB && data[2] == 0xBF) {
		data += 3;
		len -= 3;
	} else if (len >= 2 && data[0] == 0xFF && data[1] == 0xFE) {
		cs = CHARSET_UTF16LE;
		data += 2;
		len -= 2;
	} else if (len >= 2 && data[0] == 0xFE && data[1] == 0xFF) {
		cs = CHARSET_UTF16BE;
		data += 2;
		len -= 2;
	} else {
		cs = utf16_by_zeros(data, len);
	}

	if (cs == CHARSET_UTF8 && !charset_is_utf8(data, len)) {
		cs = charset_looks_cp1251(data, len) ? CHARSET_CP1251 : CHARSET_CP1252;
	}

	// The worst case of each: a UTF-16 unit is at most three bytes of UTF-8
	// (four for a pair, which takes four), a code page byte at most three.
	size_t size = cs == CHARSET_UTF8 ? len + 1 : (cs == CHARSET_UTF16LE || cs == CHARSET_UTF16BE) ? len / 2 * 3 + 5 : len * 3 + 1;
	char *out = malloc(size);
	if (!out) {
		return NULL;
	}
	switch (cs) {
	case CHARSET_UTF16LE:
	case CHARSET_UTF16BE:
		charset_utf16_to_utf8(data, len, cs == CHARSET_UTF16BE, out, size);
		break;
	case CHARSET_CP1251:
		charset_cp1251_to_utf8(data, len, out, size);
		break;
	case CHARSET_CP1252:
		charset_cp1252_to_utf8(data, len, out, size);
		break;
	case CHARSET_UTF8:
	default: {
		size_t n = strnlen((const char *)data, len);
		memcpy(out, data, n);
		out[n] = '\0';
		break;
	}
	}
	if (found) {
		*found = cs;
	}
	return out;
}
