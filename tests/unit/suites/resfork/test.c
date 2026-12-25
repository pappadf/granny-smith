// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// Unit tests for the resource-fork parser (src/core/storage/resource_fork.c).
// Exercises the documented format edge cases: num_types-1 and count-1 off-by-
// one fields, signed int16 IDs at the boundaries, type 4-CCs with a trailing
// space and with high-bit MacRoman bytes, empty resources, single-resource
// forks, missing-name (name_off == -1) records, and assorted corruption
// scenarios that must produce a defined error rather than a crash.

#include "codec.h"
#include "common.h"
#include "macroman.h"
#include "resource_fork.h"
#include "test_assert.h"

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// A compressed resource decoded whole, as resource_fork.c decodes it: the
// buffer (*out_len set), or NULL with *err the CODEC_ERR_* code.
static uint8_t *dcmp_decode(const uint8_t *src, size_t len, size_t *out_len, int *err) {
    size_t n = 0;
    int e = 0;
    uint8_t *out = codec_decode_alloc(CODEC_DCMP, src, len, CODEC_DCMP_MAX_SIZE, &n, &e);
    if (out_len)
        *out_len = n;
    if (err)
        *err = e;
    return out;
}

// ---- Big-endian writer helpers --------------------------------------------

// ---- Fork builder ----------------------------------------------------------
//
// Constructs a tiny but format-faithful resource fork in a freshly-malloc'd
// buffer.  Each type takes 8 bytes in the type list and contributes 12
// bytes per resource in the ref list.  Names are appended at the end of
// the map area.

typedef struct {
    const uint8_t cc[4];
    int16_t id;
    int16_t name_off; // -1 = no name
    uint8_t attrs;
    size_t data_len;
    const uint8_t *data; // borrowed
} test_res_t;

// Build a fork from `resources` (already grouped by type — order matters
// because the on-disk format groups ref entries per type).  `n_types` and
// `type_counts` describe the grouping.  Returns malloc'd buffer + len.
static uint8_t *build_fork(const test_res_t *resources, size_t n_resources, const uint8_t (*type_ccs)[4],
                           const size_t *type_counts, size_t n_types, const char *const *names, size_t *out_len) {
    // Data area: 4 bytes length prefix + resource bytes per entry, no
    // alignment padding (we read at any offset, the alignment hint in the
    // format is a hint not a requirement).
    size_t data_area = 0;
    for (size_t r = 0; r < n_resources; r++)
        data_area += 4 + resources[r].data_len;
    size_t name_area = 0;
    for (size_t i = 0; names && names[i]; i++)
        name_area += 1 + strlen(names[i]); // Pascal pstring
    size_t type_table_bytes = 2 + 8 * n_types;
    size_t ref_table_bytes = 12 * n_resources;
    size_t map_area = 30 + (type_table_bytes - 2) + ref_table_bytes + name_area;
    // Layout: 16-byte header + data area + map area.
    size_t fork_len = 16 + data_area + map_area;
    uint8_t *buf = calloc(1, fork_len);
    uint32_t data_off = 16;
    uint32_t map_off = (uint32_t)(16 + data_area);
    uint32_t data_len = (uint32_t)data_area;
    uint32_t map_len = (uint32_t)map_area;
    WR_BE32(buf + 0, data_off);
    WR_BE32(buf + 4, map_off);
    WR_BE32(buf + 8, data_len);
    WR_BE32(buf + 12, map_len);

    // Lay out data records and record absolute offsets within the data area.
    uint32_t *res_data_off = calloc(n_resources, sizeof(uint32_t));
    uint32_t cur = 0;
    for (size_t r = 0; r < n_resources; r++) {
        res_data_off[r] = cur;
        WR_BE32(buf + data_off + cur, (uint32_t)resources[r].data_len);
        memcpy(buf + data_off + cur + 4, resources[r].data, resources[r].data_len);
        cur += 4 + (uint32_t)resources[r].data_len;
    }

    // Map area.  Header copy 0..15 + 4 reserved bytes (16..19) +
    // reserved handle (20..21) + fork attrs (22..23) + offsets (24..27) +
    // num types - 1 (28..29).  Type list begins at 28 in the map, so
    // type_list_off (relative to map start) is 28.
    uint8_t *map = buf + map_off;
    uint16_t type_list_off = 28;
    uint16_t name_list_off = (uint16_t)(type_list_off + 2 + 8 * n_types + 12 * n_resources);
    WR_BE16(map + 22, 0); // fork attrs
    WR_BE16(map + 24, type_list_off);
    WR_BE16(map + 26, name_list_off);
    if (n_types == 0)
        WR_BE16(map + type_list_off, 0xFFFF); // num_types - 1 sentinel for empty fork
    else
        WR_BE16(map + type_list_off, (uint16_t)(n_types - 1));

    // Type list entries start at type_list_off + 2; ref list entries follow
    // the type list contiguously.
    uint16_t type_entry_off = (uint16_t)(type_list_off + 2);
    uint16_t ref_table_start = (uint16_t)(type_entry_off + 8 * n_types);
    size_t resource_cursor = 0;
    for (size_t t = 0; t < n_types; t++) {
        uint8_t *te = map + type_entry_off + 8 * t;
        memcpy(te, type_ccs[t], 4);
        WR_BE16(te + 4, (uint16_t)(type_counts[t] - 1));
        // ref-list offset is relative to type_list_off (not entry start).
        uint16_t this_ref_off = (uint16_t)(ref_table_start + 12 * resource_cursor - type_list_off);
        WR_BE16(te + 6, this_ref_off);
        for (size_t r = 0; r < type_counts[t]; r++) {
            uint8_t *re = map + ref_table_start + 12 * (resource_cursor + r);
            WR_BE16(re + 0, resources[resource_cursor + r].id);
            WR_BE16(re + 2, resources[resource_cursor + r].name_off);
            re[4] = resources[resource_cursor + r].attrs;
            uint32_t doff = res_data_off[resource_cursor + r];
            re[5] = (uint8_t)((doff >> 16) & 0xFF);
            re[6] = (uint8_t)((doff >> 8) & 0xFF);
            re[7] = (uint8_t)(doff & 0xFF);
            // 4 reserved bytes follow (already zeroed by calloc).
        }
        resource_cursor += type_counts[t];
    }
    // Append names as Pascal pstrings.
    if (names) {
        uint8_t *np = map + name_list_off;
        for (size_t i = 0; names[i]; i++) {
            size_t l = strlen(names[i]);
            np[0] = (uint8_t)l;
            memcpy(np + 1, names[i], l);
            np += 1 + l;
        }
    }
    free(res_data_off);
    *out_len = fork_len;
    return buf;
}

