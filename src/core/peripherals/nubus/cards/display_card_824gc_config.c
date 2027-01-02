// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// display_card_824gc_config.c
// The 8•24 GC's display configurations (see display_card_824gc_config.h).

#include "display_card_824gc_config.h"

#include "common.h"

#include <stddef.h>

// The geometry is the genuine v1.1 declaration ROM's (341-0266): the sResources
// $A0-$A8 and $AC, and the CRTC words of the timing block each one's boot
// loads.  PrimaryInit boots the configuration the sense lines select ($1CF6):
// codes 1, 2, 3, 4 and 6 are their own configurations, code 0 (the 21" RGB) is
// 7, and code 7 runs the extended probe ($243C): $2D (the 16") is 5, $14 (the
// NTSC encoder) 4, $00 and $30 (the PAL encoder) 0.  Code 5 (the RGB Portrait)
// and any other extended code delete every video sResource, so the card has no
// screen.  Configurations $C and 8 are the encoders' full-frame alternates:
// PrimaryInit takes them when slot PRAM names one and the encoder is there.
static const gc824_config_t s_configs[] = {
    {0x0, 640,  480, 0x11400, {1024, 1024, 1024, 1024, 2560, 2560}, 0x27E, 0x210}, // PAL encoder
    {0x1, 640,  870, 0x10000, {128, 256, 512, 1024, 0, 0},          0x09E, 0x6CC}, // 15" Portrait
    {0x2, 512,  384, 0x10000, {64, 128, 256, 512, 1024, 2048},      0x1FE, 0x300}, // 12" RGB
    {0x3, 1152, 870, 0x10000, {256, 512, 576, 1152, 0, 0},          0x11E, 0x6CC}, // 21" two-page mono
    {0x4, 512,  384, 0x11400, {1024, 1024, 1024, 1024, 1280, 2560}, 0x1FE, 0x1B1}, // NTSC encoder
    {0x5, 832,  624, 0x10000, {128, 256, 512, 1024, 1664, 0},       0x19E, 0x4E0}, // 16" RGB
    {0x6, 640,  480, 0x10000, {128, 256, 320, 640, 1280, 2560},     0x27E, 0x3C0}, // 13" RGB
    {0x7, 1152, 870, 0x10000, {256, 512, 576, 1152, 0, 0},          0x11E, 0x6CC}, // 21" RGB
    {0x8, 768,  576, 0x11400, {1024, 1024, 1024, 1024, 2560, 0},    0x2FE, 0x240}, // PAL encoder, full frame
    {0xC, 640,  480, 0x11400, {1024, 1024, 1024, 1024, 1280, 2560}, 0x27E, 0x1E1}, // NTSC encoder, full frame
};

const gc824_config_t *gc824_config(unsigned code) {
    for (size_t i = 0; i < GS_ARRAY_LEN(s_configs); i++)
        if (s_configs[i].code == (code & 0xFu))
            return &s_configs[i];
    return NULL;
}

const gc824_config_t *gc824_config_for_crtc(unsigned code, uint16_t h, uint16_t v) {
    const unsigned tries[2] = {code & 0xFu, (code ^ 8u) & 0xFu};
    for (int i = 0; i < 2; i++) {
        const gc824_config_t *c = gc824_config(tries[i]);
        if (c && c->crtc_h == h && c->crtc_v == v)
            return c;
    }
    return NULL;
}

uint32_t gc824_config_row_bytes(const gc824_config_t *c, int bpp) {
    for (int i = 0; i < 6; i++)
        if (1 << i == bpp)
            return c->row_bytes[i];
    return 0;
}
