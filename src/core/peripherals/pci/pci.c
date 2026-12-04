// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// pci.c
// The PCI bus controller: device tables, config dispatch, bridge-window
// decode, the card-kind registry, the slot walk and the lifecycle / interrupt fan-outs.  See pci.h and
// docs/internals/core/peripherals/pci.md.
//
// Nothing here knows about any machine: a family creates a bus per host
// bridge, hands the bus its decode windows, seats its own builtin devices
// and lets the slot walk seat the user's cards.  The two facts that make
// the whole model work are kept verbatim from the hand-rolled Bandit
// model this replaces:
//
//   * an IDSEL with no device registered reads ALL-ONES and swallows
//     writes — a probe must never hang, and
//   * PCI space no device decodes takes a RECOVERABLE transfer error, so
//     Open Firmware and the OSes can probe under a fault catcher.

#include "pci.h"

#include "card.h"
#include "card_registry.h"
#include "checkpoint.h"
#include "config_space.h"
#include "display.h"
#include "log.h"
#include "machine_parts.h"
#include "machine_profile.h" // machine_substrate_t (slot-IRQ routing)
#include "prom.h"
#include "system_internal.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

LOG_USE_CATEGORY_NAME("pci");

// A BUILTIN_FALLBACK stand-in's seat (below).
static void fallback_seat(pci_root_t *root, const pci_slot_decl_t *s);

#define PCI_MAX_BUSES     4
#define PCI_MAX_DEVICES   32 // IDSEL AD11..AD31 (0..10 never exist)
#define PCI_MAX_WINDOWS   4
#define PCI_WINDOW_RANGES (PCI_MAX_DEVICES * (PCI_BAR_SLOTS + PCI_FIXED_REGIONS))
#define PCI_MAX_SLOTS     16 // slot numbers are 1-based

// One decode window a bridge forwards onto its bus.
// One decoding region of a window's decode table, in probe priority order:
// a BAR (`lo` = its base, `span` = its size) or a fixed region (with the
// sparse decoder's match).
typedef struct pci_range {
    uint32_t lo, span;
    uint32_t match_mask, match_value;
    const memory_interface_t *iface;
    void *ctx;
    bool bar;
} pci_range_t;

typedef struct pci_window {
    pci_bus_t *bus;
    pci_space_t space;
    uint32_t map_base; // physical base claimed on the memory map
    uint32_t size;
    uint32_t pci_base; // PCI address of `map_base`
    uint32_t pci_mask; // address bits the bridge actually drives
    char what[32];
    memory_interface_t iface;
    // The decode table: every region that decodes in this window's space,
    // rebuilt when the bus decode generation moves on (window_ranges).
    pci_range_t range[PCI_WINDOW_RANGES];
    int range_count;
    uint32_t range_gen;
} pci_window_t;

// Bumped wherever what a window decodes can change: a BAR transition, a
// region declared, a device seated.  Every window's decode table rebuilds
// on its next access after a bump.
static uint32_t g_pci_decode_gen = 1;

struct pci_bus {
    pci_root_t *root;
    config_t *cfg;
    char name[24];
    int index; // the family's bus numbering (slot decls name it)
    pci_device_t *dev[PCI_MAX_DEVICES];
    bool owns[PCI_MAX_DEVICES]; // seated by our slot walk: we free it
    pci_window_t window[PCI_MAX_WINDOWS];
    int window_count;
    bool lane_reverse; // the bridge is reversing byte lanes (pci.h)
    // The bridge's master-abort policy (pci_bus_set_abort_policy): NULL =
    // every unclaimed access faults, the Bandit contract.
    bool (*abort_faults)(void *ctx, bool write);
    void *abort_ctx;
};

struct pci_root {
    config_t *cfg;
    const pci_slot_decl_t *slots; // the machine's topology (may be NULL)
    pci_bus_t *bus[PCI_MAX_BUSES];
    int bus_count;
    pci_device_t *slot_dev[PCI_MAX_SLOTS]; // device seated in slot N
    const pci_card_kind_t *seated_kind[PCI_MAX_SLOTS]; // and the kind that made it
    // What the document said about each slot (the card a socket seats, its
    // ROM and options): the root's checkpoint block, so a restore seats
    // exactly these.  A slot it says nothing about has slot == 0.
    slot_opts_t entry[PCI_MAX_SLOTS];
};

// === Card-kind registry =====================================================
//
// One explicit list (no linker-section magic).  Adding a card driver is one
// extern plus one entry.

extern const pci_card_kind_t tnt_control_kind; // machines/tnt/control.c
extern const pci_card_kind_t mach64_gx_kind; // peripherals/pci/cards/mach64gx.c
extern const pci_card_kind_t ati_rage_pro_kind; // ...the beige G3's on-board Rage Pro
extern const pci_card_kind_t cirrus_54m30_kind; // peripherals/pci/cards/cirrus54m30.c
extern const pci_card_kind_t sym53c825_kind; // peripherals/pci/cards/sym53c825.c (the slot card)
// The Network Server's two fast/wide SCSI controllers.  Two kinds rather
// than one because a factory takes no channel argument and the board's two
// controllers are genuinely distinct devices — different IDSELs, different
// Grand Central lines, different drive bays (cards/sym53c825.c).
extern const pci_card_kind_t sym53c825_ch0_kind;
extern const pci_card_kind_t sym53c825_ch1_kind;
extern const pci_card_kind_t voodoo2_kind; // peripherals/pci/cards/voodoo2.c
extern const pci_card_kind_t voodoo2_webgpu_kind; // ...the same card, rasterised by the host GPU
extern const pci_card_kind_t rage128_kind; // peripherals/pci/cards/rage128.c
extern const pci_card_kind_t rage128_webgpu_kind; // ...the same card, its 3D drawn by the host GPU
extern const pci_card_kind_t qd3d_kind; // peripherals/pci/cards/qd3d.c

static const pci_card_kind_t *const g_card_registry[] = {
    &tnt_control_kind,
    &mach64_gx_kind,
    &cirrus_54m30_kind,
    &sym53c825_ch0_kind,
    &sym53c825_ch1_kind,
    &voodoo2_kind,
    &voodoo2_webgpu_kind,
    &ati_rage_pro_kind,
    &rage128_kind,
    &rage128_webgpu_kind,
    &qd3d_kind,
    &sym53c825_kind,
    NULL,
};

const pci_card_kind_t *const *pci_card_registry(void) {
    return g_card_registry;
}

const pci_card_kind_t *pci_card_find(const char *id) {
    return card_registry_find((const void *const *)g_card_registry, id);
}

const char *pci_card_suggest(const char *id) {
    return card_registry_suggest((const void *const *)g_card_registry, id);
}

const pci_card_kind_t *pci_card_base(const pci_card_kind_t *k) {
    const pci_card_kind_t *base = k && k->variant_of ? pci_card_find(k->variant_of) : NULL;
    return base ? base : k;
}

const struct nubus_monitor *pci_card_monitors(const pci_card_kind_t *k) {
    k = pci_card_base(k);
    return k ? k->monitors : NULL;
}

// The row of `options` for `key`, or NULL.
static const pci_card_option_t *option_row(const pci_card_option_t *options, const char *key) {
    for (const pci_card_option_t *o = options; o && o->key; o++) {
        if (strcmp(o->key, key) == 0)
            return o;
    }
    return NULL;
}

// The index of `value` among `row`'s values, or -1.
static int option_value_index(const pci_card_option_t *row, const char *value) {
    for (int i = 0; row && row->values && row->values[i]; i++) {
        if (strcmp(row->values[i], value) == 0)
            return i;
    }
    return -1;
}

bool pci_card_accepts_option(const pci_card_kind_t *k, const char *key, const char *value) {
    k = pci_card_base(k);
    if (!k)
        return false;
    if (option_value_index(option_row(k->options, key), value) >= 0)
        return true; // an advertised value
    return k->accepts_option && k->accepts_option(key, value);
}

