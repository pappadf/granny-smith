// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// appletalk_aevt_codec.c
// The Apple event codec: AETF byte stream ⇄ VK_MAP ⇄ text form.
//
// Coding reference: docs/internals/core/network/ppc_appleevents.md §3.3.2 (stream
// layout), §5.4 (lists, records and factoring), §5.6 (descriptor types),
// §6.1 (the map form) and §6.2 (the text grammar).  Section numbers in the
// comments below refer to that document.
//
// Everything here is pure and defensive: a decode never reads past the
// buffer it was handed, and a malformed stream yields a VK_ERROR naming the
// problem rather than a partial value.  Guest data is untrusted input.

// ============================================================================
// Includes
// ============================================================================

#include "appletalk_aevt.h"
#include "common.h"

#include "log.h"
#include "macroman.h"
#include "value.h"
#include "vbuf.h"

#include <ctype.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// ============================================================================
// Constants and Macros
// ============================================================================

// How deep a nested list/record may go before we call the stream hostile.
#define AEVT_MAX_DEPTH 16

// Descriptors one event may decode to.  A real 32 KB event holds a few
// thousand (each costs at least 12 bytes); factored lists of zero-byte items
// cost nothing on the wire, and without a cap one guest event could expand
// into hundreds of thousands of values.
#define AEVT_MAX_DECODED_VALUES 16384

// A four-character code as text: its four characters when they are printable
// ASCII (as codes nearly always are), else "$" and eight hex digits, so a code
// with a NUL or a byte past 0x7F is neither cut short nor invalid UTF-8 (and
// a keyword 69 64 00 00 cannot collide with the map's own "id" key).
#define AEVT_CODE_TEXT 10

// ============================================================================
// Operations — small helpers
// ============================================================================

// Every stream item is padded to an even offset (§5.2).
static int round_up_even(int n) {
    return (n + 1) & ~1;
}

static void code_text(uint32_t v, char out[AEVT_CODE_TEXT]) {
    bool printable = true;
    for (int i = 0; i < 4; i++) {
        uint8_t c = (uint8_t)(v >> (24 - 8 * i));
        if (c < 0x20 || c > 0x7E)
            printable = false;
    }
    if (printable)
        fourcc_text(v, out);
    else
        snprintf(out, AEVT_CODE_TEXT, "$%08X", (unsigned)v);
}

// The inverse of code_text: "$" and eight hex digits, or up to four
// characters padded with spaces.
static uint32_t code_value(const char *s) {
    if (s && s[0] == '$' && strlen(s) == 9) {
        uint32_t v = 0;
        bool hex = true;
        for (int i = 1; i < 9; i++) {
            int d = isdigit((unsigned char)s[i])    ? s[i] - '0'
                    : isxdigit((unsigned char)s[i]) ? (tolower((unsigned char)s[i]) - 'a' + 10)
                                                    : -1;
            if (d < 0)
                hex = false;
            v = (v << 4) | (uint32_t)(d < 0 ? 0 : d);
        }
        if (hex)
            return v;
    }
    return fourcc_value(s);
}

// ============================================================================
// Operations — decode
// ============================================================================

// A cursor over the stream that refuses to run off the end.
typedef struct {
    int len;
    int values; // descriptors decoded so far (AEVT_MAX_DECODED_VALUES)
    bool bad;
    char why[128];
} rd_t;

static bool rd_fail(rd_t *r, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

static bool rd_fail(rd_t *r, const char *fmt, ...) {
    if (!r->bad) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(r->why, sizeof(r->why), fmt, ap);
        va_end(ap);
        r->bad = true;
    }
    return false;
}

static bool rd_have(rd_t *r, int at, int n) {
    if (at < 0 || n < 0 || at > r->len || n > r->len - at)
        return rd_fail(r, "the stream ends inside a descriptor at offset %d", at);
    return true;
}

static value_t decode_desc(rd_t *r, const char *type, const uint8_t *data, int len, int depth);

// One list or record body: count, prefix size, prefix, then the items (§5.4).
// Zero-byte items allowed in a collection beyond one per descriptor byte
#define AEVT_ZERO_ITEM_SLACK 256u

