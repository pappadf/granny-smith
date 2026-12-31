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
#include "scheduler.h"
#include "system_internal.h"

#include <stdlib.h>
#include <string.h>

LOG_USE_CLASS(machine);

// SysParam, the original 20-byte parameter RAM, as the extended RTC (and an
// XPRAM image) holds it: logical bytes $00-$0F at $10-$1F, $10-$13 at
// $08-$0B (the RTC's two command groups).  The seed writes the bytes the
// machine's own ROM's PRAMInit writes into an invalid store (its
// pram_defaults_t, measured per ROM), with two departures: byte $03, the
// serial-port use, the one record a configuration chooses; and the mouse
// tracking, which the seed always sets to "Very Slow" (below).  Writing the
// whole block valid is what keeps PRAMInit from overwriting them.

// Serial-port use: what the printer port (port B) is in use by.  A port in use
// by nothing (0) is one System 7 turns AppleTalk on for as it starts, so
// AppleTalk inactive is what the Chooser's Inactive writes: a serial driver.
#define SPCONFIG_PORTB_MASK 0x0Fu
#define SPCONFIG_USE_ATALK  0x01u
#define SPCONFIG_USE_ASYNC  0x02u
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

// What appletalk_choice returns when the configuration has no AppleTalk option.
#define APPLETALK_CHOICE_NONE (-1)

// The configuration's AppleTalk choice, or APPLETALK_CHOICE_NONE when it has no such option.
static int appletalk_choice(const machine_desc_t *d) {
    const char *v = machine_desc_option(d, "appletalk");
    if (!v)
        return APPLETALK_CHOICE_NONE;
    return strcmp(v, "active") == 0;
}

// The SysParam block, into a 256-byte image: the ROM's own bytes with the
// slow mouse tracking and, when the configuration has one (`atalk` >= 0),
// the AppleTalk choice.
static void sysparam_image(uint8_t img[256], const uint8_t sysparam[20], int atalk) {
    uint8_t sp[20];
    memcpy(sp, sysparam, sizeof(sp));
    if (atalk >= 0)
        sp[SYSPARAM_SPCONFIG] = (uint8_t)((sp[SYSPARAM_SPCONFIG] & ~SPCONFIG_PORTB_MASK) |
                                          (atalk ? SPCONFIG_USE_ATALK : SPCONFIG_USE_ASYNC));
    sp[SYSPARAM_SPVOLCTL] &= (uint8_t)~SPVOLCTL_TRACKING_MASK;
    sp[SYSPARAM_SPMISC2] &= (uint8_t)~SPMISC2_MOUSE_SCALING;
    memcpy(img + SYSPARAM_PHYS_HI, sp, 16);
    memcpy(img + SYSPARAM_PHYS_LO, sp + 16, 4);
}

void mac_seed_xpram_sysparam(uint8_t xpram[256], const machine_desc_t *d, const pram_defaults_t *pram) {
    if (pram && pram->sysparam)
        sysparam_image(xpram, pram->sysparam, appletalk_choice(d));
}

const storage_bus_decl_t *mac_seed_startup_bus(const hw_profile_t *profile, const machine_desc_t *d, int *unit) {
    machine_startup_t s;
    if (!machine_desc_startup(d, &s) || s.none || !s.bay[0])
        return NULL;
    int u = 0;
    const storage_bus_decl_t *b = machine_storage_bay_find(profile, s.bay, &u);
    if (unit)
        *unit = u;
    return b;
}

int mac_seed_startup_scsi_id(const hw_profile_t *profile, const machine_desc_t *d) {
    machine_startup_t s;
    if (!machine_desc_startup(d, &s))
        return SEED_STARTUP_UNSET;
    int unit = 0;
    const storage_bus_decl_t *bus = mac_seed_startup_bus(profile, d, &unit);
    // The record names a SCSI ID on the profile's first bus
    if (!bus || bus != profile->storage)
        return SEED_STARTUP_NONE;
    return unit;
}

