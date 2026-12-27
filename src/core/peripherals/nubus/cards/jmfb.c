// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// jmfb.c
// Apple Macintosh Display Card 8•24 (Rev B, ROM `341-0868`).  See jmfb.h
// for the contract.
//
// Implementation status (minimum-viable):
//   * The bus seats `mdc-8-24-revb-d1629664.vrom`; the card registers VRAM,
//     and the register window on the bus.
//   * I/O dispatcher in this file handles all four register blocks at
//     a single switch.  Modelled handlers cover the registers the
//     Monitors-control-panel boot path depends on; everything else is
//     accept-and-log so an OS write that should be a no-op doesn't
//     turn into a bus error.
//   * Sense lines satisfy the JMFB PrimaryInit read so the OS picks
//     up the user's `monitor=` choice.
//   * CLUT writes feed display.clut and set clut_dirty; depth changes
//     via CLUTPBCR feed display.format and set shape_dirty.
//   * Mode-table parsing inside `mdc-8-24-revb-d1629664.vrom` is left to the
//     System 7 driver — we present the bytes; it walks them.

#include "jmfb.h"

#include "jmfb_family.h"
#include "jmfb_kong_crt.h" // the Kong CRT response table (data + provenance)

#include "card.h"
#include "card_registry.h" // card_monitor_frame_ns, card_monitor_vtotal
#include "checkpoint.h"
#include "declrom.h"
#include "display.h"
#include "gsvrom.h"
#include "log.h"
#include "memory.h"
#include "nubus.h"
#include "system.h"
#include "system_internal.h"

#include <stddef.h> // offsetof — the checkpoint range
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

LOG_USE_SHARED(mdc);

// === Forward declarations ===================================================
//
// The monitor list `mdc_8_24_monitors` and the sense→monitor lookup
// live near the bottom of this file (next to the per-card kind
// descriptor that references the list); the JMFB factory body
// further up needs to reach them.  Forward declarations here let the
// factory call `monitor_for_sense` and read the resolved sense without
// reshuffling the file.
static const struct nubus_monitor *monitor_for_sense(uint8_t sense);

// The Standard RGB / 13" AppleColor's code ($6): the monitor a custom
// geometry rides (the card's own monitor arrives in its seat).
#define JMFB_SENSE_DEFAULT 0x6u

// === Per-card private state =================================================

// Field order IS the checkpoint format (the via_t / adb_t / asc_t idiom): every
// scalar the card must restore comes first, and the checkpoint is one range
// ending at `display`.  Add a scalar above that line and it is saved
// automatically; add a POINTER above it and a stale address is restored, which
// is why the pointers and the construction facts sit below with a marker.
typedef struct {
    rgba8_t clut[256];

    // RAMDAC sub-state for CLUT writes -- three sequential long writes to
    // CLUTDataReg load one palette entry, then the index auto-increments.
    // The driver uses one of two write protocols per monitor; see
    // clut_finalize_entry in jmfb_family.c.
    // The JMFB chip's own registers, modelled once for both cards that carry
    // it (jmfb_family.h).  Plain data, so it rides this struct's checkpointed
    // scalar range exactly as the loose fields it replaced did.
    jmfb_regs_t regs;

    // The Endeavor PLL block stays here: it is the one part of the chip the
    // two cards model different amounts of, so it is not shared.
    uint16_t endeavor_m;
    uint16_t endeavor_n;
    uint16_t endeavor_ext_clk;
    uint16_t endeavor_reserved;

    // --- Pointers and construction facts last; NOT part of the range above ---
    // `display` leads them because it embeds `bits`/`clut` pointers of its own;
    // its scalar head is checkpointed separately as a display_head_t.
    display_t display;
    jmfb_bind_t bind; // what `regs` acts on; rebuilt at init, never checkpointed
    nubus_card_t *card; // back-pointer for IRQ helpers
    uint8_t *vram; // 2 MB
    uint8_t *blank; // the power-on raster's black fill, shown while held blanked after /RESET
    uint32_t slot_base; // physical bus base (== nubus_slot_base(slot))
    uint16_t poweron_row_words; // RowWords at power-on: the sensed monitor's 1 bpp width (card_reset)
} jmfb_priv_t;

