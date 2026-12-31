// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// gsvrom_data.c
// The GS generic declaration ROM: runtime record generation + the
// embedded 68K code fragments.  The fragments are assembled by the core
// build (vrom68k.mk → build/vrom68k/gsvrom_fragments.h — generated,
// never committed); this file is the only translation unit that
// includes them.  gsvrom_generate turns a card kind's monitor table
// into a finished image via the declrom builder — the C monitors[]
// array is the single source of truth for mode geometry.

#include "card.h"
#include "declrom.h"
#include "display_card_824gc_config.h"
#include "gsvrom.h"
#include "gsvrom_fragments.h"
#include "gsvrom_tables.h"
#include "log.h"

#include <stdbool.h>
#include <stdio.h>
#include <string.h>

LOG_USE_CLASS(nubus_declrom);

// Per-personality fragment table, indexed by [personality][kind].
static const struct {
    const uint8_t *bytes;
    size_t size;
} s_frags[GSVROM_PERSONALITIES][3] = {
    [GSVROM_JMFB] = {{gsvrom_frag_jmfb_init, sizeof(gsvrom_frag_jmfb_init)},
                     {gsvrom_frag_jmfb_drvr, sizeof(gsvrom_frag_jmfb_drvr)},
                     {NULL, 0}                                                   },
    [GSVROM_BOOGIE] = {{gsvrom_frag_boogie_init, sizeof(gsvrom_frag_boogie_init)},
                     {gsvrom_frag_boogie_drvr, sizeof(gsvrom_frag_boogie_drvr)},
                     {gsvrom_frag_boogie_sinit, sizeof(gsvrom_frag_boogie_sinit)}},
    [GSVROM_MDCGC] = {{gsvrom_frag_mdcgc_init, sizeof(gsvrom_frag_mdcgc_init)},
                     {gsvrom_frag_mdcgc_drvr, sizeof(gsvrom_frag_mdcgc_drvr)},
                     {gsvrom_frag_mdcgc_sinit, sizeof(gsvrom_frag_mdcgc_sinit)}  },
    [GSVROM_SE30] = {{gsvrom_frag_se30_init, sizeof(gsvrom_frag_se30_init)},
                     {gsvrom_frag_se30_drvr, sizeof(gsvrom_frag_se30_drvr)},
                     {NULL, 0}                                                   },
    [GSVROM_TOBY] = {{gsvrom_frag_toby_init, sizeof(gsvrom_frag_toby_init)},
                     {gsvrom_frag_toby_drvr, sizeof(gsvrom_frag_toby_drvr)},
                     {NULL, 0}                                                   },
};

const uint8_t *gsvrom_frag(gsvrom_personality_t p, gsvrom_frag_kind_t k, size_t *out_size) {
    if ((size_t)p >= GSVROM_PERSONALITIES || (size_t)k >= 3)
        return NULL;
    if (out_size)
        *out_size = s_frags[p][k].size;
    return s_frags[p][k].bytes;
}

// === The fragments' monitor tables ============================================
//
// A personality's PrimaryInit carries what it needs of the card's monitor
// table as its own data, hand-written beside its code: the top-level spIDs it
// prunes down to (SpidTab), and how it turns what the sense lines read into
// one of them (SenseMap, by raw code; ExtMap, by extended code).  They mirror
// the card kind's monitors[], which the records are generated from; a
// mismatch would boot the wrong sResource without a word, so generation
// checks them and refuses an image whose tables disagree.  Where each table
// sits in the fragment comes from the assembler's symbols (vrom68k.mk).

// Offsets into the PrimaryInit fragment, -1 where the personality has none.
typedef struct {
    long spid_tab; // dc.w spID list, 0-terminated
    long sense_map; // dc.b spID per raw 3-bit sense code, 8 entries
    long ext_map; // dc.b (extended code, spID) pairs, ended by spID 0
    long raster_tab; // dc.w (CRTC width, height, clock bits) per 8*24 GC configuration
} gsvrom_tables_t;

static const gsvrom_tables_t s_tables[GSVROM_PERSONALITIES] = {
    [GSVROM_JMFB] = GSVROM_TABLES_jmfb, [GSVROM_BOOGIE] = GSVROM_TABLES_boogie, [GSVROM_MDCGC] = GSVROM_TABLES_mdcgc,
    [GSVROM_SE30] = GSVROM_TABLES_se30, [GSVROM_TOBY] = GSVROM_TABLES_toby,
};