// ---- Tests -----------------------------------------------------------------

TEST(test_parse_empty_fork) {
    // Fork with zero types: num_types-1 stores 0xFFFF.
    size_t fork_len;
    uint8_t *buf = build_fork(NULL, 0, NULL, NULL, 0, NULL, &fork_len);
    const char *err = NULL;
    rfork_t *rf = rfork_parse(buf, fork_len, &err);
    ASSERT_TRUE(rf != NULL);
    ASSERT_EQ_INT(0, (int)rfork_num_types(rf));
    rfork_free(rf);
    free(buf);
}

TEST(test_parse_two_types_multi_ids) {
    uint8_t cc[2][4] = {
        {'C', 'O', 'D', 'E'},
        {'v', 'e', 'r', 's'}
    };
    size_t counts[2] = {2, 1};
    const uint8_t code1[] = {0xDE, 0xAD};
    const uint8_t code2[] = {0xBE, 0xEF, 0xCA, 0xFE};
    const uint8_t vers1[] = {0x01, 0x00, 0x80, 0x01, 0x00, 0x00};
    const char *names[] = {"Main", "Init", NULL};
    test_res_t res[] = {
        {.cc = {'C', 'O', 'D', 'E'}, .id = 1, .name_off = 0,  .attrs = 0x04, .data_len = 2, .data = code1},
        {.cc = {'C', 'O', 'D', 'E'}, .id = 2, .name_off = 5,  .attrs = 0x00, .data_len = 4, .data = code2},
        {.cc = {'v', 'e', 'r', 's'}, .id = 1, .name_off = -1, .attrs = 0x00, .data_len = 6, .data = vers1},
    };
    size_t fork_len;
    uint8_t *buf = build_fork(res, 3, cc, counts, 2, names, &fork_len);
    const char *err = NULL;
    rfork_t *rf = rfork_parse(buf, fork_len, &err);
    ASSERT_TRUE(rf != NULL);
    ASSERT_EQ_INT(2, (int)rfork_num_types(rf));

    uint8_t qcc[4] = {'C', 'O', 'D', 'E'};
    ASSERT_EQ_INT(2, (int)rfork_num_resources(rf, qcc));
    ASSERT_EQ_INT(1, rfork_id_at(rf, qcc, 0));
    ASSERT_EQ_INT(2, rfork_id_at(rf, qcc, 1));

    const uint8_t *bytes = NULL;
    size_t sz = 0;
    const char *name = NULL;
    uint8_t attrs = 0;
    ASSERT_EQ_INT(0, rfork_lookup(rf, qcc, 1, &bytes, &sz, &name, &attrs));
    ASSERT_EQ_INT(2, (int)sz);
    ASSERT_EQ_INT(0x04, attrs);
    ASSERT_EQ_INT(0, memcmp(bytes, code1, 2));
    ASSERT_EQ_INT(0, strcmp(name, "Main"));

    uint8_t vcc[4] = {'v', 'e', 'r', 's'};
    ASSERT_EQ_INT(0, rfork_lookup(rf, vcc, 1, &bytes, &sz, &name, &attrs));
    ASSERT_EQ_INT(6, (int)sz);
    ASSERT_EQ_INT(0, strcmp(name, "")); // no name on this resource

    rfork_free(rf);
    free(buf);
}

TEST(test_id_boundaries) {
    // IDs at int16 extremes: -32768, -1, 0, 32767.
    uint8_t cc[1][4] = {
        {'B', 'O', 'U', 'N'}
    };
    size_t counts[1] = {4};
    const uint8_t payload[1] = {0x01};
    test_res_t res[4] = {
        {.cc = {'B', 'O', 'U', 'N'}, .id = -32768, .name_off = -1, .attrs = 0, .data_len = 1, .data = payload},
        {.cc = {'B', 'O', 'U', 'N'}, .id = -1,     .name_off = -1, .attrs = 0, .data_len = 1, .data = payload},
        {.cc = {'B', 'O', 'U', 'N'}, .id = 0,      .name_off = -1, .attrs = 0, .data_len = 1, .data = payload},
        {.cc = {'B', 'O', 'U', 'N'}, .id = 32767,  .name_off = -1, .attrs = 0, .data_len = 1, .data = payload},
    };
    size_t fork_len;
    uint8_t *buf = build_fork(res, 4, cc, counts, 1, NULL, &fork_len);
    const char *err = NULL;
    rfork_t *rf = rfork_parse(buf, fork_len, &err);
    ASSERT_TRUE(rf != NULL);
    uint8_t qcc[4] = {'B', 'O', 'U', 'N'};
    ASSERT_EQ_INT(0, rfork_lookup(rf, qcc, -32768, NULL, NULL, NULL, NULL));
    ASSERT_EQ_INT(0, rfork_lookup(rf, qcc, 32767, NULL, NULL, NULL, NULL));
    ASSERT_EQ_INT(-ENOENT, rfork_lookup(rf, qcc, 1, NULL, NULL, NULL, NULL));
    rfork_free(rf);
    free(buf);
}

