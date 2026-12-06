// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// m68k_board_overlay.c
// The ROM-at-zero overlay of the 68000/030/040 boards, with its policies.
// See m68k_board_overlay.h.

#include "m68k_board_overlay.h"

#include "cpu.h"
#include "log.h"
#include "mmu.h" // tlb_track_page
#include "page_fill.h"
#include "system.h"
#include "system_internal.h"

LOG_USE_CATEGORY_NAME("board");

// Base of the ROM image inside the RAM+ROM allocation.
static uint8_t *overlay_rom_data(const m68k_board_overlay_t *ov) {
    return ram_native_pointer(ov->cfg->memory_map, ov->cfg->ram_size);
}

// Both line-following policies: no trigger device, no aperture to fill
static bool overlay_follows_line(const m68k_board_overlay_t *ov) {
    return ov->policy != M68K_BOARD_OVERLAY_DROP_ON_ACCESS;
}

// FOLLOW_READS: point one page's READ side at `host`; the write side is left
// alone, so with the overlay on a write to low memory still lands in RAM (the
// decoder steers reads only, as on the II-family GLUE).
static void overlay_map_read_page(uint32_t p, uint8_t *host) {
    const page_entry_t *pe = memory_phys_page(p);
    if (!pe)
        return;
    uintptr_t adjusted = MEM_RAM_ENTRY((uintptr_t)host - ((uintptr_t)p << MEM_PAGE_SHIFT));
    // A split page: reads from the ROM, writes to what the page wrote before
    // (the RAM beneath) -- never into the ROM image.
    memory_page_set_split(p, host, pe->host_wr);
    if (g_supervisor_read)
        g_supervisor_read[p] = adjusted;
    if (g_user_read)
        g_user_read[p] = adjusted;
    tlb_track_page(p); // on the tracker like every fast-path entry (page_fill_68k)
    memory_logpoint_guard_page(p);
}

// Direct ROM pages over [base, end), the image mirrored from base.
static void overlay_fill_window(const m68k_board_overlay_t *ov, uint32_t base, uint32_t end) {
    uint32_t rom_pages = ov->cfg->machine->rom_size >> MEM_PAGE_SHIFT;
    uint8_t *rom_data = overlay_rom_data(ov);
    uint32_t start_page = base >> MEM_PAGE_SHIFT;
    uint32_t end_page = end >> MEM_PAGE_SHIFT;
    for (uint32_t p = start_page; p < end_page && p < g_page_count; p++)
        page_fill_68k(p, rom_data + (((p - start_page) % rom_pages) << MEM_PAGE_SHIFT), false);
}

// Route [base, end) through the trigger device, offsets relative to base.
static void overlay_route_window(m68k_board_overlay_t *ov, uint32_t base, uint32_t end) {
    uint32_t start_page = base >> MEM_PAGE_SHIFT;
    uint32_t end_page = end >> MEM_PAGE_SHIFT;
    for (uint32_t p = start_page; p < end_page && p < g_page_count; p++)
        page_route_device(p, &ov->iface, ov, base);
}

// Point the aperture(s) at direct ROM pages, mirroring the image across each.
void m68k_board_overlay_fill_aperture(const m68k_board_overlay_t *ov) {
    overlay_fill_window(ov, ov->rom_base, ov->rom_end);
    if (ov->rom_end2 > ov->rom_base2)
        overlay_fill_window(ov, ov->rom_base2, ov->rom_end2);
}

// A claimed overlay's pages changed with `armed`: report it for every range
// it claims.
static void overlay_decode_changed(m68k_board_overlay_t *ov) {
    memory_decode_changed(ov->cfg->memory_map, 0, ov->cfg->machine->rom_size);
    if (ov->rom_end > ov->rom_base)
        memory_decode_changed(ov->cfg->memory_map, ov->rom_base, ov->rom_end - ov->rom_base);
    if (ov->rom_end2 > ov->rom_base2)
        memory_decode_changed(ov->cfg->memory_map, ov->rom_base2, ov->rom_end2 - ov->rom_base2);
}