uint32_t pci_card_option_payload(const pci_card_option_t *options, const slot_opts_t *opts, const char *key,
                                 uint32_t fallback) {
    const pci_card_option_t *row = option_row(options, key);
    if (!row || !row->payloads)
        return fallback;
    const char *value = slot_opts_option(opts, key);
    int i = option_value_index(row, value ? value : row->default_value);
    if (i < 0)
        i = option_value_index(row, row->default_value); // validated already; belt and braces
    return i >= 0 ? row->payloads[i] : fallback;
}

// The entry a variant's base card is built from: `opts` with each of the
// variant's defaults the entry does not name itself added.  `opts` itself
// for a kind that is no variant.
static const slot_opts_t *variant_opts(const pci_card_kind_t *kind, const slot_opts_t *opts, slot_opts_t *scratch) {
    if (!kind->variant_defaults)
        return opts;
    *scratch = *opts;
    for (const pci_option_default_t *d = kind->variant_defaults; d->key; d++) {
        if (slot_opts_option(scratch, d->key))
            continue; // the document chose it
        if (scratch->n_options >= SLOT_OPTIONS_MAX) {
            LOG(0, "slot %d: no room for the %s default %s=%s", opts->slot, kind->id, d->key, d->value);
            continue;
        }
        slot_option_t *o = &scratch->options[scratch->n_options++];
        snprintf(o->key, sizeof o->key, "%s", d->key);
        snprintf(o->value, sizeof o->value, "%s", d->value);
    }
    return scratch;
}

// Card ↔ socket compatibility, COMPUTED from the two declarations: the
// slot must be a user-configurable socket and the kind must attach through
// a genuine PCI connector.  Builtin devices (the conservative zero
// default) exist only where a BUILTIN slot decl names them.
bool pci_card_fits_socket(const pci_slot_decl_t *s, const pci_card_kind_t *kind) {
    if (!s || !kind)
        return false;
    if (s->kind != PCI_SLOT_SOCKET)
        return false;
    return kind->attach == PCI_ATTACH_PCI;
}

// === Bridge-window decode ===================================================
//
// A window's job is the BART contract, generalised: find the seated device
// whose enabled BAR covers this PCI address, or fault recoverably.  The
// linear probe is deliberate — see pci.h's note on why v1 has no overlay
// fast path.

// What answered a window access: the handler, its context and the offset
// into the region.  BAR-derived and fixed regions both resolve to this, so
// the six accessors below don't care which kind decoded.
typedef struct pci_decode {
    const memory_interface_t *iface;
    void *ctx;
    uint32_t sub;
    bool bar; // decoded by a BAR (linear), not a fixed region
} pci_decode_t;

// Rebuild `w`'s decode table: the regions window_probe would consider, in
// its order (device order; within a device the BARs, then the fixed
// regions), with the BAR sizes looked up once here instead of per access.
static void window_ranges_build(pci_window_t *w) {
    const pci_bus_t *bus = w->bus;
    int n = 0;
    for (int d = 0; d < PCI_MAX_DEVICES; d++) {
        const pci_device_t *dev = bus->dev[d];
        if (!dev)
            continue;
        for (int b = 0; b < PCI_BAR_SLOTS; b++) {
            const pci_bar_backing_t *bk = &dev->backing[b];
            if (bk->kind == PCI_BACKING_NONE || !bk->mapped)
                continue;
            // The ROM BAR and every memory BAR live in memory space; only
            // an I/O-kind BAR answers an I/O window.
            bool is_io = (b < PCI_NUM_BARS && dev->decl && dev->decl->bar[b].kind == PCI_BAR_IO);
            if ((w->space == PCI_SPACE_IO) != is_io)
                continue;
            uint32_t size = pci_cfg_bar_size(dev, b);
            if (!size)
                continue;
            w->range[n++] =
                (pci_range_t){.lo = bk->base, .span = size, .iface = bk->iface, .ctx = bk->ctx, .bar = true};
        }
        // Then the non-BAR regions: parts that predate BAR-based I/O decode
        // at strapped addresses, and a sparse decoder answers only its own
        // congruence class inside the span (card.h).
        for (int r = 0; r < PCI_FIXED_REGIONS; r++) {
            const pci_fixed_region_t *fr = &dev->fixed[r];
            if (!fr->iface || !fr->mapped || fr->space != w->space)
                continue;
            w->range[n++] = (pci_range_t){.lo = fr->base,
                                          .span = fr->span,
                                          .match_mask = fr->match_mask,
                                          .match_value = fr->match_value,
                                          .iface = fr->iface,
                                          .ctx = fr->ctx,
                                          .bar = false};
        }
    }
    w->range_count = n;
    w->range_gen = g_pci_decode_gen;
}

// Locate whatever decodes `pci_addr` in `w`'s space.  False when nothing
// does — which is the fault path, and the whole BART contract.
static bool window_locate(const pci_window_t *cw, uint32_t pci_addr, pci_decode_t *out) {
    pci_window_t *w = (pci_window_t *)cw; // the decode table is a cache of the bus state
    if (__builtin_expect(w->range_gen != g_pci_decode_gen, 0))
        window_ranges_build(w);
    for (int i = 0; i < w->range_count; i++) {
        const pci_range_t *r = &w->range[i];
        if (pci_addr - r->lo >= r->span)
            continue;
        if ((pci_addr & r->match_mask) != r->match_value)
            continue;
        out->iface = r->iface;
        out->ctx = r->ctx;
        out->sub = pci_addr - r->lo;
        out->bar = r->bar;
        return true;
    }
    return false;
}

// PCI address of a window offset, and the fault reporter for offsets no
// device claims.
static uint32_t window_pci_addr(const pci_window_t *w, uint32_t offset) {
    return w->pci_base + (offset & w->pci_mask);
}

static void window_fault(const pci_window_t *w, uint32_t offset, bool write) {
    LOG(4, "%s: unclaimed %s $%08X", w->what, write ? "write" : "read", w->map_base + offset);
    // A bridge that terminates master aborts quietly (Grackle with TEA/MCP
    // reporting off) still reads all-ones and drops the write; it just
    // does not take the machine check.
    if (w->bus->abort_faults && !w->bus->abort_faults(w->bus->abort_ctx, write))
        return;
    memory_signal_bus_error(w->map_base + offset, write);
}

// The lane reversal (pci.h): an N-byte access at offset o is the access at
// o ^ (8-N) with its bytes reversed.  Applied once, here, before decode, so
// no device model ever sees anything but PCI byte addresses and values.
static inline uint32_t lane_offset(const pci_window_t *w, uint32_t offset, uint32_t size) {
    return w->bus->lane_reverse ? (offset ^ (8u - size)) : offset;
}

// A claimed region's read: the guest's, or an inspection's through the
// device's peek_* (memory_interface_t), falling back to read_* where the
// device has none and composing a missing width from the narrower peek, as
// memory_debug_read_* does for a device mapped directly.
static uint8_t decode_read8(const pci_decode_t *d, uint32_t sub, bool peek) {
    if (peek && d->iface->peek_uint8)
        return d->iface->peek_uint8(d->ctx, sub);
    return d->iface->read_uint8(d->ctx, sub);
}
static uint16_t decode_read16(const pci_decode_t *d, uint32_t sub, bool peek) {
    if (peek && d->iface->peek_uint16)
        return d->iface->peek_uint16(d->ctx, sub);
    if (peek && d->iface->peek_uint8)
        return (uint16_t)((decode_read8(d, sub, true) << 8) | decode_read8(d, sub + 1, true));
    return d->iface->read_uint16(d->ctx, sub);
}
static uint32_t decode_read32(const pci_decode_t *d, uint32_t sub, bool peek) {
    if (peek && d->iface->peek_uint32)
        return d->iface->peek_uint32(d->ctx, sub);
    if (peek && (d->iface->peek_uint16 || d->iface->peek_uint8))
        return ((uint32_t)decode_read16(d, sub, true) << 16) | decode_read16(d, sub + 2, true);
    return d->iface->read_uint32(d->ctx, sub);
}

