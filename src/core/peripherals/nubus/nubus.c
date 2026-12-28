// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// nubus.c
// NuBus, a library with no state: the card-kind registry, slot-entry
// validation, the slot plan, the slot-space mapping the holder does, and
// slot-IRQ routing.

#include "nubus.h"
#include "card.h"
#include "card_registry.h"
#include "card_slots.h"
#include "checkpoint.h"
#include "declrom.h"
#include "display.h"
#include "gs_assert.h"
#include "log.h"
#include "machine_profile.h"
#include "memory.h"
#include "scheduler.h"
#include "system_internal.h"
#include "vrom.h"

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

LOG_USE_CLASS(nubus_slot);

#define NUBUS_MAX_SLOTS 16 // slots are numbered $0..$F; we only populate $9..$E

// The bus-error window constants in nubus.h are spelled as literals because
// board descriptors are static initialisers; these pin them to the helpers
// they are meant to mirror, so a change to one spelling fails the build
// rather than drifting.
_Static_assert(NUBUS_BERR_LO == (0xF0000000u | (0x9u << 24)), "NUBUS_BERR_LO must equal nubus_slot_base(0x9)");
_Static_assert(NUBUS_BERR_HI == ((0xF0000000u | (0xEu << 24)) + 0x00FFFFFFu),
               "NUBUS_BERR_HI must equal nubus_slot_base(0xE) + 0xFFFFFF");
_Static_assert(NUBUS_BERR_HI_EXCL_SLOT_E == ((0xF0000000u | (0xDu << 24)) + 0x00FFFFFFu),
               "NUBUS_BERR_HI_EXCL_SLOT_E must equal nubus_slot_base(0xD) + 0xFFFFFF");

// === Card-kind registry =====================================================
//
// Single explicit list (no linker-section magic).  Adding a card driver
// is one extern + one entry.

extern const nubus_card_kind_t builtin_se30_video_kind; // machines/glue/builtin_se30_video.c
extern const nubus_card_kind_t mdc_8_24_kind; // cards/jmfb.c
extern const nubus_card_kind_t builtin_rbv_video_kind; // machines/mdu/builtin_rbv_video.c
extern const nubus_card_kind_t builtin_rbv_iisi_video_kind; // machines/mdu/builtin_rbv_video.c
extern const nubus_card_kind_t display_card_24ac_kind; // cards/display_card_24ac.c
extern const nubus_card_kind_t display_card_824gc_kind; // cards/display_card_824gc.c
extern const nubus_card_kind_t mac_ii_video_card_kind; // cards/mac_ii_video_card.c

static const nubus_card_kind_t *const s_card_registry[] = {
    &builtin_se30_video_kind, // one kind per line
    &mdc_8_24_kind,
    &builtin_rbv_video_kind,
    &builtin_rbv_iisi_video_kind,
    &display_card_24ac_kind,
    &display_card_824gc_kind,
    &mac_ii_video_card_kind,
    NULL,
};

const nubus_card_kind_t *const *nubus_card_registry(void) {
    return s_card_registry;
}

const nubus_card_kind_t *nubus_card_find(const char *id) {
    return card_registry_find((const void *const *)s_card_registry, id);
}

// Parse "monitor_Nbpp" against a kind's monitor catalogue -- see card.h.
bool nubus_monitor_mode_lookup(const nubus_monitor_t *list, const char *id, const nubus_monitor_t **out_monitor,
                               int *out_depth_bpp) {
    if (!list || !id || !*id)
        return false;
    // The LAST underscore is the boundary between the monitor name and the
    // "Nbpp" depth suffix -- monitor ids contain underscores themselves.
    const char *underscore_bpp = strrchr(id, '_');
    if (!underscore_bpp)
        return false;
    size_t mon_len = (size_t)(underscore_bpp - id);
    if (mon_len == 0 || mon_len >= NUBUS_VIDEO_MODE_ID_MAX)
        return false;
    char mon_id[NUBUS_VIDEO_MODE_ID_MAX];
    memcpy(mon_id, id, mon_len);
    mon_id[mon_len] = '\0';
    // Validate the bpp value as 1..32 before the (int) cast, which is
    // implementation-defined for out-of-range longs.
    const char *bpp_str = underscore_bpp + 1;
    char *end = NULL;
    long bpp = strtol(bpp_str, &end, 10);
    if (!end || end == bpp_str || strcmp(end, "bpp") != 0)
        return false;
    if (bpp < 1 || bpp > 32)
        return false;
    for (const nubus_monitor_t *m = list; m->id; m++) {
        if (strcmp(m->id, mon_id) != 0)
            continue;
        if (!m->depths)
            return false;
        for (const int *d = m->depths; *d; d++) {
            if ((int)bpp == *d) {
                if (out_monitor)
                    *out_monitor = m;
                if (out_depth_bpp)
                    *out_depth_bpp = (int)bpp;
                return true;
            }
        }
        return false; // monitor matched but depth didn't
    }
    return false;
}

