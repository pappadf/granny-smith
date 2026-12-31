// SPDX-License-Identifier: MIT
// Copyright (c) pappadf
// Declaration-ROM builder unit tests.  The builder is described in
// docs/internals/core/peripherals/nubus_generic_vrom.md.
//
// gsvrom_generate builds every personality's image host-side from a monitors[]
// table mirroring the card kinds'; each image must pass the structural
// validator, carry the expected identity (BoardId, vendor string, sResource
// names), splice the assembled fragments verbatim, and regenerate
// bit-identically (checkpoint-restore determinism).  Plus the validation
// guards: zero offsets, non-ascending ids, and CRC corruption must all be
// caught.

#include "card.h"
#include "declrom.h"
#include "gsvrom.h"
#include "test_assert.h"
#include "vrom.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// --- Stubs for declrom.c's loader-side dependencies (unused here) -----------
void machine_build_fail(const char *why) {
    (void)why;
}
bool vrom_identify_bytes(const uint8_t *data, size_t size, vrom_id_t *out) {
    (void)data;
    (void)size;
    (void)out;
    return false;
}
bool vrom_identify_card(const char *path, vrom_id_t *out) {
    (void)path;
    (void)out;
    return false;
}
const char *vrom_offer_find(const char *card_id, int idx, size_t *out_chip_size, uint32_t *out_crc) {
    (void)card_id;
    (void)idx;
    (void)out_chip_size;
    (void)out_crc;
    return NULL;
}

// --- Monitor tables mirroring the card kinds' --------------------------------

static const int depths4[] = {1, 2, 4, 8, 0};
static const int depths5[] = {1, 4, 8, 16, 32, 0};
static const int depths1[] = {1, 0};

static const nubus_monitor_t jmfb_mons[] = {
    {.id = "13in_rgb", .width = 640, .height = 480, .depths = depths4, .sense_code = 6, .srsrc_sister = 0xA6},
    {.id = "12in_rgb", .width = 512, .height = 384, .depths = depths4, .sense_code = 2, .srsrc_sister = 0xA2},
    {.id = "15in_bw", .width = 640, .height = 870, .depths = depths4, .sense_code = 1, .srsrc_sister = 0xA1},
    {.id = "21in_rgb", .width = 1152, .height = 870, .depths = depths4, .sense_code = 0, .srsrc_sister = 0xA7},
    {0},
};
static const nubus_monitor_t boogie_mons[] = {
    {.id = "rgb_640x480",
     .width = 640,
     .height = 480,
     .depths = depths5,
     .sense_code = 6,
     .srsrc_sister = 0x6B,
     .ext_sense = 0x03},
    {.id = "rgb_800x600",
     .width = 800,
     .height = 600,
     .depths = depths5,
     .sense_code = 6,
     .srsrc_sister = 0x6C,
     .ext_sense = 0x0B},
    {.id = "rgb_832x624",
     .width = 832,
     .height = 624,
     .depths = depths5,
     .sense_code = 6,
     .srsrc_sister = 0x6D,
     .ext_sense = 0x23},
    {0},
};
static const nubus_monitor_t gc_mons[] = {
#define GC(i, w, h, sense, ext, spid)                                                                                  \
    {.id = i, .width = w, .height = h, .depths = depths4, .sense_code = sense, .ext_sense = ext, .srsrc_sister = spid}
    GC("13in_rgb", 640, 480, 6, 0, 0xA6),
    GC("12in_rgb", 512, 384, 2, 0, 0xA2),
    GC("15in_bw", 640, 870, 1, 0, 0xA1),
    GC("21in_mono", 1152, 870, 3, 0, 0xA3),
    GC("21in_rgb", 1152, 870, 0, 0, 0xA7),
    GC("16in_rgb", 832, 624, 7, 0x2D, 0xA5),
    GC("ntsc", 512, 384, 7, 0x14, 0xA4),
    GC("ntsc_full", 640, 480, 7, 0x14, 0xAC),
    GC("pal", 640, 480, 7, 0x00, 0xA0),
    GC("pal_full", 768, 576, 7, 0x00, 0xA8),
#undef GC
    {0},
};
static const nubus_monitor_t se30_mons[] = {
    {.id = "se30_internal", .width = 512, .height = 342, .depths = depths1, .srsrc_sister = 0x80},
    {0},
};