// One window read of `size` bytes: the guest's (`peek` false) or an
// inspection's.  An unclaimed address floats to all-ones either way; only the
// guest's read reports the master abort (window_fault), so a debugger
// inspection never raises a bus error.
static uint32_t window_read(const pci_window_t *w, uint32_t offset, uint32_t size, bool peek) {
    pci_decode_t d;
    offset = lane_offset(w, offset, size);
    if (!window_locate(w, window_pci_addr(w, offset), &d)) {
        if (!peek)
            window_fault(w, offset, false);
        return size == 1 ? 0xFFu : size == 2 ? 0xFFFFu : 0xFFFFFFFFu;
    }
    if (size == 1)
        return decode_read8(&d, d.sub, peek);
    if (size == 2) {
        uint16_t v = decode_read16(&d, d.sub, peek);
        return w->bus->lane_reverse ? __builtin_bswap16(v) : v;
    }
    uint32_t v = decode_read32(&d, d.sub, peek);
    return w->bus->lane_reverse ? __builtin_bswap32(v) : v;
}

static uint8_t window_read8(void *ctx, uint32_t offset) {
    return (uint8_t)window_read(ctx, offset, 1, false);
}
static uint16_t window_read16(void *ctx, uint32_t offset) {
    return (uint16_t)window_read(ctx, offset, 2, false);
}
static uint32_t window_read32(void *ctx, uint32_t offset) {
    return window_read(ctx, offset, 4, false);
}
static uint8_t window_peek8(void *ctx, uint32_t offset) {
    return (uint8_t)window_read(ctx, offset, 1, true);
}
static uint16_t window_peek16(void *ctx, uint32_t offset) {
    return (uint16_t)window_read(ctx, offset, 2, true);
}
static uint32_t window_peek32(void *ctx, uint32_t offset) {
    return window_read(ctx, offset, 4, true);
}

static void window_write8(void *ctx, uint32_t offset, uint8_t value) {
    const pci_window_t *w = (const pci_window_t *)ctx;
    pci_decode_t d;
    offset = lane_offset(w, offset, 1);
    if (!window_locate(w, window_pci_addr(w, offset), &d)) {
        window_fault(w, offset, true);
        return;
    }
    d.iface->write_uint8(d.ctx, d.sub, value);
}

static void window_write16(void *ctx, uint32_t offset, uint16_t value) {
    const pci_window_t *w = (const pci_window_t *)ctx;
    pci_decode_t d;
    offset = lane_offset(w, offset, 2);
    if (!window_locate(w, window_pci_addr(w, offset), &d)) {
        window_fault(w, offset, true);
        return;
    }
    d.iface->write_uint16(d.ctx, d.sub, w->bus->lane_reverse ? __builtin_bswap16(value) : value);
}

static void window_write32(void *ctx, uint32_t offset, uint32_t value) {
    const pci_window_t *w = (const pci_window_t *)ctx;
    pci_decode_t d;
    offset = lane_offset(w, offset, 4);
    if (!window_locate(w, window_pci_addr(w, offset), &d)) {
        window_fault(w, offset, true);
        return;
    }
    d.iface->write_uint32(d.ctx, d.sub, w->bus->lane_reverse ? __builtin_bswap32(value) : value);
}

// A cache line (memory.h, write_line), `bytes` in the window's address
// order.  One BAR decoding all of it, with a handler that takes lines, gets
// it as a burst in PCI byte order (each 8-byte lane reversed when the bridge
// reverses lanes); otherwise it goes as the eight word writes it was made of.
static void window_write_line(void *ctx, uint32_t offset, const uint8_t *bytes) {
    const pci_window_t *w = (const pci_window_t *)ctx;
    pci_decode_t d0, d1;
    if (window_locate(w, window_pci_addr(w, offset), &d0) && d0.iface->write_line &&
        window_locate(w, window_pci_addr(w, offset + MEM_LINE_SIZE - 1), &d1) && d1.iface == d0.iface &&
        d1.ctx == d0.ctx && d1.sub - d0.sub == MEM_LINE_SIZE - 1) {
        uint8_t bus[MEM_LINE_SIZE];
        for (uint32_t i = 0; i < MEM_LINE_SIZE; i++)
            bus[i] = bytes[w->bus->lane_reverse ? i ^ 7u : i];
        d0.iface->write_line(d0.ctx, d0.sub, bus);
        return;
    }
    for (uint32_t o = 0; o < MEM_LINE_SIZE; o += 4)
        window_write32(ctx, offset + o, LOAD_BE32(bytes + o));
}

// Resolve one window page for the fast tables (memory.h,
// mem_dev_desc_t).  `out` NULL asks only whether `iface` is a PCI window.
// A page resolves when a single BAR decodes all of it linearly; anything
// else (a fixed or sparse region, a partial claim, nothing) stays on the
// window's per-access path.
static bool window_resolve_page(const memory_interface_t *iface, void *ctx, uint32_t offset, mem_dev_desc_t *out) {
    if (iface->read_uint8 != window_read8)
        return false;
    if (!out)
        return true;
    const pci_window_t *w = (const pci_window_t *)ctx;
    uint32_t a0 = window_pci_addr(w, offset), a1 = window_pci_addr(w, offset + MEM_PAGE_SIZE - 1);
    if (a1 - a0 != MEM_PAGE_SIZE - 1)
        return false;
    pci_decode_t d0, d1;
    if (!window_locate(w, a0, &d0) || !window_locate(w, a1, &d1))
        return false;
    if (!d0.bar || !d1.bar || d0.iface != d1.iface || d0.ctx != d1.ctx || d1.sub - d0.sub != MEM_PAGE_SIZE - 1)
        return false;
    out->iface = d0.iface;
    out->ctx = d0.ctx;
    out->sub_base = d0.sub;
    out->lane_reverse = w->bus->lane_reverse ? 1 : 0;
    return true;
}

void pci_bus_add_window(pci_bus_t *bus, pci_space_t space, uint32_t map_base, uint32_t size, uint32_t pci_base,
                        uint32_t pci_mask, const char *what) {
    if (!bus)
        return;
    if (bus->window_count >= PCI_MAX_WINDOWS) {
        // A family declaring one window too many loses a whole aperture; say so.
        LOG(0, "%s: no free window slot for '%s' (PCI_MAX_WINDOWS = %d); dropped", bus->name,
            what ? what : "PCI window", PCI_MAX_WINDOWS);
        return;
    }
    pci_window_t *w = &bus->window[bus->window_count++];
    w->bus = bus;
    w->space = space;
    w->map_base = map_base;
    w->size = size;
    w->pci_base = pci_base;
    w->pci_mask = pci_mask;
    snprintf(w->what, sizeof w->what, "%s", what ? what : "PCI window");
    w->iface.read_uint8 = window_read8;
    w->iface.read_uint16 = window_read16;
    w->iface.read_uint32 = window_read32;
    w->iface.write_uint8 = window_write8;
    w->iface.write_uint16 = window_write16;
    w->iface.write_uint32 = window_write32;
    w->iface.peek_uint8 = window_peek8;
    w->iface.peek_uint16 = window_peek16;
    w->iface.peek_uint32 = window_peek32;
    w->iface.write_line = window_write_line;
    memory_map_add(bus->cfg->memory_map, map_base, size, w->what, &w->iface, w);
    memory_map_set_dev_resolver(bus->cfg->memory_map, window_resolve_page); // flushes resolved pages
}

const memory_interface_t *pci_bus_window_iface(pci_bus_t *bus, int window) {
    if (!bus || window < 0 || window >= bus->window_count)
        return NULL;
    return &bus->window[window].iface;
}

void *pci_bus_window_ctx(pci_bus_t *bus, int window) {
    if (!bus || window < 0 || window >= bus->window_count)
        return NULL;
    return &bus->window[window];
}