const char *nubus_card_suggest(const char *id) {
    return card_registry_suggest((const void *const *)s_card_registry, id);
}

// Parse a "WxHxD" custom-mode spec into width/height/depth.  Returns true
// on a well-formed spec with each field in range (the numeric limits the
// substitute ROMs can honour); false — with *err set to a static reason —
// otherwise.  Shared by boot-time validation and card_init.
bool nubus_custom_mode_parse(const char *spec, uint32_t *out_w, uint32_t *out_h, uint32_t *out_d, const char **err) {
    const char *reason = NULL;
    uint32_t w = 0, h = 0, d = 0;
    if (!spec || !*spec) {
        reason = "empty custom_mode";
        goto done;
    }
    // Strict "WxHxD" grammar: three unsigned decimals joined by 'x'.
    char *end = NULL;
    long lw = strtol(spec, &end, 10);
    if (end == spec || *end != 'x' || lw <= 0) {
        reason = "expected WxHxD (e.g. 800x600x8)";
        goto done;
    }
    const char *p = end + 1;
    long lh = strtol(p, &end, 10);
    if (end == p || *end != 'x' || lh <= 0) {
        reason = "expected WxHxD (e.g. 800x600x8)";
        goto done;
    }
    p = end + 1;
    long ld = strtol(p, &end, 10);
    if (end == p || *end != '\0' || ld <= 0) {
        reason = "expected WxHxD (e.g. 800x600x8)";
        goto done;
    }
    // Width and height have ceilings: the generated sResource stores both as
    // uint16_t (gsvrom_data.c make_mode, declrom.c's put16), so a larger
    // raster would leave the declaration ROM and the scanout descriptor
    // describing different pictures -- 70000 truncates to 4464 in the ROM
    // while display.height stays 70000.  2048 is the height ceiling DAFB and
    // the Mach64 already enforce; at 1 bpp the rowBytes rule below admits
    // widths up to 131071, so the width needs its own.  Checked on the parsed
    // longs, before the narrowing casts can wrap a huge value small.
    if (lw > UINT16_MAX) {
        reason = "width must be <= 65535";
        goto done;
    }
    if (lh > 2048) {
        reason = "height must be <= 2048";
        goto done;
    }
    w = (uint32_t)lw;
    h = (uint32_t)lh;
    d = ld > 32 ? 0 : (uint32_t)ld; // 0 fails the depth check below
    // Depth must be a supported indexed/direct bit depth.
    if (d != 1 && d != 2 && d != 4 && d != 8 && d != 16 && d != 32) {
        reason = "depth must be 1/2/4/8/16/32";
        goto done;
    }
    // Width must be a multiple of 32 (the gray-fill and stride math work
    // in 32-pixel/long units) and rowBytes must stay under $4000 (the
    // vpRowBytes field's high-bit-clear limit).
    if (w % 32 != 0) {
        reason = "width must be a multiple of 32";
        goto done;
    }
    if ((uint64_t)w * d / 8 >= 0x4000) {
        reason = "rowBytes (width*depth/8) must be < 0x4000";
        goto done;
    }
done:
    if (err)
        *err = reason;
    if (reason)
        return false;
    if (out_w)
        *out_w = w;
    if (out_h)
        *out_h = h;
    if (out_d)
        *out_d = d;
    return true;
}

// Card ↔ slot compatibility, COMPUTED from the two declarations (see the
// prototype comment in nubus.h): the slot must be user-configurable and the
// kind must attach through a genuine NuBus connector.  Builtin pseudo-cards
// (attach == CARD_ATTACH_BUILTIN, the conservative zero default) never fit
// a socket — they exist only where a BUILTIN slot decl names them.
bool nubus_card_fits_socket(const nubus_slot_decl_t *s, const nubus_card_kind_t *kind) {
    if (!s || !kind)
        return false;
    if (s->kind != NUBUS_SLOT_SOCKET)
        return false;
    return kind->attach == CARD_ATTACH_NUBUS;
}