TEST(test_type_trailing_space) {
    // The "STR " type's trailing space round-trips through path conversion.
    uint8_t cc[1][4] = {
        {'S', 'T', 'R', ' '}
    };
    size_t counts[1] = {1};
    const uint8_t payload[] = {0x03, 'a', 'b', 'c'};
    test_res_t res[1] = {
        {.cc = {'S', 'T', 'R', ' '}, .id = 128, .name_off = -1, .data_len = 4, .data = payload}
    };
    size_t fork_len;
    uint8_t *buf = build_fork(res, 1, cc, counts, 1, NULL, &fork_len);
    rfork_t *rf = rfork_parse(buf, fork_len, NULL);
    ASSERT_TRUE(rf != NULL);
    const uint8_t *type_cc = rfork_type_at(rf, 0);
    ASSERT_TRUE(type_cc != NULL);
    ASSERT_EQ_INT(0, memcmp(type_cc, "STR ", 4));

    char path[16];
    rfork_type_to_path(type_cc, path, sizeof(path));
    ASSERT_EQ_INT(0, strcmp(path, "STR "));
    uint8_t round[4];
    ASSERT_EQ_INT(0, rfork_type_from_path("STR ", round));
    ASSERT_EQ_INT(0, memcmp(round, "STR ", 4));

    rfork_free(rf);
    free(buf);
}

TEST(test_type_high_bit_macroman) {
    // Type 4-CC containing high-bit MacRoman bytes round-trips through
    // UTF-8 path conversion.  In MacRoman: 0xA9 → © (U+00A9), 0xA8 → ®
    // (U+00AE), 0xAA → ™ (U+2122), 0xAB → ´ (U+00B4).  All four map into
    // BMP codepoints with 2- or 3-byte UTF-8 encodings; we round-trip
    // them all the way through type_from_path back to raw MacRoman.
    uint8_t cc[1][4] = {
        {0xA9, 0xA8, 0xAA, 0xAB}
    };
    size_t counts[1] = {1};
    const uint8_t payload[1] = {0xFF};
    test_res_t res[1] = {
        {.cc = {0xA9, 0xA8, 0xAA, 0xAB}, .id = 1, .name_off = -1, .data_len = 1, .data = payload}
    };
    size_t fork_len;
    uint8_t *buf = build_fork(res, 1, cc, counts, 1, NULL, &fork_len);
    rfork_t *rf = rfork_parse(buf, fork_len, NULL);
    ASSERT_TRUE(rf != NULL);

    char path[16];
    rfork_type_to_path(cc[0], path, sizeof(path));
    // © U+00A9 → C2 A9; ® U+00AE → C2 AE; ™ U+2122 → E2 84 A2; ´ U+00B4 → C2 B4.
    ASSERT_EQ_INT((int)0xC2, (int)(uint8_t)path[0]);
    ASSERT_EQ_INT((int)0xA9, (int)(uint8_t)path[1]);
    ASSERT_EQ_INT((int)0xC2, (int)(uint8_t)path[2]);
    ASSERT_EQ_INT((int)0xAE, (int)(uint8_t)path[3]);
    ASSERT_EQ_INT((int)0xE2, (int)(uint8_t)path[4]);
    ASSERT_EQ_INT((int)0x84, (int)(uint8_t)path[5]);
    ASSERT_EQ_INT((int)0xA2, (int)(uint8_t)path[6]);
    ASSERT_EQ_INT((int)0xC2, (int)(uint8_t)path[7]);
    ASSERT_EQ_INT((int)0xB4, (int)(uint8_t)path[8]);

    uint8_t round[4];
    ASSERT_EQ_INT(0, rfork_type_from_path(path, round));
    ASSERT_EQ_INT(0, memcmp(round, cc[0], 4));
    rfork_free(rf);
    free(buf);
}

TEST(test_empty_resource) {
    uint8_t cc[1][4] = {
        {'E', 'M', 'P', 'T'}
    };
    size_t counts[1] = {1};
    test_res_t res[1] = {
        {.cc = {'E', 'M', 'P', 'T'}, .id = 0, .name_off = -1, .data_len = 0, .data = NULL}
    };
    size_t fork_len;
    uint8_t *buf = build_fork(res, 1, cc, counts, 1, NULL, &fork_len);
    rfork_t *rf = rfork_parse(buf, fork_len, NULL);
    ASSERT_TRUE(rf != NULL);
    const uint8_t *bytes = (const uint8_t *)1;
    size_t sz = 999;
    ASSERT_EQ_INT(0, rfork_lookup(rf, cc[0], 0, &bytes, &sz, NULL, NULL));
    ASSERT_EQ_INT(0, (int)sz);
    rfork_free(rf);
    free(buf);
}

TEST(test_single_resource_fork) {
    uint8_t cc[1][4] = {
        {'O', 'N', 'L', 'Y'}
    };
    size_t counts[1] = {1};
    const uint8_t payload[3] = {1, 2, 3};
    const char *names[] = {"Sole", NULL};
    test_res_t res[1] = {
        {.cc = {'O', 'N', 'L', 'Y'}, .id = 5, .name_off = 0, .data_len = 3, .data = payload}
    };
    size_t fork_len;
    uint8_t *buf = build_fork(res, 1, cc, counts, 1, names, &fork_len);
    rfork_t *rf = rfork_parse(buf, fork_len, NULL);
    ASSERT_TRUE(rf != NULL);
    const uint8_t *bytes = NULL;
    size_t sz = 0;
    const char *name = NULL;
    ASSERT_EQ_INT(0, rfork_lookup(rf, cc[0], 5, &bytes, &sz, &name, NULL));
    ASSERT_EQ_INT(3, (int)sz);
    ASSERT_EQ_INT(0, strcmp(name, "Sole"));
    rfork_free(rf);
    free(buf);
}