static const nubus_monitor_t toby_mons[] = {
    {.id = "13in_rgb", .width = 640, .height = 480, .depths = depths4, .srsrc_sister = 0x80},
    {0},
};

static const struct {
    gsvrom_personality_t p;
    const nubus_monitor_t *mons;
    uint16_t board_id;
    const char *vid_name;
    size_t n_vidsrsrc; // directory video entries (a 24-bit sister per monitor where the
                       // family declares f32BitMode)
} PERSONALITIES[] = {
    {GSVROM_JMFB,   jmfb_mons,   0x0027, "Display_Video_Apple_MDC",    8 },
    {GSVROM_BOOGIE, boogie_mons, 0x05FA, "Display_Video_Apple_Boogie", 6 },
    {GSVROM_MDCGC,  gc_mons,     0x002C, "Display_Video_Apple_MDCGC",  20},
    {GSVROM_SE30,   se30_mons,   0x000C, "Display_Video_Apple_SE30",   1 },
    {GSVROM_TOBY,   toby_mons,   0x0005, "Display_Video_Apple_TFB",    1 },
};

// --- Image walking helpers ---------------------------------------------------

static uint32_t be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

// Resolve a list entry at `at` to its target offset (signed 24-bit
// self-relative).
static size_t target_of(const uint8_t *img, size_t at) {
    int32_t rel = (int32_t)(be32(img + at) & 0x00FFFFFF);
    if (rel & 0x800000)
        rel -= 0x1000000;
    return at + (size_t)(intptr_t)rel;
}

// Find a board-sResource entry's target block (e.g. PrimaryInit = 34);
// SIZE_MAX if absent (offset 0 is a legitimate block position — the
// first spliced fragment starts the image).
static size_t find_board_block(const uint8_t *img, size_t size, uint8_t want_id) {
    size_t fb = size - 20;
    size_t dir = target_of(img, fb);
    for (size_t e = dir; (be32(img + e) >> 24) != 0xFF; e += 4) {
        if ((uint8_t)(be32(img + e) >> 24) != 1)
            continue;
        size_t board = target_of(img, e);
        for (size_t be = board; (be32(img + be) >> 24) != 0xFF; be += 4)
            if ((uint8_t)(be32(img + be) >> 24) == want_id)
                return target_of(img, be);
    }
    return (size_t)-1;
}

// Count directory entries with id != 1 (the functional sResources).
static size_t count_vid_srsrcs(const uint8_t *img, size_t size) {
    size_t fb = size - 20;
    size_t dir = target_of(img, fb);
    size_t n = 0;
    for (size_t e = dir; (be32(img + e) >> 24) != 0xFF; e += 4)
        if ((uint8_t)(be32(img + e) >> 24) != 1)
            n++;
    return n;
}

// Find the DRVR sBlock via the first video sResource's sDriver dir;
// SIZE_MAX if absent.
static size_t find_drvr_block(const uint8_t *img, size_t size) {
    size_t fb = size - 20;
    size_t dir = target_of(img, fb);
    for (size_t e = dir; (be32(img + e) >> 24) != 0xFF; e += 4) {
        uint8_t id = (uint8_t)(be32(img + e) >> 24);
        if (id == 1)
            continue;
        size_t sr = target_of(img, e);
        for (size_t ve = sr; (be32(img + ve) >> 24) != 0xFF; ve += 4)
            if ((uint8_t)(be32(img + ve) >> 24) == 4)
                return target_of(img, target_of(img, ve)); // dir's first entry
    }
    return (size_t)-1;
}