bool nubus_card_fits_slot(const nubus_slot_decl_t *s, const nubus_card_kind_t *kind) {
    if (!s || !kind)
        return false;
    if (s->kind == NUBUS_SLOT_SOCKET)
        return nubus_card_fits_socket(s, kind);
    return s->kind == NUBUS_SLOT_BUILTIN && s->builtin_card_id && strcmp(s->builtin_card_id, kind->id) == 0;
}

bool nubus_entry_substitute(const nubus_card_kind_t *k, const slot_opts_t *e) {
    if (!k || !k->substitute)
        return false;
    return e->substitute || e->custom_mode[0] || !vrom_card_resolvable(k->id, e->rom[0] ? e->rom : NULL);
}

const nubus_monitor_t *nubus_kind_monitors(const nubus_card_kind_t *k, bool substitute) {
    if (!k)
        return NULL;
    return (substitute && k->substitute_monitors) ? k->substitute_monitors : k->monitors;
}

const nubus_monitor_t *nubus_entry_monitor(const nubus_card_kind_t *k, const slot_opts_t *e) {
    for (const nubus_monitor_t *m = nubus_kind_monitors(k, e->substitute); m && m->id; m++)
        if (strcmp(m->id, e->monitor) == 0)
            return m;
    return NULL;
}

void nubus_entry_default_monitor(const nubus_card_kind_t *k, slot_opts_t *e) {
    const nubus_monitor_t *rows = nubus_kind_monitors(k, e->substitute);
    if (e->monitor[0] || !rows || !rows->id)
        return;
    const nubus_monitor_t *row = rows;
    nubus_monitor_mode_lookup(rows, e->video_mode, &row, NULL);
    snprintf(e->monitor, sizeof e->monitor, "%s", row->id);
    e->sense = row->sense_code;
}

bool nubus_slot_entry_check(const nubus_slot_decl_t *slots, const char *model, const slot_opts_t *e, bool roms_final,
                            char *why, size_t why_len) {
    const nubus_slot_decl_t *d = NULL;
    for (const nubus_slot_decl_t *s = slots; s && s->slot; s++) {
        if (s->slot == e->slot)
            d = s;
    }
    if (!d || (d->kind != NUBUS_SLOT_SOCKET && d->kind != NUBUS_SLOT_BUILTIN))
        return card_refuse(why, why_len, "NuBus slot $%X on model '%s' takes no card", e->slot, model);
    const nubus_card_kind_t *k = NULL;
    bool named = false;
    if (e->empty) {
        if (d->kind != NUBUS_SLOT_SOCKET)
            return card_refuse(why, why_len, "NuBus slot $%X on model '%s' is built in and cannot be emptied", e->slot,
                               model);
    } else if (e->card[0]) {
        k = nubus_card_find(e->card);
        if (!k) {
            const char *near = nubus_card_suggest(e->card);
            if (near)
                return card_refuse(why, why_len, "unknown card id '%s' — did you mean '%s'? (see catalog.nubus_cards)",
                                   e->card, near);
            return card_refuse(why, why_len, "unknown card id '%s' (see catalog.nubus_cards)", e->card);
        }
        if (!nubus_card_fits_slot(d, k))
            return card_refuse(why, why_len, "card '%s' fits no slot on model '%s' (see catalog.profile(\"%s\").cards)",
                               e->card, model, model);
        named = d->kind == NUBUS_SLOT_SOCKET;
    } else {
        k = nubus_card_find(d->kind == NUBUS_SLOT_SOCKET ? d->default_card : d->builtin_card_id);
    }
    if (e->substitute && !(k && k->substitute))
        return card_refuse(why, why_len, "slot $%X's card '%s' has no substitute ROM", e->slot, k ? k->id : "(none)");
    if (e->substitute && e->rom[0])
        return card_refuse(why, why_len, "slot $%X: a ROM file and the substitute ROM cannot both be given", e->slot);
    // The rows the card drives with the ROM it will run.  A boot decides the
    // ROM from the files offered now; a restore's entry already says.
    bool substitute = roms_final ? nubus_entry_substitute(k, e) : e->substitute;
    const nubus_monitor_t *rows = nubus_kind_monitors(k, substitute);
    if (e->video_mode[0]) {
        if (!nubus_video_mode_known(e->video_mode))
            return card_refuse(why, why_len, "unknown video-mode id '%s'", e->video_mode);
        if (!k || !nubus_monitor_mode_lookup(rows, e->video_mode, NULL, NULL))
            return card_refuse(why, why_len, "video mode '%s' does not belong to slot $%X's card '%s'%s", e->video_mode,
                               e->slot, k ? k->id : "(none)", substitute ? " with its substitute ROM" : "");
    }
    if (e->custom_mode[0]) {
        const char *bad = NULL;
        uint32_t w = 0, h = 0, depth = 0;
        if (!nubus_custom_mode_parse(e->custom_mode, &w, &h, &depth, &bad))
            return card_refuse(why, why_len, "custom_mode '%s' invalid: %s", e->custom_mode, bad);
        if (!k || !k->custom_mode_fits)
            return card_refuse(why, why_len, "slot $%X's card '%s' takes no custom geometry", e->slot,
                               k ? k->id : "(none)");
        if (!k->custom_mode_fits(w, h, depth, &bad))
            return card_refuse(why, why_len, "custom_mode '%s' on slot $%X's card '%s': %s", e->custom_mode, e->slot,
                               k->id, bad);
    }
    if (!card_monitor_check(rows, e->monitor))
        return card_refuse(why, why_len, "monitor '%s' is not one slot $%X's card '%s' drives", e->monitor, e->slot,
                           k ? k->id : "(none)");
    if (e->n_options)
        return card_refuse(why, why_len, "slot $%X's card '%s' takes no option '%s'", e->slot, k ? k->id : "(none)",
                           e->options[0].key);
    if (e->rom[0]) {
        vrom_id_t vid;
        if (!vrom_identify_card(e->rom, &vid))
            return card_refuse(why, why_len, "vrom '%s' is not a recognised declaration ROM", e->rom);
        if (!k || strcmp(vid.card_id, k->id) != 0)
            return card_refuse(why, why_len, "vrom '%s' is for card '%s', not slot $%X's '%s'", e->rom, vid.card_id,
                               e->slot, k ? k->id : "(none)");
    }
    // A card the document named must find a declaration ROM before the
    // running machine is touched: Apple's, or its substitute.  A slot's own
    // default without either fails to build, leaving the slot empty with a log.
    // The kind says whether it needs one (requires_vrom, PCI's requires_prom
    // rule), not whether the ROM catalogue happens to list it.
    if (roms_final && named && k && !substitute && k->requires_vrom &&
        !vrom_card_resolvable(k->id, e->rom[0] ? e->rom : NULL))
        return card_refuse(why, why_len,
                           "card '%s' (slot $%X) needs a declaration ROM but no offered vROM file provides it", k->id,
                           e->slot);
    return true;
}