void pci_bus_set_lane_reverse(pci_bus_t *bus, bool on) {
    memory_dev_entries_flush(); // resolved window pages carry the lane mode
    if (!bus || bus->lane_reverse == on)
        return;
    bus->lane_reverse = on;
    LOG(1, "%s: byte lanes %s", bus->name, on ? "REVERSED (little-endian client)" : "straight (big-endian)");
}

void pci_bus_set_abort_policy(pci_bus_t *bus, bool (*faults)(void *ctx, bool write), void *ctx) {
    if (!bus)
        return;
    bus->abort_faults = faults;
    bus->abort_ctx = ctx;
}

bool pci_bus_lane_reverse(const pci_bus_t *bus) {
    return bus && bus->lane_reverse;
}

// === Region backing =========================================================

void pci_bar_backing_iface(pci_device_t *dev, int bar, const memory_interface_t *iface, void *ctx) {
    if (!dev || bar < 0 || bar >= PCI_BAR_SLOTS)
        return;
    pci_bar_backing_t *bk = &dev->backing[bar];
    g_pci_decode_gen++;
    bk->kind = iface ? PCI_BACKING_IFACE : PCI_BACKING_NONE;
    bk->iface = iface;
    bk->ctx = ctx;
    bk->mapped = false;
    bk->base = 0;
}

void pci_device_add_fixed_region(pci_device_t *dev, pci_space_t space, uint32_t base, uint32_t span,
                                 uint32_t match_mask, uint32_t match_value, const memory_interface_t *iface,
                                 void *ctx) {
    if (!dev || !iface || !span)
        return;
    for (int r = 0; r < PCI_FIXED_REGIONS; r++) {
        pci_fixed_region_t *fr = &dev->fixed[r];
        if (fr->iface)
            continue;
        fr->iface = iface;
        fr->ctx = ctx;
        fr->space = space;
        fr->base = base;
        fr->span = span;
        fr->match_mask = match_mask;
        fr->match_value = match_value;
        fr->mapped = false; // pci_device_regions_changed applies the gate
        g_pci_decode_gen++;
        return;
    }
    LOG(0, "%s: no free fixed-region slot (PCI_FIXED_REGIONS = %d)",
        (dev->ops && dev->ops->name) ? dev->ops->name(dev) : "device", PCI_FIXED_REGIONS);
}

// Re-derive every decoded region of `dev` from its header state.  This is
// the ONE place a BAR transition happens, so a device driver never has to
// track where it currently answers.
void pci_device_regions_changed(pci_device_t *dev) {
    memory_dev_entries_flush(); // resolved window pages may have moved
    g_pci_decode_gen++; // and the windows' decode tables
    if (!dev)
        return;
    // Non-BAR regions have no latch to move: their address is strapped, so
    // the only thing that changes is whether the command register enables
    // the space they sit in.
    for (int r = 0; r < PCI_FIXED_REGIONS; r++) {
        pci_fixed_region_t *fr = &dev->fixed[r];
        if (!fr->iface)
            continue;
        uint16_t gate = (fr->space == PCI_SPACE_IO) ? PCI_CMD_IO_SPACE : PCI_CMD_MEM_SPACE;
        bool on = (dev->cfg.command & gate) != 0;
        if (on == fr->mapped)
            continue;
        fr->mapped = on;
        LOG(2, "%s: fixed %s region $%08X+$%X %s", (dev->ops && dev->ops->name) ? dev->ops->name(dev) : "device",
            (fr->space == PCI_SPACE_IO) ? "I/O" : "memory", fr->base, fr->span, on ? "decodes" : "no longer decodes");
    }
    for (int b = 0; b < PCI_BAR_SLOTS; b++) {
        pci_bar_backing_t *bk = &dev->backing[b];
        if (bk->kind == PCI_BACKING_NONE)
            continue;
        bool on = pci_cfg_bar_enabled(dev, b);
        uint32_t base = on ? pci_cfg_bar_base(dev, b) : 0;
        if (on == bk->mapped && base == bk->base)
            continue;
        uint32_t was = bk->base;
        bk->mapped = on;
        bk->base = base;
        LOG(2, "%s: BAR %d %s $%08X", (dev->ops && dev->ops->name) ? dev->ops->name(dev) : "device", b,
            on ? "decodes at" : "no longer decodes, was at", on ? base : was);
        if (dev->ops && dev->ops->bar_map)
            dev->ops->bar_map(dev, b, base, on);
    }
}

// === Buses and devices ======================================================

pci_root_t *pci_root_create(config_t *cfg) {
    if (!cfg)
        return NULL;
    pci_root_t *root = calloc(1, sizeof(*root));
    if (!root)
        return NULL;
    root->cfg = cfg;
    return root;
}

pci_bus_t *pci_bus_create(pci_root_t *root, const char *name, int index) {
    if (!root || root->bus_count >= PCI_MAX_BUSES)
        return NULL;
    pci_bus_t *bus = calloc(1, sizeof(*bus));
    if (!bus)
        return NULL;
    bus->root = root;
    bus->cfg = root->cfg;
    bus->index = index;
    snprintf(bus->name, sizeof bus->name, "%s", name ? name : "PCI");
    root->bus[root->bus_count++] = bus;
    return bus;
}

pci_bus_t *pci_bus_by_index(pci_root_t *root, int index) {
    if (!root)
        return NULL;
    for (int i = 0; i < root->bus_count; i++) {
        if (root->bus[i]->index == index)
            return root->bus[i];
    }
    return NULL;
}

void pci_bus_add_device(pci_bus_t *bus, pci_device_t *dev, int device_num) {
    if (!bus || !dev || device_num < 0 || device_num >= PCI_MAX_DEVICES)
        return;
    if (bus->dev[device_num]) {
        LOG(0, "%s: device %d already seated by '%s'", bus->name, device_num,
            (bus->dev[device_num]->ops && bus->dev[device_num]->ops->name)
                ? bus->dev[device_num]->ops->name(bus->dev[device_num])
                : "?");
        return;
    }
    dev->bus = bus;
    dev->device_num = device_num;
    bus->dev[device_num] = dev;
    g_pci_decode_gen++;
    pci_device_regions_changed(dev); // a hardwired command register may
                                     // already decode (command_reset)
}

pci_device_t *pci_bus_device(pci_bus_t *bus, int device_num) {
    if (!bus || device_num < 0 || device_num >= PCI_MAX_DEVICES)
        return NULL;
    return bus->dev[device_num];
}

bool pci_bus_is_populated(const pci_bus_t *bus) {
    if (!bus)
        return false;
    for (int i = 0; i < PCI_MAX_DEVICES; i++)
        if (bus->dev[i])
            return true;
    return false;
}

uint32_t pci_bus_cfg_read(pci_bus_t *bus, int dev, uint32_t fn, uint32_t reg) {
    pci_device_t *d = pci_bus_device(bus, dev);
    // Absent device, or a function no multi-function device implements:
    // all-ones.  This is the entire empty-slot model.
    if (!d || fn != 0)
        return 0xFFFFFFFFu;
    return pci_cfg_read(d, reg & 0xFCu);
}

void pci_bus_cfg_write(pci_bus_t *bus, int dev, uint32_t fn, uint32_t reg, uint32_t byte, uint8_t value) {
    pci_device_t *d = pci_bus_device(bus, dev);
    if (!d || fn != 0)
        return; // writes to an absent device vanish
    pci_cfg_write(d, reg & 0xFCu, byte, value);
}

// === Slot table =============================================================

void pci_init(pci_root_t *root, const pci_slot_decl_t *slots) {
    if (!root)
        return;
    root->slots = slots;
}

const pci_slot_decl_t *pci_slot_decl_get(pci_root_t *root, int slot) {
    if (!root || !root->slots)
        return NULL;
    for (const pci_slot_decl_t *s = root->slots; s->slot != 0; s++) {
        if (s->slot == slot)
            return s;
    }
    return NULL;
}