// A load of the owner's block: the overlay is as saved.  A claimed overlay
// decodes through its claims, so its pages are marked stale and nothing else
// runs (no change hook: what the board derives from the overlay is in its
// own block).  An unclaimed one still pushes pages, by arm or drop.
void m68k_board_overlay_loaded(m68k_board_overlay_t *ov, bool armed) {
    if (!ov->claimed) {
        if (armed)
            m68k_board_overlay_arm(ov);
        else
            m68k_board_overlay_drop(ov);
        return;
    }
    ov->armed = armed;
    overlay_decode_changed(ov);
}

// RAM at zero, aperture direct.  Idempotent.
void m68k_board_overlay_drop(m68k_board_overlay_t *ov) {
    if (!ov->armed)
        return;
    ov->armed = false;
    if (ov->claimed) {
        LOG(2, "%s overlay off: RAM at $00000000 (pc=%08X)", ov->name, cpu_get_pc(ov->cfg->cpu));
        overlay_decode_changed(ov);
        if (ov->on_change)
            ov->on_change(ov->cfg, false);
        return;
    }
    if (overlay_follows_line(ov)) {
        LOG(2, "%s overlay off: RAM at $00000000 (pc=%08X)", ov->name, cpu_get_pc(ov->cfg->cpu));
        ov->map_ram(ov->cfg);
    } else {
        LOG(1, "%s overlay drop: RAM at $00000000, ROM direct in aperture (pc=%08X)", ov->name,
            cpu_get_pc(ov->cfg->cpu));
        ov->map_ram(ov->cfg);
        m68k_board_overlay_fill_aperture(ov);
    }
    if (ov->on_change)
        ov->on_change(ov->cfg, false);
}

void m68k_board_overlay_set_line(m68k_board_overlay_t *ov, bool on) {
    if (ov->armed == on)
        return;
    if (on)
        m68k_board_overlay_arm(ov);
    else
        m68k_board_overlay_drop(ov);
}

// ROM readable at zero; aperture pages routed to the trigger device.
void m68k_board_overlay_arm(m68k_board_overlay_t *ov) {
    uint32_t rom_pages = ov->cfg->machine->rom_size >> MEM_PAGE_SHIFT;
    uint8_t *rom_data = overlay_rom_data(ov);

    ov->armed = true;
    if (ov->claimed) {
        overlay_decode_changed(ov);
        if (ov->on_change)
            ov->on_change(ov->cfg, true);
        return;
    }

    // ROM mapped read-only at zero -- or, steering reads only, ROM read and
    // RAM written.
    for (uint32_t p = 0; p < rom_pages && p < g_page_count; p++) {
        if (ov->policy == M68K_BOARD_OVERLAY_FOLLOW_READS)
            overlay_map_read_page(p, rom_data + (p << MEM_PAGE_SHIFT));
        else
            page_fill_68k(p, rom_data + (p << MEM_PAGE_SHIFT), false);
    }

    // A line-following overlay has no trigger: the ROM window stays direct.
    // Otherwise route the aperture(s) through the trigger device:
    // memory_map_add did the page plumbing once, and later arms re-point the
    // pages by hand.
    if (!overlay_follows_line(ov)) {
        overlay_route_window(ov, ov->rom_base, ov->rom_end);
        if (ov->rom_end2 > ov->rom_base2)
            overlay_route_window(ov, ov->rom_base2, ov->rom_end2);
    }
    if (ov->on_change)
        ov->on_change(ov->cfg, true);
}

// Trigger-device handlers: any access drops the overlay and completes from the
// ROM image.  `offset` is relative to the aperture base.
static inline uint8_t *overlay_rom_ptr(const m68k_board_overlay_t *ov, uint32_t offset) {
    return overlay_rom_data(ov) + (offset % ov->cfg->machine->rom_size);
}

static uint8_t overlay_read8(void *ctx, uint32_t offset) {
    m68k_board_overlay_t *ov = (m68k_board_overlay_t *)ctx;
    m68k_board_overlay_drop(ov);
    return overlay_rom_ptr(ov, offset)[0];
}

// An inspection reads the ROM byte without throwing the switch.
static uint8_t overlay_peek8(void *ctx, uint32_t offset) {
    return overlay_rom_ptr((m68k_board_overlay_t *)ctx, offset)[0]; // wider peeks compose
}