// The layout above is load-bearing.  If this fires, a member moved across the
// boundary: re-check what the checkpoint range now covers before updating it.
_Static_assert(offsetof(jmfb_priv_t, display) < offsetof(jmfb_priv_t, card),
               "jmfb checkpoint range must end before the pointer block");

// === Memory interface (register window I/O) =================================

// The Endeavor PLL block, this card's own (jmfb_family.h): the bind's hooks.
// Its registers are 16-bit-in-32-bit-slot too -- the meaningful value lands at
// slot+2 when the driver writes them with `move.l`.
static void endeavor_write16(void *ctx, uint32_t off, uint16_t val) {
    jmfb_priv_t *p = ctx;
    switch (off) {
    case EndeavorM:
    case EndeavorN:
    case EndeavorExtClkSel:
    case EndeavorReserved:
        return; // high half of long write — bus discards
    case EndeavorM + 2:
        p->endeavor_m = val;
        break;
    case EndeavorN + 2:
        p->endeavor_n = val;
        break;
    case EndeavorExtClkSel + 2:
        p->endeavor_ext_clk = val;
        break;
    case EndeavorReserved + 2:
        p->endeavor_reserved = val;
        break;
    default:
        LOG_OBJ(p->card->object, 1, "JMFB: Endeavor block write at +%02x = %04x (unmodeled)", off, val);
        return;
    }
    LOG_OBJ(p->card->object, 4, "JMFB: Endeavor +%02x = %04x (accept-and-log)", off, val);
}

static uint16_t endeavor_read16(void *ctx, uint32_t off) {
    jmfb_priv_t *p = ctx;
    switch (off) {
    case EndeavorM:
    case EndeavorN:
    case EndeavorExtClkSel:
    case EndeavorReserved:
        return 0; // high half of long read — bus drives zero
    case EndeavorM + 2:
        return p->endeavor_m;
    case EndeavorN + 2:
        return p->endeavor_n;
    case EndeavorExtClkSel + 2:
        return p->endeavor_ext_clk;
    case EndeavorReserved + 2:
        return EndeavorID;
    default:
        LOG_OBJ(p->card->object, 1, "JMFB: Endeavor block read at +%02x (unmodeled)", off);
        return 0;
    }
}

// The register window: the shared chip's bus side (jmfb_bus_read/write), with
// the address relative to the block base.  A peek is an inspection
// (memory_interface_t.peek_*), which leaves the Stopwatch VBL toggle alone.
static uint8_t io_read8(void *dev, uint32_t addr) {
    jmfb_priv_t *p = dev;
    return (uint8_t)jmfb_bus_read(&p->regs, &p->bind, addr, 1, false);
}
static uint16_t io_read16(void *dev, uint32_t addr) {
    jmfb_priv_t *p = dev;
    return (uint16_t)jmfb_bus_read(&p->regs, &p->bind, addr, 2, false);
}
static uint32_t io_read32(void *dev, uint32_t addr) {
    jmfb_priv_t *p = dev;
    return jmfb_bus_read(&p->regs, &p->bind, addr, 4, false);
}
static uint8_t io_peek8(void *dev, uint32_t addr) {
    jmfb_priv_t *p = dev;
    return (uint8_t)jmfb_bus_read(&p->regs, &p->bind, addr, 1, true);
}
static uint16_t io_peek16(void *dev, uint32_t addr) {
    jmfb_priv_t *p = dev;
    return (uint16_t)jmfb_bus_read(&p->regs, &p->bind, addr, 2, true);
}
static uint32_t io_peek32(void *dev, uint32_t addr) {
    jmfb_priv_t *p = dev;
    return jmfb_bus_read(&p->regs, &p->bind, addr, 4, true);
}
static void io_write8(void *dev, uint32_t addr, uint8_t val) {
    jmfb_priv_t *p = dev;
    jmfb_bus_write(&p->regs, &p->bind, addr, val, 1);
}
static void io_write16(void *dev, uint32_t addr, uint16_t val) {
    jmfb_priv_t *p = dev;
    jmfb_bus_write(&p->regs, &p->bind, addr, val, 2);
}
static void io_write32(void *dev, uint32_t addr, uint32_t val) {
    jmfb_priv_t *p = dev;
    jmfb_bus_write(&p->regs, &p->bind, addr, val, 4);
}