pci_device_t *pci_slot_device(pci_root_t *root, int slot) {
    if (!root || slot < 0 || slot >= PCI_MAX_SLOTS)
        return NULL;
    return root->slot_dev[slot];
}

const pci_card_kind_t *pci_seated_kind(pci_root_t *root, int slot) {
    if (!root || slot < 0 || slot >= PCI_MAX_SLOTS)
        return NULL;
    return root->seated_kind[slot];
}

// The card a SOCKET seats: the boot document's entry for it (machine_slots.c
// validated that the card fits), else the declared default_card (NULL = the
// socket ships empty).
static const char *socket_card_id(const pci_slot_decl_t *s, const slot_opts_t *e) {
    if (e && e->empty)
        return NULL;
    if (e && e->card[0])
        return e->card;
    // The slot's factory card -- unless it needs an expansion ROM nobody
    // offers, which leaves the socket empty (and a stand-in, if the machine
    // has one, in its place).
    const pci_card_kind_t *k = s->default_card ? pci_card_find(s->default_card) : NULL;
    if (k && k->requires_prom && !prom_card_resolvable(pci_card_rom_id(k), NULL))
        return NULL;
    return s->default_card;
}

bool pci_slot_entry_check(const pci_slot_decl_t *slots, const char *model, const slot_opts_t *e, bool roms_final,
                          char *why, size_t why_len) {
    const pci_slot_decl_t *d = NULL;
    for (const pci_slot_decl_t *s = slots; s && s->slot; s++) {
        if (s->slot == e->slot)
            d = s;
    }
    if (!d || d->kind == PCI_SLOT_ABSENT)
        return card_refuse(why, why_len, "PCI slot %d on model '%s' takes no card", e->slot, model);
    const pci_card_kind_t *k = NULL;
    bool named = false;
    if (e->empty) {
        if (d->kind != PCI_SLOT_SOCKET)
            return card_refuse(why, why_len, "PCI slot %d on model '%s' is built in and cannot be emptied", e->slot,
                               model);
    } else if (e->card[0]) {
        k = pci_card_find(e->card);
        if (!k) {
            const char *near = pci_card_suggest(e->card);
            if (near)
                return card_refuse(why, why_len, "unknown card id '%s' — did you mean '%s'? (see catalog.pci_cards)",
                                   e->card, near);
            return card_refuse(why, why_len, "unknown card id '%s' (see catalog.pci_cards)", e->card);
        }
        bool fits = d->kind == PCI_SLOT_SOCKET ? pci_card_fits_socket(d, k)
                                               : (d->builtin_card_id && strcmp(d->builtin_card_id, k->id) == 0);
        if (!fits)
            return card_refuse(why, why_len,
                               "card '%s' fits no slot on model '%s' (see catalog.profile(\"%s\").pci_slots)", e->card,
                               model, model);
        named = d->kind == PCI_SLOT_SOCKET;
    } else {
        k = pci_card_find(d->kind == PCI_SLOT_SOCKET ? d->default_card : d->builtin_card_id);
    }
    if (e->video_mode[0] || e->custom_mode[0])
        return card_refuse(why, why_len, "PCI slot %d takes no video mode (a PCI display card senses its monitor)",
                           e->slot);
    for (int i = 0; i < e->n_options; i++) {
        if (!pci_card_accepts_option(k, e->options[i].key, e->options[i].value))
            return card_refuse(why, why_len, "slot %d's card '%s' does not take option %s=%s", e->slot,
                               k ? k->id : "(none)", e->options[i].key, e->options[i].value);
    }
    if (!card_monitor_check(pci_card_monitors(k), e->monitor))
        return card_refuse(why, why_len, "monitor '%s' is not one slot %d's card '%s' drives", e->monitor, e->slot,
                           k ? k->id : "(none)");
    if (e->rom[0]) {
        prom_id_t pid;
        if (!prom_identify_card(e->rom, &pid))
            return card_refuse(
                why, why_len,
                "prom '%s' is not a recognised PCI expansion ROM (see catalog.proms.identify for what it is "
                "instead)",
                e->rom);
        if (!k || strcmp(pid.card_id, pci_card_rom_id(k)) != 0)
            return card_refuse(why, why_len, "prom '%s' is for card '%s', not slot %d's '%s'", e->rom, pid.card_id,
                               e->slot, k ? k->id : "(none)");
    }
    if (roms_final && named && k && k->requires_prom &&
        !prom_card_resolvable(pci_card_rom_id(k), e->rom[0] ? e->rom : NULL))
        return card_refuse(why, why_len,
                           "card '%s' (PCI slot %d) needs a PCI expansion ROM but no offered .prom file provides it",
                           k->id, e->slot);
    return true;
}

// ============================================================================
// The expansion ROM
// ============================================================================
// A card whose kind requires_prom runs its own FCode: the bus resolves it
// before the card is built (the image its checkpoint carries on a restore,
// else the slot's file or the offered candidates) and owns it as dev->rom.
// A device that declares a ROM BAR and backs it with nothing of its own gets
// the default face below: dev->rom as big-endian bytes, $FF past the image
// (an unprogrammed chip), writes ignored.  Reads have no side effects, so
// there is no peek.

static uint8_t rom_bar_read8(void *ctx, uint32_t off) {
    const pci_device_t *dev = (const pci_device_t *)ctx;
    if (!dev->rom || off >= dev->rom_size)
        return 0xFFu;
    return dev->rom[off];
}

static uint16_t rom_bar_read16(void *ctx, uint32_t off) {
    return (uint16_t)((rom_bar_read8(ctx, off) << 8) | rom_bar_read8(ctx, off + 1u));
}

static uint32_t rom_bar_read32(void *ctx, uint32_t off) {
    return ((uint32_t)rom_bar_read16(ctx, off) << 16) | rom_bar_read16(ctx, off + 2u);
}

static void rom_bar_write8(void *ctx, uint32_t off, uint8_t v) {
    const pci_device_t *dev = (const pci_device_t *)ctx;
    LOG(2, "slot %d: write to the expansion ROM at +$%05X = $%02X — ignored (it is a ROM)", dev->slot_index, off, v);
}

static void rom_bar_write16(void *ctx, uint32_t off, uint16_t v) {
    rom_bar_write8(ctx, off, (uint8_t)(v >> 8));
}

static void rom_bar_write32(void *ctx, uint32_t off, uint32_t v) {
    rom_bar_write8(ctx, off, (uint8_t)(v >> 24));
}

// The default ROM-BAR face (see above).
static const memory_interface_t pci_rom_bar_iface = {
    .read_uint8 = rom_bar_read8,
    .read_uint16 = rom_bar_read16,
    .read_uint32 = rom_bar_read32,
    .write_uint8 = rom_bar_write8,
    .write_uint16 = rom_bar_write16,
    .write_uint32 = rom_bar_write32,
};

// The expansion ROM a requires_prom kind runs, into *out (malloc'd, the
// caller's): the restored image when the checkpoint carried one, else the
// slot's file or the offered candidates.  False when none resolves.
static bool resolve_card_rom(const pci_card_kind_t *kind, const slot_opts_t *opts, const rom_image_t *restored,
                             rom_image_t *out) {
    *out = (rom_image_t){0};
    if (restored && restored->data && restored->size) {
        uint8_t *copy = (uint8_t *)malloc(restored->size);
        if (!copy)
            return false;
        memcpy(copy, restored->data, restored->size);
        out->data = copy;
        out->size = restored->size;
        return true;
    }
    uint8_t *buf = NULL;
    size_t size = 0;
    if (!prom_load_card(pci_card_rom_id(kind), opts->rom[0] ? opts->rom : NULL, &buf, &size, NULL))
        return false;
    out->data = buf;
    out->size = size;
    return true;
}

// A device's checkpoint part, opened before it is built and closed after
// (defined with the part's save, below).
static void device_part_open(config_t *cfg, checkpoint_t *cp, const char *name, rom_image_t *rom);
static void device_part_close(config_t *cfg, checkpoint_t *cp, pci_device_t *dev, const char *name);

