// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// common.h
// Small project-local helpers with no better home: the unaligned byte-order
// accessors, the four-character-code converters, GS_ARRAY_LEN, MIN/MAX and
// the 32-bit bit scans, hex digits,
// the Mac epoch and FNV-1a.  Charter: only header-only helpers that are
// genuinely used across subsystems and depend on nothing but
// <stdint.h>/<stdbool.h>/<stddef.h>.  Not a place for module types, status
// codes (status.h), assertions (gs_assert.h) or libc bundles -- a TU includes
// the libc headers it uses itself.

#ifndef COMMON_H
#define COMMON_H

// What the helpers below use (uint*_t, bool, size_t); nothing else
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// === Unaligned byte-order accessors =========================================
// For on-disk and on-wire structures, which are read at arbitrary offsets:
// HFS catalog records, AFP reply blocks, APM partition entries, DBDMA
// descriptors.  memory.h's LOAD_BE*/STORE_BE* are these same macros under
// the name that marks a guest-memory access (RAM, ROM, VRAM, register
// windows); there is no alignment difference between the two spellings.
//
// Macros, not static inline: at -Og (the `make debug` build) a static
// inline helper is NOT reliably inlined — measured, it emitted a real call
// — while these expand to a single load plus a byte-swap at every -O level
// this project builds with.  __builtin_memcpy into a compound literal is
// what makes the unaligned access well-defined (no cast through a wider
// pointer, so no strict-aliasing violation); it compiles to the bare load.
// Each argument is expanded exactly once, so RD_BE32(p++) is safe.
//
// This is also the seam where a host could diverge: if a platform grows a
// cheaper unaligned byte-swapped load, it is redefined here and no call
// site changes.
// The RD_*/WR_* forms below assume a little-endian host: BE is a byte-swap
// of a native load, LE the native load itself.
_Static_assert(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__, "RD_*/WR_* assume a little-endian host");

#define RD_BE16(p) __builtin_bswap16(*(const uint16_t *)__builtin_memcpy(&(uint16_t){0}, (p), 2))
#define RD_BE32(p) __builtin_bswap32(*(const uint32_t *)__builtin_memcpy(&(uint32_t){0}, (p), 4))
#define RD_BE64(p) __builtin_bswap64(*(const uint64_t *)__builtin_memcpy(&(uint64_t){0}, (p), 8))
#define RD_LE16(p) (*(const uint16_t *)__builtin_memcpy(&(uint16_t){0}, (p), 2))
#define RD_LE32(p) (*(const uint32_t *)__builtin_memcpy(&(uint32_t){0}, (p), 4))
#define RD_LE64(p) (*(const uint64_t *)__builtin_memcpy(&(uint64_t){0}, (p), 8))

// A signed big-endian 16-bit field (resource-fork offsets, COFF symbols,
// dialog item rectangles), and the 24-bit big-endian field some formats and
// controllers carry (a 3-byte LBA, a ProFile block number).
#define RD_BE16S(p) ((int16_t)RD_BE16(p))
#define RD_BE24(p)                                                                                                     \
    ({                                                                                                                 \
        const uint8_t *b24_ = (const uint8_t *)(p);                                                                    \
        uint32_t v24_ = (uint32_t)RD_BE16(b24_) << 8 | b24_[2];                                                        \
        v24_;                                                                                                          \
    })

#define WR_BE16(p, v) ((void)__builtin_memcpy((p), &(uint16_t){__builtin_bswap16((uint16_t)(v))}, 2))
#define WR_BE32(p, v) ((void)__builtin_memcpy((p), &(uint32_t){__builtin_bswap32((uint32_t)(v))}, 4))
#define WR_BE64(p, v) ((void)__builtin_memcpy((p), &(uint64_t){__builtin_bswap64((uint64_t)(v))}, 8))
#define WR_LE16(p, v) ((void)__builtin_memcpy((p), &(uint16_t){(uint16_t)(v)}, 2))
#define WR_LE32(p, v) ((void)__builtin_memcpy((p), &(uint32_t){(uint32_t)(v)}, 4))
#define WR_LE64(p, v) ((void)__builtin_memcpy((p), &(uint64_t){(uint64_t)(v)}, 8))

// The IEEE single whose bit pattern is `bits`, as a device register holds one.
static inline float f32_from_bits(uint32_t bits) {
    float f;
    __builtin_memcpy(&f, &bits, sizeof(f));
    return f;
}

// The number of elements of an array -- an array, not a pointer: a
// pointer passed by mistake is refused at compile time (the GNU builtins
// tell an array from a pointer to its first element).
#define GS_ARRAY_LEN(a)                                                                                                \
    (sizeof(a) / sizeof((a)[0]) +                                                                                      \
     0 * sizeof(char[1 - 2 * __builtin_types_compatible_p(__typeof__(a), __typeof__(&(a)[0]))]))
// The same count as an int, for loops and comparisons with int indices.
#define GS_ARRAY_COUNT(a) ((int)GS_ARRAY_LEN(a))

