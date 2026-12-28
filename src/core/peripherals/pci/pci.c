// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// pci.c
// The PCI bus controller: device tables, config dispatch, bridge-window
// decode, the card-kind registry, the slot plan and the interrupt and DMA
// paths.  See pci.h and docs/internals/core/peripherals/pci.md.
//
// Nothing here knows about any machine: a family creates a bus per host
// bridge, hands the bus its decode windows, seats its own builtin devices
// and seats the cards its slots were built with (pci_bus_seat_cards).  The two facts that make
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
#include "card_slots.h"
#include "checkpoint.h"
#include "config_space.h"
#include "display.h"
#include "log.h"
#include "machine_profile.h"
#include "prom.h"
#include "scheduler.h"
#include "system_internal.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

LOG_USE_CLASS(pci_slot);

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
    uint8_t *(*host_page)(void *ctx, uint32_t off); // a BAR's host pages (pci_bar_backing_host)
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
    bool host_mapped; // some page resolved to a device's host memory since the last redecode
} pci_window_t;

// Bumped wherever what a window decodes can change: a header write or load,
// a region declared, a device seated.  Every window's decode table rebuilds
// on its next access after a bump, from the devices' headers.
static uint32_t s_pci_decode_gen = 1;

struct pci_bus {
    config_t *cfg;
    char name[24];
    int index; // the family's bus numbering (slot decls name it)
    pci_device_t *dev[PCI_MAX_DEVICES];
    pci_window_t window[PCI_MAX_WINDOWS];
    int window_count;
    // Whether the bridge is reversing byte lanes (pci.h): its register, read
    // through the bridge.  NULL: straight lanes.
    bool (*lane_reversed)(void *ctx);
    void *lane_ctx;
    // The bridge's master-abort policy (pci_bus_set_abort_policy): NULL =
    // every unclaimed access faults, the Bandit contract.
    bool (*abort_faults)(void *ctx, bool write);
    void *abort_ctx;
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

static const pci_card_kind_t *const s_card_registry[] = {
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
    return s_card_registry;
}

const pci_card_kind_t *pci_card_find(const char *id) {
    return card_registry_find((const void *const *)s_card_registry, id);
}

const char *pci_card_suggest(const char *id) {
    return card_registry_suggest((const void *const *)s_card_registry, id);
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

// What option_value_index returns when the row has no such value.
#define PCI_OPTION_NONE (-1)

// The index of `value` among `row`'s values, or -1.
static int option_value_index(const pci_card_option_t *row, const char *value) {
    for (int i = 0; row && row->values && row->values[i]; i++) {
        if (strcmp(row->values[i], value) == 0)
            return i;
    }
    return PCI_OPTION_NONE;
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

// The entry a variant's base card is built from, into `out`: `opts` with
// each of the variant's defaults the entry does not name itself added (just
// `opts` for a kind that is no variant).
static void variant_opts(const pci_card_kind_t *kind, const slot_opts_t *opts, slot_opts_t *out) {
    slot_opts_t *scratch = out; // `opts` and `out` are distinct entries
    *scratch = *opts;
    if (!kind->variant_defaults)
        return;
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
    uint8_t *(*host_page)(void *ctx, uint32_t off);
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
            if (bk->kind == PCI_BACKING_NONE || !pci_cfg_bar_enabled(dev, b))
                continue;
            // The ROM BAR and every memory BAR live in memory space; only
            // an I/O-kind BAR answers an I/O window.
            bool is_io = (b < PCI_NUM_BARS && dev->decl && dev->decl->bar[b].kind == PCI_BAR_IO);
            if ((w->space == PCI_SPACE_IO) != is_io)
                continue;
            uint32_t size = pci_cfg_bar_size(dev, b);
            if (!size)
                continue;
            w->range[n++] = (pci_range_t){.lo = pci_cfg_bar_base(dev, b),
                                          .span = size,
                                          .iface = bk->iface,
                                          .ctx = bk->ctx,
                                          .host_page = bk->host_page,
                                          .bar = true};
        }
        // Then the non-BAR regions: parts that predate BAR-based I/O decode
        // at strapped addresses, and a sparse decoder answers only its own
        // congruence class inside the span (card.h).
        // The command register gates them as it gates a BAR.
        for (int r = 0; r < PCI_FIXED_REGIONS; r++) {
            const pci_fixed_region_t *fr = &dev->fixed[r];
            uint16_t gate = (fr->space == PCI_SPACE_IO) ? PCI_CMD_IO_SPACE : PCI_CMD_MEM_SPACE;
            if (!fr->iface || !(dev->cfg.command & gate) || fr->space != w->space)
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
    w->range_gen = s_pci_decode_gen;
}

// Locate whatever decodes `pci_addr` in `w`'s space.  False when nothing
// does — which is the fault path, and the whole BART contract.
static bool window_locate(const pci_window_t *cw, uint32_t pci_addr, pci_decode_t *out) {
    pci_window_t *w = (pci_window_t *)cw; // the decode table is a cache of the bus state
    if (__builtin_expect(w->range_gen != s_pci_decode_gen, 0))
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
        out->host_page = r->host_page;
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
    return pci_bus_lane_reverse(w->bus) ? (offset ^ (8u - size)) : offset;
}

// A claimed region's read: the guest's, or an inspection's through the
// device's peek_* (memory_interface_t), falling back to read_* where the
// device has none and composing a missing width from the narrower peek, as
// memory_debug_read_* does for a device mapped directly.
// By the interface contract (memory.h, memory_iface_*): a width the card's
// interface leaves NULL is composed from the narrower ones, as the memory
// map does for a board device.
static uint8_t decode_read8(const pci_decode_t *d, uint32_t sub, bool peek) {
    return memory_iface_read8(d->iface, d->ctx, sub, peek);
}
static uint16_t decode_read16(const pci_decode_t *d, uint32_t sub, bool peek) {
    return peek ? memory_iface_peek16(d->iface, d->ctx, sub) : memory_iface_read16(d->iface, d->ctx, sub);
}
static uint32_t decode_read32(const pci_decode_t *d, uint32_t sub, bool peek) {
    return peek ? memory_iface_peek32(d->iface, d->ctx, sub) : memory_iface_read32(d->iface, d->ctx, sub);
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
        return pci_bus_lane_reverse(w->bus) ? __builtin_bswap16(v) : v;
    }
    uint32_t v = decode_read32(&d, d.sub, peek);
    return pci_bus_lane_reverse(w->bus) ? __builtin_bswap32(v) : v;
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
    memory_iface_write8(d.iface, d.ctx, d.sub, value);
}

static void window_write16(void *ctx, uint32_t offset, uint16_t value) {
    const pci_window_t *w = (const pci_window_t *)ctx;
    pci_decode_t d;
    offset = lane_offset(w, offset, 2);
    if (!window_locate(w, window_pci_addr(w, offset), &d)) {
        window_fault(w, offset, true);
        return;
    }
    memory_iface_write16(d.iface, d.ctx, d.sub, pci_bus_lane_reverse(w->bus) ? __builtin_bswap16(value) : value);
}

static void window_write32(void *ctx, uint32_t offset, uint32_t value) {
    const pci_window_t *w = (const pci_window_t *)ctx;
    pci_decode_t d;
    offset = lane_offset(w, offset, 4);
    if (!window_locate(w, window_pci_addr(w, offset), &d)) {
        window_fault(w, offset, true);
        return;
    }
    memory_iface_write32(d.iface, d.ctx, d.sub, pci_bus_lane_reverse(w->bus) ? __builtin_bswap32(value) : value);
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
            bus[i] = bytes[pci_bus_lane_reverse(w->bus) ? i ^ 7u : i];
        d0.iface->write_line(d0.ctx, d0.sub, bus);
        return;
    }
    for (uint32_t o = 0; o < MEM_LINE_SIZE; o += 4)
        window_write32(ctx, offset + o, LOAD_BE32(bytes + o));
}

// Resolve one window page for the fast tables (memory.h, mem_dev_desc_t):
// the window interface's resolve_page.  A page resolves when a single BAR
// decodes all of it linearly; anything else (a fixed or sparse region, a
// partial claim, nothing) stays on the window's per-access path.
static bool window_resolve_page(void *ctx, uint32_t offset, mem_dev_desc_t *out) {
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
    out->lane_reverse = pci_bus_lane_reverse(w->bus) ? 1 : 0;
    return true;
}

// The window's claim (memory.h): each page of it decodes to the window,
// unless one BAR decodes the whole page linearly, its device maps the page
// as host bytes (pci_bar_backing_host) and the lanes are straight: then the
// page is that host memory.
static void window_claim_resolve(void *owner, uint32_t page, decode_side_t *rd, decode_side_t *wr) {
    pci_window_t *w = owner;
    uint32_t offset = (page << MEM_PAGE_SHIFT) - w->map_base;
    uint32_t a0 = window_pci_addr(w, offset), a1 = window_pci_addr(w, offset + MEM_PAGE_SIZE - 1);
    pci_decode_t d0, d1;
    if (w->space == PCI_SPACE_MEM && a1 - a0 == MEM_PAGE_SIZE - 1 && !pci_bus_lane_reverse(w->bus) &&
        window_locate(w, a0, &d0) && d0.bar && d0.host_page && window_locate(w, a1, &d1) && d1.ctx == d0.ctx &&
        d1.sub - d0.sub == MEM_PAGE_SIZE - 1) {
        uint8_t *host = d0.host_page(d0.ctx, d0.sub);
        if (host) {
            w->host_mapped = true;
            *rd = *wr = (decode_side_t){.kind = DECODE_HOST, .host = host};
            return;
        }
    }
    *rd = *wr = (decode_side_t){.kind = DECODE_DEVICE, .dev = &w->iface, .dev_context = w, .base_addr = w->map_base};
}

// The bus's decode changed in a way a host-mapped page may depend on: every
// window that mapped one is resolved again.
static void bus_host_pages_changed(pci_bus_t *bus) {
    if (!bus || !bus->cfg || !bus->cfg->memory_map)
        return;
    for (int i = 0; i < bus->window_count; i++) {
        pci_window_t *w = &bus->window[i];
        if (!w->host_mapped)
            continue;
        w->host_mapped = false;
        memory_decode_changed(bus->cfg->memory_map, w->map_base, w->size);
    }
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
    w->iface.resolve_page = window_resolve_page;
    // The bridge's claim of the window: every page of it is the window,
    // which finds the BAR per access (and per page for the fast tables).
    memory_claim(
        bus->cfg->memory_map,
        &(decode_claim_t){
            .owner = w, .base = map_base, .size = size, .level = 1, .resolve = window_claim_resolve, .name = w->what});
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

void pci_bus_set_lane_source(pci_bus_t *bus, bool (*reversed)(void *ctx), void *ctx) {
    if (!bus)
        return;
    bus->lane_reversed = reversed;
    bus->lane_ctx = ctx;
    memory_dev_entries_flush(); // resolved window pages carry the lane mode
}

void pci_bus_lane_changed(pci_bus_t *bus) {
    memory_dev_entries_flush(); // resolved window pages carry the lane mode
    bus_host_pages_changed(bus); // and host pages show straight lanes only
    if (bus)
        LOG(2, "%s: byte lanes %s", bus->name,
            pci_bus_lane_reverse(bus) ? "REVERSED (little-endian client)" : "straight (big-endian)");
}

void pci_bus_set_abort_policy(pci_bus_t *bus, bool (*faults)(void *ctx, bool write), void *ctx) {
    if (!bus)
        return;
    bus->abort_faults = faults;
    bus->abort_ctx = ctx;
}

bool pci_bus_lane_reverse(const pci_bus_t *bus) {
    return bus && bus->lane_reversed && bus->lane_reversed(bus->lane_ctx);
}

// === Region backing =========================================================

void pci_bar_backing_iface(pci_device_t *dev, int bar, const memory_interface_t *iface, void *ctx) {
    if (!dev || bar < 0 || bar >= PCI_BAR_SLOTS)
        return;
    pci_bar_backing_t *bk = &dev->backing[bar];
    s_pci_decode_gen++;
    bk->kind = iface ? PCI_BACKING_IFACE : PCI_BACKING_NONE;
    bk->iface = iface;
    bk->ctx = ctx;
    bk->host_page = NULL;
    bus_host_pages_changed(dev->bus);
}

void pci_bar_backing_host(pci_device_t *dev, int bar, uint8_t *(*host_page)(void *ctx, uint32_t off)) {
    if (!dev || bar < 0 || bar >= PCI_BAR_SLOTS)
        return;
    dev->backing[bar].host_page = host_page;
    s_pci_decode_gen++;
    bus_host_pages_changed(dev->bus);
}

// Only the device's own host BARs are resolved again, where a window shows
// them once; a window that aliases its PCI range is resolved again whole.
void pci_bar_host_changed(pci_device_t *dev) {
    pci_bus_t *bus = dev ? dev->bus : NULL;
    if (!bus || !bus->cfg || !bus->cfg->memory_map)
        return;
    for (int i = 0; i < bus->window_count; i++) {
        pci_window_t *w = &bus->window[i];
        if (!w->host_mapped)
            continue;
        if ((uint64_t)w->pci_mask + 1u < w->size) {
            w->host_mapped = false;
            memory_decode_changed(bus->cfg->memory_map, w->map_base, w->size);
            continue;
        }
        for (int b = 0; b < PCI_BAR_SLOTS; b++) {
            uint32_t size = dev->backing[b].host_page && pci_cfg_bar_enabled(dev, b) ? pci_cfg_bar_size(dev, b) : 0;
            uint32_t off = pci_cfg_bar_base(dev, b) - w->pci_base;
            if (!size || off >= w->size)
                continue;
            memory_decode_changed(bus->cfg->memory_map, w->map_base + off, size < w->size - off ? size : w->size - off);
        }
    }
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
        s_pci_decode_gen++;
        return;
    }
    LOG(0, "%s: no free fixed-region slot (PCI_FIXED_REGIONS = %d)",
        (dev->ops && dev->ops->name) ? dev->ops->name(dev) : "device", PCI_FIXED_REGIONS);
}

// What `dev` decodes is a function of its header; the header changed, so the
// windows' decode tables and every resolved window page are dropped, and the
// next access decodes from the header as it is now.
void pci_device_regions_changed(pci_device_t *dev) {
    memory_dev_entries_flush(); // resolved window pages may have moved
    s_pci_decode_gen++; // and the windows' decode tables
    if (dev)
        bus_host_pages_changed(dev->bus); // and the host pages
}

// === Buses and devices ======================================================

pci_bus_t *pci_bus_create(config_t *cfg, const char *name, int index) {
    pci_bus_t *bus = cfg ? calloc(1, sizeof(*bus)) : NULL;
    if (!bus)
        return NULL;
    bus->cfg = cfg;
    bus->index = index;
    snprintf(bus->name, sizeof bus->name, "%s", name ? name : "PCI");
    return bus;
}

// The bus's windows are the owners of their memory claims (pci_bus_add_window),
// and the map has no way to drop a claim: the claims go with the map, which
// the machine's teardown frees after the bridge that deleted this bus (built
// first, destroyed last).  Nothing resolves a page in between -- the
// scheduler is stopped and the teardown is synchronous -- so the claims'
// owners may go first; a bus deleted while its map lives on is not.
void pci_bus_delete(pci_bus_t *bus) {
    if (!bus)
        return;
    for (int d = 0; d < PCI_MAX_DEVICES; d++)
        if (bus->dev[d])
            bus->dev[d]->bus = NULL; // its owner frees it
    s_pci_decode_gen++;
    free(bus);
}

void pci_bus_add_device(pci_bus_t *bus, pci_device_t *dev, int device_num) {
    if (!bus || !dev || device_num < 0 || device_num >= PCI_MAX_DEVICES)
        return;
    if (bus->dev[device_num] == dev)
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
    pci_device_regions_changed(dev); // a hardwired command register may
                                     // already decode (command_reset)
}

void pci_bus_remove_device(pci_bus_t *bus, pci_device_t *dev) {
    if (!bus || !dev || dev->device_num < 0 || dev->device_num >= PCI_MAX_DEVICES || bus->dev[dev->device_num] != dev)
        return;
    bus->dev[dev->device_num] = NULL;
    dev->bus = NULL;
    pci_device_regions_changed(dev);
    bus_host_pages_changed(bus); // its host pages go with it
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

const pci_slot_decl_t *pci_slot_decl_find(const pci_slot_decl_t *slots, int slot) {
    for (const pci_slot_decl_t *s = slots; s && s->slot != 0; s++) {
        if (s->slot == slot)
            return s;
    }
    return NULL;
}

// The card a SOCKET seats: the boot document's entry for it (machine_slots.c
// validated that the card fits), else the declared default_card (NULL = the
// socket ships empty).  Whether the factory card can run -- its expansion ROM
// offered on this host -- is the resolver's decision, made before the build
// (machine_slots_resolve empties the socket's entry when it cannot): the plan
// is a function of the description and the profile alone.
static const char *socket_card_id(const pci_slot_decl_t *s, const slot_opts_t *e) {
    if (e && e->empty)
        return NULL;
    if (e && e->card[0])
        return e->card;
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
    LOG(1, "slot %d: write to the expansion ROM at +$%05X = $%02X — ignored (it is a ROM)", dev->slot_index, off, v);
}

static void rom_bar_write16(void *ctx, uint32_t off, uint16_t v) {
    rom_bar_write8(ctx, off, (uint8_t)(v >> 8));
}

static void rom_bar_write32(void *ctx, uint32_t off, uint32_t v) {
    rom_bar_write8(ctx, off, (uint8_t)(v >> 24));
}

// The default ROM-BAR face (see above).
const memory_interface_t pci_rom_bar_iface = {
    .read_uint8 = rom_bar_read8,
    .read_uint16 = rom_bar_read16,
    .read_uint32 = rom_bar_read32,
    .write_uint8 = rom_bar_write8,
    .write_uint16 = rom_bar_write16,
    .write_uint32 = rom_bar_write32,
};

bool pci_card_rom_copy(const rom_image_t *restored, rom_image_t *out) {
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
    // Nothing else: the resolver read the PROM (prom_load_card) and the
    // description names it by content; the build reads no file
    return false;
}

// The bus's slot-entry check as a card_entry_check_fn.
static bool slot_entry_check_thunk(const void *slots, const char *model, const slot_opts_t *e, bool roms_final,
                                   char *why, size_t why_len) {
    return pci_slot_entry_check(slots, model, e, roms_final, why, why_len);
}

bool pci_slot_seat_valid(const pci_slot_decl_t *slots, const char *model, slot_opts_t *entry) {
    return card_slot_seat_valid(entry, slot_entry_check_thunk, slots, model, "PCI", false);
}

// A stand-in that seats takes the place of the display card it stands in for:
// that card's monitor (the first socket's default card's first monitor, as
// the stand-in's own row for that monitor; else the stand-in's default), and
// the connection when no other display device has it.
static void fallback_seat(const pci_slot_decl_t *slots, const machine_slots_t *o, slot_opts_t *entry,
                          const pci_slot_decl_t *s) {
    slot_opts_t *e = &entry[s->slot];
    bool taken = o->builtin_connected;
    for (int i = 0; i < PCI_MAX_SLOTS; i++)
        taken |= i != s->slot && entry[i].connected;
    const nubus_monitor_t *stood_for = NULL;
    for (const pci_slot_decl_t *x = slots; x->slot && !stood_for; x++)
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

int pci_plan_slots(const pci_slot_decl_t *slots, const machine_slots_t *o, pci_slot_plan_t *out, int max) {
    // What the document said about each slot (the card a socket seats, its
    // ROM and options), or a restore's definite seats: the description.  A
    // slot it says nothing about has slot == 0.
    slot_opts_t entry[PCI_MAX_SLOTS];
    memset(entry, 0, sizeof entry);
    for (int i = 0; i < o->n_slots; i++) {
        const slot_opts_t *e = &o->slots[i];
        if (e->slot > 0 && e->slot < PCI_MAX_SLOTS)
            entry[e->slot] = *e;
    }
    if (!o->slots_definite) {
        // A built-in video's monitor is an argument of its construction, so
        // its slot entry carries the build's monitor, sense and connection (as
        // the NuBus seats do), and the description gives them back on a
        // restore.
        for (const pci_slot_decl_t *s = slots; s && s->slot != 0; s++) {
            if (s->kind != PCI_SLOT_BUILTIN || s->slot <= 0 || s->slot >= PCI_MAX_SLOTS)
                continue;
            entry[s->slot].slot = s->slot;
            if (pci_card_monitors(pci_card_find(s->builtin_card_id)))
                snprintf(entry[s->slot].monitor, sizeof entry[s->slot].monitor, "%s", o->builtin_monitor);
            entry[s->slot].sense = o->builtin_sense;
            entry[s->slot].connected = o->builtin_connected;
        }
    }
    // Which card classes the SOCKETS will supply, first, so a
    // BUILTIN_FALLBACK can stand down whatever the declaration order -- the
    // machine's slot table lists the fallback last, but a socket card must win
    // regardless.
    const char *socket_classes[PCI_MAX_SLOTS];
    int n_socket_classes = 0;
    for (const pci_slot_decl_t *s = slots; s && s->slot != 0; s++) {
        if (s->kind != PCI_SLOT_SOCKET || s->slot <= 0 || s->slot >= PCI_MAX_SLOTS)
            continue;
        const slot_opts_t *e = entry[s->slot].slot == s->slot ? &entry[s->slot] : NULL;
        const pci_card_kind_t *k = pci_card_find(socket_card_id(s, e));
        if (k && k->card_class && n_socket_classes < PCI_MAX_SLOTS)
            socket_classes[n_socket_classes++] = k->card_class;
    }
    int n = 0;
    for (const pci_slot_decl_t *s = slots; s && s->slot != 0 && n < max; s++) {
        if (s->kind == PCI_SLOT_ABSENT || s->slot <= 0 || s->slot >= PCI_MAX_SLOTS)
            continue;
        const pci_card_kind_t *kind = NULL;
        switch (s->kind) {
        case PCI_SLOT_BUILTIN:
            kind = pci_card_find(s->builtin_card_id);
            break;
        case PCI_SLOT_BUILTIN_FALLBACK:
            kind = pci_card_find(s->builtin_card_id);
            for (int i = 0; kind && kind->card_class && i < n_socket_classes; i++)
                if (strcmp(socket_classes[i], kind->card_class) == 0)
                    kind = NULL; // a socket supplies its class: it stands down
            if (kind && !o->slots_definite)
                fallback_seat(slots, o, entry, s);
            break;
        case PCI_SLOT_SOCKET:
            kind = pci_card_find(socket_card_id(s, entry[s->slot].slot == s->slot ? &entry[s->slot] : NULL));
            break;
        case PCI_SLOT_ABSENT:
            break;
        }
        pci_slot_plan_t *p = &out[n++];
        memset(p, 0, sizeof *p);
        p->decl = s;
        if (entry[s->slot].slot == s->slot)
            p->entry = entry[s->slot];
        // A variant is built by the card it is a variant of.
        const pci_card_kind_t *builder = pci_card_base(kind);
        if (!builder || !builder->init)
            continue;
        p->kind = kind;
        // A slot the document says nothing about builds with the card's
        // defaults; a display card always reads a definite monitor: the
        // entry's, else its kind's first row (whose sense the connector then
        // reads).
        slot_opts_t seat = {.slot = s->slot, .sense = MACHINE_SENSE_NONE};
        if (p->entry.slot)
            seat = p->entry;
        if (!seat.monitor[0] && pci_card_monitors(kind))
            card_entry_set_monitor(&seat, card_monitor_row(pci_card_monitors(kind), ""));
        variant_opts(kind, &seat, &p->seat);
        // A card that runs its own FCode is useless without it: Open
        // Firmware runs it to build the node, and Mac OS loads the ndrv the
        // same image publishes.  A card the document named that cannot
        // resolve one has already failed machine.boot's validation, and a
        // slot DEFAULT that could not was emptied by the resolver; a restore
        // carries the ROM with its description.  The plan asks no host.
    }
    return n;
}

// Every slot card the machine was built with, in slot order: the cards in
// its sockets and the soldered functions it names (a function's node
// registers a slot record as a socket's does, pci_class.c).
static int slot_cards(config_t *cfg, pci_device_t **out, int max) {
    int n = 0;
    for (int i = 1; i < MACHINE_SLOTS_MAX && n < max; i++) {
        card_slot_t *s = card_slot_find(cfg, i);
        if (s && s->card)
            out[n++] = s->card;
    }
    return n;
}

pci_device_t *pci_slot_device(config_t *cfg, int slot) {
    card_slot_t *s = card_slot_find(cfg, slot);
    return s ? s->card : NULL;
}

void pci_bus_seat_cards(config_t *cfg, pci_bus_t *bus, int bus_index) {
    for (const pci_slot_decl_t *d = cfg && cfg->machine ? cfg->machine->pci_slots : NULL; bus && d && d->slot; d++) {
        pci_device_t *dev = d->bus == bus_index ? pci_slot_device(cfg, d->slot) : NULL;
        if (!dev)
            continue;
        pci_bus_add_device(bus, dev, d->device);
        if (pci_bus_device(bus, d->device) != dev) {
            // The IDSEL was already taken (a slot table that names one twice):
            // the card is unreachable.
            LOG(0, "slot %d: device %d on bus %d is already seated; the card is not on the bus", d->slot, d->device,
                d->bus);
            continue;
        }
        // Seed the interrupt LINE register: early Apple OF publishes
        // AAPL,interrupts and the OSes copy the number into $3C, so the slot
        // table and the header cannot disagree.  Kept outside the header so
        // every RST# re-applies it (pci_class.c card_reset); a restore loads
        // the header over it.
        dev->interrupt_line_seed = (uint8_t)d->int_line;
        dev->cfg.interrupt_line = dev->interrupt_line_seed;
    }
}

void pci_bus_reset(pci_bus_t *bus) {
    for (int d = 0; bus && d < PCI_MAX_DEVICES; d++) {
        pci_device_t *dev = bus->dev[d];
        if (!dev || dev->slot_index > 0)
            continue; // a slot card: its object resets it
        pci_cfg_reset(dev);
        pci_device_regions_changed(dev);
        if (dev->ops && dev->ops->reset)
            dev->ops->reset(dev, bus->cfg);
    }
}

void pci_tick_vbl(config_t *cfg) {
    pci_device_t *devs[MACHINE_SLOTS_MAX];
    int n = slot_cards(cfg, devs, MACHINE_SLOTS_MAX);
    uint64_t now = scheduler_cpu_cycles(cfg->scheduler);
    for (int i = 0; i < n; i++) {
        pci_device_t *d = devs[i];
        if (d->vbl_at && now > d->vbl_at)
            d->vbl_period = now - d->vbl_at;
        d->vbl_at = now;
        if (d->ops && d->ops->on_vbl)
            d->ops->on_vbl(d, cfg);
    }
}

uint64_t pci_card_frame_pos(const pci_device_t *dev, config_t *cfg, uint64_t *period) {
    uint64_t p = dev->vbl_period;
    if (!p)
        p = cfg->machine && cfg->machine->freq >= 60u ? cfg->machine->freq / 60u : 1u;
    *period = p;
    uint64_t now = scheduler_cpu_cycles(cfg->scheduler);
    // Never ticked (a device no VBL drives): the raster free-runs from zero.
    return dev->vbl_at && now >= dev->vbl_at ? now - dev->vbl_at : now;
}

// === Slot interrupts ========================================================

// A slot card's strapped INTA-D is its slot's line (card_slots.h): the card
// drives it, and the board joins it, in its connect, to the interrupt
// controller input the slot table names (TNT: Grand Central externals 23-25 /
// 27-29; Gossamer: Heathrow).  The bus keeps NO aggregate of asserted slot
// lines: the chipset owns the OR.  See the note above nubus_assert_irq.
void pci_assert_irq(pci_device_t *dev) {
    if (!dev || !dev->bus || dev->slot_index <= 0 || dev->slot_index >= PCI_MAX_SLOTS)
        return;
    card_slot_drive_irq(dev->bus->cfg, dev->slot_index, /*active*/ true);
}

void pci_deassert_irq(pci_device_t *dev) {
    if (!dev || !dev->bus || dev->slot_index <= 0 || dev->slot_index >= PCI_MAX_SLOTS)
        return;
    card_slot_drive_irq(dev->bus->cfg, dev->slot_index, /*active*/ false);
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
    return cfg->memory_map && phys < memory_ram_size(cfg->memory_map) && len <= memory_ram_size(cfg->memory_map) - phys;
}

uint32_t pci_dma_read(pci_device_t *dev, uint32_t phys, void *buf, uint32_t len) {
    uint8_t *out = (uint8_t *)buf;
    if (!dma_permitted(dev, "read", phys, len)) {
        memset(out, 0xFF, len); // nothing drove the bus: all-ones
        return 0;
    }
    config_t *cfg = dev->bus->cfg;
    bool rev = pci_bus_lane_reverse(dev->bus);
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
    bool rev = pci_bus_lane_reverse(dev->bus);
    if (dma_in_ram(cfg, phys, len)) {
        uint8_t *ram = ram_native_pointer(cfg->memory_map, 0);
        // A bus master writing over cached code: the predecode cache and the
        // JIT drop what they derived from these bytes (memory.h).
        if (!rev) {
            memory_host_written(ram + phys, len);
            memcpy(ram + phys, in, len);
        } else {
            // Reversed lanes keep each byte within its aligned doubleword.
            uint32_t lo = phys & ~7u;
            memory_host_written(ram + lo, ((phys + len + 7u) & ~7u) - lo);
            for (uint32_t i = 0; i < len; i++)
                ram[(phys + i) ^ 7u] = in[i];
        }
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