// Composed from byte reads so every byte wraps within the mirror
// independently.  Indexing p[1..3] off a single wrapped base instead would
// read past the end of the RAM+ROM allocation when the base landed on the last
// bytes of a mirror period -- the ROM sits at the top of that one calloc.
//
// That was not reachable: the memory dispatcher only calls a device's 16/32-bit
// handler when (addr & MEM_PAGE_MASK) <= MEM_PAGE_SIZE - 2/-4 and splits anything
// closer to a page end, and rom_size is a multiple of the 4 KiB page size, so
// "within 3 bytes of a mirror top" is always also "within 3 bytes of a page
// end".  Confirmed under ASAN: a long read at the top of a q700 mirror reaches
// this handler only after being decomposed.  But that safety lives in another
// file and depends on an unstated size relationship, so it is made local here.
// (the drop is idempotent, so the repeated call costs nothing.)
static uint16_t overlay_read16(void *ctx, uint32_t offset) {
    return (uint16_t)((overlay_read8(ctx, offset) << 8) | overlay_read8(ctx, offset + 1));
}

static uint32_t overlay_read32(void *ctx, uint32_t offset) {
    return ((uint32_t)overlay_read16(ctx, offset) << 16) | overlay_read16(ctx, offset + 2);
}

static void overlay_write8(void *ctx, uint32_t offset, uint8_t value) {
    (void)value;
    m68k_board_overlay_drop((m68k_board_overlay_t *)ctx); // a write also triggers the switch
    LOG(2, "ROM aperture write $%X ignored", offset);
}

static void overlay_write16(void *ctx, uint32_t offset, uint16_t value) {
    overlay_write8(ctx, offset, (uint8_t)value);
}

static void overlay_write32(void *ctx, uint32_t offset, uint32_t value) {
    overlay_write8(ctx, offset, (uint8_t)value);
}

// Fill in `ov` and its trigger interface.  Does not arm.
void m68k_board_overlay_init(m68k_board_overlay_t *ov, struct config *cfg, uint32_t rom_base, uint32_t rom_end,
                             void (*map_ram)(struct config *cfg), const char *name) {
    ov->cfg = cfg;
    ov->rom_base = rom_base;
    ov->rom_end = rom_end;
    ov->rom_base2 = 0;
    ov->rom_end2 = 0;
    ov->map_ram = map_ram;
    ov->on_change = NULL;
    ov->name = name;
    ov->policy = M68K_BOARD_OVERLAY_DROP_ON_ACCESS;
    ov->armed = false;
    ov->claimed = false;
    ov->iface.read_uint8 = overlay_read8;
    ov->iface.read_uint16 = overlay_read16;
    ov->iface.read_uint32 = overlay_read32;
    ov->iface.peek_uint8 = overlay_peek8;
    ov->iface.peek_uint16 = NULL;
    ov->iface.peek_uint32 = NULL;
    ov->iface.write_uint8 = overlay_write8;
    ov->iface.write_uint16 = overlay_write16;
    ov->iface.write_uint32 = overlay_write32;
}

// RAM back at zero: the identity map of the pages the overlay covered (ROM
// size from zero), wrapped into the installed RAM -- a no-op on every board
// whose RAM is at least its ROM's size, and the 64 KB-ROM 128K's or a 2.5 MB
// board's RAM images stay right regardless.
void m68k_board_overlay_map_ram_identity(struct config *cfg) {
    uint32_t rom_pages = cfg->machine->rom_size >> MEM_PAGE_SHIFT;
    uint8_t *ram_base = ram_native_pointer(cfg->memory_map, 0);
    for (uint32_t p = 0; p < rom_pages && p < g_page_count; p++)
        page_fill_68k(p, ram_base + ((p << MEM_PAGE_SHIFT) % cfg->ram_size), true);
}

// The same for FOLLOW_READS: the read sides only.
static void overlay_map_ram_identity_reads(struct config *cfg) {
    uint32_t rom_pages = cfg->machine->rom_size >> MEM_PAGE_SHIFT;
    uint8_t *ram_base = ram_native_pointer(cfg->memory_map, 0);
    for (uint32_t p = 0; p < rom_pages; p++)
        overlay_map_read_page(p, ram_base + ((p << MEM_PAGE_SHIFT) % cfg->ram_size));
}

void m68k_board_overlay_init_line(m68k_board_overlay_t *ov, struct config *cfg, const char *name) {
    // No aperture: rom_base/rom_end stay 0 and the trigger interface unused
    m68k_board_overlay_init(ov, cfg, 0, 0, m68k_board_overlay_map_ram_identity, name);
    ov->policy = M68K_BOARD_OVERLAY_FOLLOW_LINE;
}