static const memory_interface_t s_jmfb_mem_iface = {
    .read_uint8 = io_read8,
    .read_uint16 = io_read16,
    .read_uint32 = io_read32,
    .write_uint8 = io_write8,
    .write_uint16 = io_write16,
    .write_uint32 = io_write32,
    .peek_uint8 = io_peek8,
    .peek_uint16 = io_peek16,
    .peek_uint32 = io_peek32,
};

// === Card vtable ============================================================

// The substitute's monitors for a slot with a custom resolution: the card's
// list with the default monitor's (13" RGB, sense $6) geometry rewritten to
// it, in `scratch`; the rest stay so their sResources still exist (the sensed
// one wins at boot).  NULL when the slot runs no custom geometry -- Apple's
// ROM, or the substitute at the card's own modes.  *w / *h get the geometry.
static const nubus_monitor_t *custom_monitors(const slot_opts_t *opts, nubus_monitor_t *scratch, uint32_t *w,
                                              uint32_t *h) {
    uint32_t cw = 0, ch = 0, cd = 0;
    if (!opts->substitute || !opts->custom_mode[0] || !nubus_custom_mode_parse(opts->custom_mode, &cw, &ch, &cd, NULL))
        return NULL;
    size_t n = 0;
    for (const nubus_monitor_t *mm = mdc_8_24_kind.substitute_monitors; mm->id && n < NUBUS_SUBST_MONITORS_MAX - 1;
         mm++)
        scratch[n++] = *mm;
    for (size_t i = 0; i < n; i++) {
        if (scratch[i].sense_code == 0x6) {
            scratch[i].width = cw;
            scratch[i].height = ch;
        }
    }
    scratch[n] = (nubus_monitor_t){0};
    if (w)
        *w = cw;
    if (h)
        *h = ch;
    return scratch;
}

// The kind's substitute_monitors_for: the bus seats the substitute with the
// custom geometry (declrom_seat).
static const nubus_monitor_t *substitute_monitors_for(const slot_opts_t *opts, nubus_monitor_t *scratch) {
    return custom_monitors(opts, scratch, NULL, NULL);
}

// What the card answers in slot space (the slot holder maps it): VRAM
// (writable) and the declaration ROM (read-only) as host-backed regions, the
// register window through a memory_interface_t, and the 24-bit-mode VRAM
// mirror.
static void card_regions(nubus_card_t *card, nubus_regions_t *rs) {
    jmfb_priv_t *p = card->priv;
    // Host-backed regions: VRAM is writable;
    // the declaration ROM is read-only.  The register window goes
    // is a device region with a memory_interface_t since it needs
    // I/O dispatch on every access.
    nubus_region_host(rs, "jmfb_vram", p->vram, p->slot_base, JMFB_VRAM_SIZE, /*writable*/ true);
    nubus_region_host(rs, "jmfb_declrom", p->card->declrom, p->slot_base + JMFB_DECLROM_BUS_OFFSET,
                      JMFB_DECLROM_BUS_SIZE, /*writable*/ false);
    nubus_region_device(rs, p->slot_base + JMFB_BLOCK_OFFSET, JMFB_WINDOW_SIZE, "JMFB regs", &s_jmfb_mem_iface, p);

    // The frame buffer again in the card's 24-bit window, slot offset
    // $s00000 (nubus_minor_slot_base).  In 24-bit mode the Slot Manager gives
    // the driver the base $Fss00000, and the ROM's MMU setup sends
    // supervisor writes through it to NuBus unchanged, so QuickDraw's early
    // drawing lands at that slot offset until the base is rewritten to the
    // 32-bit form later in the boot.
    nubus_region_alias_sized(rs, nubus_minor_slot_base(card->slot), p->slot_base, NUBUS_MINOR_SLOT_SIZE);
}

static void reset_registers(jmfb_priv_t *p);