// Whether some row of `monitors` has top-level spID `spid`.
static bool monitors_have_spid(const nubus_monitor_t *monitors, unsigned spid) {
    for (const nubus_monitor_t *m = monitors; m->id; m++)
        if (m->srsrc_sister == spid)
            return true;
    return false;
}

// Whether the personality's drivers program direct (16/32 bpp) depths.
static bool personality_has_direct(gsvrom_personality_t p) {
    return p == GSVROM_BOOGIE || p == GSVROM_MDCGC;
}

// The spID the sense lines select for row `m`: its own, or, for a monitor's
// alternate raster -- a later row with the same codes, whose spID differs in
// the personality's alternate bit (the fragments' GS_ALT_BIT) -- the first
// such row's, which slot PRAM then turns into this one.
static uint8_t sensed_spid(gsvrom_personality_t p, const nubus_monitor_t *monitors, const nubus_monitor_t *m) {
    const uint8_t alt = p == GSVROM_MDCGC ? 8u : 0u;
    for (const nubus_monitor_t *f = monitors; alt && f != m; f++)
        if (f->sense_code == m->sense_code && f->ext_sense == m->ext_sense &&
            (f->srsrc_sister ^ m->srsrc_sister) == alt && (f->srsrc_sister & 3) == 0)
            return f->srsrc_sister;
    return m->srsrc_sister;
}

bool gsvrom_tables_check(gsvrom_personality_t p, const nubus_monitor_t *monitors, char *why, size_t why_len) {
    size_t n = 0;
    const uint8_t *f = gsvrom_frag(p, GSVROM_FRAG_INIT, &n);
    if (!f || !monitors) {
        snprintf(why, why_len, "no PrimaryInit fragment or no monitors");
        return false;
    }
    const gsvrom_tables_t *t = &s_tables[p];
    // Every depth a row offers is one the personality's driver programs
    for (const nubus_monitor_t *m = monitors; m->id; m++)
        for (const int *d = m->depths; d && *d; d++)
            if (*d > 8 && !personality_has_direct(p)) {
                snprintf(why, why_len, "row %s offers %d bpp, which this ROM's driver cannot program", m->id, *d);
                return false;
            }
    // SpidTab: exactly the rows' spIDs
    if (t->spid_tab >= 0) {
        for (size_t at = (size_t)t->spid_tab; at + 1 < n; at += 2) {
            unsigned id = (unsigned)f[at] << 8 | f[at + 1];
            if (!id)
                break;
            if (!monitors_have_spid(monitors, id)) {
                snprintf(why, why_len, "SpidTab lists $%02X, which no monitor row has", id);
                return false;
            }
        }
        for (const nubus_monitor_t *m = monitors; m->id; m++) {
            bool found = false;
            for (size_t at = (size_t)t->spid_tab; at + 1 < n && !found; at += 2) {
                unsigned id = (unsigned)f[at] << 8 | f[at + 1];
                if (!id)
                    break;
                found = id == m->srsrc_sister;
            }
            if (!found) {
                snprintf(why, why_len, "row %s's spID $%02X is missing from SpidTab", m->id, m->srsrc_sister);
                return false;
            }
        }
    }
    // A row the extended probe tells from the others: every one where there is
    // no raw-code map, else those that read code 7
#define VIA_EXT(m) (t->ext_map >= 0 && (t->sense_map < 0 || ((m)->sense_code & 7) == 7))
    // SenseMap: each row's raw code selects its spID; every entry is a row's
    if (t->sense_map >= 0 && (size_t)t->sense_map + 8 <= n) {
        const uint8_t *map = f + t->sense_map;
        for (const nubus_monitor_t *m = monitors; m->id; m++)
            if (!VIA_EXT(m) && map[m->sense_code & 7] != sensed_spid(p, monitors, m)) {
                snprintf(why, why_len, "SenseMap gives $%02X for row %s's sense code %u, not its spID $%02X",
                         map[m->sense_code & 7], m->id, m->sense_code & 7, sensed_spid(p, monitors, m));
                return false;
            }
        for (int code = 0; code < 8; code++)
            if (map[code] && !monitors_have_spid(monitors, map[code])) {
                snprintf(why, why_len, "SenseMap gives $%02X for code %d, which no monitor row has", map[code], code);
                return false;
            }
    }
    // ExtMap: each row's extended code selects its spID; every pair is a row's
    if (t->ext_map >= 0) {
        for (const nubus_monitor_t *m = monitors; m->id; m++) {
            bool found = !VIA_EXT(m);
            for (size_t at = (size_t)t->ext_map; !found && at + 1 < n && f[at + 1]; at += 2)
                if (f[at] == m->ext_sense) {
                    found = f[at + 1] == sensed_spid(p, monitors, m);
                    break;
                }
            if (!found) {
                snprintf(why, why_len, "ExtMap does not take row %s's extended code $%02X to its spID $%02X", m->id,
                         m->ext_sense, sensed_spid(p, monitors, m));
                return false;
            }
        }
        for (size_t at = (size_t)t->ext_map; at + 1 < n && f[at + 1]; at += 2)
            if (!monitors_have_spid(monitors, f[at + 1])) {
                snprintf(why, why_len, "ExtMap gives $%02X for code $%02X, which no monitor row has", f[at + 1], f[at]);
                return false;
            }
    }
#undef VIA_EXT
    // RasterTab: each row's configuration loads the CRTC words the card model
    // knows its raster by
    for (const nubus_monitor_t *m = monitors; t->raster_tab >= 0 && m->id; m++) {
        const gc824_config_t *c = gc824_config(m->srsrc_sister);
        size_t at = (size_t)t->raster_tab + 6u * (m->srsrc_sister & 0xFu);
        if (!c || c->width != m->width || c->height != m->height || at + 4 > n ||
            (f[at] << 8 | f[at + 1]) != c->crtc_h || (f[at + 2] << 8 | f[at + 3]) != c->crtc_v) {
            snprintf(why, why_len, "row %s and RasterTab do not agree with configuration $%X", m->id,
                     m->srsrc_sister & 0xFu);
            return false;
        }
    }
    return true;
}