// The bus's slot-entry check as a card_entry_check_fn.
static bool slot_entry_check_thunk(const void *slots, const char *model, const slot_opts_t *e, bool roms_final,
                                   char *why, size_t why_len) {
    return pci_slot_entry_check(slots, model, e, roms_final, why, why_len);
}

// A restore's slot table is a file the user supplied: every entry that seats
// a card goes through the checks machine.boot applies to a document's, bar
// the PROM file (the card's PROM comes from its own block).  A bad entry
// fails the restore, naming the slot.
static bool slot_table_valid(slot_opts_t *entry, const pci_slot_decl_t *slots, const char *model) {
    char why[256];
    int n = card_slot_table_check(entry, PCI_MAX_SLOTS, slot_entry_check_thunk, slots, model, why, sizeof why);
    if (n < 0)
        return true;
    if (!why[0])
        LOG(0, "Error: the checkpoint's PCI slot %d entry is malformed", n);
    else
        LOG(0, "Error: the checkpoint's PCI slot %d: %s", n, why);
    return false;
}

static void pci_slots_part_save(void *obj, checkpoint_t *cp) {
    pci_root_t *root = obj;
    system_write_checkpoint_data(cp, root->entry, sizeof(root->entry), "pci");
}

// The document's entry for `slot`, or NULL when it said nothing about it.
static const slot_opts_t *slot_entry(const pci_root_t *root, int slot) {
    if (slot < 0 || slot >= PCI_MAX_SLOTS || root->entry[slot].slot != slot || !slot)
        return NULL;
    return &root->entry[slot];
}

void pci_seat_slots(pci_root_t *root, checkpoint_t *cp) {
    if (!root)
        return;
    // A boot takes the slot entries from the document; a restore, from the
    // root's own block.
    machine_part_begin(root->cfg, cp, "pci");
    if (cp) {
        system_read_checkpoint_data(cp, root->entry, sizeof(root->entry), "pci");
        if (!slot_table_valid(root->entry, root->slots, root->cfg->machine->id))
            checkpoint_set_error(cp);
    } else {
        for (int i = 0; i < root->cfg->build_opts.n_slots; i++) {
            const slot_opts_t *e = &root->cfg->build_opts.slots[i];
            if (e->slot > 0 && e->slot < PCI_MAX_SLOTS)
                root->entry[e->slot] = *e;
        }
        // A built-in video's monitor is an argument of its construction, so
        // its slot entry carries the build's monitor, sense and connection (as
        // the NuBus seats do), and the table's block gives them back on a
        // restore.
        for (const pci_slot_decl_t *s = root->slots; s && s->slot != 0; s++) {
            if (s->kind != PCI_SLOT_BUILTIN || s->slot <= 0 || s->slot >= PCI_MAX_SLOTS)
                continue;
            root->entry[s->slot].slot = s->slot;
            if (pci_card_monitors(pci_card_find(s->builtin_card_id)))
                snprintf(root->entry[s->slot].monitor, sizeof root->entry[s->slot].monitor, "%s",
                         root->cfg->build_opts.builtin_monitor);
            root->entry[s->slot].sense = root->cfg->build_opts.builtin_sense;
            root->entry[s->slot].connected = root->cfg->build_opts.builtin_connected;
        }
    }
    machine_part(root->cfg, cp, "pci", pci_slots_part_save, root);
    if (root->slots) {
        // Which card classes the SOCKETS will supply.  Resolved in a first
        // pass so a BUILTIN_FALLBACK can stand down before it is built —
        // the machine's slot table lists the fallback last, but a socket
        // card must win regardless of declaration order.
        const char *socket_classes[PCI_MAX_SLOTS];
        int n_socket_classes = 0;
        for (const pci_slot_decl_t *s = root->slots; s->slot != 0; s++) {
            if (s->kind != PCI_SLOT_SOCKET)
                continue;
            const pci_card_kind_t *k = pci_card_find(socket_card_id(s, slot_entry(root, s->slot)));
            if (k && k->card_class && n_socket_classes < PCI_MAX_SLOTS)
                socket_classes[n_socket_classes++] = k->card_class;
        }

        for (const pci_slot_decl_t *s = root->slots; s->slot != 0; s++) {
            const pci_card_kind_t *kind = NULL;
            const slot_opts_t *entry = slot_entry(root, s->slot);
            switch (s->kind) {
            case PCI_SLOT_BUILTIN:
                kind = pci_card_find(s->builtin_card_id);
                break;
            case PCI_SLOT_BUILTIN_FALLBACK: {
                kind = pci_card_find(s->builtin_card_id);
                if (!kind || !kind->card_class)
                    break;
                for (int i = 0; i < n_socket_classes; i++) {
                    if (strcmp(socket_classes[i], kind->card_class) != 0)
                        continue;
                    LOG(1, "slot %d: '%s' stands down — a socket supplies a '%s' card", s->slot, kind->id,
                        kind->card_class);
                    kind = NULL;
                    break;
                }
                if (kind && !cp) {
                    fallback_seat(root, s);
                    entry = slot_entry(root, s->slot);
                }
                break;
            }
            case PCI_SLOT_SOCKET:
                kind = pci_card_find(socket_card_id(s, entry));
                break;
            case PCI_SLOT_ABSENT:
                continue;
            }
            // A variant is built by the card it is a variant of.
            const pci_card_kind_t *builder = pci_card_base(kind);
            if (!builder || (!builder->init && !builder->factory))
                continue;
            if (s->slot < 0 || s->slot >= PCI_MAX_SLOTS) {
                LOG(0, "slot %d out of range; ignored", s->slot);
                continue;
            }
            // Resolve the bus BEFORE building anything, so a mis-declared
            // slot cannot leak a device nothing owns.
            pci_bus_t *bus = pci_bus_by_index(root, s->bus);
            if (!bus) {
                LOG(0, "slot %d names bus %d, which this machine does not have", s->slot, s->bus);
                continue;
            }
            // Each seated card is a part of its own, after the slot table: on a
            // restore its block gives the expansion ROM it runs, which the
            // factory takes, then its config header and state.
            char part[32];
            snprintf(part, sizeof part, "pci.slot.%d", s->slot);
            rom_image_t rom;
            device_part_open(root->cfg, cp, part, &rom);
            // A slot the document says nothing about builds with the card's
            // defaults.
            slot_opts_t seat = {.slot = s->slot, .sense = MACHINE_SENSE_NONE};
            if (entry)
                seat = *entry;
            // A display card always reads a definite monitor: the entry's, else
            // its kind's first row (whose sense the connector then reads).
            if (!seat.monitor[0] && pci_card_monitors(kind))
                card_entry_set_monitor(&seat, card_monitor_row(pci_card_monitors(kind), ""));
            const slot_opts_t *opts = &seat;
            // A card that runs its own FCode is useless without it: Open
            // Firmware runs it to build the node, and Mac OS loads the ndrv
            // the same image publishes.  A card the document named that cannot
            // resolve one has already failed machine.boot's validation;
            // reaching here with nothing means a slot DEFAULT could not
            // resolve, which degrades to an empty slot with a log rather than
            // killing the boot.
            rom_image_t prom = {0};
            pci_device_t *dev = NULL;
            if (kind->requires_prom && !resolve_card_rom(kind, opts, &rom, &prom))
                LOG(0,
                    "slot %d: no expansion ROM available for the %s — the card cannot enumerate without its own "
                    "FCode, so the slot is left empty",
                    s->slot, kind->display_name ? kind->display_name : kind->id);
            else {
                slot_opts_t merged;
                dev = pci_card_construct(builder, bus, s->slot, root->cfg,
                                         kind->requires_prom ? &prom : (rom.data ? &rom : NULL),
                                         variant_opts(kind, opts, &merged));
            }
            free((void *)rom.data);
            if (dev && prom.data) {
                // The bus owns the ROM the card runs (pci_root_delete frees it)
                dev->rom = (uint8_t *)prom.data;
                dev->rom_size = prom.size;
                prom.data = NULL;
            }
            free((void *)prom.data);
            // A declared ROM BAR the device backs with nothing: the default face
            if (dev && dev->decl && dev->decl->rom_size && dev->backing[PCI_ROM_BAR_INDEX].kind == PCI_BACKING_NONE)
                pci_bar_backing_iface(dev, PCI_ROM_BAR_INDEX, &pci_rom_bar_iface, dev);
            if (!dev) {
                LOG(1, "slot %d card factory '%s' returned NULL", s->slot, kind->id);
                if (cp) {
                    LOG(0, "Error: the checkpoint's PCI slot %d card '%s' could not be built", s->slot, kind->id);
                    checkpoint_set_error(cp);
                }
                machine_part_cancel(root->cfg);
                continue;
            }
            pci_bus_add_device(bus, dev, s->device);
            if (pci_bus_device(bus, s->device) != dev) {
                // The IDSEL was already taken (a slot table that names one
                // twice): the device is unreachable, so drop it rather than
                // leave a phantom nobody frees.
                LOG(0, "slot %d: device %d on bus %d is already seated; '%s' dropped", s->slot, s->device, s->bus,
                    kind->id);
                machine_part_cancel(root->cfg);
                dev->bus = NULL; // never seated
                pci_device_free(dev, root->cfg);
                continue;
            }
            bus->owns[s->device] = true; // our factory made it; we free it
            root->slot_dev[s->slot] = dev;
            root->seated_kind[s->slot] = kind;
            // Seed the interrupt LINE register: early Apple OF publishes
            // AAPL,interrupts and the OSes copy the number into $3C, so
            // the slot table and the header cannot disagree.
            dev->cfg.interrupt_line = (uint8_t)s->int_line;
            device_part_close(root->cfg, cp, dev, part);
        }
    }
    // machine.pci's tree is built by the install step (system_install), like
    // machine.nubus's.
}

