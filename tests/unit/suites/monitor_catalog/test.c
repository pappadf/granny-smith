// SPDX-License-Identifier: MIT
// Copyright (c) pappadf
//
// The monitors' response curves (monitor_catalog.h, crt_response.h).
//
// A monitor's response is the inverse of the gamma table Apple's ROMs load for
// it by default, measured against "Mac Std Gamma": white and the grays a
// driver sends through that table come back as the ones Mac Std gives the
// 13" RGB, whose response is the identity.  The tables below are every 17th
// level (the System palette's grays) of the ones in Apple's ROMs.

#include "crt_response.h"
#include "monitor_catalog.h"

#include "test_assert.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LEVELS 16

static const uint8_t k_mac_std[LEVELS] = {0x00, 0x27, 0x3F, 0x54, 0x66, 0x77, 0x87, 0x96,
                                          0xA5, 0xB3, 0xC0, 0xCD, 0xDA, 0xE7, 0xF3, 0xFF};
static const uint8_t k_mac_rgb[LEVELS] = {0x05, 0x1C, 0x33, 0x48, 0x5B, 0x6D, 0x7D, 0x8E,
                                          0x9D, 0xAC, 0xBA, 0xC9, 0xD6, 0xE4, 0xF1, 0xFF};
static const uint8_t k_mac_gray[LEVELS] = {0x00, 0x41, 0x57, 0x6A, 0x7A, 0x89, 0x97, 0xA3,
                                           0xB0, 0xBC, 0xC7, 0xD3, 0xDE, 0xE8, 0xF4, 0xFF};
static const uint8_t k_page_white[3][LEVELS] = {
    {0x00, 0x22, 0x44, 0x54, 0x65, 0x75, 0x85, 0x94, 0xA3, 0xB1, 0xBE, 0xCB, 0xD8, 0xE5, 0xF2, 0xFF},
    {0x00, 0x2C, 0x44, 0x54, 0x65, 0x74, 0x84, 0x92, 0x9F, 0xAC, 0xB9, 0xC6, 0xD2, 0xDE, 0xEB, 0xF7},
    {0x00, 0x27, 0x3D, 0x4A, 0x57, 0x65, 0x72, 0x7E, 0x8A, 0x96, 0xA1, 0xAC, 0xB6, 0xC1, 0xCB, 0xD6},
};

// Every level of `table` (one channel's bytes) through channel `c` of `response`
static void check_neutral(const uint8_t (*response)[256], int c, const uint8_t *table) {
    for (int i = 0; i < LEVELS; i++)
        ASSERT_TRUE(abs(response[c][table[i]] - k_mac_std[i]) <= 2);
    ASSERT_EQ_INT(0, response[c][table[0]]); // black and white are exact
    ASSERT_EQ_INT(255, response[c][table[LEVELS - 1]]);
}

// Page-White undone on the two monitors it is the reference for
TEST(page_white_is_neutral_on_the_16_and_21_inch) {
    static const char *const ids[] = {"16in_rgb", "21in_rgb"};
    for (size_t m = 0; m < 2; m++) {
        const monitor_catalog_entry_t *e = monitor_catalog_find(ids[m]);
        ASSERT_TRUE(e && e->response);
        for (int c = 0; c < 3; c++)
            check_neutral(e->response, c, k_page_white[c]);
        // Under Mac Std the grays are bluish: the response is the monitor's,
        // whatever the driver loads
        ASSERT_TRUE(e->response[2][k_mac_std[8]] > e->response[0][k_mac_std[8]] + 10);
    }
}

// Mac RGB undone on the built-in 10" screen and the 12" RGB, Mac Gray on the
// two large monochrome displays
TEST(the_single_channel_tables_are_neutral_on_their_monitors) {
    static const struct {
        const char *id;
        const uint8_t *table;
    } rows[] = {
        {"compact_10in_color", k_mac_rgb },
        {"12in_rgb",           k_mac_rgb },
        {"15in_portrait",      k_mac_gray},
        {"21in_mono",          k_mac_gray},
    };
    for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++) {
        const monitor_catalog_entry_t *e = monitor_catalog_find(rows[i].id);
        ASSERT_TRUE(e && e->response);
        for (int c = 0; c < 3; c++)
            check_neutral(e->response, c, rows[i].table);
    }
}

// No curve runs backwards: a brighter byte is never shown darker
TEST(responses_are_monotonic) {
    for (const monitor_catalog_entry_t *e = monitor_catalog_all(); e->id; e++)
        for (int c = 0; e->response && c < 3; c++)
            for (int v = 1; v < 256; v++)
                ASSERT_TRUE(e->response[c][v] >= e->response[c][v - 1]);
}

// Plugging a monitor in replaces the last one's response; an unknown or absent
// one is the identity
TEST(a_display_takes_its_monitors_response) {
    static const rgba8_t clut[1];
    display_t d = {.format = PIXEL_8BPP, .clut = clut, .clut_len = 1};
    display_set_monitor(&d, "21in_rgb");
    ASSERT_TRUE(d.response_dirty);
    ASSERT_TRUE(display_response(&d) == monitor_catalog_find("21in_rgb")->response);
    static const char *const identities[] = {"13in_rgb", MONITOR_NONE, "no_such_monitor", NULL};
    for (size_t i = 0; i < sizeof identities / sizeof identities[0]; i++) {
        display_set_monitor(&d, "21in_rgb");
        display_set_monitor(&d, identities[i]);
        ASSERT_TRUE(display_response(&d) == NULL);
    }
}

// The driver's correction sits in the DAC's table: a picture that goes past it
// is shown as it is, one through either table is not
TEST(the_response_applies_behind_the_dac_table) {
    static const uint8_t lut[3][256];
    display_t d = {.format = PIXEL_32BPP_XRGB};
    display_set_monitor(&d, "21in_rgb");
    ASSERT_TRUE(display_response(&d) == NULL);
    // A card whose palette stays attached, unused, in its direct modes
    static const rgba8_t clut[256];
    d.clut = clut;
    d.clut_len = 256;
    ASSERT_TRUE(display_response(&d) == NULL);
    d.format = PIXEL_16BPP_555;
    ASSERT_TRUE(display_response(&d) == NULL);
    d.dac_lut = lut;
    ASSERT_TRUE(display_response(&d) == crt_response_page_white);
}

int main(void) {
    RUN(page_white_is_neutral_on_the_16_and_21_inch);
    RUN(the_single_channel_tables_are_neutral_on_their_monitors);
    RUN(responses_are_monotonic);
    RUN(a_display_takes_its_monitors_response);
    RUN(the_response_applies_behind_the_dac_table);
    printf("[PASS] monitor_catalog\n");
    return 0;
}