// The first video sResource's name cString, or NULL.
static const char *find_vid_name(const uint8_t *img, size_t size) {
    size_t fb = size - 20;
    size_t dir = target_of(img, fb);
    for (size_t e = dir; (be32(img + e) >> 24) != 0xFF; e += 4) {
        uint8_t id = (uint8_t)(be32(img + e) >> 24);
        if (id == 1)
            continue;
        size_t sr = target_of(img, e);
        for (size_t ve = sr; (be32(img + ve) >> 24) != 0xFF; ve += 4)
            if ((uint8_t)(be32(img + ve) >> 24) == 2)
                return (const char *)img + target_of(img, ve);
    }
    return NULL;
}

// --- A minimal JMFB-shaped build used by the guard tests ---------------------

static void add_jmfb_monitor(declrom_builder_t *b, uint8_t spid, uint16_t w, uint16_t h) {
    declrom_vidmode_t modes[4];
    for (int i = 0; i < 4; i++) {
        uint16_t bpp = (uint16_t)(1u << i);
        modes[i] = (declrom_vidmode_t){
            .base_offset = 0,
            .row_bytes = (uint16_t)(w * bpp / 8),
            .width = w,
            .height = h,
            .pixel_type = 0,
            .pixel_size = bpp,
            .cmp_count = 1,
            .cmp_size = bpp,
            .dev_type = 0, // clutType
            .page_count = 1,
        };
    }
    declrom_vidsrsrc_t v = {
        .name = "Display_Video_Apple_MDC",
        .drhw = 0x0019,
        .flags = 2, // fOpenAtStart
        .use_major = false,
        .base = 0xA00,
        .length = (uint32_t)w * h,
        .modes = modes,
        .mode_count = 4,
    };
    ASSERT_TRUE(declrom_add_video_srsrc(b, spid, &v));
}

// --- Tests -------------------------------------------------------------------

TEST(test_generate_all_personalities) {
    for (size_t i = 0; i < sizeof(PERSONALITIES) / sizeof(PERSONALITIES[0]); i++) {
        declrom_builder_t *b = gsvrom_generate(PERSONALITIES[i].p, PERSONALITIES[i].mons);
        ASSERT_TRUE(b != NULL);
        size_t n = 0;
        const uint8_t *img = declrom_builder_bytes(b, &n);
        ASSERT_TRUE(img != NULL && n > 20);
        // Structural validation.
        ASSERT_TRUE(declrom_image_validate(img, n));
        // Identity: vendor string + BoardId (the structural-recognition
        // pair vrom.identify keys on).
        uint16_t board_id = 0;
        ASSERT_TRUE(declrom_identify_vendor(img, n, "granny-smith", &board_id));
        ASSERT_EQ_INT(PERSONALITIES[i].board_id, board_id);
        // The functional sResources: count + name.
        ASSERT_EQ_INT((int)PERSONALITIES[i].n_vidsrsrc, (int)count_vid_srsrcs(img, n));
        const char *vname = find_vid_name(img, n);
        ASSERT_TRUE(vname && strcmp(vname, PERSONALITIES[i].vid_name) == 0);
        // The spliced code blocks are the assembled fragments, verbatim.
        size_t fn = 0;
        const uint8_t *frag = gsvrom_frag(PERSONALITIES[i].p, GSVROM_FRAG_INIT, &fn);
        size_t pi = find_board_block(img, n, 34);
        ASSERT_TRUE(frag && pi != (size_t)-1 && memcmp(img + pi, frag, fn) == 0);
        frag = gsvrom_frag(PERSONALITIES[i].p, GSVROM_FRAG_DRVR, &fn);
        size_t dr = find_drvr_block(img, n);
        ASSERT_TRUE(frag && dr != (size_t)-1 && memcmp(img + dr, frag, fn) == 0);
        frag = gsvrom_frag(PERSONALITIES[i].p, GSVROM_FRAG_SINIT, &fn);
        size_t si = find_board_block(img, n, 38);
        if (PERSONALITIES[i].p == GSVROM_MDCGC || PERSONALITIES[i].p == GSVROM_BOOGIE)
            ASSERT_TRUE(frag && si != (size_t)-1 && memcmp(img + si, frag, fn) == 0);
        else
            ASSERT_TRUE(!frag && si == (size_t)-1);
        // The Macintosh II Video Card's window for its declaration ROM is
        // 16 KB (TOBY_DECLROM_BUS_SIZE): the dense image must fit it.
        if (PERSONALITIES[i].p == GSVROM_TOBY)
            ASSERT_TRUE(n <= 0x4000);
        declrom_builder_free(b);
    }
}