void pci_root_delete(pci_root_t *root) {
    if (!root)
        return;
    // Drop the object-model trees before the devices they read go away
    // (ownership-checked: on checkpoint restore this root may already have
    // been superseded by the new machine's tree).
    pci_objects_teardown_owned(root);
    for (int i = 0; i < root->bus_count; i++) {
        pci_bus_t *bus = root->bus[i];
        for (int d = 0; d < PCI_MAX_DEVICES; d++) {
            pci_device_t *dev = bus->dev[d];
            if (!dev)
                continue;
            if (bus->owns[d])
                pci_device_free(dev, bus->cfg); // teardown, ROM, bus-allocated priv, the device
            else if (dev->ops && dev->ops->teardown)
                dev->ops->teardown(dev, bus->cfg);
            bus->dev[d] = NULL;
        }
        g_pci_decode_gen++;
        free(bus);
        root->bus[i] = NULL;
    }
    free(root);
}

// === Lifecycle fan-outs =====================================================

// Collect every seated device in canonical (bus index, device number)
// order — the order the positional checkpoint stream and every fan-out
// below walk, so save and restore can never fall out of step.
static int pci_collect(pci_root_t *root, pci_device_t **out, int max) {
    int n = 0;
    for (int b = 0; b < root->bus_count; b++) {
        for (int d = 0; d < PCI_MAX_DEVICES && n < max; d++) {
            if (root->bus[b]->dev[d])
                out[n++] = root->bus[b]->dev[d];
        }
    }
    return n;
}

#define PCI_MAX_TOTAL_DEVICES (PCI_MAX_BUSES * PCI_MAX_DEVICES)

// The largest expansion ROM a device's block may carry.
#define DEVICE_ROM_MAX (256u * 1024u)

// A device's block: its expansion ROM (none for most), its config header,
// then its own state.  The ROM is always in the block, so a checkpoint
// restores the card it was saved with whatever PROM files the host offers now.
static void pci_device_part_save(void *obj, checkpoint_t *cp) {
    pci_device_t *dev = obj;
    checkpoint_write_blob(cp, dev->rom, dev->rom ? (uint32_t)dev->rom_size : 0, "pci.rom");
}

// A device's config header and state, its own part after its ROM's.
static void pci_device_state_save(void *obj, checkpoint_t *cp) {
    pci_device_t *dev = obj;
    system_write_checkpoint_data(cp, &dev->cfg, sizeof(dev->cfg), "pci.cfg");
    if (dev->ops && dev->ops->checkpoint_save)
        dev->ops->checkpoint_save(dev, cp);
}

// A device's config header and state, loaded over the device as built.
static void pci_device_state_load(void *obj, checkpoint_t *cp) {
    pci_device_t *dev = obj;
    system_read_checkpoint_data(cp, &dev->cfg, sizeof(dev->cfg), "pci.cfg");
    if (dev->ops && dev->ops->checkpoint_restore)
        dev->ops->checkpoint_restore(dev, cp);
}

// Open the part `name` and, on a restore, read the expansion ROM its block
// begins with into *rom (data owned by the caller; size 0 for none).
static void device_part_open(config_t *cfg, checkpoint_t *cp, const char *name, rom_image_t *rom) {
    *rom = (rom_image_t){0};
    machine_part_begin(cfg, cp, name);
    if (!cp)
        return;
    uint32_t size = 0;
    uint8_t *data = checkpoint_read_blob(cp, DEVICE_ROM_MAX, &size, "pci.rom");
    *rom = (rom_image_t){.data = data, .size = size};
}

// Register a built device as the open part (its ROM), and its config header
// and state as the part "<name>.state", loaded once the machine is built.
static void device_part_close(config_t *cfg, checkpoint_t *cp, pci_device_t *dev, const char *name) {
    machine_part(cfg, cp, name, pci_device_part_save, dev);
    char state[40];
    snprintf(state, sizeof state, "%s.state", name);
    machine_part_obj(cfg, cp, state, pci_device_state_save, pci_device_state_load, dev);
}

void pci_device_part(config_t *cfg, checkpoint_t *cp, pci_device_t *dev, const char *name) {
    rom_image_t rom;
    device_part_open(cfg, cp, name, &rom);
    if (rom.data) {
        // A board chip carries no expansion ROM; a block that says otherwise
        // was not written by this machine.
        LOG(0, "Error: the checkpoint gives board device '%s' an expansion ROM", name);
        checkpoint_set_error(cp);
        free((void *)rom.data);
    }
    device_part_close(cfg, cp, dev, name);
}

void pci_replay_decode(pci_root_t *root) {
    if (!root)
        return;
    pci_device_t *devs[PCI_MAX_TOTAL_DEVICES];
    int n = pci_collect(root, devs, PCI_MAX_TOTAL_DEVICES);
    for (int i = 0; i < n; i++)
        pci_device_regions_changed(devs[i]);
}

void pci_reset(pci_root_t *root) {
    if (!root)
        return;
    pci_device_t *devs[PCI_MAX_TOTAL_DEVICES];
    int n = pci_collect(root, devs, PCI_MAX_TOTAL_DEVICES);
    for (int i = 0; i < n; i++) {
        pci_cfg_reset(devs[i]);
        pci_device_regions_changed(devs[i]);
        if (devs[i]->ops && devs[i]->ops->reset)
            devs[i]->ops->reset(devs[i], root->cfg);
    }
}

// The power-cycle default: a device with VRAM comes up as a cold one does --
// power-on registers, VRAM lost, the raster black -- rather than showing the
// last session's picture until its ROM redraws (the NuBus default's twin).
static void pci_device_power_on_default(pci_device_t *dev, config_t *cfg) {
    uint8_t *vram = NULL;
    size_t size = dev->ops->vram ? dev->ops->vram(dev, &vram) : 0;
    if (!size || !vram)
        return; // nothing the power held
    // Registers first: the blank below paints the power-on raster
    if (dev->ops->reset)
        dev->ops->reset(dev, cfg);
    memset(vram, 0, size);
    if (dev->ops->display)
        display_blank_raster(dev->ops->display(dev));
}

