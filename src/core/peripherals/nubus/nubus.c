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
#include "machine_profile.h" // machine_substrate_t (slot-IRQ routing)
#include "memory.h"
#include "system_internal.h"
#include "vrom.h"

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

LOG_USE_CATEGORY_NAME("nubus");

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

static const nubus_card_kind_t *const g_card_registry[] = {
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
    return g_card_registry;
}

const nubus_card_kind_t *nubus_card_find(const char *id) {
    return card_registry_find((const void *const *)g_card_registry, id);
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
    return card_registry_suggest((const void *const *)g_card_registry, id);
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
    char why[256];
    if (card_slot_entry_valid(seat, seat->slot, slot_entry_check_thunk, slots, model, why, sizeof why))
        return true;
    if (!why[0])
        LOG(0, "Error: the checkpoint's NuBus slot $%X entry is malformed", seat->slot);
    else
        LOG(0, "Error: the checkpoint's NuBus slot $%X: %s", seat->slot, why);
    return false;
}

int nubus_plan_slots(const nubus_slot_decl_t *slots, const struct machine_build_opts *o, nubus_slot_plan_t *out,
                     int max) {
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
            const slot_opts_t *e = machine_build_opts_slot(o, s->slot);
            if (e)
                *seat = *e;
            seat->slot = s->slot;
        } else {
            const slot_opts_t *entry = machine_build_opts_slot(o, s->slot);
            if (entry)
                *seat = *entry;
            seat->slot = s->slot;
            const char *declared = s->kind == NUBUS_SLOT_BUILTIN ? s->builtin_card_id : s->default_card;
            if (!seat->empty && !seat->card[0] && declared)
                snprintf(seat->card, sizeof seat->card, "%s", declared);
            if (seat->empty || !seat->card[0])
                continue;
            const nubus_card_kind_t *kind = nubus_card_find(seat->card);
            seat->substitute = nubus_entry_substitute(kind, seat);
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
        // Apple's declaration ROM, when the card runs it, must be there: the
        // description's on a restore, else an offered file.  A card whose ROM
        // cannot be loaded and that has no substitute to fall back on leaves
        // the slot empty (its slot logs it).
        if (kind->declrom_bus_size && !seat->substitute && !kind->declrom_falls_back &&
            !(o->slots_definite && o->slot_rom[s->slot].data) &&
            !vrom_card_resolvable(kind->id, seat->rom[0] ? seat->rom : NULL)) {
            p->rom_missing = kind;
            seat->empty = true;
            continue;
        }
        p->kind = kind;
    }
    return n;
}

// The slot card the machine has in `slot`, or NULL.
nubus_card_t *nubus_slot_card(config_t *cfg, int slot) {
    card_slot_t *s = card_slot_find(cfg, slot);
    return s && cfg->machine && nubus_slot_decl_find(cfg->machine->nubus_slots, slot) ? s->card : NULL;
}

bool nubus_startup_record(config_t *cfg, int slot, uint8_t rec[8]) {
    nubus_card_t *card = nubus_slot_card(cfg, slot);
    const card_slot_t *s = card_slot_find(cfg, slot);
    const nubus_card_kind_t *k = card ? card->kind : NULL;
    if (!k || !k->startup_record || strcmp(s->seat.monitor, "none") == 0)
        return false;
    return k->startup_record(&s->seat, rec);
}

void nubus_region_host(nubus_regions_t *rs, const char *name, uint8_t *host, uint32_t addr, uint32_t size,
                       bool writable) {
    if (rs->n < NUBUS_REGIONS_MAX)
        rs->r[rs->n++] = (nubus_region_t){
            .kind = NUBUS_REGION_HOST, .name = name, .addr = addr, .size = size, .host = host, .writable = writable};
}

void nubus_region_alias(nubus_regions_t *rs, uint32_t addr, uint32_t original) {
    if (rs->n < NUBUS_REGIONS_MAX)
        rs->r[rs->n++] = (nubus_region_t){.kind = NUBUS_REGION_ALIAS, .addr = addr, .original = original};
}