// The Start Manager's startup-drive wait ($01 bit 7 clear) follows the
// startup device's medium.  The RTC is built with the bit set (rtc.h
// PRAM_STARTMGR_NO_WAIT), so a machine with no disk does not wait 20 s for
// one.  But the IIx-family ROM (SE/30, IIx, IIcx) reads block 0 of each SCSI
// ID once, the power-on UNIT ATTENTION fails that read, and only the wait
// retries the internal disk: without it a bootable CD at a higher ID is
// queued first and boots instead of the disk "Start up from" names.
// So a medium put in the startup bay before the first instruction clears
// the bit, as a factory-fresh store has it -- the wait ends as soon as the
// disk's driver is in the drive queue, so it costs nothing then.  68k only:
// the PDM Power Macs' poll cannot succeed (rtc.md, "PRAM at construction"), and the Open
// Firmware machines keep the startup device in NVRAM.  After the machine
// has run, the store is the guest's.
void machine_startup_medium_inserted(config_t *cfg, const char *bay, struct image *img) {
    machine_startup_t s;
    if (!cfg || !cfg->machine || !cfg->desc || !cfg->scheduler || !bay)
        return;
    if (scheduler_cpu_cycles(cfg->scheduler) != 0)
        return; // the machine has run: PRAM is the guest's
    if (!machine_desc_startup(cfg->desc, &s) || s.none || strcmp(s.bay, bay) != 0)
        return; // not the startup device's bay
    if (cfg->machine->startup_medium)
        cfg->machine->startup_medium(cfg, img, s.partition);
    const pram_defaults_t *pd = cfg->machine->pram;
    if (!cfg->cpu || !pd || !pd->startmgr || mac_seed_startup_scsi_id(cfg->machine, cfg->desc) < 0)
        return; // not a 68k machine, or no Start Manager record naming a SCSI ID
    struct object *node = machine_find_role_node("rtc", 0);
    rtc_t *rtc = node && object_class(node) == &rtc_class ? machine_find_role("rtc", 0) : NULL;
    if (!rtc)
        return;
    uint8_t wait = rtc_pram_read(rtc, PRAM_STARTMGR_WAIT);
    if (wait & PRAM_STARTMGR_NO_WAIT)
        rtc_pram_write(rtc, PRAM_STARTMGR_WAIT, (uint8_t)(wait & ~PRAM_STARTMGR_NO_WAIT));
}

void mac_seed_of_nvram(uint8_t *nv, const hw_profile_t *profile, const machine_desc_t *desc,
                       const of_nvram_defaults_t *d) {
    mac_seed_xpram_sysparam(nv + OF_NVRAM_XPRAM, desc, d->pram); // SysParam into XPRAM
    int id = mac_seed_startup_scsi_id(profile, desc);
    if (id != SEED_STARTUP_UNSET) // the configuration names a startup device (or none)
        of_nvram_set_startup_scsi(nv, id, d);
}

void mac_seed_of_config_vars(uint8_t *nv, const machine_desc_t *d) {
    const char *bad = NULL;
    char *packed = malloc(MACHINE_OF_VARS_BYTES);
    if (!packed)
        return;
    int n = machine_desc_of_vars(d, packed, MACHINE_OF_VARS_BYTES);
    const char *err = of_nvram_setenv_packed(nv, n, packed, &bad);
    free(packed);
    if (err)
        LOG(0, "configuration nvram %s: %s", bad, err);
}

// Start Manager record (PRAMInitTbl, mac-pram.md §4.2): $77 the default OS, $78-$7B
// the default startup device as the SCSI driver refnum -(33 + id).
#define PRAM_DEFAULT_OS   0x77u
#define PRAM_BOOT_REFNUM  0x78u
#define PRAM_OS_MACINTOSH 0x01u

// One byte of the seed set outright.
static void seed_byte(rtc_pram_seed_t *seed, unsigned addr, uint8_t value) {
    seed->keep[addr & 0xFFu] = 0;
    seed->set[addr & 0xFFu] = value;
}