void pci_power_on(pci_root_t *root) {
    if (!root)
        return;
    pci_device_t *devs[PCI_MAX_TOTAL_DEVICES];
    int n = pci_collect(root, devs, PCI_MAX_TOTAL_DEVICES);
    for (int i = 0; i < n; i++) {
        if (!devs[i]->ops)
            continue;
        if (devs[i]->ops->power_on)
            devs[i]->ops->power_on(devs[i], root->cfg);
        else
            pci_device_power_on_default(devs[i], root->cfg);
    }
}

void pci_tick_vbl(pci_root_t *root) {
    if (!root)
        return;
    pci_device_t *devs[PCI_MAX_TOTAL_DEVICES];
    int n = pci_collect(root, devs, PCI_MAX_TOTAL_DEVICES);
    for (int i = 0; i < n; i++) {
        if (devs[i]->ops && devs[i]->ops->on_vbl)
            devs[i]->ops->on_vbl(devs[i], root->cfg);
    }
}

// A stand-in that seats takes the place of the display card it stands in for:
// that card's monitor (the first socket's default card's first monitor, as
// the stand-in's own row for that monitor; else the stand-in's default), and
// the connection when no other display device has it.
static void fallback_seat(pci_root_t *root, const pci_slot_decl_t *s) {
    slot_opts_t *e = &root->entry[s->slot];
    bool taken = root->cfg->build_opts.builtin_connected;
    for (int i = 0; i < PCI_MAX_SLOTS; i++)
        taken |= i != s->slot && root->entry[i].connected;
    const nubus_monitor_t *stood_for = NULL;
    for (const pci_slot_decl_t *x = root->slots; x->slot && !stood_for; x++)
        if (x->kind == PCI_SLOT_SOCKET && x->default_card)
            stood_for = card_monitor_row(pci_card_monitors(pci_card_find(x->default_card)), "");
    const nubus_monitor_t *own = pci_card_monitors(pci_card_find(s->builtin_card_id));
    const nubus_monitor_t *row = card_monitor_row(own, "");
    for (const nubus_monitor_t *m = own; stood_for && m && m->id; m++)
        if (m->monitor && stood_for->monitor && strcmp(m->monitor, stood_for->monitor) == 0) {
            row = m;
            break;
        }
    e->slot = s->slot;
    card_entry_set_monitor(e, row);
    e->connected = !taken;
}

pci_device_t *pci_connected_display_card(pci_root_t *root) {
    // A pass-through 3D card (the Voodoo2) sits between the display card and
    // the monitor and answers display() only while it holds the output:
    // then the monitor shows it, whichever device it is connected to.
    for (int i = 0; root && i < PCI_MAX_SLOTS; i++) {
        pci_device_t *dev = root->slot_dev[i];
        const pci_card_kind_t *k = pci_seated_kind(root, i);
        if (dev && k && k->card_class && strcmp(k->card_class, "3d") == 0 && dev->ops && dev->ops->display &&
            dev->ops->display(dev))
            return dev;
    }
    for (int i = 0; root && i < PCI_MAX_SLOTS; i++) {
        pci_device_t *dev = root->slot_dev[i];
        if (dev && root->entry[i].connected && dev->ops && dev->ops->display)
            return dev;
    }
    return NULL;
}

display_t *pci_connected_display(pci_root_t *root) {
    pci_device_t *dev = pci_connected_display_card(root);
    return dev ? dev->ops->display(dev) : NULL;
}

// === Slot interrupts ========================================================

// Drive a slot's strapped INTA-D line through the machine substrate: the
// bus owns the aggregate, the chipset owns HOW the line reaches the CPU
// (TNT → Grand Central externals 23-25 / 27-29).  pci.c stays
// machine-agnostic — no cfg->machine chipset pokes here.
static void pci_route_slot_irq(config_t *cfg, int slot, bool active) {
    if (cfg && cfg->machine && cfg->machine->substrate->pci_slot_irq)
        cfg->machine->substrate->pci_slot_irq(cfg, slot, active);
}

// Like the NuBus side, the PCI root keeps NO aggregate of asserted slot
// lines: the chipset owns the OR, and the mask here was maintained and
// checkpointed but read by nothing.  See the note above nubus_assert_irq
// before reintroducing it.
void pci_assert_irq(pci_device_t *dev) {
    if (!dev || !dev->bus || dev->slot_index <= 0 || dev->slot_index >= PCI_MAX_SLOTS)
        return;
    pci_route_slot_irq(dev->bus->cfg, dev->slot_index, /*active*/ true);
}

void pci_deassert_irq(pci_device_t *dev) {
    if (!dev || !dev->bus || dev->slot_index <= 0 || dev->slot_index >= PCI_MAX_SLOTS)
        return;
    pci_route_slot_irq(dev->bus->cfg, dev->slot_index, /*active*/ false);
}

// === Bus mastering ==========================================================

// May `dev` master the bus right now?  Seated, on a bus with a machine
// behind it, and its driver has set BUS_MASTER_EN.
static bool dma_permitted(const pci_device_t *dev, const char *dir, uint32_t phys, uint32_t len) {
    if (!dev || !dev->bus || !dev->bus->cfg)
        return false;
    if (!(dev->cfg.command & PCI_CMD_MASTER)) {
        // Logged rather than silent: a driver that forgets the bit hangs
        // waiting on a transfer that never happens, and this line says why.
        LOG(1, "%s: DMA %s of %u bytes at $%08X refused: BUS_MASTER_EN is clear",
            dev->ops && dev->ops->name ? dev->ops->name(dev) : "device", dir, (unsigned)len, (unsigned)phys);
        return false;
    }
    return true;
}

// Does [phys, phys+len) lie wholly inside the machine's RAM?
static bool dma_in_ram(const config_t *cfg, uint32_t phys, uint32_t len) {
    return cfg->memory_map && phys < cfg->ram_size && len <= cfg->ram_size - phys;
}

uint32_t pci_dma_read(pci_device_t *dev, uint32_t phys, void *buf, uint32_t len) {
    uint8_t *out = (uint8_t *)buf;
    if (!dma_permitted(dev, "read", phys, len)) {
        memset(out, 0xFF, len); // nothing drove the bus: all-ones
        return 0;
    }
    config_t *cfg = dev->bus->cfg;
    bool rev = dev->bus->lane_reverse;
    if (dma_in_ram(cfg, phys, len)) {
        const uint8_t *ram = ram_native_pointer(cfg->memory_map, 0);
        if (!rev)
            memcpy(out, ram + phys, len);
        else
            // The XOR never leaves the aligned 8-byte group, so a block
            // inside RAM stays inside RAM.
            for (uint32_t i = 0; i < len; i++)
                out[i] = ram[(phys + i) ^ 7u];
        return len;
    }
    // Device space or a range straddling the end of RAM: the slow path.
    for (uint32_t i = 0; i < len; i++)
        out[i] = memory_read_uint8_slow(rev ? ((phys + i) ^ 7u) : (phys + i));
    return len;
}

uint32_t pci_dma_write(pci_device_t *dev, uint32_t phys, const void *buf, uint32_t len) {
    const uint8_t *in = (const uint8_t *)buf;
    if (!dma_permitted(dev, "write", phys, len))
        return 0;
    config_t *cfg = dev->bus->cfg;
    bool rev = dev->bus->lane_reverse;
    if (dma_in_ram(cfg, phys, len)) {
        uint8_t *ram = ram_native_pointer(cfg->memory_map, 0);
        if (!rev)
            memcpy(ram + phys, in, len);
        else
            for (uint32_t i = 0; i < len; i++)
                ram[(phys + i) ^ 7u] = in[i];
        return len;
    }
    // Device space or a range straddling the end of RAM: byte writes.
    if (!rev) {
        memory_write_bytes_slow(phys, in, len);
        return len;
    }
    for (uint32_t i = 0; i < len; i++)
        memory_write_uint8_slow((phys + i) ^ 7u, in[i]);
    return len;
}