static value_t decode_collection(rd_t *r, const uint8_t *data, int len, bool keyed, int depth) {
    if (len < 8)
        return (rd_fail(r, "a %s descriptor is shorter than its header", keyed ? "record" : "list"), val_none());
    uint32_t count = RD_BE32(data);
    uint32_t prefix = RD_BE32(data + 4);
    if (prefix != 0 && prefix != 4 && prefix < 8)
        return (rd_fail(r, "illegal factoring prefix size %u", (unsigned)prefix), val_none());
    if (prefix > (uint32_t)len - 8)
        return (rd_fail(r, "factoring prefix runs past the descriptor"), val_none());
    if (count > (uint32_t)AEVT_MAX_STREAM)
        return (rd_fail(r, "implausible item count %u", (unsigned)count), val_none());

    char shared_type[AEVT_CODE_TEXT] = "    ";
    int fixed_len = -1;
    if (prefix >= 4)
        code_text(RD_BE32(data + 8), shared_type);
    if (prefix >= 8) {
        fixed_len = (int)RD_BE32(data + 12);
        if (fixed_len < 0)
            return (rd_fail(r, "negative factored item length"), val_none());
    }

    int pos = 8 + round_up_even((int)prefix);

    // Bound the count by the bytes behind it, so a tiny descriptor cannot
    // ask for thousands of items: each item takes at least its keyword, type,
    // length and fixed data.  Zero-byte items (an unkeyed list factored down
    // to nothing) are legal but cost no bytes, so they get an allowance of
    // AEVT_ZERO_ITEM_SLACK plus one per descriptor byte: real lists fit, and
    // a stream of tiny descriptors cannot expand into millions of values.
    uint32_t min_item = (keyed ? 4u : 0u) + (prefix == 0 ? 4u : 0u) + (prefix <= 4 ? 4u : (uint32_t)fixed_len);
    uint32_t avail = pos < len ? (uint32_t)(len - pos) : 0u; // an odd prefix may pad one byte past len
    if (min_item == 0 ? count > (uint32_t)len + AEVT_ZERO_ITEM_SLACK : (uint64_t)count * min_item > avail)
        return (rd_fail(r, "item count %u exceeds the descriptor's %d bytes", (unsigned)count, len), val_none());

    value_map_builder_t *rec = keyed ? val_map_new() : NULL;
    value_t *items = NULL;
    size_t items_len = 0, items_cap = 0;

    for (uint32_t i = 0; i < count && !r->bad; i++) {
        int start = pos;
        char key[AEVT_CODE_TEXT] = "    ";
        if (keyed) {
            if (pos + 4 > len) {
                rd_fail(r, "record item %u has no keyword", (unsigned)i);
                break;
            }
            code_text(RD_BE32(data + pos), key);
            pos += 4;
        }
        char type[AEVT_CODE_TEXT];
        if (prefix == 0) {
            if (pos + 4 > len) {
                rd_fail(r, "item %u has no type", (unsigned)i);
                break;
            }
            code_text(RD_BE32(data + pos), type);
            pos += 4;
        } else {
            memcpy(type, shared_type, sizeof(type));
        }
        int item_len;
        if (prefix <= 4) {
            if (pos + 4 > len) {
                rd_fail(r, "item %u has no length", (unsigned)i);
                break;
            }
            item_len = (int)RD_BE32(data + pos);
            pos += 4;
        } else {
            item_len = fixed_len;
        }
        if (item_len < 0 || item_len > len - pos) {
            rd_fail(r, "item %u claims %d bytes but only %d remain", (unsigned)i, item_len, len - pos);
            break;
        }
        value_t leaf = decode_desc(r, type, data + pos, item_len, depth + 1);
        if (r->bad) {
            value_free(&leaf);
            break;
        }
        if (keyed) {
            val_map_put(rec, key, leaf);
        } else if (!val_list_push(&items, &items_len, &items_cap, leaf)) {
            rd_fail(r, "out of memory decoding a list");
            break;
        }

        // Advance by the item's own size, rounded to even — except for the
        // packed case, where each item is exactly one byte (§5.4).
        int total = (pos - start) + item_len;
        if (total != 1)
            total = round_up_even(total);
        pos = start + total;
    }

    if (r->bad) {
        if (rec) {
            value_t partial = val_map_finish(rec);
            value_free(&partial);
        }
        for (size_t i = 0; i < items_len; i++)
            value_free(&items[i]);
        free(items);
        return val_none();
    }
    if (keyed)
        return val_map_finish(rec);
    return val_list(items, items_len);
}

// Uppercase hex of a descriptor's raw bytes, the `hex` body of §6.1.
static value_t hex_of(const uint8_t *data, int len) {
    char *hex = (char *)malloc((size_t)len * 2 + 1);
    if (!hex)
        return val_err("out of memory");
    hex_encode(hex, data, (size_t)len, true);
    value_t v = val_str(hex);
    free(hex);
    return v;
}

// A leaf, by descriptor type (§5.6).  Anything we do not model — and anything
// whose length contradicts its type — is kept as raw bytes, so it re-encodes
// byte for byte and a surprising descriptor is never an error.
static value_t decode_desc(rd_t *r, const char *type, const uint8_t *data, int len, int depth) {
    if (depth > AEVT_MAX_DEPTH)
        return (rd_fail(r, "descriptors nested more than %d deep", AEVT_MAX_DEPTH), val_none());
    if (++r->values > AEVT_MAX_DECODED_VALUES)
        return (rd_fail(r, "more than %d descriptors in one event", AEVT_MAX_DECODED_VALUES), val_none());

    value_t body = val_none();
    bool have_body = false;
    bool opaque = false;

    if (!strcmp(type, "TEXT") || !strcmp(type, "cstr")) {
        // MacRoman on the wire, UTF-8 here.  A NUL inside the text (other
        // than a cstr's terminator) cannot live in a string: such a
        // descriptor is kept as bytes, so it re-encodes unchanged.
        int n = len;
        if (!strcmp(type, "cstr")) {
            if (n > 0 && data[n - 1] == '\0')
                n--; // the terminator is framing, not content
            else
                opaque = true; // a cstr without its terminator
        }
        if (!opaque && memchr(data, 0, (size_t)n))
            opaque = true;
        if (!opaque) {
            char *s = (char *)malloc((size_t)n * 3 + 1);
            if (!s)
                return (rd_fail(r, "out of memory"), val_none());
            macroman_to_utf8(data, (size_t)n, s, (size_t)n * 3 + 1);
            body = val_str(s);
            have_body = true;
            free(s);
        }
    } else if (!strcmp(type, "utxt")) {
        opaque = true; // UTF-16: kept as bytes (a C string cannot hold it)
    } else if (!strcmp(type, "long")) {
        opaque = (len != 4);
        if (!opaque) {
            body = val_int((int32_t)RD_BE32(data));
            have_body = true;
        }
    } else if (!strcmp(type, "magn")) {
        opaque = (len != 4); // typeMagnitude is unsigned
        if (!opaque) {
            body = val_int((int64_t)RD_BE32(data));
            have_body = true;
        }
    } else if (!strcmp(type, "shor")) {
        opaque = (len != 2);
        if (!opaque) {
            body = val_int((int16_t)RD_BE16(data));
            have_body = true;
        }
    } else if (!strcmp(type, "comp")) {
        opaque = (len != 8);
        if (!opaque) {
            body = val_int((int64_t)(((uint64_t)RD_BE32(data) << 32) | RD_BE32(data + 4)));
            have_body = true;
        }
    } else if (!strcmp(type, "bool")) {
        opaque = (len != 1);
        if (!opaque) {
            body = val_bool(data[0] != 0);
            have_body = true;
        }
    } else if (!strcmp(type, "true") || !strcmp(type, "fals")) {
        opaque = (len != 0); // a zero-length type with a body is not one of ours
    } else if (!strcmp(type, "null") || !strcmp(type, "msng")) {
        opaque = (len != 0); // carries neither data nor hex (§6.1)
    } else if (!strcmp(type, "type") || !strcmp(type, "enum") || !strcmp(type, "sign") || !strcmp(type, "prop") ||
               !strcmp(type, "keyw")) {
        opaque = (len != 4);
        if (!opaque) {
            char code[AEVT_CODE_TEXT];
            code_text(RD_BE32(data), code);
            body = val_str(code);
            have_body = true;
        }
    } else if (!strcmp(type, "list")) {
        body = decode_collection(r, data, len, false, depth);
        have_body = true;
    } else if (!strcmp(type, "reco") || !strcmp(type, "obj ") || !strcmp(type, "rang") || !strcmp(type, "insl")) {
        body = decode_collection(r, data, len, true, depth);
        have_body = true;
    } else {
        opaque = true;
    }

    if (r->bad) {
        value_free(&body);
        return val_none();
    }

    value_map_builder_t *b = val_map_new();
    val_map_put(b, "type", val_str(type));
    if (opaque)
        val_map_put(b, "hex", hex_of(data, len));
    else if (have_body)
        val_map_put(b, "data", body);
    else
        value_free(&body);
    return val_map_finish(b);
}

