// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// config_seed.c
// See config_seed.h.

#include "config_seed.h"

#include "log.h"
#include "machine_config.h"
#include "machine_profile.h"
#include "nubus.h"
#include "of_nvram.h"
#include "rtc.h"
#include "system_internal.h"

#include <string.h>

LOG_USE_CATEGORY_NAME("board");

// SysParam, the original 20-byte parameter RAM, as the extended RTC (and an
// XPRAM image) holds it: logical bytes $00-$0F at $10-$1F, $10-$13 at
// $08-$0B (the RTC's two command groups).  The seed writes the bytes the
// machine's own ROM's PRAMInit writes into an invalid store (its
// pram_defaults_t, measured per ROM), with two departures: byte $03, the
// serial-port use, the one record a configuration chooses; and the mouse
// tracking, which the seed always sets to "Very Slow" (below).  Writing the
// whole block valid is what keeps PRAMInit from overwriting them.

// Serial-port use: the printer port (port B) in use by AppleTalk.
#define SPCONFIG_PORTB_MASK 0x0Fu
#define SPCONFIG_USE_ATALK  0x01u
#define SYSPARAM_PHYS_HI    0x10u
#define SYSPARAM_PHYS_LO    0x08u
#define SYSPARAM_SPCONFIG   0x03u

// Mouse tracking (mac-pram.md §4.1).  SPVolCtl ($10) bits 5..3 index the
// System's 'mcky' acceleration tables, 0 ("Very Slow") the one with no
// threshold: no acceleration at all.  SPMisc2 ($13) bit 6 is the older
// mouse scaling (the Plus ROM's CrsrScale: deltas past CrsrThresh doubled).
// The ROMs leave tracking 0..3 with scaling on, which feels far too fast
// here: the host pointer arrives already accelerated (pointer lock hands the
// guest the host's own deltas), so the guest's acceleration compounds it.
// The seed turns both off, so the guest cursor follows the host pointer.
#define SYSPARAM_SPVOLCTL      0x10u
#define SPVOLCTL_TRACKING_MASK 0x38u
#define SYSPARAM_SPMISC2       0x13u
#define SPMISC2_MOUSE_SCALING  0x40u

// The slot records (sPRAMRec): 8 bytes per NuBus slot from $9, at $46.
#define SLOT_PRAM_BASE 0x46u

// The configuration's AppleTalk choice, or -1 when it has no such option.
static int appletalk_choice(const struct config *cfg) {
    const char *v = machine_build_opts_option(&cfg->build_opts, "appletalk");
    if (!v)
        return -1;
    return strcmp(v, "active") == 0;
}

// The SysParam block, into a 256-byte image: the ROM's own bytes with the
// slow mouse tracking and, when the configuration has one (`atalk` >= 0),
// the AppleTalk choice.
static void sysparam_image(uint8_t img[256], const uint8_t sysparam[20], int atalk) {
    uint8_t sp[20];
    memcpy(sp, sysparam, sizeof(sp));
    if (atalk >= 0)
        sp[SYSPARAM_SPCONFIG] =
            (uint8_t)((sp[SYSPARAM_SPCONFIG] & ~SPCONFIG_PORTB_MASK) | (atalk ? SPCONFIG_USE_ATALK : 0));
    sp[SYSPARAM_SPVOLCTL] &= (uint8_t)~SPVOLCTL_TRACKING_MASK;
    sp[SYSPARAM_SPMISC2] &= (uint8_t)~SPMISC2_MOUSE_SCALING;
    memcpy(img + SYSPARAM_PHYS_HI, sp, 16);
    memcpy(img + SYSPARAM_PHYS_LO, sp + 16, 4);
}

void mac_seed_xpram_sysparam(uint8_t xpram[256], const struct config *cfg, const pram_defaults_t *pram) {
    if (pram && pram->sysparam)
        sysparam_image(xpram, pram->sysparam, appletalk_choice(cfg));
}

const storage_bus_decl_t *mac_seed_startup_bus(const struct config *cfg, int *unit) {
    const machine_startup_t *s = &cfg->build_opts.startup;
    if (!cfg->build_opts.storage_given || s->none || !s->bay[0])
        return NULL;
    int u = 0;
    const storage_bus_decl_t *b = machine_storage_bay_find(cfg->machine, s->bay, &u);
    if (unit)
        *unit = u;
    return b;
}

int mac_seed_startup_scsi_id(const struct config *cfg) {
    if (!cfg->build_opts.storage_given)
        return SEED_STARTUP_UNSET;
    int unit = 0;
    const storage_bus_decl_t *bus = mac_seed_startup_bus(cfg, &unit);
    // The record names a SCSI ID on the profile's first bus
    if (!bus || bus != cfg->machine->storage)
        return SEED_STARTUP_NONE;
    return unit;
}