void nubus_region_device(nubus_regions_t *rs, uint32_t addr, uint32_t size, const char *name,
                         const memory_interface_t *iface, void *ctx) {
    if (rs->n < NUBUS_REGIONS_MAX)
        rs->r[rs->n++] = (nubus_region_t){
            .kind = NUBUS_REGION_DEVICE, .name = name, .addr = addr, .size = size, .iface = iface, .ctx = ctx};
}

void nubus_map_slots(config_t *cfg) {
    for (int i = 0; i < NUBUS_MAX_SLOTS; i++) {
        nubus_card_t *card = nubus_slot_card(cfg, i);
        if (!card || !card->ops->regions)
            continue;
        nubus_regions_t rs = {0};
        card->ops->regions(card, &rs);
        GS_ASSERTF(rs.n < NUBUS_REGIONS_MAX, "slot $%X: more regions than nubus_regions_t holds", i);
        for (int r = 0; r < rs.n; r++) {
            const nubus_region_t *g = &rs.r[r];
            switch (g->kind) {
            case NUBUS_REGION_HOST:
                memory_map_host_region(cfg->memory_map, g->name, g->host, g->addr, g->size, g->writable);
                break;
            case NUBUS_REGION_ALIAS:
                memory_map_host_region_alias(cfg->memory_map, g->addr, g->original);
                break;
            case NUBUS_REGION_DEVICE:
                memory_map_add(cfg->memory_map, g->addr, g->size, g->name, g->iface, g->ctx);
                break;
            }
        }
    }
}

void nubus_tick_vbl(config_t *cfg) {
    for (int i = 0; i < NUBUS_MAX_SLOTS; i++) {
        nubus_card_t *card = nubus_slot_card(cfg, i);
        if (card && card->ops && card->ops->on_vbl)
            card->ops->on_vbl(card, cfg);
    }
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

// === Slot-IRQ aggregation ===================================================
//
// Each NuBus slot's /NMRQ line maps to a VIA2 PA bit (active-low):
//   slot $9 → PA0 ... slot $E → PA5
// The bus controller drives the per-slot bit and pulses CA1 on the
// umbrella transition (no slot asserted → any slot asserted).

// Drive a slot's /NMRQ line through the machine substrate: the chipset owns
// HOW the line reaches the CPU (GLUE/MCU → VIA2; MDU → the RBV; OSS → the
// OSS; AV → the PSC; PDM → BART), including converting the slot number into
// whatever its controller numbers sources by.  nubus.c stays
// machine-agnostic — no cfg->via2 here.  A card built before its board (the
// board's construct runs after its children) has no line to drive yet; the
// line is deasserted then.
static void nubus_route_slot_irq(config_t *cfg, int slot, bool active) {
    if (cfg && cfg->machine && cfg->machine_context && cfg->machine->substrate->nubus_slot_irq)
        cfg->machine->substrate->nubus_slot_irq(cfg, slot, active);
}

// No aggregate of which slots are asserting is kept here, deliberately.
//
// It used to: a `slot_irq_mask` here computed an `umbrella_edge` that was
// passed down to the substrate.  That was wrong, because only the chipset can
// see the non-NuBus contributors to /SLOTIRQ -- the SE/30's built-in video,
// the MCU's DAFB on PA6 and SONIC on PA0 -- so a bus-side OR was always a
// partial one.  With the edge consumer gone the mask was maintained and
// checkpointed but read by nothing, and it is now deleted.
//
// Do not bring it back as an edge source.  Its checkpointing exists in the
// history for a reason (restoring it as zero while a slot was still asserting
// made both edges compute from a lie), and reintroducing the mask without
// that fix reintroduces the bug.  The chipset owns the OR.
void nubus_assert_irq(nubus_card_t *card) {
    if (!card)
        return;
    nubus_route_slot_irq(card->cfg, card->slot, /*active*/ true);
}

void nubus_deassert_irq(nubus_card_t *card) {
    if (!card)
        return;
    nubus_route_slot_irq(card->cfg, card->slot, /*active*/ false);
}
