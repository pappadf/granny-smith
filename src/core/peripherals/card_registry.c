// SPDX-License-Identifier: MIT
// Copyright (c) pappadf
// card_registry.c
// The card-kind registry helpers NuBus and PCI share (see card_registry.h).

#include "card_registry.h"

#include "card_monitor.h"
#include "display_timing.h"
#include "monitor_catalog.h" // MONITOR_NONE

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// ============================================================================
// Static Helpers
// ============================================================================

// The id of registry entry `kind`: its first member (each kind type
// asserts that offsetof(kind, id) is 0, beside its definition).
static const char *kind_id(const void *kind) {
    return *(const char *const *)kind;
}

// Compare two ids ignoring underscores — "8_24gc" for "824gc", "mdc_824"
// for "mdc_8_24": a typo that close deserves a suggestion.
static bool ids_match_sans_underscores(const char *a, const char *b) {
    while (*a == '_')
        a++;
    while (*b == '_')
        b++;
    while (*a && *b) {
        if (*a != *b)
            return false;
        a++;
        b++;
        while (*a == '_')
            a++;
        while (*b == '_')
            b++;
    }
    return *a == '\0' && *b == '\0';
}

// ============================================================================
// Operations (Public API)
// ============================================================================

const void *card_registry_find(const void *const *registry, const char *id) {
    // No kind has an empty id, so "" is refused like NULL on both buses
    if (!registry || !id || !*id)
        return NULL;
    for (const void *const *p = registry; *p; p++) {
        if (strcmp(kind_id(*p), id) == 0)
            return *p;
    }
    return NULL;
}

const char *card_registry_suggest(const void *const *registry, const char *id) {
    if (!registry || !id || !*id)
        return NULL;
    for (const void *const *p = registry; *p; p++) {
        if (ids_match_sans_underscores(kind_id(*p), id))
            return kind_id(*p);
    }
    return NULL;
}

value_t card_registry_list(const void *const *registry, const char *what) {
    size_t n = 0;
    for (const void *const *p = registry; p && *p; p++)
        n++;
    if (n == 0)
        return val_list(NULL, 0);
    value_t *items = (value_t *)calloc(n, sizeof(value_t));
    if (!items)
        return val_err("%s: out of memory", what);
    size_t i = 0;
    for (const void *const *p = registry; *p; p++)
        items[i++] = val_str(kind_id(*p));
    return val_list(items, n);
}

bool card_slot_entry_valid(slot_opts_t *e, int slot, card_entry_check_fn check, const void *slots, const char *model,
                           char *why, size_t why_len) {
    // An entry whose strings or counts are out of range is refused before reading it
    if (!slot_opts_sanitize(e, slot)) {
        if (why_len)
            why[0] = '\0';
        return false;
    }
    if (!e->card[0])
        return true;
    // The ROM path is a boot-time input; a restore's ROM comes from its block
    slot_opts_t probe = *e;
    probe.rom[0] = '\0';
    return check(slots, model, &probe, false, why, why_len);
}

int card_slot_table_check(slot_opts_t *table, int n_slots, card_entry_check_fn check, const void *slots,
                          const char *model, char *why, size_t why_len) {
    for (int n = 0; n < n_slots; n++) {
        if (!card_slot_entry_valid(&table[n], n, check, slots, model, why, why_len))
            return n;
    }
    return -EINVAL;
}

bool card_refuse(char *why, size_t len, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(why, len, fmt, ap);
    va_end(ap);
    return false;
}

bool card_monitor_check(const card_monitor_t *rows, const char *monitor) {
    if (!monitor[0] || strcmp(monitor, MONITOR_NONE) == 0)
        return true;
    for (const card_monitor_t *m = rows; m && m->id; m++)
        if (strcmp(m->id, monitor) == 0)
            return true;
    return false;
}

const card_monitor_t *card_monitor_row(const card_monitor_t *rows, const char *monitor) {
    if (!rows || !rows->id || strcmp(monitor, MONITOR_NONE) == 0)
        return NULL;
    if (!monitor[0])
        return rows;
    for (const card_monitor_t *m = rows; m->id; m++)
        if (strcmp(m->id, monitor) == 0)
            return m;
    return NULL;
}

void card_entry_set_monitor(slot_opts_t *e, const card_monitor_t *row) {
    snprintf(e->monitor, sizeof e->monitor, "%s", row ? row->id : MONITOR_NONE);
    e->sense = row ? row->sense_code : MACHINE_SENSE_NONE;
}

uint8_t card_monitor_sense_read(uint8_t primary, uint8_t ext, uint8_t driven) {
    uint8_t ext01 = (ext >> 4) & 3u; // line 2 driven: (line 1, line 0)
    uint8_t ext02 = (ext >> 2) & 3u; // line 1 driven: (line 2, line 0)
    uint8_t ext12 = ext & 3u; // line 0 driven: (line 2, line 1)
    switch (driven & 7u) {
    case 0:
        return primary & 7u;
    case 1:
        return (uint8_t)((((ext12 >> 1) & 1u) << 2) | ((ext12 & 1u) << 1));
    case 2:
        return (uint8_t)((((ext02 >> 1) & 1u) << 2) | (ext02 & 1u));
    case 4:
        return ext01;
    default:
        return 7u;
    }
}

uint8_t card_monitor_ext_sense(const card_monitor_t *row) {
    if (!row)
        return 0x3Fu; // no cable: every line floats high in every configuration
    if (row->ext_sense)
        return row->ext_sense;
    uint8_t p = row->sense_code;
    // With line k driven low, the other two read their own strapped levels
    uint8_t ext01 = (uint8_t)((((p >> 1) & 1u) << 1) | (p & 1u));
    uint8_t ext02 = (uint8_t)((((p >> 2) & 1u) << 1) | (p & 1u));
    uint8_t ext12 = (uint8_t)((((p >> 2) & 1u) << 1) | ((p >> 1) & 1u));
    return (uint8_t)((ext01 << 4) | (ext02 << 2) | ext12);
}

uint64_t card_monitor_frame_ns(const card_monitor_t *row) {
    if (!row)
        return 0;
    uint32_t mhz = row->refresh_mhz;
    if (!mhz) {
        const display_timing_t *t = display_timing_for_sense(row->sense_code);
        mhz = t ? t->refresh_mhz : 0;
    }
    return mhz ? 1000000000000ull / mhz : 0;
}

uint32_t card_monitor_vtotal(const card_monitor_t *row) {
    if (!row)
        return 0;
    if (row->vtotal)
        return row->vtotal;
    const display_timing_t *t = display_timing_for_sense(row->sense_code);
    return t ? t->vtotal : 0;
}