// The power-on picture: registers at PrimaryInit's starting point (1 bpp,
// the sensed monitor's raster), the /RESET blank buffer, a black cold-boot
// scanout, the CRT response and a grayscale starting CLUT.
static void init_power_on_state(jmfb_priv_t *p, const nubus_monitor_t *monitor, uint32_t mon_w, uint32_t mon_h,
                                bool substitute) {
    // Default register state from PrimaryInit's expected starting point.
    // The Apple Display Card 8•24 powers up at 1 bpp; PrimaryInit fills
    // VRAM with the canonical $AAAAAAAA / $55555555 gray pattern in that
    // mode, and the OS later switches depth via cscSetMode.  Defaulting
    // to 8 bpp here makes that gray fill render as black/white stripes.
    p->regs.csr = 0;
    p->regs.video_base = 0xA00 / 32; // driver convention: $A00 byte offset
    p->regs.row_words = mon_w / 32u; // 1bpp longs/row for the chosen monitor
    p->poweron_row_words = p->regs.row_words; // what a /RESET returns to

    p->regs.raster_h = mon_h;
    // The blank a /RESET scans out (card_reset): the power-on raster, 1 bpp.
    // Too small a buffer only shortens the blanked raster (display_set_scanout).
    p->bind.blank_size = (size_t)p->poweron_row_words * 4u * mon_h;
    p->bind.blank = p->blank = calloc(1, p->bind.blank_size);
    if (!p->blank)
        p->bind.blank_size = 0;
    p->display.format = PIXEL_1BPP_MSB;
    // Derive the descriptor from the registers just set, the same way every
    // later write does.  The old hard-coded `stride = 640/8` described a
    // 640-wide raster no matter which monitor was sensed, so on the 1152-wide
    // Kong the register said 36 row-words and the descriptor said 80 bytes
    // until the driver first wrote RowWords: the blank below covered 80x870
    // of a 144x870 raster (the rest stayed white at 1 bpp -- the exact cold
    // boot flash this blank exists to prevent) and every consumer sheared its
    // rows walking width=1152 over a stride-80 row.
    jmfb_apply_scanout(&p->regs, &p->bind);
    p->display.clut = p->clut;
    p->display.clut_len = 256;
    p->display.shape_dirty = true;
    p->display.clut_dirty = true;
    p->display.fb_dirty = true;
    // CRT response for the attached monitor — see display_t::crt_response.
    // NULL means "identity gamma", which is the right model for 12"/13"
    // RGB and Portrait B&W (their gamma tables are near-identity in our
    // CLUT trace, so a software display without monitor compensation
    // renders neutral grays correctly).  Kong's CRT amplified blue more
    // than R/G, so its non-NULL kong_crt_response table inverts Apple's
    // gamma pre-correction at display time.
    // The substitute ROM always uses identity response: the GS vROM ships
    // identity gamma for every monitor, so there is no Apple gamma
    // pre-correction to invert.  This is the ONLY place that distinction is
    // made -- both ROMs drive the same monitors (the substitute's table is
    // the same rows at the indexed depths), so the decision is the ROM's.
    p->display.crt_response = (!substitute && monitor) ? monitor->crt_response : NULL;
    p->display.response_dirty = true;

    // Initial CLUT — a simple grayscale ramp so the canvas isn't blank
    // before the OS programs a palette.  The driver's first cscSetEntries
    // will overwrite this.
    display_seed_gray_ramp(p->clut);
}