TEST(test_truncated_header) {
    uint8_t buf[8] = {0};
    const char *err = NULL;
    rfork_t *rf = rfork_parse(buf, sizeof(buf), &err);
    ASSERT_TRUE(rf == NULL);
    ASSERT_TRUE(err != NULL);
}

// A resource length near 4 GB must not pass the bounds check by wrapping
// (it did in wasm32's 32-bit size_t: do24 + 4 + rlen overflowed).
// Type entries whose reference lists alias one another cannot claim more
// references than the map holds: each list fits the map on its own, but
// together they would multiply the allocation.
TEST(test_aliased_ref_lists_rejected) {
    uint8_t cc[4][4] = {
        {'A', 'A', 'A', 'A'},
        {'B', 'B', 'B', 'B'},
        {'C', 'C', 'C', 'C'},
        {'D', 'D', 'D', 'D'}
    };
    size_t counts[4] = {1, 1, 1, 1};
    const uint8_t d[] = {1};
    test_res_t res[4] = {
        {.id = 1, .name_off = -1, .data_len = 1, .data = d},
        {.id = 1, .name_off = -1, .data_len = 1, .data = d},
        {.id = 1, .name_off = -1, .data_len = 1, .data = d},
        {.id = 1, .name_off = -1, .data_len = 1, .data = d},
    };
    size_t fork_len;
    uint8_t *buf = build_fork(res, 4, cc, counts, 4, NULL, &fork_len);
    const char *err = NULL;
    rfork_t *rf = rfork_parse(buf, fork_len, &err);
    ASSERT_TRUE(rf != NULL); // well-formed as built
    rfork_free(rf);
    // Every type now claims all four references of the first type's list.
    uint8_t *map = buf + RD_BE32(buf + 4);
    uint16_t ref0 = RD_BE16(map + 28 + 2 + 6);
    for (int t = 0; t < 4; t++) {
        WR_BE16(map + 28 + 2 + 8 * t + 4, 3);
        WR_BE16(map + 28 + 2 + 8 * t + 6, ref0);
    }
    rf = rfork_parse(buf, fork_len, &err);
    ASSERT_TRUE(rf == NULL);
    free(buf);
}

TEST(test_huge_resource_length_rejected) {
    uint8_t cc[1][4] = {
        {'B', 'I', 'G', ' '}
    };
    size_t counts[1] = {1};
    const uint8_t payload[3] = {1, 2, 3};
    test_res_t res[1] = {
        {.cc = {'B', 'I', 'G', ' '}, .id = 1, .name_off = -1, .data_len = 3, .data = payload}
    };
    size_t fork_len;
    uint8_t *buf = build_fork(res, 1, cc, counts, 1, NULL, &fork_len);
    WR_BE32(buf + 16, 0xFFFFFFF0u); // the resource's length word
    const char *err = NULL;
    rfork_t *rf = rfork_parse(buf, fork_len, &err);
    ASSERT_TRUE(rf == NULL);
    ASSERT_TRUE(err != NULL);
    free(buf);
}

// The .info sidecar holds the worst-case name: 63 control characters, each
// escaped to six bytes, still fit (the escape buffer used to be 256 bytes).
TEST(test_info_format_worst_case_name) {
    char name[64];
    memset(name, 0x01, 63);
    name[63] = 0;
    char out[512];
    int w = rfork_info_format(name, 0xFF, 16u << 20, out, sizeof(out));
    ASSERT_TRUE(w > 6 * 63);
    ASSERT_TRUE(strstr(out, "\\u0001") != NULL);
}

TEST(test_corrupt_offsets) {
    // Header fields claim data and map regions past the end of the buffer.
    uint8_t buf[64] = {0};
    WR_BE32(buf + 0, 16); // data_off
    WR_BE32(buf + 4, 4096); // map_off way past EOF
    WR_BE32(buf + 8, 0);
    WR_BE32(buf + 12, 30); // map_len
    const char *err = NULL;
    rfork_t *rf = rfork_parse(buf, sizeof(buf), &err);
    ASSERT_TRUE(rf == NULL);
    ASSERT_TRUE(err != NULL);
}

TEST(test_id_path_parse) {
    int16_t v = 0;
    ASSERT_EQ_INT(0, rfork_id_from_path("0", &v));
    ASSERT_EQ_INT(0, v);
    ASSERT_EQ_INT(0, rfork_id_from_path("-16", &v));
    ASSERT_EQ_INT(-16, v);
    ASSERT_EQ_INT(0, rfork_id_from_path("32767", &v));
    ASSERT_EQ_INT(32767, v);
    ASSERT_EQ_INT(0, rfork_id_from_path("-32768", &v));
    ASSERT_EQ_INT(-32768, v);
    // Out of range.
    ASSERT_EQ_INT(-EINVAL, rfork_id_from_path("32768", &v));
    ASSERT_EQ_INT(-EINVAL, rfork_id_from_path("-32769", &v));
    // Trailing junk.
    ASSERT_EQ_INT(-EINVAL, rfork_id_from_path("12x", &v));
    ASSERT_EQ_INT(-EINVAL, rfork_id_from_path("", &v));
}