// === Slots ==================================================================

const nubus_slot_decl_t *nubus_slot_decl_find(const nubus_slot_decl_t *slots, int slot) {
    for (const nubus_slot_decl_t *s = slots; s && s->slot != 0; s++) {
        if (s->slot == slot)
            return s;
    }
    return NULL;
}

// The bus's slot-entry check as a card_entry_check_fn.
static bool slot_entry_check_thunk(const void *slots, const char *model, const slot_opts_t *e, bool roms_final,
                                   char *why, size_t why_len) {
    return nubus_slot_entry_check(slots, model, e, roms_final, why, why_len);
}

bool nubus_slot_seat_valid(const nubus_slot_decl_t *slots, const char *model, slot_opts_t *seat) {
    return card_slot_seat_valid(seat, slot_entry_check_thunk, slots, model, "NuBus", true);
}

int nubus_plan_slots(const nubus_slot_decl_t *slots, const struct machine_slots *o, nubus_slot_plan_t *out, int max) {
    int n = 0;
    for (const nubus_slot_decl_t *s = slots; s && s->slot != 0 && n < max; s++) {
        if (s->slot <= 0 || s->slot >= NUBUS_MAX_SLOTS)
            continue;
        if (s->kind != NUBUS_SLOT_BUILTIN && s->kind != NUBUS_SLOT_SOCKET)
            continue; // no connector: no slot object
        nubus_slot_plan_t *p = &out[n++];
        memset(p, 0, sizeof *p);
        p->decl = s;
        slot_opts_t *seat = &p->seat;
        if (o->slots_definite) {
            // A restore: the definite seat its description gives
            const slot_opts_t *e = machine_slots_find(o, s->slot);
            if (e)
                *seat = *e;
            seat->slot = s->slot;
        } else {
            const slot_opts_t *entry = machine_slots_find(o, s->slot);
            if (entry)
                *seat = *entry;
            seat->slot = s->slot;
            const char *declared = s->kind == NUBUS_SLOT_BUILTIN ? s->builtin_card_id : s->default_card;
            if (!seat->empty && !seat->card[0] && declared)
                snprintf(seat->card, sizeof seat->card, "%s", declared);
            if (seat->empty || !seat->card[0])
                continue;
            // Whether the card runs the substitute ROM is the resolver's
            // decision, in the entry (machine_slots_resolve)
            const nubus_card_kind_t *kind = nubus_card_find(seat->card);
            if (s->kind == NUBUS_SLOT_BUILTIN) {
                // The port's own monitor row -- the one whose code the sense
                // lines read, else its default (a video_sense= override) --
                // unless none is plugged in; the sense lines read what the
                // build resolved.
                seat->connected = o->builtin_connected;
                if (o->builtin_sense == MACHINE_SENSE_NONE)
                    snprintf(seat->monitor, sizeof seat->monitor, "none");
                for (const nubus_monitor_t *m = kind ? kind->monitors : NULL; m && m->id && !seat->monitor[0]; m++)
                    if (m->sense_code == o->builtin_sense)
                        snprintf(seat->monitor, sizeof seat->monitor, "%s", m->id);
                nubus_entry_default_monitor(kind, seat);
                seat->sense = o->builtin_sense;
            } else {
                nubus_entry_default_monitor(kind, seat);
            }
        }
        if (seat->empty || !seat->card[0])
            continue;
        const nubus_card_kind_t *kind = nubus_card_find(seat->card);
        if (!kind || !kind->ops || !kind->ops->init) {
            seat->empty = true;
            continue;
        }
        // Apple's declaration ROM, when the card runs it, is the description's
        // on a restore, else an offered file; a seat whose ROM no file offers
        // was emptied by the resolver.  The plan asks no host.
        p->kind = kind;
    }
    return n;
}