void mac_pram_seed(const hw_profile_t *profile, const machine_desc_t *d, const machine_slots_t *slots,
                   rtc_pram_seed_t *seed) {
    memset(seed->keep, 0xFF, sizeof seed->keep);
    memset(seed->set, 0, sizeof seed->set);
    const pram_defaults_t *pd = profile->pram;
    if (pd && pd->sysparam) {
        uint8_t img[256] = {0};
        sysparam_image(img, pd->sysparam, appletalk_choice(d));
        for (unsigned i = 0; i < 16; i++)
            seed_byte(seed, SYSPARAM_PHYS_HI + i, img[SYSPARAM_PHYS_HI + i]);
        for (unsigned i = 0; i < 4; i++)
            seed_byte(seed, SYSPARAM_PHYS_LO + i, img[SYSPARAM_PHYS_LO + i]);
    }
    // The addressing mode: MMFlags bit 0, as the Memory control panel saves
    // it.  32-bit writes what a System booted that way leaves ($05), so
    // 7.6 and later find it set and do not rewrite it and restart.
    const char *addressing = machine_desc_option(d, "addressing");
    if (addressing) {
        if (strcmp(addressing, "32") == 0)
            seed->set[PRAM_MMFLAGS] |= PRAM_MMFLAGS_32BIT_BOOTED;
        else
            seed->keep[PRAM_MMFLAGS] &= (uint8_t)~PRAM_MMFLAGS_32BIT;
    }
    // The built-in video's startup video mode, and each NuBus card's: the
    // slot PRAM record the Monitors control panel would have saved (the
    // profile and the card know the format), from the seats the slots are
    // built with.
    int bslot = 0;
    uint8_t brec[8];
    if (machine_desc_builtin_startup(d, &bslot, brec) && bslot >= 0x9 && bslot <= 0xE)
        for (int i = 0; i < 8; i++)
            seed_byte(seed, SLOT_PRAM_BASE + (unsigned)(bslot - 0x9) * 8u + (unsigned)i, brec[i]);
    nubus_slot_plan_t plan[16]; // slots $0..$F
    int n = profile->nubus_slots ? nubus_plan_slots(profile->nubus_slots, slots, plan, 16) : 0;
    for (int slot = 0x9; slot <= 0xE; slot++) {
        for (int k = 0; k < n; k++) {
            const nubus_slot_plan_t *pl = &plan[k];
            uint8_t rec[8];
            if (pl->decl->slot != slot || !pl->kind || !pl->kind->startup_record ||
                strcmp(pl->seat.monitor, "none") == 0 || !pl->kind->startup_record(&pl->seat, rec))
                continue;
            for (int i = 0; i < 8; i++)
                seed_byte(seed, SLOT_PRAM_BASE + (unsigned)(slot - 0x9) * 8u + (unsigned)i, rec[i]);
        }
    }
    // The record names a device on the profile's first bus.  A profile
    // whose bus cannot hold the startup device (the Plus) has no record to
    // seed; one that can has it, whether or not its ROM also writes a Start
    // Manager default table (the SE, SE FDHD and Classic keep the record but
    // share the Plus's defaults).
    bool startup_bus = profile->storage && profile->storage[0].path && profile->storage[0].startup_ok;
    if (pd && !pd->startmgr && !startup_bus)
        return;
    int id = mac_seed_startup_scsi_id(profile, d);
    if (id == SEED_STARTUP_UNSET)
        return;
    // "No default": the refnum of no driver, which the Start Manager answers
    // by searching every drive.
    uint32_t refnum = id >= 0 ? (uint32_t)(-33 - id) : 0u;
    seed_byte(seed, PRAM_DEFAULT_OS, PRAM_OS_MACINTOSH);
    for (int i = 0; i < 4; i++)
        seed_byte(seed, PRAM_BOOT_REFNUM + (unsigned)i, (uint8_t)(refnum >> (24 - 8 * i)));
}