TEST(test_generate_determinism) {
    // Regeneration must be bit-identical (checkpoint restore rebuilds the
    // image from the recorded configuration).
    for (size_t i = 0; i < sizeof(PERSONALITIES) / sizeof(PERSONALITIES[0]); i++) {
        declrom_builder_t *b1 = gsvrom_generate(PERSONALITIES[i].p, PERSONALITIES[i].mons);
        declrom_builder_t *b2 = gsvrom_generate(PERSONALITIES[i].p, PERSONALITIES[i].mons);
        ASSERT_TRUE(b1 && b2);
        size_t n1 = 0, n2 = 0;
        const uint8_t *i1 = declrom_builder_bytes(b1, &n1);
        const uint8_t *i2 = declrom_builder_bytes(b2, &n2);
        ASSERT_EQ_INT((int)n1, (int)n2);
        ASSERT_TRUE(memcmp(i1, i2, n1) == 0);
        declrom_builder_free(b1);
        declrom_builder_free(b2);
    }
}

// The tables a PrimaryInit fragment carries by hand must agree with the
// monitors the records come from: a row the fragment would not prune to, a
// sense or extended code that selects another row's spID, or a depth the
// personality's driver cannot program each refuse generation.
TEST(test_fragment_tables_checked) {
    char why[160];
    for (size_t i = 0; i < sizeof(PERSONALITIES) / sizeof(PERSONALITIES[0]); i++)
        ASSERT_TRUE(gsvrom_tables_check(PERSONALITIES[i].p, PERSONALITIES[i].mons, why, sizeof why));
    // A fifth 8*24 row: not in SpidTab
    nubus_monitor_t extra[6];
    memcpy(extra, jmfb_mons, sizeof jmfb_mons);
    extra[4] = (nubus_monitor_t){.id = "16in", .width = 832, .height = 624, .depths = depths4, .srsrc_sister = 0xA5};
    extra[5] = (nubus_monitor_t){0};
    ASSERT_TRUE(!gsvrom_tables_check(GSVROM_JMFB, extra, why, sizeof why));
    ASSERT_TRUE(gsvrom_generate(GSVROM_JMFB, extra) == NULL);
    // The 12" row on the 13"'s sense code: SenseMap selects the 13"
    nubus_monitor_t wrong_sense[5];
    memcpy(wrong_sense, jmfb_mons, sizeof jmfb_mons);
    wrong_sense[1].sense_code = 6;
    ASSERT_TRUE(!gsvrom_tables_check(GSVROM_JMFB, wrong_sense, why, sizeof why));
    // A 24AC row whose extended code is another's
    nubus_monitor_t wrong_ext[4];
    memcpy(wrong_ext, boogie_mons, sizeof boogie_mons);
    wrong_ext[2].ext_sense = 0x0B;
    ASSERT_TRUE(!gsvrom_tables_check(GSVROM_BOOGIE, wrong_ext, why, sizeof why));
    // A direct depth on the 8*24 substitute, whose driver programs only 1-8
    static const int direct[] = {8, 32, 0};
    nubus_monitor_t deep[5];
    memcpy(deep, jmfb_mons, sizeof jmfb_mons);
    deep[0].depths = direct;
    ASSERT_TRUE(!gsvrom_tables_check(GSVROM_JMFB, deep, why, sizeof why));
}