// The slot card the machine has in `slot`, or NULL.
nubus_card_t *nubus_slot_card(config_t *cfg, int slot) {
    card_slot_t *s = card_slot_find(cfg, slot);
    return s && cfg->machine && nubus_slot_decl_find(cfg->machine->nubus_slots, slot) ? s->card : NULL;
}

// Append one region.  A card that declares more than the set holds has its
// extra regions dropped, and the count goes one past the limit so the
// decoder's check (decode_regions) reports it.
static void nubus_region_add(nubus_regions_t *rs, nubus_region_t r) {
    if (rs->n < NUBUS_REGIONS_MAX)
        rs->r[rs->n++] = r;
    else
        rs->n = NUBUS_REGIONS_MAX + 1;
}

void nubus_region_host(nubus_regions_t *rs, const char *name, uint8_t *host, uint32_t addr, uint32_t size,
                       bool writable) {
    nubus_region_host_mirrored(rs, name, host, addr, size, size, writable);
}

void nubus_region_host_mirrored(nubus_regions_t *rs, const char *name, uint8_t *host, uint32_t addr, uint32_t size,
                                uint32_t period, bool writable) {
    // The decoder maps whole pages: a region that started or ended inside a
    // page would map host bytes before or past its buffer there.
    GS_ASSERTF((addr & MEM_PAGE_MASK) == 0 && (size & MEM_PAGE_MASK) == 0 && (period & MEM_PAGE_MASK) == 0,
               "host region %s must be page-aligned", name ? name : "?");
    nubus_region_add(rs, (nubus_region_t){.kind = NUBUS_REGION_HOST,
                                          .name = name,
                                          .addr = addr,
                                          .size = size,
                                          .period = period,
                                          .host = host,
                                          .writable = writable});
}

void nubus_region_alias(nubus_regions_t *rs, uint32_t addr, uint32_t original) {
    nubus_region_alias_sized(rs, addr, original, 0);
}

void nubus_region_alias_sized(nubus_regions_t *rs, uint32_t addr, uint32_t original, uint32_t size) {
    nubus_region_add(rs,
                     (nubus_region_t){.kind = NUBUS_REGION_ALIAS, .addr = addr, .original = original, .size = size});
}

void nubus_region_device(nubus_regions_t *rs, uint32_t addr, uint32_t size, const char *name,
                         const memory_interface_t *iface, void *ctx) {
    nubus_region_add(
        rs, (nubus_region_t){
                .kind = NUBUS_REGION_DEVICE, .name = name, .addr = addr, .size = size, .iface = iface, .ctx = ctx});
}

