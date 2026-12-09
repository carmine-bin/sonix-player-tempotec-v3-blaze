#ifndef CHARSET_H
#define CHARSET_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Text that arrives in an encoding nobody declared: tags that say Latin-1 and
// are UTF-8 or Windows-1251, CUE sheets written by whatever the ripper's
// Windows was set to. Everything here writes UTF-8, the only encoding the
// interface, the database and the card's file names (vfat, iocharset=utf8)
// use.

// The length of the UTF-8 sequence opened by `c`, or 0 when `c` cannot open
// one.
size_t charset_utf8_sequence_length(uint8_t c);

// Whether `len` bytes, up to the first NUL, are well-formed UTF-8. Plain ASCII
// is.
bool charset_is_utf8(const uint8_t *p, size_t len);

// Well-formed UTF-8 that is not plain ASCII.
bool charset_is_wide_utf8(const uint8_t *p, size_t len);

// Whether high bytes that are not UTF-8 read as Cyrillic in Windows-1251
// rather than as accents in Latin-1/Windows-1252: a whole word of them with no
// ASCII letter touching it.
bool charset_looks_cp1251(const uint8_t *data, size_t len);

// The conversions, up to the first NUL or `len`; `out` is always terminated.
void charset_cp1251_to_utf8(const uint8_t *data, size_t len, char *out, size_t out_size);
void charset_cp1252_to_utf8(const uint8_t *data, size_t len, char *out, size_t out_size);
void charset_utf16_to_utf8(const uint8_t *data, size_t len, bool big_endian, char *out, size_t out_size);

typedef enum {
	CHARSET_UTF8,
	CHARSET_UTF16LE,
	CHARSET_UTF16BE,
	CHARSET_CP1251,
	CHARSET_CP1252,
} charset_t;

// A whole text file as UTF-8, whatever it was written in: a byte-order mark
// (UTF-8, UTF-16 LE or BE) is believed and dropped; UTF-16 without one is
// told by its zero bytes; otherwise valid UTF-8 stays as it is, and anything
// else is Windows-1251 or Windows-1252 by charset_looks_cp1251(). Returns a
// new NUL-terminated buffer (free() it) and what the text was found to be, or
// NULL when out of memory.
char *charset_text_to_utf8(const uint8_t *data, size_t len, charset_t *found);

const char *charset_name(charset_t charset);

#endif // CHARSET_H
