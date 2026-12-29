// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// monitor_catalog.c
// The shared monitor catalogue (see monitor_catalog.h).  Names follow Apple's
// product names; geometry is the display's native raster.

#include "monitor_catalog.h"

#include "crt_response.h"

#include <stdio.h>
#include <string.h>

// "″" (U+2033 DOUBLE PRIME), spelled once.
#define IN "\xe2\x80\xb3"

// The responses are the inverses of the gamma tables Apple's ROMs load by
// default for each monitor (docs/reference/hardware/monitor-gamma.md).  Three
// monitors have no agreed table and keep the identity: the 12" RGB ("Mac RGB
// Gamma" in most ROMs, the standard table in the IIci's, IIfx's and IIsi's) and
// the two large monochrome ones ("Mac Gray Gamma", whose bytes in the PCI Power
// Macintosh ROMs are Mac RGB's).
static const monitor_catalog_entry_t s_catalog[] = {
    {"12in_rgb",            "12" IN " Macintosh RGB Display",          512,  384, false, NULL                   },
    {"12in_mono",           "12" IN " Macintosh Monochrome Display",   640,  480, true,  NULL                   },
    {"13in_rgb",            "13" IN " AppleColor High-Resolution RGB", 640,  480, false, NULL                   },
    {"15in_portrait",       "15" IN " Macintosh Portrait Display",     640,  870, true,  NULL                   },
    {"15in_portrait_color", "15" IN " Color Portrait Display",         640,  870, false, NULL                   },
    {"16in_rgb",            "16" IN " Macintosh Color Display",        832,  624, false, crt_response_page_white},
    {"19in_rgb",            "19" IN " RGB Display",                    1024, 768, false, NULL                   },
    {"21in_rgb",            "21" IN " Macintosh Color Display",        1152, 870, false, crt_response_page_white},
    {"21in_mono",           "21" IN " Two-Page Monochrome Display",    1152, 870, true,  NULL                   },
    {"audiovision_14",      "AudioVision 14 Display",                  640,  480, false, NULL                   },
    {"multiscan_15",        "15" IN " Apple Multiple Scan Display",    832,  624, false, NULL                   },
    {"multiscan_17",        "17" IN " Apple Multiple Scan Display",    1024, 768, false, NULL                   },
    {"multiscan_20",        "20" IN " Apple Multiple Scan Display",    1152, 870, false, NULL                   },
    {"vga",                 "VGA monitor",                             640,  480, false, NULL                   },
    {"vga_noddc",           "VGA monitor without DDC",                 640,  480, false, NULL                   },
    {"svga",                "SVGA monitor",                            800,  600, false, NULL                   },
    {"ntsc",                "NTSC television",                         640,  480, false, NULL                   },
    {"pal",                 "PAL television",                          768,  576, false, NULL                   },
    {"compact_9in",         "Built-in 9" IN " screen",                 512,  342, true,  NULL                   },
    {"lisa_12in",           "Built-in 12" IN " screen",                720,  364, true,  NULL                   },
    {"compact_10in_color",  "Built-in 10" IN " color screen",          512,  384, false, crt_response_mac_rgb   },
    {"builtin_14in_color",  "Built-in 14" IN " color display",         640,  480, false, NULL                   },
    {MONITOR_NONE,          "No monitor",                              0,    0,   false, NULL                   },
    {NULL,                  NULL,                                      0,    0,   false, NULL                   },
};

const monitor_catalog_entry_t *monitor_catalog_find(const char *id) {
    if (!id)
        return NULL;
    for (const monitor_catalog_entry_t *m = s_catalog; m->id; m++) {
        if (strcmp(m->id, id) == 0)
            return m;
    }
    return NULL;
}

const monitor_catalog_entry_t *monitor_catalog_all(void) {
    return s_catalog;
}

void display_set_monitor(display_t *d, const char *id) {
    const monitor_catalog_entry_t *m = monitor_catalog_find(id);
    d->crt_response = m ? m->response : NULL;
    d->response_dirty = true;
}

void monitor_mode_label(const monitor_catalog_entry_t *m, uint32_t width, uint32_t height, int depth, char *buf,
                        size_t len) {
    bool grays = m && m->grays;
    const char *words;
    switch (depth) {
    case 1:
        words = "Black & white";
        break;
    case 2:
        words = grays ? "4 grays" : "4 colors";
        break;
    case 4:
        words = grays ? "16 grays" : "16 colors";
        break;
    case 8:
        words = grays ? "256 grays" : "256 colors";
        break;
    case 15:
    case 16:
        words = "Thousands of colors";
        break;
    case 24:
    case 32:
        words = "Millions of colors";
        break;
    default:
        words = NULL;
        break;
    }
    if (words)
        snprintf(buf, len, "%u \xc3\x97 %u, %s", width, height, words);
    else
        snprintf(buf, len, "%u \xc3\x97 %u, %d bits", width, height, depth);
}