static int card_init(nubus_card_t *card, config_t *cfg, const slot_opts_t *opts) {
    (void)cfg;
    // The monitor on the card's connector: its seat's sense (from the
    // document on a boot, from the bus's block on a restore).
    uint8_t sense = opts->sense;
    bool substitute = opts->substitute;
    jmfb_priv_t *p = calloc(1, sizeof(*p));
    if (!p)
        return -1;
    p->card = card;
    p->slot_base = nubus_slot_base(card->slot);
    // VBL IRQ starts masked — bit 1 is active-high disable.  Mac OS's
    // InstallSlotInterrupt clears it once the SlotIQE is installed.
    p->regs.sw_ic = JMFB_SWIC_VINT_DISABLE;

    p->vram = calloc(1, JMFB_VRAM_SIZE);
    if (!p->vram) {
        free(p);
        return -1;
    }

    // Bind the shared chip model to what THIS card's registers act on.  The
    // 8*24 scans its own VRAM; the GC's copy of the same chip addresses a
    // different store, which is the whole reason the bindings are separate
    // from the register state (jmfb_family.h).
    p->bind = (jmfb_bind_t){.display = &p->display,
                            .store = p->vram,
                            .store_size = JMFB_VRAM_SIZE,
                            .clut = p->clut,
                            .card = card,
                            .tag = "JMFB",
                            .endeavor_read16 = endeavor_read16,
                            .endeavor_write16 = endeavor_write16,
                            .endeavor_ctx = p};

    // A custom resolution overrides the default monitor's geometry: the card
    // senses its default 13" RGB monitor, but that monitor's video sResource
    // -- seated by the bus from the same list (substitute_monitors_for) -- and
    // the HLE display carry the WxHxD the document asked for (checked against
    // this card by jmfb_custom_mode_fits before the boot began).
    nubus_monitor_t scratch[NUBUS_SUBST_MONITORS_MAX];
    uint32_t custom_w = 0, custom_h = 0;
    bool custom_active = custom_monitors(opts, scratch, &custom_w, &custom_h) != NULL;

    // A validated custom resolution overrode the default monitor above, so
    // the card senses that monitor, the 13" RGB ($6); the seeding step saves
    // its sister ($A6) at the requested depth (jmfb_startup_record).
    if (custom_active)
        sense = JMFB_SENSE_DEFAULT;
    p->regs.sense_code = sense;

    const nubus_monitor_t *monitor = monitor_for_sense(p->regs.sense_code);
    p->bind.vtotal = card_monitor_vtotal(monitor);
    uint32_t mon_w = monitor ? monitor->width : 640;
    uint32_t mon_h = monitor ? monitor->height : 480;
    // The custom resolution rides the sensed default monitor's slot, so
    // the HLE display geometry follows the override, not the stock 13".
    if (custom_active) {
        mon_w = custom_w;
        mon_h = custom_h;
    }

    init_power_on_state(p, monitor, mon_w, mon_h, substitute);

    // A cold start is a power cycle (card_slots.c, card_slots_power_cycle): the
    // chip out of /RESET, sync off and the blank scanned, VRAM zero.  The
    // guest can read VRAM, so the two must leave the same bytes there.
    reset_registers(p);
    display_blank_raster(&p->display);

    card->priv = p;
    return 0;
}

static void card_teardown(nubus_card_t *card, config_t *cfg) {
    (void)cfg;
    jmfb_priv_t *p = card->priv;
    if (!p)
        return;
    free(p->vram);
    free(p->blank);
    free(p);
    card->priv = NULL;
}

// NuBus /RESET: the chip's registers back to the power-on state card_init
// gives them -- 1 bpp, the driver's $A00 base, the VBL interrupt masked --
// with the monitor still the one plugged in (the sense lines are a strap) and
// VRAM left alone, as on the 24AC and the 8*24 GC.  The controller comes out
// of /RESET with sync off, so the card scans out black -- not the old VRAM
// picture -- until the guest writes VideoBase (jmfb_family.c).  The card had
// no reset op, so nubus_reset skipped it: a machine reset left the OS's VBL
// interrupt enabled, the card kept asserting its slot line, and the next
// start-up took that interrupt before POST had a handler (a IIfx failed phase
// $92 on it).
static void reset_registers(jmfb_priv_t *p) {
    uint8_t sense = p->regs.sense_code;
    uint32_t raster_h = p->regs.raster_h;
    memset(&p->regs, 0, sizeof(p->regs));
    p->regs.sense_code = sense;
    p->regs.raster_h = raster_h;
    p->regs.sw_ic = JMFB_SWIC_VINT_DISABLE;
    p->regs.video_base = 0xA00 / 32;
    p->regs.row_words = p->poweron_row_words;
    p->regs.blanked = 1;
    p->display.format = PIXEL_1BPP_MSB;
    jmfb_apply_scanout(&p->regs, &p->bind);
    p->display.shape_dirty = true;
    p->display.fb_dirty = true;
}

static void card_reset(nubus_card_t *card, config_t *cfg) {
    (void)cfg;
    jmfb_priv_t *p = card->priv;
    if (!p)
        return;
    nubus_deassert_irq(card); // drop any pending slot VBL request
    reset_registers(p);
}

static void card_on_vbl(nubus_card_t *card, config_t *cfg) {
    (void)cfg;
    jmfb_priv_t *p = card->priv;
    if (!p)
        return;
    if (!(p->regs.sw_ic & JMFB_SWIC_VINT_DISABLE))
        nubus_assert_irq(card);
    // Mark the framebuffer dirty every VBL so the renderer re-uploads.
    // CPU writes to VRAM happen directly through the host_region mapping
    // and don't otherwise notify the renderer, so this VBL pulse is what
    // surfaces ongoing Mac OS drawing to the canvas.
    p->display.fb_dirty = true;
}