// The top-level sResource `spid`'s list; SIZE_MAX if absent.
static size_t find_srsrc(const uint8_t *img, size_t size, uint8_t spid) {
    for (size_t e = target_of(img, size - 20); (be32(img + e) >> 24) != 0xFF; e += 4)
        if ((uint8_t)(be32(img + e) >> 24) == spid)
            return target_of(img, e);
    return (size_t)-1;
}

// The 8*24 GC's sResources as its genuine v1.1 ROM (341-0266) declares them:
// each family's address window and page offset, and its row bytes per mode.
TEST(test_gc_srsrcs_match_the_genuine_rom) {
    static const struct {
        uint8_t spid;
        uint32_t base; // MajorBaseOS, or MinorBaseOS in the 24-bit family
        uint32_t page;
        int row_bytes[7]; // modes $80 up, 0-terminated
    } want[] = {
        {0xA0, 0xC000000, 0x11400, {1024, 1024, 1024, 1024, 2560, 2560}},
        {0xA1, 0xC000000, 0x10000, {128, 256, 512, 1024}               },
        {0xA2, 0xC000000, 0x10000, {64, 128, 256, 512, 1024, 2048}     },
        {0xA3, 0xC000000, 0x10000, {256, 512, 576, 1152}               },
        {0xA4, 0xC000000, 0x11400, {1024, 1024, 1024, 1024, 1280, 2560}},
        {0xA5, 0xC000000, 0x10000, {128, 256, 512, 1024, 1664}         },
        {0xA6, 0xC000000, 0x10000, {128, 256, 320, 640, 1280, 2560}    },
        {0xA7, 0xC000000, 0x10000, {256, 512, 576, 1152}               },
        {0xA8, 0xC000000, 0x11400, {1024, 1024, 1024, 1024, 2560}      },
        {0xAC, 0xC000000, 0x11400, {1024, 1024, 1024, 1024, 1280, 2560}},
        {0xB0, 0,         0x11400, {1024, 1024, 1024, 1024}            },
        {0xB3, 0,         0x10000, {256, 512, 576}                     }, // 8 bpp does not fit 1 MB
        {0xB5, 0,         0x10000, {128, 256, 512, 1024}               },
        {0xB7, 0,         0x10000, {256, 512, 576}                     },
        {0xB8, 0,         0x11400, {1024, 1024, 1024, 1024}            },
    };
    declrom_builder_t *b = gsvrom_generate(GSVROM_MDCGC, gc_mons);
    ASSERT_TRUE(b != NULL);
    size_t n = 0;
    const uint8_t *img = declrom_builder_bytes(b, &n);
    for (size_t i = 0; i < sizeof want / sizeof want[0]; i++) {
        size_t sr = find_srsrc(img, n, want[i].spid);
        ASSERT_TRUE(sr != (size_t)-1);
        int modes = 0;
        for (size_t e = sr; (be32(img + e) >> 24) != 0xFF; e += 4) {
            uint8_t id = (uint8_t)(be32(img + e) >> 24);
            if (id == 10 || id == 12)
                ASSERT_EQ_INT((int)want[i].base, (int)be32(img + target_of(img, e)));
            if (id < 0x80)
                continue;
            const uint8_t *vp = img + target_of(img, target_of(img, e)) + 4; // mVidParams leads the mode list
            ASSERT_EQ_INT((int)want[i].page, (int)be32(vp));
            ASSERT_TRUE(modes < 6);
            ASSERT_EQ_INT(want[i].row_bytes[modes++], vp[4] << 8 | vp[5]);
        }
        ASSERT_EQ_INT(0, want[i].row_bytes[modes]);
    }
    declrom_builder_free(b);
    // An alternate raster needs its monitor's own row first
    char why[160];
    nubus_monitor_t orphan[11];
    memcpy(orphan, gc_mons, sizeof orphan);
    orphan[6].ext_sense = 0x15; // "ntsc" gone: "ntsc_full" stands alone
    ASSERT_TRUE(!gsvrom_tables_check(GSVROM_MDCGC, orphan, why, sizeof why));
}

