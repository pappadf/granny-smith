// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// vbuf.h
// The growable text buffer (vbuf_t).  It started in object/value_format as
// the renderers' output and is used well beyond them (jobs, the expression
// interpolator, scripts, the Apple-event codec), so it lives in core with
// no dependency on the object model; value_format.h re-exports it.  Also
// gs_grow(), the doubling grow step for typed arrays, and the plain string
// helpers (gs_strdup, str_printf) and JSON escapes (json_escape,
// json_escape_dup, json_fputs) that need no buffer.

#ifndef GS_VBUF_H
#define GS_VBUF_H

#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#ifdef __cplusplus
extern "C" {
#endif

// A growable text buffer.  Zero-initialise, append, then free `p` (or take
// it with vbuf_take).  `oom` is sticky: the first append that cannot grow
// the buffer sets it and every later append is a no-op, so the text stops
// at the failure instead of continuing with a hole in it -- a truncated
// JSON escape reads as well-formed but is not.  Check it once at the end.
typedef struct {
    char *p;
    size_t len;
    size_t cap;
    bool oom; // an append failed; the text is incomplete
} vbuf_t;

void vbuf_append(vbuf_t *b, const char *s, size_t n);
void vbuf_append_str(vbuf_t *b, const char *s); // NUL-terminated; NULL appends nothing
void vbuf_appendf(vbuf_t *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void vbuf_free(vbuf_t *b);

// Hands over the text (NUL-terminated; "" when nothing was appended) and
// resets `b`; NULL when even that allocation fails.  Callers that care
// check `oom` first.
char *vbuf_take(vbuf_t *b);

// Appends one character; inline because the expression interpolator and
// the parsers push a character at a time.
static inline void vbuf_putc(vbuf_t *b, char c) {
    if (!b->oom && b->len + 2 <= b->cap) {
        b->p[b->len++] = c;
        b->p[b->len] = '\0';
    } else {
        vbuf_append(b, &c, 1);
    }
}

// The capacity that holds `need` (>= 1) elements of `elem` bytes, grown
// from `cap` by doubling (from `seed`, or 1, when `cap` is 0), or 0 when the
// count passes `max` or the byte size overflows.  The step behind gs_grow.
static inline size_t gs_grow_cap(size_t cap, size_t need, size_t elem, size_t seed, size_t max) {
    size_t ncap = cap ? cap : (seed ? seed : 1);
    while (ncap < need) {
        if (ncap > max / 2)
            return 0; // the count overflows
        ncap *= 2;
    }
    if (ncap > max || (elem && ncap > SIZE_MAX / elem))
        return 0; // the count, or the byte size, overflows
    return ncap;
}

// gs_grow for one capacity type: the array, reallocated to the doubled
// capacity, with *cap updated; NULL, with `p` and *cap untouched, on failure.
#define GS_GROW_DEFINE(name, cap_t, max)                                                                               \
    static inline void *name(void *p, cap_t *cap, size_t need, size_t elem, size_t seed) {                             \
        size_t cur = *cap;                                                                                             \
        if (need <= cur)                                                                                               \
            return p;                                                                                                  \
        size_t ncap = gs_grow_cap(cur, need, elem, seed, (max));                                                       \
        void *np = ncap ? realloc(p, ncap * elem) : NULL;                                                              \
        if (!np)                                                                                                       \
            return NULL;                                                                                               \
        *cap = (cap_t)ncap;                                                                                            \
        return np;                                                                                                     \
    }
GS_GROW_DEFINE(gs_grow_size, size_t, SIZE_MAX)
GS_GROW_DEFINE(gs_grow_uint, unsigned, UINT_MAX)
GS_GROW_DEFINE(gs_grow_int, int, INT_MAX)

// Makes room for `need` (>= 1) elements of `elem` bytes in the array `p`
// of capacity *cap: the capacity doubles, starting from `seed` when it is 0,
// until it holds `need`.  Returns the array, moved or not, with *cap
// updated; NULL, with `p` and *cap untouched, when realloc fails or the
// size overflows (the count past what *cap's type holds, or the bytes past
// SIZE_MAX).  `cap` points at a size_t, an unsigned (uint32_t) or an int;
// any other type does not compile.  The usual push:
//   rec_t *nv = gs_grow(a->v, &a->cap, a->n + 1, sizeof(*a->v), 64);
//   if (!nv) return -ENOMEM;
//   a->v = nv;
//   a->v[a->n++] = rec;
#define gs_grow(p, cap, need, elem, seed)                                                                              \
    _Generic((cap), size_t *: gs_grow_size, unsigned *: gs_grow_uint, int *: gs_grow_int)((p), (cap), (need), (elem),  \
                                                                                          (seed))

// === Strings and JSON escapes =================================================

// strdup that tolerates NULL (returns NULL).
char *gs_strdup(const char *s);

// A freshly malloc'd, formatted string; NULL on OOM or a format error.
char *str_printf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

// JSON-escape `src` (the body of a string literal, no quotes) into `dst`
// with the one escape set (json_escape.h): quote, backslash, \b \f \n \r
// \t, and any other control byte as \u00XX.
// Returns the escaped length, or -EINVAL if it does not fit in `cap` with
// its NUL.
int json_escape(const char *src, char *dst, size_t cap);

// The same into a malloc'd string ("" for NULL); NULL on OOM.
char *json_escape_dup(const char *src);

// Write `s` to `fp` as a quoted JSON string literal (NULL writes ""): the
// form for tools and manifest writers.
void json_fputs(FILE *fp, const char *s);

#ifdef __cplusplus
}
#endif

#endif // GS_VBUF_H