static display_t *card_display(nubus_card_t *card) {
    jmfb_priv_t *p = card->priv;
    return p ? &p->display : NULL;
}

// The frame period of the sensed monitor's raster: its VBL rate.
static uint64_t card_frame_ns(nubus_card_t *card) {
    jmfb_priv_t *p = card->priv;
    return p ? card_monitor_frame_ns(monitor_for_sense(p->regs.sense_code)) : 0;
}

// The guest physical address of the first displayed byte: the VRAM sits at
// the bottom of the card's slot space, and VideoBase picks the scan start in
// it.  0 while the blank is scanned.
static uint64_t card_fb_base(nubus_card_t *card) {
    jmfb_priv_t *p = card->priv;
    return p ? display_guest_addr(&p->display, p->vram, JMFB_VRAM_SIZE, p->slot_base) : 0;
}

// The VRAM a power cycle loses (the bus default, card_slots_power_cycle).
static size_t card_vram(nubus_card_t *card, uint8_t **base) {
    jmfb_priv_t *p = card->priv;
    *base = p ? p->vram : NULL;
    return p ? JMFB_VRAM_SIZE : 0;
}

// The checkpointed plain-data prefix, up to the first host pointer
CHECKPOINT_PREFIX(jmfb_priv_t, display);

// === Checkpoint =============================================================
// VRAM is a private calloc (card_init), not part of the RAM image
// memory_map_checkpoint saves, so without these a restored machine comes back
// with a blank screen and a default palette until the guest happens to redraw.
//
// The pointer members (card, vram, blank) and the construction facts beside
// them (slot_base) are deliberately NOT in the stream:
// they are rebuilt by card_init before the restore runs, and writing them back
// from a checkpoint would install stale addresses.
//
// Save and restore share ONE field list, walked in both directions.  Two
// hand-mirrored lists are how a checkpoint stream silently goes out of step.
static void card_checkpoint_save(nubus_card_t *card, checkpoint_t *cp) {
    jmfb_priv_t *p = card ? card->priv : NULL;
    if (!p)
        return;
    system_write_checkpoint_data(cp, p->vram, JMFB_VRAM_SIZE);
    checkpoint_save_prefix(cp, p, jmfb_priv_t);
    display_head_save(cp, &p->display);
}

static void card_checkpoint_restore(nubus_card_t *card, checkpoint_t *cp) {
    jmfb_priv_t *p = card ? card->priv : NULL;
    if (!p)
        return;
    system_read_checkpoint_data(cp, p->vram, JMFB_VRAM_SIZE);
    checkpoint_load_prefix(cp, p, jmfb_priv_t);
    display_head_restore(cp, &p->display);

    // stride, width and the scan base are all derived from row_words,
    // video_base and the restored format -- and the restore must land on a
    // descriptor VRAM can back, the same as any register write would.  The
    // restored `regs.blanked` rides the range, so a card checkpointed between
    // a /RESET and PrimaryInit comes back blanked.
    jmfb_apply_scanout(&p->regs, &p->bind);

    // display.bits still points into p->vram (card_init set it and the buffer
    // has not moved), but everything the frontend caches about this display is
    // now stale.
    display_mark_all_dirty(&p->display);
}

// The block: the VRAM, the registers and the display head, each its size in
// this build.
static bool card_checkpoint_check(checkpoint_t *cp, const char *path) {
    const uint64_t sizes[] = {JMFB_VRAM_SIZE, jmfb_priv_t_cp_prefix, sizeof(display_head_t)};
    return checkpoint_check_record_sizes(cp, path, sizes, 3);
}

static const nubus_card_ops_t mdc_8_24_ops = {
    .init = card_init,
    .regions = card_regions,
    .reset = card_reset,
    .teardown = card_teardown,
    .on_vbl = card_on_vbl,
    .frame_ns = card_frame_ns,
    .display = card_display,
    .fb_base = card_fb_base,
    .vram = card_vram, // a power cycle takes the bus default
    .checkpoint_save = card_checkpoint_save,
    .checkpoint_restore = card_checkpoint_restore,
    .checkpoint_check = card_checkpoint_check,
};

// === Factory + kind descriptor ==============================================