TEST(test_type_path_parse) {
    uint8_t out[4];
    ASSERT_EQ_INT(0, rfork_type_from_path("CODE", out));
    ASSERT_EQ_INT(0, memcmp(out, "CODE", 4));
    ASSERT_EQ_INT(0, rfork_type_from_path("STR ", out));
    ASSERT_EQ_INT(0, memcmp(out, "STR ", 4));
    // 3-char input must fail.
    ASSERT_EQ_INT(-EINVAL, rfork_type_from_path("STR", out));
    // 5-char input must fail.
    ASSERT_EQ_INT(-EINVAL, rfork_type_from_path("CODES", out));
    // Empty fails.
    ASSERT_EQ_INT(-EINVAL, rfork_type_from_path("", out));
}

TEST(test_info_format) {
    char buf[256];
    int n = rfork_info_format("Hello", 0x04, 1576, buf, sizeof(buf));
    ASSERT_TRUE(n > 0);
    ASSERT_TRUE(strstr(buf, "\"name\":\"Hello\"") != NULL);
    ASSERT_TRUE(strstr(buf, "\"preload\"") != NULL);
    ASSERT_TRUE(strstr(buf, "\"size\":1576") != NULL);
    // Empty name + no attrs.
    n = rfork_info_format("", 0, 0, buf, sizeof(buf));
    ASSERT_TRUE(n > 0);
    ASSERT_TRUE(strstr(buf, "\"name\":\"\"") != NULL);
    ASSERT_TRUE(strstr(buf, "\"attrs\":[]") != NULL);
    // JSON escape: a name with a quote and backslash.
    n = rfork_info_format("ab\"c\\d", 0, 0, buf, sizeof(buf));
    ASSERT_TRUE(n > 0);
    ASSERT_TRUE(strstr(buf, "\\\"") != NULL);
    ASSERT_TRUE(strstr(buf, "\\\\") != NULL);
}

// ---- dcmp 0 decompressor tests --------------------------------------------
//
// Build a minimal valid compressed payload by hand and confirm the
// decompressor produces the expected output.  This exercises the
// LiteralN opcode (variable-length literal copy) and the constant-word
// emit table (three different table entries) plus the end-of-stream
// terminator — covering the three most common opcode classes.

TEST(test_dcmp_is_compressed) {
    uint8_t magic[4] = {0xA8, 0x9F, 0x65, 0x72};
    ASSERT_TRUE(codec_dcmp_is_compressed(magic, 4));
    uint8_t notmagic[4] = {0xA8, 0x9F, 0x65, 0x71};
    ASSERT_TRUE(!codec_dcmp_is_compressed(notmagic, 4));
    ASSERT_TRUE(!codec_dcmp_is_compressed(NULL, 0));
    ASSERT_TRUE(!codec_dcmp_is_compressed(magic, 3)); // too short
}

TEST(test_dcmp_roundtrip_minimal) {
    // Header (18 bytes) + payload exercising LiteralN + constant-word emit.
    // Payload semantics:
    //   0x03 0x11 0x22 0x33 0x44 0x55 0x66   -> Literal6 emits 6 raw bytes
    //   0x4C                                  -> const-word 0x4EBA (JSR.L)
    //   0x4E                                  -> const-word 0x4E75 (RTS)
    //   0x4D                                  -> const-word 0x0008
    //   0xFF                                  -> end of stream
    // Total emitted: 6 + 2 + 2 + 2 = 12 bytes.
    uint8_t payload[18 + 11] = {
        // Header
        0xA8, 0x9F, 0x65, 0x72, // signature
        0x00, 0x12, // header_length = 18
        0x08, // version 8
        0x00, // attrs
        0x00, 0x00, 0x00, 0x0C, // actual_size = 12
        0x40, // var_ratio (gives var table 12*0x40/256 = 3 → rounded up to 4)
        0x00, // overrun
        0x00, 0x00, // dcmp_id = 0
        0x00, 0x00, // ctable_id
        // Payload
        0x03, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, // Literal6
        0x4C, // const 0x4EBA
        0x4E, // const 0x4E75
        0x4D, // const 0x0008
        0xFF, // end
    };

    size_t out_len = 0;
    int err = 0;
    uint8_t *out = dcmp_decode(payload, sizeof(payload), &out_len, &err);
    ASSERT_TRUE(out != NULL);
    ASSERT_TRUE(err == 0);
    ASSERT_EQ_INT(12, (int)out_len);

    uint8_t expected[12] = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x4E, 0xBA, 0x4E, 0x75, 0x00, 0x08};
    ASSERT_EQ_INT(0, memcmp(out, expected, 12));
    free(out);
}