value_t aevt_decode(const char *class4, const char *id4, const uint8_t *stream, int len) {
    rd_t r = {.len = len};
    value_map_builder_t *ev = val_map_new();
    val_map_put(ev, "class", val_str(class4 ? class4 : "????"));
    val_map_put(ev, "id", val_str(id4 ? id4 : "????"));

    value_map_builder_t *attrs = val_map_new();
    int pos = 0;
    bool in_params = false;

    // An event with no parameters may be sent as zero bytes (§5.2).
    if (len > 0) {
        if (len < 8 || memcmp(stream, AEVT_SIGNATURE, 4) != 0) {
            rd_fail(&r, "the stream does not start with an %s header", AEVT_SIGNATURE);
        } else {
            uint32_t version = RD_BE32(stream + 4);
            if (version != AEVT_VERSION)
                rd_fail(&r, "unsupported AETF version 0x%08X", (unsigned)version);
            pos = 8;
        }
    }

    while (!r.bad && pos < len) {
        if (!rd_have(&r, pos, 4))
            break;
        char key[AEVT_CODE_TEXT];
        code_text(RD_BE32(stream + pos), key);
        if (!strcmp(key, AEVT_META_END)) {
            if (in_params) {
                rd_fail(&r, "a second meta-section terminator at offset %d", pos);
                break;
            }
            in_params = true;
            pos += 4; // the marker is the one item that is only four bytes
            continue;
        }
        if (!rd_have(&r, pos, 12))
            break;
        char type[AEVT_CODE_TEXT];
        code_text(RD_BE32(stream + pos + 4), type);
        int dlen = (int)RD_BE32(stream + pos + 8);
        if (dlen < 0 || !rd_have(&r, pos + 12, dlen))
            break;
        value_t leaf = decode_desc(&r, type, stream + pos + 12, dlen, 0);
        if (r.bad) {
            value_free(&leaf);
            break;
        }
        if (in_params) {
            val_map_put(ev, key, leaf);
        } else {
            val_map_put(attrs, key, leaf);
        }
        pos += round_up_even(12 + dlen);
    }

    if (!r.bad && pos != len && len > 0)
        rd_fail(&r, "%d trailing bytes after the last parameter", len - pos);
    if (!r.bad && len > 0 && !in_params)
        rd_fail(&r, "the stream ends without a '%s' meta-section terminator", AEVT_META_END);

    if (r.bad) {
        // val_map_finish hands back an owning value even on the error path.
        value_t partial_attrs = val_map_finish(attrs);
        value_free(&partial_attrs);
        value_t partial_ev = val_map_finish(ev);
        value_free(&partial_ev);
        return val_err("malformed Apple event: %s", r.why);
    }
    val_map_put(ev, "attrs", val_map_finish(attrs));
    return val_map_finish(ev);
}

bool aevt_set_attr(value_t *event, const char *key, value_t leaf) {
    if (!event || event->kind != VK_MAP || !key) {
        value_free(&leaf);
        return false;
    }
    // Rebuild the event map with the attribute merged into `attrs`; maps are
    // immutable once finished, and keeping the key order stable matters
    // because it decides the order attributes are written to the wire.
    value_map_builder_t *out = val_map_new();
    value_map_builder_t *attrs = val_map_new();
    bool had_attrs = false;
    for (size_t i = 0; i < event->map.len; i++) {
        const char *k = event->map.entries[i].key;
        if (!strcmp(k, "attrs")) {
            had_attrs = true;
            const value_t *existing = &event->map.entries[i].val;
            if (existing->kind == VK_MAP) {
                for (size_t j = 0; j < existing->map.len; j++)
                    val_map_put(attrs, existing->map.entries[j].key, value_dup(&existing->map.entries[j].val));
            }
        }
    }
    val_map_put(attrs, key, leaf);
    value_t merged = val_map_finish(attrs);

    bool placed = false;
    for (size_t i = 0; i < event->map.len; i++) {
        const char *k = event->map.entries[i].key;
        if (!strcmp(k, "attrs")) {
            val_map_put(out, "attrs", merged);
            placed = true;
            continue;
        }
        val_map_put(out, k, value_dup(&event->map.entries[i].val));
    }
    if (!had_attrs || !placed)
        val_map_put(out, "attrs", merged);

    value_t rebuilt = val_map_finish(out);
    if (val_is_error(&rebuilt)) {
        value_free(&rebuilt);
        return false;
    }
    value_free(event);
    *event = rebuilt;
    return true;
}