// === Per-personality identity + mode rules ==================================
// Board identity
// (byte-authentic where Mac-side software matches on them), video sResource
// names the OS pattern-matches, and each card's framebuffer window geometry.

typedef struct {
    const char *board_name; // board sRsrcName
    uint16_t board_id; // BoardId (load-bearing: Mac-side software keys on it)
    const char *rev_level; // VendorInfo RevLevel string
    const char *vid_name; // functional sResource name
    uint16_t drhw; // sRsrcType DrHW
    uint32_t fb_minor; // MinorBaseOS (std-slot device base)
    // vpBaseOffset: the framebuffer's offset from that base.  Apple's 8*24 ROM
    // declares MinorBaseOS 0 and vpBaseOffset $A00, and software that reads
    // only the VPBlock (A/UX's console) depends on it: with the offset in
    // MinorBaseOS instead, A/UX 1.1 drew its console $A00 bytes (32 rows at
    // 1 bpp) above the framebuffer.
    uint32_t fb_offset;
    // mPageCnt: how many framebuffers this personality's card has, as a
    // counting number (Designing Cards and Drivers 3ed, p.242).  The SE/30 has
    // two, selected by VIA1 PA6, and both the hand-built fallback ROM and the
    // GENERATED ROM (the SE/30 profile's default) declare them.  This
    // must agree with the driver's GS_NPAGES: the declaration and the DRVR are
    // two halves of one claim, and the DRVR's cscSetMode / GetPages /
    // GetBaseAddr serve exactly this many pages.
    uint16_t page_count;
} gsvrom_traits_t;

// The GC accelerator's host driver version-gates on this exact string
// ("MDC 8<bullet>24 GC 1.1" with the MacRoman bullet $A5).
static const char gc_rev_level[] = "MDC 8\xA5"
                                   "24 GC 1.1";

#define SE30_FB_OFFSET 0x8040u // primary buffer offset (vpBaseOffset)
// The Macintosh II Video Card: the page base Apple's ROM declares
// (vpBaseOffset $20), and the TFB's 1024-pixel line at every depth
#define TOBY_FB_OFFSET   0x20u
#define TOBY_LINE_PIXELS 1024u

static const gsvrom_traits_t s_traits[GSVROM_PERSONALITIES] = {
    [GSVROM_JMFB] = {"GS Generic Display (8*24)",    0x0027, "1.0",        "Display_Video_Apple_MDC",    0x0019, 0, 0xA00,          1},
    [GSVROM_BOOGIE] = {"GS Generic Display (24AC)",    0x05FA, "1.0",        "Display_Video_Apple_Boogie", 0x002B, 0, 0,              1},
    [GSVROM_MDCGC] = {"GS Generic Display (8*24 GC)", 0x002C, gc_rev_level, "Display_Video_Apple_MDCGC",  0x001D, 0, 0,
                     1                                                                                                               },
    [GSVROM_SE30] = {"GS Generic Display (SE/30)",   0x000C, "1.0",        "Display_Video_Apple_SE30",   0x0009, 0, SE30_FB_OFFSET,
                     2                                                                                                               },
    [GSVROM_TOBY] = {"GS Generic Display (Mac II)",  0x0005, "1.0",        "Display_Video_Apple_TFB",    0x0001, 0, TOBY_FB_OFFSET,
                     1                                                                                                               },
};