// Monitor types the Rev B ROM supports (the mode catalog Apple ships in
// chip[$4000..$502B] of the JMFB VROM).
//
// `depths` lists the modes the card offers.  The 13" and 12" RGB carry the
// 32 bpp direct mode as their fifth (spDepth $84) beside 1/2/4/8 -- it lives
// in their $Ax sister sResources ($A6, $A2), the ones PrimaryInit boots --
// and the card offers it on every machine: graphics modes are the card's and
// the monitor's, never the machine's.  Whether a boot lands in it is the
// guest's: a IIci (32-bit QuickDraw in its ROM) boots a saved $84 at 32 bpp,
// while the IIcx's PrimaryInit rewrites it to $80 and boots 1 bpp, as on
// hardware.  At run time cscSetMode reaches it on both.  The Portrait and the
// 21" have no direct mode (the VRAM cannot hold one at their size).
//
// `sense_code` is the value the card's monitor-sense lines report
// when this display is connected.  `srsrc_sister` is the top-level
// "Ax" sister sResource ID that PrimaryInit selects for this
// monitor (the ACTIVE list when 32-bit QuickDraw isn't loaded; on
// stock System 7.0.1 we stay on Ax).  Both bytes were verified
// empirically by the iicx-video-modes integration test.
// 13" RGB is listed first so it's the catalog default — matches the
// JMFB's cold-init sense ($6 = 13" RGB) when no monitor is explicitly
// chosen.  monitor_for_sense() looks up by sense_code, not list order.
static const int mdc_8_24_4depths[] = {1, 2, 4, 8, 0};
static const int mdc_8_24_direct_depths[] = {1, 2, 4, 8, 32, 0};

// The rows, with `rgb_depths` the 13" and 12" RGB's depth list.
// clang-format off
#define MDC_8_24_MONITORS(rgb_depths) {                                                                          \
    {.id = "13in_rgb", .monitor = "13in_rgb", .width = 640, .height = 480, .depths = rgb_depths,                 \
     .sense_code = 0x6, .srsrc_sister = 0xA6},                                                                   \
    {.id = "12in_rgb", .monitor = "12in_rgb", .width = 512, .height = 384, .depths = rgb_depths,                 \
     .sense_code = 0x2, .srsrc_sister = 0xA2},                                                                   \
    {.id = "15in_bw", .monitor = "15in_portrait", .width = 640, .height = 870, .depths = mdc_8_24_4depths,       \
     .sense_code = 0x1, .srsrc_sister = 0xA1},                                                                   \
    {.id = "21in_rgb", .monitor = "21in_rgb", .width = 1152, .height = 870, .depths = mdc_8_24_4depths,          \
     .sense_code = 0x0, .srsrc_sister = 0xA7, .crt_response = kong_crt_response},                                \
    {0},                                                                                                         \
}
// clang-format on

// Apple's ROM: every mode the card has.
static const nubus_monitor_t mdc_8_24_monitors[] = MDC_8_24_MONITORS(mdc_8_24_direct_depths);
// The substitute ROM: the same monitors at the indexed depths, the only ones
// its driver programs (gsvrom_tables_check refuses a direct depth on it).
static const nubus_monitor_t mdc_8_24_substitute_monitors[] = MDC_8_24_MONITORS(mdc_8_24_4depths);

// Map the JMFB's 3-bit raw monitor sense to the (width, height) the
// JMFB driver's PrimaryInit will configure once it scans the sense
// lines and picks the matching mode-list sRsrc out of the declaration
// ROM.  The raw sense codes and the monitors they name:
//
//   000 = RGB Workstation (Kong)        — 21" RGB,  1152x870
//   001 = B/W Full Page (Portrait)      — 15" Mono, 640x870
//   010 = Modified Apple II-GS (Rubik)  — 12" RGB,  512x384
//   011 = B/W Workstation (Kong)        — 21" B&W,  1152x870
//   100 = NTSC (Interlaced)             — 640x480 approximation
//   101 = RGB Full Page (Portrait)      — 15" RGB,  640x870
//   110 = Standard RGB                  — 13" RGB,  640x480  (default)
//   111 = no connect / extended sense   — unsupported here
//
// Returns the matching nubus_monitor_t for a given sense code, or NULL
// for the no-connect code so the caller can fall back to safe defaults.
// (Extended-sense detection — for the 16" RGB and Sarnoff NTSC box —
// would key off this NULL return; we don't model it.)
static const nubus_monitor_t *monitor_for_sense(uint8_t sense) {
    static const struct {
        uint8_t sense;
        const char *id;
    } map[] = {
        {0x0, "21in_rgb"}, // RGB Workstation
        {0x1, "15in_bw" }, // B&W Portrait
        {0x2, "12in_rgb"}, // Rubik
        {0x3, "21in_rgb"}, // B&W Workstation (same dimensions as RGB Kong)
        {0x4, "13in_rgb"}, // NTSC — approximate as 640x480
        {0x5, "15in_bw" }, // RGB Portrait (same dimensions as B&W Portrait)
        {0x6, "13in_rgb"}, // Standard RGB
    };
    for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++) {
        if (map[i].sense != (sense & 7))
            continue;
        for (const nubus_monitor_t *m = mdc_8_24_monitors; m->id; m++) {
            if (strcmp(m->id, map[i].id) == 0)
                return m;
        }
    }
    return NULL;
}