int64_t aevt_reply_errn(const value_t *event) {
    // The reply's error number is an ordinary parameter (§5.5); the event
    // object republishes it so a script asserts on it without descending.
    const value_t *leaf = value_map_get(event, AEVT_KEY_ERRN);
    const value_t *data = leaf ? value_map_get(leaf, "data") : NULL;
    if (!data)
        return 0;
    return val_as_i64(data, NULL);
}

// ============================================================================
// Operations — encode
// ============================================================================

// A growable output cursor with a hard ceiling; overflow is an error, never
// a truncation.
typedef struct {
    uint8_t *out;
    int max;
    int pos;
    bool bad;
    char why[128];
} wr_t;

static bool wr_fail(wr_t *w, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

static bool wr_fail(wr_t *w, const char *fmt, ...) {
    if (!w->bad) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(w->why, sizeof(w->why), fmt, ap);
        va_end(ap);
        w->bad = true;
    }
    return false;
}

static bool wr_room(wr_t *w, int n) {
    if (n < 0 || w->pos > w->max - n)
        return wr_fail(w, "the event does not fit in %d bytes", w->max);
    return true;
}

static void wr_bytes(wr_t *w, const void *p, int n) {
    if (!wr_room(w, n))
        return;
    if (n > 0)
        memcpy(w->out + w->pos, p, (size_t)n);
    w->pos += n;
}

static void wr_pad_even(wr_t *w) {
    if (w->pos & 1) {
        uint8_t z = 0;
        wr_bytes(w, &z, 1);
    }
}

static void wr_fourcc(wr_t *w, const char *code) {
    uint8_t buf[4];
    WR_BE32(buf, code_value(code));
    wr_bytes(w, buf, 4);
}

static void encode_leaf_body(wr_t *w, const value_t *leaf, int depth);

// A descriptor: type, length, data, pad.  The length is backfilled once the
// body is known, which keeps nesting simple.
static void encode_desc(wr_t *w, const value_t *leaf, int depth) {
    const value_t *tv = value_map_get(leaf, "type");
    const char *type = tv ? val_as_str(tv) : NULL;
    if (!type) {
        wr_fail(w, "a descriptor has no type");
        return;
    }
    wr_fourcc(w, type);
    int len_at = w->pos;
    uint8_t zero[4] = {0};
    wr_bytes(w, zero, 4);
    int body_at = w->pos;
    encode_leaf_body(w, leaf, depth);
    if (w->bad)
        return;
    WR_BE32(w->out + len_at, (uint32_t)(w->pos - body_at));
    wr_pad_even(w);
}

// A list or record body, always emitted unfactored (prefix size 0, §5.4):
// legal for every reader, and it keeps the encoder honest about lengths.
static void encode_collection(wr_t *w, const value_t *v, bool keyed, int depth) {
    size_t count = 0;
    if (keyed)
        count = (v && v->kind == VK_MAP) ? v->map.len : 0;
    else
        count = (v && v->kind == VK_LIST) ? v->list.len : 0;

    uint8_t hdr[8];
    WR_BE32(&hdr[0], (uint32_t)count);
    WR_BE32(&hdr[4], 0);
    wr_bytes(w, hdr, 8);

    for (size_t i = 0; i < count && !w->bad; i++) {
        if (keyed) {
            wr_fourcc(w, v->map.entries[i].key);
            encode_desc(w, &v->map.entries[i].val, depth + 1);
        } else {
            encode_desc(w, &v->list.items[i], depth + 1);
        }
    }
}