// The GC's frame buffer window, the card's DRAM in super-slot space, and the
// 1 MB of standard slot space a 24-bit system reaches a card through
#define GC_DRAM_BASE  0xC000000u
#define GC_DRAM_SIZE  0x200000u
#define STD_SLOT_SIZE 0x100000u

// Fill one declrom_vidmode_t for `bpp` under this personality's rules.
static declrom_vidmode_t make_mode(gsvrom_personality_t p, const nubus_monitor_t *m, int bpp) {
    declrom_vidmode_t v = {
        .base_offset = s_traits[p].fb_offset,
        .row_bytes = (p == GSVROM_TOBY) ? (uint16_t)(TOBY_LINE_PIXELS * (uint32_t)bpp / 8)
                                        : (uint16_t)(m->width * (uint32_t)bpp / 8),
        .width = (uint16_t)m->width,
        .height = (uint16_t)m->height,
        .pixel_type = 0, // chunky indexed
        .pixel_size = (uint16_t)bpp,
        .cmp_count = 1,
        .cmp_size = (uint16_t)bpp,
        .dev_type = 0, // settable CLUT
        .page_count = s_traits[p].page_count,
    };
    if (p == GSVROM_MDCGC) {
        // The configuration's page and row bytes, not the raster's own
        const gc824_config_t *c = gc824_config(m->srsrc_sister);
        v.base_offset = c ? c->fb_offset : 0;
        v.row_bytes = c ? (uint16_t)gc824_config_row_bytes(c, bpp) : 0;
    }
    if (bpp >= 16) {
        // The direct-RGB depths: 16 bpp = 3×5, 32 bpp = 3×8.
        v.pixel_type = 0x10; // chunky direct
        v.cmp_count = 3;
        v.cmp_size = (bpp == 16) ? 5 : 8;
        v.dev_type = 2; // direct
    }
    return v;
}

// The window length the sResource declares (the assembled images'
// VS*Len values): bytes at the deepest declared depth.
static uint32_t window_length(gsvrom_personality_t p, const nubus_monitor_t *m) {
    switch (p) {
    case GSVROM_JMFB:
        return s_traits[p].fb_offset + m->width * m->height; // through the 8 bpp FB end
    case GSVROM_BOOGIE:
        return m->width * m->height * 4; // 32 bpp max
    case GSVROM_MDCGC:
        return GC_DRAM_SIZE;
    case GSVROM_SE30:
        return SE30_FB_OFFSET + (m->width / 8) * m->height; // through FB end
    case GSVROM_TOBY:
        return TOBY_FB_OFFSET + TOBY_LINE_PIXELS * m->height; // through the 8 bpp FB end
    case GSVROM_PERSONALITIES:
        break;
    }
    return 0;
}

// The modes row `m`'s sResource declares: its depths[], or, for the GC, whose
// rows list the startup depths, every depth its configuration has.  A 24-bit
// sister declares those whose frame fits standard slot space at 8 bpp or less,
// as the genuine ROMs' do: a ROM without 32-bit QuickDraw runs it, which
// neither draws direct depths nor reaches past the slot's 1 MB.
static size_t row_modes(gsvrom_personality_t p, const nubus_monitor_t *m, bool sister24, declrom_vidmode_t *modes,
                        size_t max) {
    size_t n = 0;
    if (p == GSVROM_MDCGC) {
        const gc824_config_t *c = gc824_config(m->srsrc_sister);
        for (int bpp = 1; c && bpp <= 32 && n < max; bpp *= 2) {
            uint32_t rb = gc824_config_row_bytes(c, bpp);
            if (rb && !(sister24 && (bpp > 8 || c->fb_offset + rb * c->height > STD_SLOT_SIZE)))
                modes[n++] = make_mode(p, m, bpp);
        }
        return n;
    }
    for (const int *d = m->depths; d && *d && n < max; d++)
        if (!sister24 || *d <= 8)
            modes[n++] = make_mode(p, m, *d);
    return n;
}