// The substitute ROM's custom geometry: an indexed depth (the card has no
// direct modes) whose framebuffer fits the VRAM window.
static bool jmfb_custom_mode_fits(uint32_t w, uint32_t h, uint32_t d, const char **why) {
    if (d != 1 && d != 2 && d != 4 && d != 8) {
        *why = "this card has no direct modes; use depth 1/2/4/8";
        return false;
    }
    if ((uint64_t)w * h * d / 8 + 0xA00 > JMFB_VRAM_SIZE) {
        *why = "the framebuffer exceeds the card's VRAM window";
        return false;
    }
    return true;
}

// Parse "monitor_Nbpp" into (monitor, N).  monitor portion is matched
// case-sensitively against entries in mdc_8_24_monitors[]; N is parsed
// as a decimal integer and validated against the monitor's depth list.
static bool jmfb_video_mode_lookup(const char *id, const nubus_monitor_t **out_monitor, int *out_depth_bpp) {
    return nubus_monitor_mode_lookup(mdc_8_24_monitors, id, out_monitor, out_depth_bpp);
}

// The slot's startup-mode record: the sPRAMRec the Monitors control
// panel saves -- BoardID $0027, savedMode (spDepth: $80 + the depth's place
// in the monitor's mode list, so 32 bpp after 8 is $84),
// and the monitor's sister sResource as both savedSRsrcID and
// savedRawSRsrcID; bytes 5..7 are zero (docs/reference/formats/mac-pram.md
// §6).  A custom geometry rides the 13" RGB row (card_init).
static bool jmfb_startup_record(const slot_opts_t *e, uint8_t rec[8]) {
    const nubus_monitor_t *row = NULL;
    int depth = 0;
    uint32_t w = 0, h = 0, d = 0;
    if (e->custom_mode[0] && nubus_custom_mode_parse(e->custom_mode, &w, &h, &d, NULL)) {
        row = monitor_for_sense(JMFB_SENSE_DEFAULT);
        depth = (int)d;
    } else if (!e->video_mode[0] || !jmfb_video_mode_lookup(e->video_mode, &row, &depth)) {
        return false;
    }
    uint8_t sp_depth = 0x80;
    for (const int *dp = row->depths; dp && *dp && *dp != depth; dp++)
        sp_depth++;
    const uint8_t r[8] = {0x00, 0x27, sp_depth, row->srsrc_sister, row->srsrc_sister, 0, 0, 0};
    memcpy(rec, r, sizeof r);
    return true;
}

const nubus_card_kind_t mdc_8_24_kind = {
    .id = "mdc_8_24",
    .display_name = "Macintosh Display Card 8\xe2\x80\xa2"
                    "24",
    .attach = CARD_ATTACH_NUBUS,
    .requires_vrom = true,
    // The same monitors for both ROMs: the substitute generates its records
    // from its indexed-depth copy, and identity gamma for every row is
    // card_init's decision.
    .substitute = true,
    .monitors = mdc_8_24_monitors,
    .substitute_monitors = mdc_8_24_substitute_monitors,
    .substitute_monitors_for = substitute_monitors_for,
    .declrom_bus_size = JMFB_DECLROM_BUS_SIZE,
    .gsvrom = GSVROM_JMFB,
    .ops = &mdc_8_24_ops,
    .custom_mode_fits = jmfb_custom_mode_fits,
    .startup_record = jmfb_startup_record,
};