static void encode_leaf_body(wr_t *w, const value_t *leaf, int depth) {
    if (depth > AEVT_MAX_DEPTH) {
        wr_fail(w, "descriptors nested more than %d deep", AEVT_MAX_DEPTH);
        return;
    }
    const value_t *tv = value_map_get(leaf, "type");
    const char *type = val_as_str(tv);
    const value_t *hex = value_map_get(leaf, "hex");
    const value_t *data = value_map_get(leaf, "data");

    // Raw bytes win: this is how an undecoded descriptor round-trips.
    if (hex) {
        const char *h = val_as_str(hex);
        size_t n = h ? strlen(h) : 0;
        if (!h || (n & 1)) {
            wr_fail(w, "the hex body of a '%s' descriptor has an odd digit count", type ? type : "????");
            return;
        }
        for (size_t i = 0; i < n; i += 2) {
            int hi = hex_digit(h[i]), lo = hex_digit(h[i + 1]);
            if (hi < 0 || lo < 0) {
                wr_fail(w, "'%c%c' is not a hex byte", h[i], h[i + 1]);
                return;
            }
            uint8_t byte = (uint8_t)((hi << 4) | lo);
            wr_bytes(w, &byte, 1);
        }
        return;
    }

    if (!strcmp(type, "true") || !strcmp(type, "fals") || !strcmp(type, "null") || !strcmp(type, "msng")) {
        return; // zero-length by definition
    }
    if (!data) {
        wr_fail(w, "a '%s' descriptor carries neither data nor hex", type);
        return;
    }
    if (!strcmp(type, "TEXT") || !strcmp(type, "cstr")) {
        // UTF-8 here, MacRoman on the wire
        const char *s = val_as_str(data);
        size_t n = s ? strlen(s) : 0;
        if (!wr_room(w, (int)n + 1))
            return;
        int got = n ? macroman_from_utf8(s, w->out + w->pos, n) : 0;
        if (got < 0) {
            wr_fail(w, "a '%s' descriptor has text MacRoman cannot hold", type);
            return;
        }
        w->pos += got;
        if (!strcmp(type, "cstr")) {
            uint8_t nul = 0;
            wr_bytes(w, &nul, 1);
        }
    } else if (!strcmp(type, "utxt")) {
        // UTF-8 here, UTF-16 (big-endian, the Basic Multilingual Plane) on the wire
        const char *s = val_as_str(data);
        const uint8_t *p = (const uint8_t *)(s ? s : "");
        while (*p && !w->bad) {
            uint32_t cp;
            int extra = *p < 0x80 ? 0 : (*p & 0xE0) == 0xC0 ? 1 : (*p & 0xF0) == 0xE0 ? 2 : -1;
            if (extra < 0) {
                wr_fail(w, "a 'utxt' descriptor has a character outside UTF-16's first plane");
                return;
            }
            cp = extra == 0 ? *p : extra == 1 ? (*p & 0x1Fu) : (*p & 0x0Fu);
            for (int k = 1; k <= extra; k++) {
                if ((p[k] & 0xC0) != 0x80) {
                    wr_fail(w, "a 'utxt' descriptor's text is not UTF-8");
                    return;
                }
                cp = (cp << 6) | (p[k] & 0x3Fu);
            }
            p += 1 + extra;
            uint8_t b[2];
            WR_BE16(b, (uint16_t)cp);
            wr_bytes(w, b, 2);
        }
    } else if (!strcmp(type, "long") || !strcmp(type, "magn")) {
        int64_t v = val_as_i64(data, NULL);
        bool fits = !strcmp(type, "long") ? (v >= INT32_MIN && v <= INT32_MAX) : (v >= 0 && v <= (int64_t)UINT32_MAX);
        if (!fits) {
            wr_fail(w, "%lld does not fit a '%s' descriptor", (long long)v, type);
            return;
        }
        uint8_t b[4];
        WR_BE32(b, (uint32_t)v);
        wr_bytes(w, b, 4);
    } else if (!strcmp(type, "shor")) {
        int64_t v = val_as_i64(data, NULL);
        if (v < INT16_MIN || v > INT16_MAX) {
            wr_fail(w, "%lld does not fit a 'shor' descriptor", (long long)v);
            return;
        }
        uint8_t b[2];
        WR_BE16(b, (uint16_t)v);
        wr_bytes(w, b, 2);
    } else if (!strcmp(type, "comp")) {
        uint8_t b[8];
        uint64_t u = (uint64_t)val_as_i64(data, NULL);
        WR_BE32(&b[0], (uint32_t)(u >> 32));
        WR_BE32(&b[4], (uint32_t)u);
        wr_bytes(w, b, 8);
    } else if (!strcmp(type, "bool")) {
        uint8_t b = val_as_bool(data) ? 1 : 0;
        wr_bytes(w, &b, 1);
    } else if (!strcmp(type, "type") || !strcmp(type, "enum") || !strcmp(type, "sign") || !strcmp(type, "prop") ||
               !strcmp(type, "keyw")) {
        wr_fourcc(w, val_as_str(data));
    } else if (!strcmp(type, "list")) {
        if (data->kind != VK_LIST) {
            wr_fail(w, "a 'list' descriptor needs a list body");
            return;
        }
        encode_collection(w, data, false, depth);
    } else if (!strcmp(type, "reco") || !strcmp(type, "obj ") || !strcmp(type, "rang") || !strcmp(type, "insl")) {
        if (data->kind != VK_MAP) {
            wr_fail(w, "a '%s' descriptor needs a record body", type);
            return;
        }
        encode_collection(w, data, true, depth);
    } else {
        wr_fail(w, "cannot encode a '%s' descriptor without a hex body", type);
    }
}

int aevt_encode(const value_t *event, uint8_t *out, int out_max, char *err, size_t err_len) {
    if (!event || event->kind != VK_MAP || !out) {
        if (err)
            snprintf(err, err_len, "an event must be a map with class, id and parameters");
        return -EINVAL;
    }
    wr_t w = {.out = out, .max = out_max};
    wr_bytes(&w, AEVT_SIGNATURE, 4);
    uint8_t ver[4];
    WR_BE32(ver, AEVT_VERSION);
    wr_bytes(&w, ver, 4);

    // Meta section first, then the terminator, then the parameters (§5.2).
    const value_t *attrs = value_map_get(event, "attrs");
    if (attrs && attrs->kind == VK_MAP) {
        for (size_t i = 0; i < attrs->map.len && !w.bad; i++) {
            wr_fourcc(&w, attrs->map.entries[i].key);
            encode_desc(&w, &attrs->map.entries[i].val, 0);
        }
    }
    wr_bytes(&w, AEVT_META_END, 4);

    for (size_t i = 0; i < event->map.len && !w.bad; i++) {
        const char *key = event->map.entries[i].key;
        // class, id and attrs are framing; everything else is a parameter,
        // including `errn`, which the event object also republishes (§6.1).
        if (!strcmp(key, "class") || !strcmp(key, "id") || !strcmp(key, "attrs"))
            continue;
        const value_t *leaf = &event->map.entries[i].val;
        if (leaf->kind != VK_MAP) {
            wr_fail(&w, "parameter '%s' is not a descriptor", key);
            break;
        }
        wr_fourcc(&w, key);
        encode_desc(&w, leaf, 0);
    }

    if (w.bad) {
        if (err)
            snprintf(err, err_len, "%s", w.why);
        return -EINVAL;
    }
    return w.pos;
}

bool aevt_event_codes(const value_t *event, char class4[5], char id4[5]) {
    if (!event || event->kind != VK_MAP)
        return false;
    const value_t *c = value_map_get(event, "class");
    const value_t *i = value_map_get(event, "id");
    const char *cs = val_as_str(c);
    const char *is = val_as_str(i);
    if (!cs || !is)
        return false;
    snprintf(class4, 5, "%-4.4s", cs);
    snprintf(id4, 5, "%-4.4s", is);
    return true;
}

// ============================================================================
// Operations — the text grammar (§6.2)
// ============================================================================

typedef struct {
    const char *s;
    int pos;
    bool bad;
    char why[160];
} tx_t;