// === Slot space: the holder's claims ========================================
//
// The object that holds the slots decodes their space: one level-1 claim per
// slot it declares (a socket or a built-in) over the slot's standard space
// ($Fs000000, 16 MB) and one over its super slot space ($s0000000, 256 MB).
// A page resolves through the slot to the card seated there, by the regions
// the card declares; a page no region covers, or a slot with no card, is
// declined, so the level beneath answers -- a bridge's empty-slot window
// (level 0), else nothing, which the board's bus-error window turns into a
// fault or the bus floats.
//
// Where the card's regions overlap, the order is the one the map always had:
// host memory (VRAM, a declaration ROM) over a register window, a register
// window over a mirror (the 8*24 GC's command block inside its frame-buffer
// mirror), and among host memory and mirrors the later declaration.

struct nubus_decode {
    config_t *cfg;
    bool mode24; // the board has the Mode-24 slot window (nubus_decode_mode24)
    uint32_t mode24_ram_top; // its floor: installed low RAM wins below it
    struct {
        bool known; // regions read
        nubus_regions_t rs;
    } slot[NUBUS_MAX_SLOTS];
};

// The regions of the card in `slot`, read once (a card's regions are fixed
// for its life); NULL for an empty slot
static const nubus_regions_t *decode_regions(nubus_decode_t *d, int slot) {
    if (slot <= 0 || slot >= NUBUS_MAX_SLOTS)
        return NULL;
    if (!d->slot[slot].known) {
        nubus_card_t *card = nubus_slot_card(d->cfg, slot);
        d->slot[slot].rs.n = 0;
        if (card && card->ops && card->ops->regions) {
            card->ops->regions(card, &d->slot[slot].rs);
            GS_ASSERTF(d->slot[slot].rs.n <= NUBUS_REGIONS_MAX, "slot $%X: more regions than nubus_regions_t holds",
                       slot);
            if (d->slot[slot].rs.n > NUBUS_REGIONS_MAX)
                d->slot[slot].rs.n = NUBUS_REGIONS_MAX;
        }
        d->slot[slot].known = true;
    }
    return d->slot[slot].rs.n ? &d->slot[slot].rs : NULL;
}

// Whether region `r` (or, for a mirror, the region it shows) covers page
// address `a`; *off is `a`'s offset into the host bytes for host memory
static const nubus_region_t *region_at(const nubus_regions_t *rs, const nubus_region_t *r, uint32_t a, uint32_t *off) {
    if (r->kind == NUBUS_REGION_ALIAS) {
        for (int i = 0; i < rs->n; i++) {
            const nubus_region_t *o = &rs->r[i];
            if (o->kind == NUBUS_REGION_HOST && o->addr == r->original) {
                uint32_t extent = r->size && r->size < o->size ? r->size : o->size;
                if (a < r->addr || a - r->addr >= extent)
                    return NULL;
                *off = (a - r->addr) % (o->period ? o->period : o->size);
                return o;
            }
        }
        return NULL; // a mirror of nothing
    }
    // A region claims every page it touches (a register block smaller than a
    // page answers its whole page)
    uint32_t first = r->addr & ~(uint32_t)MEM_PAGE_MASK;
    if (a < first || a > r->addr + (r->size - 1))
        return NULL;
    *off = a - r->addr;
    if (r->kind == NUBUS_REGION_HOST)
        *off %= r->period ? r->period : r->size;
    return r;
}

// Page `a` of a slot whose card declares `rs`
static void decode_resolve_card(const nubus_regions_t *rs, uint32_t a, decode_side_t *rd, decode_side_t *wr) {
    const nubus_region_t *host = NULL, *dev = NULL;
    uint32_t host_off = 0;
    bool any_dev = false;
    for (int i = 0; i < rs->n; i++) {
        uint32_t off;
        const nubus_region_t *r = &rs->r[i];
        if (r->kind == NUBUS_REGION_DEVICE && region_at(rs, r, a, &off)) {
            dev = r;
            any_dev = true;
        }
    }
    for (int i = 0; i < rs->n; i++) {
        uint32_t off;
        const nubus_region_t *r = &rs->r[i];
        if (r->kind == NUBUS_REGION_DEVICE || (r->kind == NUBUS_REGION_ALIAS && any_dev))
            continue; // a mirror never shadows a register window
        const nubus_region_t *h = region_at(rs, r, a, &off);
        if (h) {
            host = h;
            host_off = off;
        }
    }
    if (host) {
        *rd = (decode_side_t){.kind = DECODE_HOST, .host = host->host + host_off};
        *wr = host->writable ? *rd : (decode_side_t){.kind = DECODE_EMPTY};
    } else if (dev) {
        *rd = *wr =
            (decode_side_t){.kind = DECODE_DEVICE, .dev = dev->iface, .dev_context = dev->ctx, .base_addr = dev->addr};
    }
}