// Four-character codes (OSType, ResType, an Apple event's class and ID): four
// bytes on the wire, read as a big-endian uint32; as text, those characters and
// a NUL.  A code shorter than four is padded with spaces, as the Mac pads one.
// The Apple-event layer and its codec had a copy each of both directions.
static inline void fourcc_text(uint32_t v, char out[5]) {
    out[0] = (char)(v >> 24);
    out[1] = (char)(v >> 16);
    out[2] = (char)(v >> 8);
    out[3] = (char)v;
    out[4] = '\0';
}
static inline uint32_t fourcc_value(const char *s) {
    uint32_t v = 0;
    bool ended = !s;
    for (int i = 0; i < 4; i++) {
        if (!ended && !s[i])
            ended = true;
        v = (v << 8) | (ended ? (uint8_t)' ' : (uint8_t)s[i]);
    }
    return v;
}

// What hex_digit returns for a character that is not a hex digit.
#define HEX_DIGIT_NONE (-1)

// The value of hex digit `c` (either case), or HEX_DIGIT_NONE when it is not one.
static inline int hex_digit(int c) {
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return HEX_DIGIT_NONE;
}

// `n` bytes as 2n hex digits (upper or lower case) into `out`, which must
// hold 2n + 1: NUL-terminated.
static inline void hex_encode(char *out, const uint8_t *in, size_t n, bool upper) {
    const char *digits = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    for (size_t i = 0; i < n; i++) {
        out[2 * i] = digits[in[i] >> 4];
        out[2 * i + 1] = digits[in[i] & 0xF];
    }
    out[2 * n] = '\0';
}

// The Mac epoch: seconds from 1904-01-01 (the Mac's clock, HFS and AFP
// dates) to 1970-01-01 (Unix).  The conversions do not clamp: a caller keeps
// its own policy for dates outside the other side's range.
#define MAC_EPOCH_UNIX_OFFSET 2082844800u

static inline int64_t mac_to_unix64(uint32_t mac) {
    return (int64_t)mac - MAC_EPOCH_UNIX_OFFSET;
}

static inline int64_t unix_to_mac64(int64_t unix_secs) {
    return unix_secs + MAC_EPOCH_UNIX_OFFSET;
}

// True when all `n` bytes at `p` are zero: a word at a time, then the tail.
static inline bool mem_is_zero(const void *p, size_t n) {
    const uint8_t *b = (const uint8_t *)p;
    size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t v;
        __builtin_memcpy(&v, b + i, 8);
        if (v)
            return false;
    }
    for (; i < n; i++)
        if (b[i])
            return false;
    return true;
}

// A long operation's progress and cancel hook: told `done` of `total` bytes
// before each piece, nonzero stops the operation (it fails -ECANCELED).
// Work run as an I/O job passes io_leaf_report_progress (io/io_leaf.h); the
// storage layer that streams knows nothing of jobs.
typedef int (*progress_fn)(void *ctx, uint64_t done, uint64_t total);

// FNV-1a, 32- and 64-bit: a hash `h` (start from FNV1A32_INIT /
// FNV1A64_INIT) continued over `n` bytes, or over a C string.  Standard
// FNV-1a, so values that reach a file (checkpoint block tags, the AFP remote
// cache names) are the published algorithm's.  Callers hashing whole words
// rather than bytes (the GPU texture keys, the PPC JIT signatures) keep their
// own loops with these constants.
#define FNV1A32_INIT  2166136261u
#define FNV1A32_PRIME 16777619u
#define FNV1A64_INIT  14695981039346656037ull
#define FNV1A64_PRIME 1099511628211ull

static inline uint32_t fnv1a32(uint32_t h, const void *p, size_t n) {
    const uint8_t *b = (const uint8_t *)p;
    for (size_t i = 0; i < n; i++)
        h = (h ^ b[i]) * FNV1A32_PRIME;
    return h;
}

static inline uint32_t fnv1a32_str(uint32_t h, const char *s) {
    for (const uint8_t *b = (const uint8_t *)s; *b; b++)
        h = (h ^ *b) * FNV1A32_PRIME;
    return h;
}

static inline uint64_t fnv1a64(uint64_t h, const void *p, size_t n) {
    const uint8_t *b = (const uint8_t *)p;
    for (size_t i = 0; i < n; i++)
        h = (h ^ b[i]) * FNV1A64_PRIME;
    return h;
}

static inline uint64_t fnv1a64_str(uint64_t h, const char *s) {
    for (const uint8_t *b = (const uint8_t *)s; *b; b++)
        h = (h ^ *b) * FNV1A64_PRIME;
    return h;
}

// === MIN / MAX and the bit scans ===========================================

#ifndef MIN
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#endif
#ifndef MAX
#define MAX(a, b) ((a) > (b) ? (a) : (b))
#endif

// Count trailing zeros in a 32-bit value (32 for zero).
static inline int ntz32(uint32_t mask) {
    return mask ? __builtin_ctz(mask) : 32;
}

// The highest set bit's position (bit scan reverse); -1 for zero.
static inline int bsr32(uint32_t value) {
    return value ? 31 - __builtin_clz(value) : -1;
}

#endif // COMMON_H