static bool tx_fail(tx_t *t, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

static bool tx_fail(tx_t *t, const char *fmt, ...) {
    if (!t->bad) {
        char msg[128];
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(msg, sizeof(msg), fmt, ap);
        va_end(ap);
        snprintf(t->why, sizeof(t->why), "%s at offset %d", msg, t->pos);
        t->bad = true;
    }
    return false;
}

static void tx_skip_space(tx_t *t) {
    while (t->s[t->pos] && isspace((unsigned char)t->s[t->pos]))
        t->pos++;
}

static bool tx_eat(tx_t *t, char c) {
    tx_skip_space(t);
    if (t->s[t->pos] != c)
        return false;
    t->pos++;
    return true;
}

static bool tx_expect(tx_t *t, char c) {
    if (tx_eat(t, c))
        return true;
    return tx_fail(t, "expected '%c'", c);
}

static bool tx_peek_word(tx_t *t, const char *word) {
    tx_skip_space(t);
    size_t n = strlen(word);
    if (strncmp(t->s + t->pos, word, n) != 0)
        return false;
    char after = t->s[t->pos + n];
    return !(isalnum((unsigned char)after) || after == '_');
}

static bool tx_eat_word(tx_t *t, const char *word) {
    if (!tx_peek_word(t, word))
        return false;
    t->pos += (int)strlen(word);
    return true;
}

// A four-character code: bare when identifier-safe, quoted otherwise.
static bool tx_fourcc(tx_t *t, char out[AEVT_CODE_TEXT]) {
    tx_skip_space(t);
    if (t->s[t->pos] == '\'') {
        t->pos++;
        // '$' and eight hex digits names a code by value (code_text)
        int max = t->s[t->pos] == '$' ? 9 : 4;
        int n = 0;
        while (t->s[t->pos] && t->s[t->pos] != '\'' && n < max)
            out[n++] = t->s[t->pos++];
        if (t->s[t->pos] != '\'')
            return tx_fail(t, "unterminated four-character code");
        t->pos++;
        while (n < 4)
            out[n++] = ' ';
        out[n] = '\0';
        return true;
    }
    int n = 0;
    while (t->s[t->pos] && (isalnum((unsigned char)t->s[t->pos]) || t->s[t->pos] == '_') && n < 4)
        out[n++] = t->s[t->pos++];
    if (n == 0)
        return tx_fail(t, "expected a four-character code");
    while (n < 4)
        out[n++] = ' ';
    out[4] = '\0';
    return true;
}

// A double-quoted string with \" and \\ escapes.  The caller frees.
static char *tx_string(tx_t *t) {
    tx_skip_space(t);
    if (t->s[t->pos] != '"') {
        tx_fail(t, "expected a quoted string");
        return NULL;
    }
    t->pos++;
    size_t cap = 32, len = 0;
    char *buf = (char *)malloc(cap);
    if (!buf) {
        tx_fail(t, "out of memory");
        return NULL;
    }
    while (t->s[t->pos] && t->s[t->pos] != '"') {
        char c = t->s[t->pos++];
        if (c == '\\' && t->s[t->pos])
            c = t->s[t->pos++];
        if (len + 1 >= cap) {
            char *grown = (char *)gs_grow(buf, &cap, len + 2, 1, 32);
            if (!grown) {
                free(buf);
                tx_fail(t, "out of memory");
                return NULL;
            }
            buf = grown;
        }
        buf[len++] = c;
    }
    if (t->s[t->pos] != '"') {
        free(buf);
        tx_fail(t, "unterminated string");
        return NULL;
    }
    t->pos++;
    buf[len] = '\0';
    return buf;
}

// Decimal, or hexadecimal after 0x (§6.2): a leading zero is not octal.
static bool tx_integer(tx_t *t, int64_t *out) {
    tx_skip_space(t);
    char *end = NULL;
    const char *start = t->s + t->pos;
    const char *digits = start + (*start == '-' || *start == '+');
    int base = (digits[0] == '0' && (digits[1] == 'x' || digits[1] == 'X')) ? 16 : 10;
    errno = 0;
    long long v = strtoll(start, &end, base);
    if (end == start)
        return tx_fail(t, "expected an integer");
    if (errno == ERANGE)
        return tx_fail(t, "the integer at offset %d is out of range", t->pos);
    t->pos += (int)(end - start);
    *out = (int64_t)v;
    return true;
}

static value_t tx_desc(tx_t *t, int depth);

// Build the standard {type, data} leaf.
static value_t leaf_of(const char *type, value_t data, bool has_data) {
    value_map_builder_t *b = val_map_new();
    val_map_put(b, "type", val_str(type));
    if (has_data)
        val_map_put(b, "data", data);
    return val_map_finish(b);
}

// key ':' desc, appended to a builder.
static bool tx_param(tx_t *t, value_map_builder_t *into, int depth) {
    char key[AEVT_CODE_TEXT];
    if (!tx_fourcc(t, key))
        return false;
    if (!tx_expect(t, ':'))
        return false;
    value_t v = tx_desc(t, depth + 1);
    if (t->bad) {
        value_free(&v);
        return false;
    }
    val_map_put(into, key, v);
    return true;
}

static value_t tx_desc(tx_t *t, int depth) {
    if (depth > AEVT_MAX_DEPTH)
        return (tx_fail(t, "descriptors nested too deeply"), val_none());
    tx_skip_space(t);
    char c = t->s[t->pos];

    if (c == '"') {
        char *s = tx_string(t);
        if (!s)
            return val_none();
        value_t leaf = leaf_of("TEXT", val_str(s), true);
        free(s);
        return leaf;
    }
    if (c == '[') {
        t->pos++;
        value_t *items = NULL;
        size_t len = 0, cap = 0;
        if (!tx_eat(t, ']')) {
            do {
                value_t item = tx_desc(t, depth + 1);
                if (t->bad) {
                    value_free(&item);
                    break;
                }
                if (!val_list_push(&items, &len, &cap, item)) {
                    tx_fail(t, "out of memory");
                    break;
                }
            } while (tx_eat(t, ','));
            if (!t->bad)
                tx_expect(t, ']');
        }
        if (t->bad) {
            for (size_t i = 0; i < len; i++)
                value_free(&items[i]);
            free(items);
            return val_none();
        }
        return leaf_of("list", val_list(items, len), true);
    }
    if (tx_eat_word(t, "true"))
        return leaf_of("true", val_none(), false);
    if (tx_eat_word(t, "false"))
        return leaf_of("fals", val_none(), false);

    // Constructor forms: name(...) or name{...}
    if (tx_peek_word(t, "null")) {
        t->pos += 4;
        if (!tx_expect(t, '(') || !tx_expect(t, ')'))
            return val_none();
        return leaf_of("null", val_none(), false);
    }
    if (tx_peek_word(t, "type") || tx_peek_word(t, "enum")) {
        char kind[5] = {0};
        memcpy(kind, t->s + t->pos, 4);
        t->pos += 4;
        char code[AEVT_CODE_TEXT];
        if (!tx_expect(t, '(') || !tx_fourcc(t, code) || !tx_expect(t, ')'))
            return val_none();
        return leaf_of(kind, val_str(code), true);
    }
    if (tx_eat_word(t, "hex")) {
        char code[AEVT_CODE_TEXT];
        if (!tx_expect(t, '(') || !tx_fourcc(t, code) || !tx_expect(t, ','))
            return val_none();
        char *h = tx_string(t);
        if (!h)
            return val_none();
        if (!tx_expect(t, ')')) {
            free(h);
            return val_none();
        }
        value_map_builder_t *b = val_map_new();
        val_map_put(b, "type", val_str(code));
        val_map_put(b, "hex", val_str(h));
        free(h);
        return val_map_finish(b);
    }
    if (tx_eat_word(t, "fss")) {
        // An FSSpec: volume reference, parent directory, name (§6.2).  The
        // Apple Event Manager coerces this to an alias on the guest side.
        int64_t vref = 0, parid = 0;
        if (!tx_expect(t, '(') || !tx_integer(t, &vref) || !tx_expect(t, ',') || !tx_integer(t, &parid) ||
            !tx_expect(t, ','))
            return val_none();
        char *name = tx_string(t);
        if (!name)
            return val_none();
        if (!tx_expect(t, ')')) {
            free(name);
            return val_none();
        }
        if (vref < INT16_MIN || vref > UINT16_MAX || parid < INT32_MIN || parid > UINT32_MAX) {
            free(name);
            return (tx_fail(t, "fss volume reference or directory out of range"), val_none());
        }
        size_t n = strlen(name);
        if (n > 63)
            n = 63;
        uint8_t body[2 + 4 + 64];
        memset(body, 0, sizeof(body));
        WR_BE16(&body[0], (uint16_t)vref);
        WR_BE32(&body[2], (uint32_t)parid);
        body[6] = (uint8_t)n;
        memcpy(&body[7], name, n);
        free(name);
        char hex[sizeof(body) * 2 + 1];
        hex_encode(hex, body, sizeof(body), true);
        value_map_builder_t *b = val_map_new();
        val_map_put(b, "type", val_str("fss "));
        val_map_put(b, "hex", val_str(hex));
        return val_map_finish(b);
    }
    if (tx_peek_word(t, "rec") || tx_peek_word(t, "obj")) {
        bool is_obj = tx_peek_word(t, "obj");
        t->pos += 3;
        if (!tx_expect(t, '{'))
            return val_none();
        value_map_builder_t *b = val_map_new();
        if (!tx_eat(t, '}')) {
            do {
                if (!tx_param(t, b, depth))
                    break;
            } while (tx_eat(t, ','));
            if (!t->bad)
                tx_expect(t, '}');
        }
        value_t body = val_map_finish(b);
        if (t->bad) {
            value_free(&body);
            return val_none();
        }
        return leaf_of(is_obj ? "obj " : "reco", body, true);
    }

    // Anything else must be an integer.
    int64_t n = 0;
    if (!tx_integer(t, &n))
        return val_none();
    return leaf_of("long", val_int(n), true);
}

value_t aevt_parse_text(const char *text, char *err, size_t err_len) {
    if (!text || !*text) {
        if (err)
            snprintf(err, err_len, "the event text is empty");
        return val_err("the event text is empty");
    }
    tx_t t = {.s = text};
    char class4[AEVT_CODE_TEXT], id4[AEVT_CODE_TEXT];
    if (!tx_fourcc(&t, class4) || !tx_expect(&t, '/') || !tx_fourcc(&t, id4)) {
        if (err)
            snprintf(err, err_len, "%s", t.why);
        return val_err("%s", t.why);
    }

    value_map_builder_t *ev = val_map_new();
    val_map_put(ev, "class", val_str(class4));
    val_map_put(ev, "id", val_str(id4));
    value_map_builder_t *params = val_map_new();

    if (tx_eat(&t, '{')) {
        if (!tx_eat(&t, '}')) {
            do {
                if (!tx_param(&t, params, 0))
                    break;
            } while (tx_eat(&t, ','));
            if (!t.bad)
                tx_expect(&t, '}');
        }
    }
    tx_skip_space(&t);
    if (!t.bad && t.s[t.pos])
        tx_fail(&t, "unexpected trailing text");

    value_t body = val_map_finish(params);
    if (t.bad) {
        value_free(&body);
        value_t partial = val_map_finish(ev);
        value_free(&partial);
        if (err)
            snprintf(err, err_len, "%s", t.why);
        return val_err("%s", t.why);
    }
    // Parameters sit at the top level of the event map (§6.1).
    if (body.kind == VK_MAP) {
        for (size_t i = 0; i < body.map.len; i++)
            val_map_put(ev, body.map.entries[i].key, value_dup(&body.map.entries[i].val));
    }
    value_free(&body);
    return val_map_finish(ev);
}

// ============================================================================
// Operations — rendering back to text
// ============================================================================

// The text accumulates in a vbuf_t; its sticky `oom` marks a failed render.

// A code is written bare when it is identifier-safe, quoted otherwise.
static void sb_fourcc(vbuf_t *s, const char *code) {
    bool safe = code && *code;
    for (const char *p = code; safe && *p; p++)
        if (!(isalnum((unsigned char)*p) || *p == '_'))
            safe = false;
    if (safe)
        vbuf_appendf(s, "%s", code);
    else
        vbuf_appendf(s, "'%s'", code ? code : "");
}

static void sb_quoted(vbuf_t *s, const char *text) {
    vbuf_appendf(s, "\"");
    for (const char *p = text ? text : ""; *p; p++) {
        if (*p == '"' || *p == '\\')
            vbuf_appendf(s, "\\%c", *p);
        else
            vbuf_appendf(s, "%c", *p);
    }
    vbuf_appendf(s, "\"");
}

static void sb_desc(vbuf_t *s, const value_t *leaf);

// hex(type, "<bytes>"): the form for any descriptor the grammar has no
// literal for, from its re-encoded body, so the text parses back to the same
// descriptor (an empty body said, falsely, that it had none).
static void sb_hex_body(vbuf_t *s, const char *type, const value_t *leaf) {
    uint8_t *buf = (uint8_t *)malloc(AEVT_MAX_STREAM);
    wr_t w = {.out = buf, .max = buf ? AEVT_MAX_STREAM : 0};
    if (buf)
        encode_leaf_body(&w, leaf, 0);
    char *hex = (buf && !w.bad) ? (char *)malloc((size_t)w.pos * 2 + 1) : NULL;
    if (hex)
        hex_encode(hex, buf, (size_t)w.pos, true);
    vbuf_appendf(s, "hex(");
    sb_fourcc(s, type);
    vbuf_appendf(s, ", ");
    sb_quoted(s, hex ? hex : "");
    vbuf_appendf(s, ")");
    if (!hex)
        s->oom = true; // no faithful text: the render fails rather than mislead
    free(hex);
    free(buf);
}

static void sb_params(vbuf_t *s, const value_t *map) {
    for (size_t i = 0; i < map->map.len; i++) {
        if (i)
            vbuf_appendf(s, ", ");
        sb_fourcc(s, map->map.entries[i].key);
        vbuf_appendf(s, ":");
        sb_desc(s, &map->map.entries[i].val);
    }
}

static void sb_desc(vbuf_t *s, const value_t *leaf) {
    const value_t *tv = value_map_get(leaf, "type");
    const char *type = val_as_str(tv);
    const value_t *hex = value_map_get(leaf, "hex");
    const value_t *data = value_map_get(leaf, "data");
    if (!type) {
        vbuf_appendf(s, "null()");
        return;
    }
    if (hex) {
        vbuf_appendf(s, "hex(");
        sb_fourcc(s, type);
        vbuf_appendf(s, ", ");
        sb_quoted(s, val_as_str(hex));
        vbuf_appendf(s, ")");
        return;
    }
    if (!strcmp(type, "TEXT") && data) {
        sb_quoted(s, val_as_str(data));
        return;
    }
    // A bare integer parses as a long; the other integer types keep theirs
    // through the hex form below.
    if (!strcmp(type, "long") && data) {
        vbuf_appendf(s, "%lld", (long long)val_as_i64(data, NULL));
        return;
    }
    if (!strcmp(type, "true"))
        return vbuf_appendf(s, "true");
    if (!strcmp(type, "fals"))
        return vbuf_appendf(s, "false");
    if (!strcmp(type, "null"))
        return vbuf_appendf(s, "null()");
    if ((!strcmp(type, "type") || !strcmp(type, "enum")) && data) {
        vbuf_appendf(s, "%s(", type);
        sb_fourcc(s, val_as_str(data));
        vbuf_appendf(s, ")");
        return;
    }
    if (!strcmp(type, "list") && data && data->kind == VK_LIST) {
        vbuf_appendf(s, "[");
        for (size_t i = 0; i < data->list.len; i++) {
            if (i)
                vbuf_appendf(s, ", ");
            sb_desc(s, &data->list.items[i]);
        }
        vbuf_appendf(s, "]");
        return;
    }
    if ((!strcmp(type, "reco") || !strcmp(type, "obj ")) && data && data->kind == VK_MAP) {
        vbuf_appendf(s, "%s{", !strcmp(type, "obj ") ? "obj" : "rec");
        sb_params(s, data);
        vbuf_appendf(s, "}");
        return;
    }
    // cstr, utxt, shor, magn, comp, bool, msng, sign, prop, keyw, rang, insl
    // and the rest: no literal of their own.
    sb_hex_body(s, type, leaf);
}

char *aevt_render_text(const value_t *event) {
    char class4[5], id4[5];
    if (!aevt_event_codes(event, class4, id4))
        return NULL;
    vbuf_t s = {0};
    sb_fourcc(&s, class4);
    vbuf_appendf(&s, "/");
    sb_fourcc(&s, id4);
    vbuf_appendf(&s, "{");
    bool first = true;
    for (size_t i = 0; i < event->map.len; i++) {
        const char *key = event->map.entries[i].key;
        if (!strcmp(key, "class") || !strcmp(key, "id") || !strcmp(key, "attrs"))
            continue;
        if (!first)
            vbuf_appendf(&s, ", ");
        first = false;
        sb_fourcc(&s, key);
        vbuf_appendf(&s, ":");
        sb_desc(&s, &event->map.entries[i].val);
    }
    vbuf_appendf(&s, "}");
    if (s.oom) {
        vbuf_free(&s);
        return NULL;
    }
    return vbuf_take(&s);
}