// A page of standard or super slot space: through the slot to its card
static void decode_resolve_slot(void *owner, uint32_t page, decode_side_t *rd, decode_side_t *wr) {
    nubus_decode_t *d = owner;
    uint32_t a = page << MEM_PAGE_SHIFT;
    int slot = (a >> 28) == 0xFu ? (int)((a >> 24) & 0xFu) : (int)(a >> 28);
    const nubus_regions_t *rs = decode_regions(d, slot);
    if (rs)
        decode_resolve_card(rs, a, rd, wr);
}

// The Mode-24 slot window: page $00sxxxxx shows the first megabyte of the
// writable host memory the card in slot s declares in its standard space,
// above the board's installed low RAM (which wins there)
static void decode_resolve_mode24(void *owner, uint32_t page, decode_side_t *rd, decode_side_t *wr) {
    nubus_decode_t *d = owner;
    uint32_t a = page << MEM_PAGE_SHIFT;
    if (a < d->mode24_ram_top)
        return;
    int slot = (int)((a >> 20) & 0xFu);
    uint32_t k = a & 0x000FFFFFu;
    const nubus_regions_t *rs = decode_regions(d, slot);
    const nubus_region_t *win = NULL;
    for (int i = 0; rs && i < rs->n; i++) {
        const nubus_region_t *r = &rs->r[i];
        if (r->kind == NUBUS_REGION_HOST && r->writable && (r->addr >> 28) == 0xFu &&
            (int)((r->addr >> 24) & 0xFu) == slot && k < r->size)
            win = r;
    }
    if (win)
        *rd = *wr =
            (decode_side_t){.kind = DECODE_HOST, .host = win->host + k % (win->period ? win->period : win->size)};
}

void nubus_decode_mode24_resolve(nubus_decode_t *d, uint32_t page, decode_side_t *rd, decode_side_t *wr) {
    if (d && d->mode24)
        decode_resolve_mode24(d, page, rd, wr);
}

static const char *const s_std_names[NUBUS_MAX_SLOTS] = {
    [0x9] = "NuBus slot $9", [0xA] = "NuBus slot $A", [0xB] = "NuBus slot $B",
    [0xC] = "NuBus slot $C", [0xD] = "NuBus slot $D", [0xE] = "NuBus slot $E"};
static const char *const s_super_names[NUBUS_MAX_SLOTS] = {
    [0x9] = "NuBus super slot $9", [0xA] = "NuBus super slot $A", [0xB] = "NuBus super slot $B",
    [0xC] = "NuBus super slot $C", [0xD] = "NuBus super slot $D", [0xE] = "NuBus super slot $E"};

nubus_decode_t *nubus_decode_claim(config_t *cfg) {
    nubus_decode_t *d = calloc(1, sizeof *d);
    GS_ASSERTF(d != NULL, "out of memory for the slot decode");
    d->cfg = cfg;
    const nubus_slot_decl_t *slots = cfg->machine ? cfg->machine->nubus_slots : NULL;
    for (const nubus_slot_decl_t *s = slots; s && s->slot; s++) {
        if (s->kind != NUBUS_SLOT_SOCKET && s->kind != NUBUS_SLOT_BUILTIN)
            continue; // no connector: nothing seats there
        if (s->slot < 0x9 || s->slot > 0xE)
            continue;
        memory_claim(cfg->memory_map, &(decode_claim_t){.owner = d,
                                                        .base = nubus_slot_base(s->slot),
                                                        .size = 0x01000000u,
                                                        .level = 1,
                                                        .resolve = decode_resolve_slot,
                                                        .name = s_std_names[s->slot]});
        memory_claim(cfg->memory_map, &(decode_claim_t){.owner = d,
                                                        .base = nubus_super_slot_base(s->slot),
                                                        .size = 0x10000000u,
                                                        .level = 1,
                                                        .resolve = decode_resolve_slot,
                                                        .name = s_super_names[s->slot]});
    }
    return d;
}

void nubus_decode_mode24(nubus_decode_t *d, uint32_t ram_top) {
    if (!d)
        return;
    d->mode24 = true;
    d->mode24_ram_top = ram_top;
}