// The spID bit that names a monitor's 24-bit sister (0: none): the
// personalities whose sResources declare f32BitMode (the fragments'
// GS_SISTER24, which must agree).
static uint8_t gsvrom_sister24(gsvrom_personality_t p) {
    return (p == GSVROM_JMFB || p == GSVROM_BOOGIE || p == GSVROM_MDCGC) ? 0x10u : 0u;
}

declrom_builder_t *gsvrom_generate(gsvrom_personality_t p, const nubus_monitor_t *monitors) {
    if ((size_t)p >= GSVROM_PERSONALITIES || !monitors)
        return NULL;
    const gsvrom_traits_t *t = &s_traits[p];
    char why[160];
    if (!gsvrom_tables_check(p, monitors, why, sizeof why)) {
        LOG(0, "gsvrom: personality %d: the PrimaryInit's tables disagree with the card's monitors: %s", (int)p, why);
        return NULL;
    }
    declrom_builder_t *b = declrom_builder_new(0x8000);
    if (!b)
        return NULL;

    // Board identity + vendor strings + slot-PRAM defaults (savedMode =
    // $80, 1 bpp; PrimaryInit fills the sister ids once sense is known).
    static const uint8_t pram_init[6] = {0x80, 0, 0, 0, 0, 0};
    bool ok = declrom_set_board(b, t->board_name, t->board_id);
    declrom_set_vendor(b, "granny-smith", t->rev_level, "gsvrom");
    declrom_set_pram_init(b, pram_init);

    // Splice the personality's code fragments.
    size_t n = 0;
    const uint8_t *frag = gsvrom_frag(p, GSVROM_FRAG_INIT, &n);
    ok = ok && frag && declrom_add_exec(b, DECLROM_PRIMARY_INIT, frag, n);
    frag = gsvrom_frag(p, GSVROM_FRAG_DRVR, &n);
    ok = ok && frag && declrom_add_drvr(b, frag, n);
    frag = gsvrom_frag(p, GSVROM_FRAG_SINIT, &n);
    if (frag)
        ok = ok && declrom_add_exec(b, DECLROM_SECONDARY_INIT, frag, n);

    // One functional video sResource per monitor, records straight from
    // the monitors[] row: spID from srsrc_sister, modes from depths[].
    for (const nubus_monitor_t *m = monitors; ok && m->id; m++) {
        declrom_vidmode_t modes[8];
        size_t nmodes = row_modes(p, m, false, modes, 8);
        declrom_vidsrsrc_t v = {
            .name = t->vid_name,
            .drhw = t->drhw,
            // fOpenAtStart, plus f32BitMode where Apple's own ROM for the
            // card declares it (every video sResource of the 8•24, the 24AC
            // and the 8•24 GC carries $0006; the SE/30's carries none).
            // Without it a 32-bit-mode System builds the screen's GDevice
            // without ext32Device, and 7.1's Finder on it hits memory-full
            // system errors (SysError 25) over and over and never draws
            // its desktop.  The Macintosh II Video Card's ROM
            // (1987) declares no flags, so the default, fOpenAtStart.
            .flags = (uint16_t)(p == GSVROM_SE30 || p == GSVROM_TOBY ? 2 : 2 | 4),
            .use_major = p == GSVROM_MDCGC, // its 32-bit family is in super-slot space
            .base = p == GSVROM_MDCGC ? GC_DRAM_BASE : t->fb_minor,
            .length = window_length(p, m),
            .modes = modes,
            .mode_count = nmodes,
        };
        ok = ok && declrom_add_video_srsrc(b, m->srsrc_sister, &v);
        if (ok && gsvrom_sister24(p)) {
            // The monitor's 24-bit sister: its modes of 8 bpp or less without
            // f32BitMode, so the Slot Manager gives a 24-bit system the
            // device base in the $Fss00000 form its code reaches (Apple's
            // 8*24 ROM pairs its $Ax family with $Bx the same way).
            // PrimaryInit keeps the one the boot's addressing mode wants.
            declrom_vidsrsrc_t s24 = v;
            s24.flags = 2; // fOpenAtStart
            s24.mode_count = row_modes(p, m, true, modes, 8);
            if (p == GSVROM_MDCGC) {
                s24.use_major = false;
                s24.base = t->fb_minor;
                s24.length = STD_SLOT_SIZE;
            }
            ok = declrom_add_video_srsrc(b, (uint8_t)(m->srsrc_sister ^ gsvrom_sister24(p)), &s24);
        }
    }

    if (!ok || !declrom_finalise(b, 0x0F)) {
        LOG(0, "gsvrom: generation failed for personality %d", (int)p);
        declrom_builder_free(b);
        return NULL;
    }
    return b;
}
