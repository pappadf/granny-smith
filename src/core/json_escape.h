// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// json_escape.h
// The one JSON string escape set (RFC 8259): quote, backslash, the short
// forms \b \f \n \r \t, every other control byte as \u00XX, a well-formed
// UTF-8 sequence as itself, and every other byte at or above 0x80 as \u00XX
// (its Latin-1 reading).  Guest text is MacRoman, not UTF-8 (file and volume
// names): escaping the bytes that are not UTF-8 keeps every document valid
// UTF-8 JSON that strict readers accept, and a consumer that wants the
// MacRoman characters reads the escaped code points back as bytes.
// Header-only and dependency-free so each writer builds on it whatever it
// links: value_format's vbuf form (vbuf_append_json_string /
// vbuf_append_json_escaped), vbuf.c's bounded-buffer and FILE* forms
// (json_escape, json_escape_dup, json_fputs), the logger's JSON lines, the
// job output records, the event text records and the mailbox's errors.

#ifndef JSON_ESCAPE_H
#define JSON_ESCAPE_H

#include <stddef.h>

// Longest escape of one byte (\u00XX), without a terminator.
#define JSON_ESCAPE_MAX 6

// The escape JSON needs for ASCII byte `c` inside a string literal, written
// to `out` (not terminated).  Returns its length, or 0 when `c` stands for
// itself.  Bytes at or above 0x80 go through json_escape_next, which knows
// whether they are UTF-8.
static inline size_t json_escape_char(unsigned char c, char out[JSON_ESCAPE_MAX]) {
    static const char hex[] = "0123456789abcdef";
    char short_form = 0;
    switch (c) {
    case '"':
    case '\\':
        short_form = (char)c;
        break;
    case '\b':
        short_form = 'b';
        break;
    case '\f':
        short_form = 'f';
        break;
    case '\n':
        short_form = 'n';
        break;
    case '\r':
        short_form = 'r';
        break;
    case '\t':
        short_form = 't';
        break;
    default:
        if (c >= 0x20)
            return 0;
        // The remaining control bytes have no short form
        out[0] = '\\';
        out[1] = 'u';
        out[2] = '0';
        out[3] = '0';
        out[4] = hex[c >> 4];
        out[5] = hex[c & 0xF];
        return 6;
    }
    out[0] = '\\';
    out[1] = short_form;
    return 2;
}

// The length of the well-formed UTF-8 sequence (RFC 3629: no overlong
// forms, no surrogates, nothing above U+10FFFF) that starts at `s`, of the
// `n` bytes left; 0 when the bytes there are not one.  An ASCII byte is a
// sequence of 1.
static inline size_t json_utf8_len(const unsigned char *s, size_t n) {
    if (!n)
        return 0;
    unsigned char c = s[0];
    if (c < 0x80)
        return 1;
    // The sequence length and the range its second byte must fall in
    size_t len;
    unsigned char lo = 0x80, hi = 0xBF;
    if (c >= 0xC2 && c <= 0xDF)
        len = 2;
    else if (c >= 0xE0 && c <= 0xEF) {
        len = 3;
        if (c == 0xE0)
            lo = 0xA0; // no overlong three-byte form
        else if (c == 0xED)
            hi = 0x9F; // no UTF-16 surrogates
    } else if (c >= 0xF0 && c <= 0xF4) {
        len = 4;
        if (c == 0xF0)
            lo = 0x90; // no overlong four-byte form
        else if (c == 0xF4)
            hi = 0x8F; // nothing above U+10FFFF
    } else
        return 0;
    if (n < len || s[1] < lo || s[1] > hi)
        return 0;
    // The remaining bytes are plain continuation bytes
    for (size_t i = 2; i < len; i++)
        if ((s[i] & 0xC0u) != 0x80u)
            return 0;
    return len;
}

// The escape for the text at `s` (`n` > 0 bytes left), written to `out`
// (not terminated): returns its length and sets *used to the bytes it
// stands for, or returns 0 when the *used bytes (one character: an ASCII
// byte or a whole UTF-8 sequence) stand for themselves.
static inline size_t json_escape_next(const unsigned char *s, size_t n, size_t *used, char out[JSON_ESCAPE_MAX]) {
    if (s[0] < 0x80) {
        *used = 1;
        return json_escape_char(s[0], out);
    }
    size_t k = json_utf8_len(s, n);
    if (k) {
        *used = k;
        return 0;
    }
    // A byte that is not UTF-8: its Latin-1 code point
    static const char hex[] = "0123456789abcdef";
    *used = 1;
    out[0] = '\\';
    out[1] = 'u';
    out[2] = '0';
    out[3] = '0';
    out[4] = hex[s[0] >> 4];
    out[5] = hex[s[0] & 0xF];
    return 6;
}

// The escaped length of the character at `s` (`n` > 0 bytes left), with
// *used set to the bytes it covers: what a writer that sizes its output
// first counts.
static inline size_t json_escaped_len_next(const unsigned char *s, size_t n, size_t *used) {
    char tmp[JSON_ESCAPE_MAX];
    size_t k = json_escape_next(s, n, used, tmp);
    return k ? k : *used;
}

#endif // JSON_ESCAPE_H