TEST(test_validation_guards) {
    declrom_builder_t *b = declrom_builder_new(0x8000);
    ASSERT_TRUE(declrom_set_board(b, "Guard", 0x0001));
    add_jmfb_monitor(b, 0x80, 640, 480);
    ASSERT_TRUE(declrom_finalise(b, 0x0F));
    size_t n = 0;
    const uint8_t *img = declrom_builder_bytes(b, &n);
    uint8_t *copy = malloc(n);
    ASSERT_TRUE(copy != NULL);

    // 1. A zero offset in a directory entry (the silent-|-fold class).
    memcpy(copy, img, n);
    size_t dir = target_of(copy, n - 20);
    copy[dir + 1] = copy[dir + 2] = copy[dir + 3] = 0;
    ASSERT_TRUE(!declrom_image_validate(copy, n));

    // 2. Non-ascending directory ids.
    memcpy(copy, img, n);
    copy[dir] = 0x90;
    copy[dir + 4] = 0x80; // second entry now lower than first
    ASSERT_TRUE(!declrom_image_validate(copy, n));

    // 3. A flipped content byte breaks the CRC.
    memcpy(copy, img, n);
    copy[target_of(copy, dir)] ^= 0xFF;
    ASSERT_TRUE(!declrom_image_validate(copy, n));

    // 4. The pristine image still validates.
    ASSERT_TRUE(declrom_image_validate(img, n));

    free(copy);
    declrom_builder_free(b);
}

TEST(test_builder_input_guards) {
    declrom_builder_t *b = declrom_builder_new(0x8000);
    // finalise without a board must fail.
    ASSERT_TRUE(!declrom_finalise(b, 0x0F));
    ASSERT_TRUE(declrom_set_board(b, "X", 1));
    // Only dense 4-lane images are generated.
    ASSERT_TRUE(!declrom_finalise(b, 0x78));
    // spid colliding with the board id / terminator.
    declrom_vidmode_t m = {
        .row_bytes = 64, .width = 512, .height = 342, .pixel_size = 1, .cmp_count = 1, .cmp_size = 1, .page_count = 1};
    declrom_vidsrsrc_t v = {.name = "n", .modes = &m, .mode_count = 1, .length = 64 * 342};
    ASSERT_TRUE(!declrom_add_video_srsrc(b, 0x01, &v));
    ASSERT_TRUE(!declrom_add_video_srsrc(b, 0xFF, &v));
    // duplicate spid.
    ASSERT_TRUE(declrom_add_video_srsrc(b, 0x80, &v));
    ASSERT_TRUE(!declrom_add_video_srsrc(b, 0x80, &v));
    // bad exec fragment: undersized / wrong revision.
    static const uint8_t tiny[4] = {0, 0, 0, 4};
    ASSERT_TRUE(!declrom_add_exec(b, DECLROM_PRIMARY_INIT, tiny, sizeof tiny));
    static const uint8_t badrev[12] = {0, 0, 0, 12, 0x03, 0x02, 0, 0, 0, 0, 0, 4};
    ASSERT_TRUE(!declrom_add_exec(b, DECLROM_PRIMARY_INIT, badrev, sizeof badrev));
    declrom_builder_free(b);

    // Overflow: a builder too small for its content fails finalise.
    declrom_builder_t *small = declrom_builder_new(64);
    ASSERT_TRUE(declrom_set_board(small, "Too big for 64 bytes", 1));
    ASSERT_TRUE(!declrom_finalise(small, 0x0F));
    declrom_builder_free(small);
}

int main(void) {
    RUN(test_generate_all_personalities);
    RUN(test_generate_determinism);
    RUN(test_fragment_tables_checked);
    RUN(test_gc_srsrcs_match_the_genuine_rom);
    RUN(test_validation_guards);
    RUN(test_builder_input_guards);
    fprintf(stderr, "declrom: all tests passed\n");
    return 0;
}