void mac_seed_of_nvram(uint8_t *nv, const struct config *cfg, const of_nvram_defaults_t *d) {
    mac_seed_xpram_sysparam(nv + OF_NVRAM_XPRAM, cfg, d->pram); // SysParam into XPRAM
    int id = mac_seed_startup_scsi_id(cfg);
    if (id != SEED_STARTUP_UNSET) // the configuration names a startup device (or none)
        of_nvram_set_startup_scsi(nv, id, d);
}

void mac_seed_of_config_vars(uint8_t *nv, const struct config *cfg) {
    const char *bad = NULL;
    const char *err = of_nvram_setenv_packed(nv, cfg->build_opts.n_of_vars, cfg->build_opts.of_vars, &bad);
    if (err)
        LOG(0, "configuration nvram %s: %s", bad, err);
}

// Start Manager record (PRAMInitTbl, pram.md §4.2): $77 the default OS, $78-$7B
// the default startup device as the SCSI driver refnum -(33 + id).
#define PRAM_DEFAULT_OS   0x77u
#define PRAM_BOOT_REFNUM  0x78u
#define PRAM_OS_MACINTOSH 0x01u

void mac_seed_rtc_pram(struct config *cfg) {
    rtc_t *rtc = machine_find_role("rtc", 0); // the machine's clock chip, wherever its board puts it
    if (!rtc)
        return;
    const pram_defaults_t *pd = cfg->machine->pram;
    if (pd && pd->sysparam) {
        uint8_t img[256];
        for (int i = 0; i < 256; i++)
            img[i] = rtc_pram_read(rtc, (uint8_t)i);
        sysparam_image(img, pd->sysparam, appletalk_choice(cfg));
        for (unsigned i = 0; i < 16; i++)
            rtc_pram_write(rtc, (uint8_t)(SYSPARAM_PHYS_HI + i), img[SYSPARAM_PHYS_HI + i]);
        for (unsigned i = 0; i < 4; i++)
            rtc_pram_write(rtc, (uint8_t)(SYSPARAM_PHYS_LO + i), img[SYSPARAM_PHYS_LO + i]);
    }
    // The addressing mode: MMFlags bit 0, as the Memory control panel saves
    // it.  32-bit writes what a System booted that way leaves ($05), so
    // 7.6 and later find it set and do not rewrite it and restart.
    const char *addressing = machine_build_opts_option(&cfg->build_opts, "addressing");
    if (addressing) {
        uint8_t mm = rtc_pram_read(rtc, PRAM_MMFLAGS);
        if (strcmp(addressing, "32") == 0)
            mm |= PRAM_MMFLAGS_32BIT_BOOTED;
        else
            mm &= (uint8_t)~PRAM_MMFLAGS_32BIT;
        rtc_pram_write(rtc, PRAM_MMFLAGS, mm);
    }
    // The built-in video's startup video mode, and each NuBus card's: the
    // slot PRAM record the Monitors control panel would have saved (the
    // profile and the card know the format).
    const machine_build_opts_t *o = &cfg->build_opts;
    if (o->builtin_startup.slot >= 0x9 && o->builtin_startup.slot <= 0xE)
        for (int i = 0; i < 8; i++)
            rtc_pram_write(rtc, (uint8_t)(SLOT_PRAM_BASE + (o->builtin_startup.slot - 0x9) * 8 + i),
                           o->builtin_startup.record[i]);
    for (int slot = 0x9; slot <= 0xE; slot++) {
        uint8_t rec[8];
        if (!nubus_startup_record(cfg, slot, rec))
            continue;
        for (int i = 0; i < 8; i++)
            rtc_pram_write(rtc, (uint8_t)(SLOT_PRAM_BASE + (slot - 0x9) * 8 + i), rec[i]);
    }
    // A ROM with no Start Manager table (the Plus's) has no record to seed.
    if (pd && !pd->startmgr)
        return;
    int id = mac_seed_startup_scsi_id(cfg);
    if (id == SEED_STARTUP_UNSET)
        return;
    // "No default": the refnum of no driver, which the Start Manager answers
    // by searching every drive.
    uint32_t refnum = id >= 0 ? (uint32_t)(-33 - id) : 0u;
    rtc_pram_write(rtc, PRAM_DEFAULT_OS, PRAM_OS_MACINTOSH);
    for (int i = 0; i < 4; i++)
        rtc_pram_write(rtc, (uint8_t)(PRAM_BOOT_REFNUM + i), (uint8_t)(refnum >> (24 - 8 * i)));
}