void m68k_board_overlay_init_line_reads(m68k_board_overlay_t *ov, struct config *cfg, const char *name,
                                        void (*on_change)(struct config *cfg, bool armed)) {
    m68k_board_overlay_init(ov, cfg, 0, 0, overlay_map_ram_identity_reads, name);
    ov->policy = M68K_BOARD_OVERLAY_FOLLOW_READS;
    ov->on_change = on_change;
}

void m68k_board_overlay_set_alias(m68k_board_overlay_t *ov, uint32_t base2, uint32_t end2) {
    ov->rom_base2 = base2;
    ov->rom_end2 = end2;
}

// The overlay's pages at zero: the ROM while armed (writes dropped, or left
// to the RAM claim beneath when only reads are steered); declined once
// dropped.
static void overlay_resolve_low(void *owner, uint32_t page, decode_side_t *rd, decode_side_t *wr) {
    m68k_board_overlay_t *ov = owner;
    if (!ov->armed)
        return;
    uint32_t rom_pages = ov->cfg->machine->rom_size >> MEM_PAGE_SHIFT;
    *rd = (decode_side_t){.kind = DECODE_HOST, .host = overlay_rom_data(ov) + ((page % rom_pages) << MEM_PAGE_SHIFT)};
    if (ov->policy != M68K_BOARD_OVERLAY_FOLLOW_READS)
        *wr = (decode_side_t){.kind = DECODE_EMPTY};
}

// One aperture's page: the trigger device while armed; the ROM mirrored
// across the aperture from `base` once dropped.
static void overlay_resolve_window(m68k_board_overlay_t *ov, uint32_t base, uint32_t page, decode_side_t *rd,
                                   decode_side_t *wr) {
    if (ov->armed) {
        *rd = *wr = (decode_side_t){.kind = DECODE_DEVICE, .dev = &ov->iface, .dev_context = ov, .base_addr = base};
        return;
    }
    uint32_t rom_pages = ov->cfg->machine->rom_size >> MEM_PAGE_SHIFT;
    uint32_t off = (page - (base >> MEM_PAGE_SHIFT)) % rom_pages;
    *rd = (decode_side_t){.kind = DECODE_HOST, .host = overlay_rom_data(ov) + (off << MEM_PAGE_SHIFT)};
    *wr = (decode_side_t){.kind = DECODE_EMPTY};
}

// The aperture and its alias
static void overlay_resolve_aperture(void *owner, uint32_t page, decode_side_t *rd, decode_side_t *wr) {
    m68k_board_overlay_t *ov = owner;
    overlay_resolve_window(ov, ov->rom_base, page, rd, wr);
}
static void overlay_resolve_alias(void *owner, uint32_t page, decode_side_t *rd, decode_side_t *wr) {
    m68k_board_overlay_t *ov = owner;
    overlay_resolve_window(ov, ov->rom_base2, page, rd, wr);
}

void m68k_board_overlay_claim(m68k_board_overlay_t *ov) {
    memory_map_t *map = ov->cfg->memory_map;
    ov->claimed = true;
    memory_claim(map, &(decode_claim_t){.owner = ov,
                                        .base = 0,
                                        .size = ov->cfg->machine->rom_size,
                                        .level = 2,
                                        .resolve = overlay_resolve_low,
                                        .name = "ROM overlay"});
    if (ov->policy == M68K_BOARD_OVERLAY_DROP_ON_ACCESS && ov->rom_end > ov->rom_base)
        memory_claim(map, &(decode_claim_t){.owner = ov,
                                            .base = ov->rom_base,
                                            .size = ov->rom_end - ov->rom_base,
                                            .level = 2,
                                            .resolve = overlay_resolve_aperture,
                                            .name = "ROM overlay aperture"});
    if (ov->policy == M68K_BOARD_OVERLAY_DROP_ON_ACCESS && ov->rom_end2 > ov->rom_base2)
        memory_claim(map, &(decode_claim_t){.owner = ov,
                                            .base = ov->rom_base2,
                                            .size = ov->rom_end2 - ov->rom_base2,
                                            .level = 2,
                                            .resolve = overlay_resolve_alias,
                                            .name = "ROM overlay alias"});
}