void nubus_decode_claim_mode24(nubus_decode_t *d, uint32_t ram_top) {
    if (!d)
        return;
    nubus_decode_mode24(d, ram_top);
    memory_claim(d->cfg->memory_map, &(decode_claim_t){.owner = d,
                                                       .base = NUBUS_MODE24_BASE,
                                                       .size = NUBUS_MODE24_END - NUBUS_MODE24_BASE,
                                                       .level = 2,
                                                       .resolve = decode_resolve_mode24,
                                                       .name = "Mode-24 slot window"});
}

void nubus_decode_free(nubus_decode_t *d) {
    free(d);
}

// === The cards' frames ======================================================

uint64_t nubus_card_frame_ns(nubus_card_t *card) {
    uint64_t ns = card && card->ops && card->ops->frame_ns ? card->ops->frame_ns(card) : 0;
    return ns ? ns : MAC_VBL_PERIOD_NS;
}

// The card's frame period in CPU cycles (at least one).
static uint64_t frame_cycles(nubus_card_t *card) {
    uint64_t cycles = nubus_card_frame_ns(card) * scheduler_frequency(card->cfg->scheduler) / 1000000000ull;
    return cycles ? cycles : 1;
}

// One frame: the card's VBL, and the next one a period after the cycle this
// one was due at.
static void card_frame(void *source, uint64_t data) {
    (void)data;
    nubus_card_t *card = source;
    struct scheduler *s = card->cfg->scheduler;
    uint64_t due = scheduler_event_deadline(s);
    scheduler_new_cpu_event_at(s, card->ev_frame, 0, due + frame_cycles(card));
    card->ops->on_vbl(card, card->cfg);
}

void nubus_card_attach_frames(nubus_card_t *card) {
    if (card && card->ops && card->ops->on_vbl && card->cfg && card->cfg->scheduler)
        card->ev_frame = scheduler_new_event_type(card->cfg->scheduler, card, "frame", card_frame);
}

void nubus_card_start_frames(nubus_card_t *card) {
    if (!card || !card->ev_frame || has_event(card->cfg->scheduler, card->ev_frame))
        return;
    scheduler_new_cpu_event(card->cfg->scheduler, card->ev_frame, 0, frame_cycles(card), 0);
}

bool nubus_card_beam(nubus_card_t *card, uint32_t vactive, uint32_t vtotal, uint32_t *line) {
    uint64_t next = 0;
    if (!card || !card->ev_frame || !scheduler_event_due(card->cfg->scheduler, card->ev_frame, &next)) {
        if (line)
            *line = 0;
        return false; // no frames: the raster is not running
    }
    uint64_t period = frame_cycles(card);
    uint64_t now = scheduler_cpu_cycles(card->cfg->scheduler);
    // The frame began (vertical blanking began) one period before the next
    uint64_t start = next > period ? next - period : 0;
    return display_beam(now > start ? now - start : 0, period, vactive, vtotal, line);
}

// The NuBus /RESET line: every seated card to its power-on state, exactly as
// the /RESET pin does in hardware.  Cards without a reset hook keep their
// state (safe).
void nubus_reset_cards(config_t *cfg) {
    for (int i = 0; i < NUBUS_MAX_SLOTS; i++) {
        nubus_card_t *card = nubus_slot_card(cfg, i);
        if (card && card->ops && card->ops->reset)
            card->ops->reset(card, cfg);
    }
}

// === Slot interrupts ========================================================
//
// A card's /NMRQ is its slot's line (card_slots.h): the card drives it, and
// the chipset that aggregates the slots -- VIA2 on GLUE and MCU, the RBV,
// the OSS, the PSC, BART -- is its receiver, joined in the family's connect.
// It also owns HOW the line reaches the CPU, including converting the slot
// number into whatever its controller numbers sources by.
//
// No aggregate of which slots are asserting is kept here, deliberately.  It
// used to be: a `slot_irq_mask` here computed an `umbrella_edge` passed down
// to the chipset.  That was wrong, because only the chipset can see the
// non-NuBus contributors to /SLOTIRQ -- the SE/30's built-in video, the MCU's
// DAFB on PA6 and SONIC on PA0 -- so a bus-side OR was always a partial one.
// Do not bring it back as an edge source: the chipset owns the OR.
void nubus_assert_irq(nubus_card_t *card) {
    if (!card)
        return;
    card_slot_drive_irq(card->cfg, card->slot, /*active*/ true);
}

void nubus_deassert_irq(nubus_card_t *card) {
    if (!card)
        return;
    card_slot_drive_irq(card->cfg, card->slot, /*active*/ false);
}