TEST(test_dcmp_remember_then_reuse) {
    // Exercise the var-table dictionary: Remember2 stores a 2-byte literal,
    // then ReuseData0 emits it again.  `actual_size` is padded to 20 so the
    // var table is big enough (var_ratio 0x80 ⇒ 20·128/256 = 10 bytes —
    // room for the index list plus a 2-byte string at the tail).  The
    // remaining 14 bytes of the output come back as zero padding.
    //   0x11 0xAA 0xBB                       -> Remember2: emit + store "AA BB"
    //   0x4B                                  -> emit const 0x0000
    //   0x23                                  -> ReuseData0 — fetch entry 0 = "AA BB"
    //   0xFF                                  -> end
    uint8_t payload[18 + 6] = {
        0xA8, 0x9F, 0x65, 0x72, 0x00, 0x12, 0x08, 0x00, 0x00, 0x00, 0x00, 0x14, // actual_size = 20
        0x80, // var_ratio = 0x80 → 20·128/256 = 10 bytes
        0x00, 0x00, 0x00, 0x00, 0x00,
        // Payload
        0x11, 0xAA, 0xBB, // Remember2
        0x4B, // const 0x0000
        0x23, // ReuseData0
        0xFF, // end
    };
    size_t out_len = 0;
    int err = 0;
    uint8_t *out = dcmp_decode(payload, sizeof(payload), &out_len, &err);
    ASSERT_TRUE(out != NULL);
    ASSERT_EQ_INT(20, (int)out_len);
    uint8_t expected[20] = {0xAA, 0xBB, 0x00, 0x00, 0xAA, 0xBB, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    ASSERT_EQ_INT(0, memcmp(out, expected, 20));
    free(out);
}

TEST(test_dcmp_rejects_bad_magic) {
    uint8_t bad[18] = {0xDE, 0xAD, 0xBE, 0xEF, 0x00, 0x12, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    int err = 0;
    uint8_t *out = dcmp_decode(bad, sizeof(bad), NULL, &err);
    ASSERT_TRUE(out == NULL);
    ASSERT_TRUE(err != 0);
}

TEST(test_dcmp_rejects_wrong_dcmp_id) {
    // Valid magic + header, but an unsupported (version, dcmp_id) combination:
    // header_version 8 (DonnBits) with dcmp_id 2 (GreggyBits, which requires
    // version 9).  Hits the "unsupported dcmp" reject path.  (For v8 the dcmp_id
    // is read from offset +14, so the 0x02 below lands there as dcmp_id = 2.)
    uint8_t hdr[18] = {0xA8, 0x9F, 0x65, 0x72, 0x00, 0x12, 0x08, 0x00,
                       0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, // dcmp_id = 2
                       0x00, 0x00};
    int err = 0;
    uint8_t *out = dcmp_decode(hdr, sizeof(hdr), NULL, &err);
    ASSERT_TRUE(out == NULL);
    ASSERT_TRUE(err != 0);
}

TEST(test_dcmp2_greggy_static_nonbitmapped) {
    // Header version 9 + dcmp 2 (GreggyBits), non-bitmapped, no dynamic
    // table.  Each input byte indexes the static table.  We choose two
    // known entries: index 0x00 -> 0x0000, index 0x04 -> 0x4E75 (RTS).
    uint8_t payload[18 + 2] = {
        0xA8, 0x9F, 0x65, 0x72, // signature
        0x00, 0x12, // header_length = 18
        0x09, // version 9 (GreggyBits)
        0x00, // attrs
        0x00, 0x00, 0x00, 0x04, // actual_size = 4 bytes (2 words)
        0x00, 0x02, // dcmp_id = 2 (GreggyBits)
        0x00, 0x00, // decompress_slop
        0x00, // byte_table_size (irrelevant — no dynamic table)
        0x00, // compress_flags: 0 = static table, non-bitmapped
        // Payload: 2 bytes producing 2 output words.
        0x00, // -> static[0x00] = 0x0000
        0x04, // -> static[0x04] = 0x4E75
    };
    size_t out_len = 0;
    int err = 0;
    uint8_t *out = dcmp_decode(payload, sizeof(payload), &out_len, &err);
    ASSERT_TRUE(out != NULL);
    ASSERT_EQ_INT(4, (int)out_len);
    // Output: 0x0000 (BE) then 0x4E75 (BE) = 00 00 4E 75
    uint8_t expected[4] = {0x00, 0x00, 0x4E, 0x75};
    ASSERT_EQ_INT(0, memcmp(out, expected, 4));
    free(out);
}

TEST(test_dcmp2_greggy_bitmapped) {
    // GreggyBits with bitmapped data: one bitmap byte 0xC0 (bits 7+6 set)
    // controls 8 output words: first 2 are compressed (1-byte index), next 6
    // are uncompressed (2 bytes each).  We pad actual_size to exactly 8
    // words so the run-loop hits the full-run path.
    // Expected output: static[0x04] + static[0x05] + then 6 raw words.
    uint8_t payload[] = {
        0xA8, 0x9F, 0x65, 0x72, 0x00, 0x12, 0x09, 0x00, 0x00, 0x00, 0x00, 0x10, // actual_size = 16 bytes (8 words)
        0x00, 0x02, // dcmp_id = 2
        0x00, 0x00, // slop
        0x00, // byte_table_size
        0x02, // compress_flags: bitmappedData
        // Payload: one bitmap byte, then mixed compressed/uncompressed.
        0xC0, // bitmap: 11000000 — first 2 words compressed, next 6 raw
        0x04, // -> static[0x04] = 0x4E75
        0x05, // -> static[0x05] = 0x000C
        0xAA, 0xBB, // raw word 0xAABB
        0xCC, 0xDD, // raw word 0xCCDD
        0xEE, 0xFF, // raw word 0xEEFF
        0x11, 0x22, // raw word 0x1122
        0x33, 0x44, // raw word 0x3344
        0x55, 0x66, // raw word 0x5566
    };
    size_t out_len = 0;
    uint8_t *out = dcmp_decode(payload, sizeof(payload), &out_len, NULL);
    ASSERT_TRUE(out != NULL);
    ASSERT_EQ_INT(16, (int)out_len);
    uint8_t expected[16] = {
        0x4E, 0x75, // static[0x04]
        0x00, 0x0C, // static[0x05]
        0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66,
    };
    ASSERT_EQ_INT(0, memcmp(out, expected, 16));
    free(out);
}

TEST(test_dcmp2_greggy_bitmapped_tail) {
    // A full all-literal run (bitmap 0x00), then a 2-word final run
    // (bitmap 0x80: one table index, one raw word), then the odd byte:
    // actual_size 21 = 10 words + 1.  Covers the final-run decoder.
    uint8_t payload[] = {
        0xA8, 0x9F, 0x65, 0x72, 0x00, 0x12, 0x09, 0x00, 0x00, 0x00, 0x00, 0x15, // actual_size = 21 bytes
        0x00, 0x02, // dcmp_id = 2
        0x00, 0x00, // slop
        0x00, // byte_table_size
        0x02, // compress_flags: bitmappedData
        0x00, // bitmap: 8 raw words
        0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F, 0x10,
        0x80, // bitmap of the last 2 words: first compressed, second raw
        0x04, // -> static[0x04] = 0x4E75
        0xAB, 0xCD, // raw word
        0x7E, // the odd trailing byte
    };
    size_t out_len = 0;
    uint8_t *out = dcmp_decode(payload, sizeof(payload), &out_len, NULL);
    ASSERT_TRUE(out != NULL);
    ASSERT_EQ_INT(21, (int)out_len);
    uint8_t expected[21] = {
        0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0A, 0x0B,
        0x0C, 0x0D, 0x0E, 0x0F, 0x10, 0x4E, 0x75, 0xAB, 0xCD, 0x7E,
    };
    ASSERT_EQ_INT(0, memcmp(out, expected, 21));
    free(out);
}

TEST(test_dcmp_zero_pads_short_streams) {
    // actual_size = 10 but the stream emits 4 bytes before 0xFF — the
    // remaining 6 bytes must come back as zeros so callers see a buffer
    // of exactly actual_size.
    uint8_t payload[] = {
        0xA8, 0x9F, 0x65, 0x72, 0x00, 0x12, 0x08, 0x00, 0x00, 0x00, 0x00, 0x0A, // actual_size = 10
        0x40, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x11, 0x22, 0x33, 0x44, // Literal4
        0xFF, // end
    };
    size_t out_len = 0;
    uint8_t *out = dcmp_decode(payload, sizeof(payload), &out_len, NULL);
    ASSERT_TRUE(out != NULL);
    ASSERT_EQ_INT(10, (int)out_len);
    uint8_t expected[10] = {0x11, 0x22, 0x33, 0x44, 0, 0, 0, 0, 0, 0};
    ASSERT_EQ_INT(0, memcmp(out, expected, 10));
    free(out);
}

// actual_size is a 32-bit header field, and dcmp 0 sized its buffer as
// `(size_t)actual_size + overrun` then zero-padded a short stream out to
// actual_size.  With actual_size near 4 GiB that sum wraps when size_t is 32
// bits -- the shipping wasm build -- so a 16-byte malloc met a ~4 GiB memset: a
// heap overflow from one resource.  (Natively it is a real 4 GiB allocation and
// memset instead.)  Must be refused before allocating, on every target; this
// suite runs under run-wasm32, where the unfixed code overflows.
TEST(test_dcmp_huge_actual_size_is_refused) {
    uint8_t payload[] = {
        0xA8, 0x9F, 0x65, 0x72, 0x00, 0x12, 0x08, 0x00, // signature, header length 18, v8
        0xFF, 0xFF, 0xFF, 0xF0, // actual_size = 0xFFFFFFF0
        0x40, 0x20, // var_ratio, overrun 0x20
        0x00, 0x00, 0x00, 0x00, // dcmp 0, ctable
        0xFF, // end of stream at once
    };
    size_t out_len = 0;
    int err = 0;
    uint8_t *out = dcmp_decode(payload, sizeof(payload), &out_len, &err);
    ASSERT_TRUE(out == NULL);
    ASSERT_TRUE(err != 0);
}

// The bound is exact: CODEC_DCMP_MAX_SIZE decodes (zero-padded), one byte more
// does not.
TEST(test_dcmp_size_bound_is_exact) {
    uint8_t payload[] = {
        0xA8, 0x9F, 0x65, 0x72, 0x00, 0x12, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, // actual_size set below
        0x40, 0x00, 0x00, 0x00, 0x00, 0x00, 0xFF,
    };
    uint32_t sizes[2] = {CODEC_DCMP_MAX_SIZE, CODEC_DCMP_MAX_SIZE + 1};
    for (int i = 0; i < 2; i++) {
        WR_BE32(payload + 8, sizes[i]);
        size_t out_len = 0;
        uint8_t *out = dcmp_decode(payload, sizeof(payload), &out_len, NULL);
        if (i == 0) {
            ASSERT_TRUE(out != NULL);
            ASSERT_TRUE(out_len == CODEC_DCMP_MAX_SIZE);
            free(out);
        } else {
            ASSERT_TRUE(out == NULL);
        }
    }
}

// ---- MacRoman round trip ---------------------------------------------------

// Every MacRoman byte survives MacRoman -> UTF-8 -> MacRoman.  The inverse
// used to be a 128-entry copy of the forward table in resource_fork.c,
// which nothing checked against the original.
TEST(test_macroman_round_trips_every_byte) {
    for (int c = 1; c < 256; c++) { // 0 would end the UTF-8 string
        uint8_t in = (uint8_t)c, back[4] = {0};
        char utf8[8];
        macroman_to_utf8(&in, 1, utf8, sizeof(utf8));
        ASSERT_EQ_INT(1, macroman_from_utf8(utf8, back, sizeof(back)));
        ASSERT_EQ_INT(c, back[0]);
    }
    uint8_t out[4];
    ASSERT_EQ_INT(-EINVAL, macroman_from_utf8("\xE4\xB8\xAD", out, sizeof(out))); // U+4E2D: not MacRoman
    ASSERT_EQ_INT(-EINVAL, macroman_from_utf8("abcde", out, 4)); // too long
    ASSERT_EQ_INT(-EINVAL, macroman_from_utf8("\xC3", out, sizeof(out))); // cut-off sequence
}

// ---- Inflation on lookup ----------------------------------------------------

// A dcmp 0 resource declaring `actual` bytes whose stream ends at once: it
// inflates to `actual` zero bytes.  hdr[] is 19 bytes.
static void dcmp0_zeros(uint8_t hdr[19], uint32_t actual) {
    static const uint8_t base[19] = {0xA8, 0x9F, 0x65, 0x72, 0x00, 0x12, 0x08, 0x00, 0,   0,
                                     0,    0,    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xFF};
    memcpy(hdr, base, sizeof(base));
    WR_BE32(hdr + 8, actual);
}

// A compressed resource is handed back inflated, and the same inflated copy
// on every lookup.
TEST(test_compressed_resource_inflates_on_lookup) {
    uint8_t hdr[19];
    dcmp0_zeros(hdr, 100);
    static const uint8_t cc[1][4] = {
        {'D', 'A', 'T', 'A'}
    };
    test_res_t res[] = {
        {{'D', 'A', 'T', 'A'}, 1, -1, RFORK_ATTR_COMPRESSED, sizeof(hdr), hdr}
    };
    size_t counts[] = {1};
    size_t len = 0;
    uint8_t *fork = build_fork(res, 1, cc, counts, 1, NULL, &len);
    rfork_t *rf = rfork_parse(fork, len, NULL);
    ASSERT_TRUE(rf != NULL);
    const uint8_t *b1 = NULL, *b2 = NULL;
    size_t sz = 0;
    ASSERT_EQ_INT(0, rfork_lookup(rf, cc[0], 1, &b1, &sz, NULL, NULL));
    ASSERT_EQ_INT(100, (int)sz);
    for (size_t i = 0; i < sz; i++)
        ASSERT_EQ_INT(0, b1[i]);
    ASSERT_EQ_INT(0, rfork_lookup(rf, cc[0], 1, &b2, &sz, NULL, NULL));
    ASSERT_TRUE(b1 == b2);
    rfork_free(rf);
    free(fork);
}

// Parsing inflates nothing, and a fork holds at most RFORK_INFLATE_BUDGET
// (64 MiB) inflated.  Five resources that each inflate to 16 MiB: the first
// four fill the budget, the fifth comes back raw.  At parse time every one
// used to be inflated, however many the map declared.
TEST(test_inflation_is_budgeted_per_fork) {
    uint8_t hdr[19];
    dcmp0_zeros(hdr, 16u * 1024u * 1024u);
    static const uint8_t cc[1][4] = {
        {'D', 'A', 'T', 'A'}
    };
    test_res_t res[5] = {
        {{'D', 'A', 'T', 'A'}, 1, -1, RFORK_ATTR_COMPRESSED, sizeof(hdr), hdr},
        {{'D', 'A', 'T', 'A'}, 2, -1, RFORK_ATTR_COMPRESSED, sizeof(hdr), hdr},
        {{'D', 'A', 'T', 'A'}, 3, -1, RFORK_ATTR_COMPRESSED, sizeof(hdr), hdr},
        {{'D', 'A', 'T', 'A'}, 4, -1, RFORK_ATTR_COMPRESSED, sizeof(hdr), hdr},
        {{'D', 'A', 'T', 'A'}, 5, -1, RFORK_ATTR_COMPRESSED, sizeof(hdr), hdr},
    };
    size_t counts[] = {5};
    size_t len = 0;
    uint8_t *fork = build_fork(res, 5, cc, counts, 1, NULL, &len);
    rfork_t *rf = rfork_parse(fork, len, NULL);
    ASSERT_TRUE(rf != NULL);
    for (int i = 0; i < 5; i++) {
        const uint8_t *b = NULL;
        size_t sz = 0;
        ASSERT_EQ_INT(0, rfork_lookup(rf, cc[0], (int16_t)(i + 1), &b, &sz, NULL, NULL));
        if (i < 4) {
            ASSERT_EQ_INT(16 * 1024 * 1024, (int)sz);
        } else {
            ASSERT_EQ_INT((int)sizeof(hdr), (int)sz); // over budget: the raw payload
            ASSERT_TRUE(codec_dcmp_is_compressed(b, sz));
        }
    }
    rfork_free(rf);
    free(fork);
}

int main(void) {
    RUN(test_parse_empty_fork);
    RUN(test_parse_two_types_multi_ids);
    RUN(test_id_boundaries);
    RUN(test_type_trailing_space);
    RUN(test_type_high_bit_macroman);
    RUN(test_empty_resource);
    RUN(test_single_resource_fork);
    RUN(test_truncated_header);
    RUN(test_corrupt_offsets);
    RUN(test_id_path_parse);
    RUN(test_type_path_parse);
    RUN(test_info_format);
    RUN(test_dcmp_is_compressed);
    RUN(test_dcmp_roundtrip_minimal);
    RUN(test_dcmp_remember_then_reuse);
    RUN(test_dcmp_rejects_bad_magic);
    RUN(test_dcmp_rejects_wrong_dcmp_id);
    RUN(test_dcmp2_greggy_static_nonbitmapped);
    RUN(test_dcmp2_greggy_bitmapped);
    RUN(test_dcmp2_greggy_bitmapped_tail);
    RUN(test_dcmp_zero_pads_short_streams);
    RUN(test_dcmp_huge_actual_size_is_refused);
    RUN(test_dcmp_size_bound_is_exact);
    RUN(test_macroman_round_trips_every_byte);
    RUN(test_compressed_resource_inflates_on_lookup);
    RUN(test_inflation_is_budgeted_per_fork);
    RUN(test_aliased_ref_lists_rejected);
    RUN(test_huge_resource_length_rejected);
    RUN(test_info_format_worst_case_name);
    fprintf(stderr, "All resfork tests passed.\n");
    return 0;
}
