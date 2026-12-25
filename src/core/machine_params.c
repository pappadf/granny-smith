// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// machine_params.c
// Typed views of the machine's description -- see machine_params.h.

#include "machine_params.h"

#include "codec.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void rom_content_id(char *out, size_t n, uint64_t size, uint64_t crc64) {
    snprintf(out, n, "rom-%llu-%016llx", (unsigned long long)size, (unsigned long long)crc64);
}

// --- Slots ----------------------------------------------------------------------

static const param_field_t k_slot_fields[] = {
    PARAM_FIELD(slot_opts_t, slot, PARAM_INT, "slot"),
    PARAM_FIELD(slot_opts_t, card, PARAM_STR, "card"),
    PARAM_FIELD(slot_opts_t, empty, PARAM_BOOL, "empty"),
    PARAM_FIELD(slot_opts_t, video_mode, PARAM_STR, "video_mode"),
    PARAM_FIELD(slot_opts_t, custom_mode, PARAM_STR, "custom_mode"),
    PARAM_FIELD(slot_opts_t, rom, PARAM_STR, "rom"),
    PARAM_FIELD(slot_opts_t, substitute, PARAM_BOOL, "substitute"),
    PARAM_FIELD(slot_opts_t, monitor, PARAM_STR, "monitor"),
    PARAM_FIELD(slot_opts_t, sense, PARAM_UINT, "sense"),
    PARAM_FIELD(slot_opts_t, connected, PARAM_BOOL, "connected"),
};
#define N_SLOT_FIELDS (sizeof k_slot_fields / sizeof k_slot_fields[0])

value_t slot_opts_value(const slot_opts_t *e) {
    value_t v = params_value(k_slot_fields, N_SLOT_FIELDS, e);
    if (v.kind != VK_MAP)
        return v;
    value_map_builder_t *b = val_map_new();
    for (int i = 0; i < e->n_options && i < SLOT_OPTIONS_MAX; i++)
        val_map_put(b, e->options[i].key, val_str(e->options[i].value));
    value_t opts = val_map_finish(b);
    // append "options" to the map
    struct value_entry *p = realloc(v.map.entries, (v.map.len + 1) * sizeof *p);
    char *k = strdup("options");
    if (!p || !k) {
        free(k);
        if (p)
            v.map.entries = p;
        value_free(&opts);
        value_free(&v);
        return val_err("out of memory");
    }
    v.map.entries = p;
    p[v.map.len].key = k;
    p[v.map.len].val = opts;
    v.map.len++;
    return v;
}

value_t machine_slot_seat_value(const slot_opts_t *e, const rom_image_t *rom) {
    value_t v = slot_opts_value(e);
    if (v.kind != VK_MAP || !rom || !rom->data || !rom->size)
        return v;
    char cid[ROM_CONTENT_ID_MAX];
    rom_content_id(cid, sizeof cid, rom->size, codec_crc64(0, rom->data, rom->size));
    value_map_builder_t *b = val_map_new();
    for (size_t k = 0; k < v.map.len; k++)
        val_map_put(b, v.map.entries[k].key, value_dup(&v.map.entries[k].val));
    val_map_put(b, "rom_content", val_str(cid));
    val_map_put(b, "rom_hint", val_str(rom->path ? rom->path : ""));
    value_free(&v);
    return val_map_finish(b);
}

bool slot_opts_from_value(const value_t *v, slot_opts_t *e) {
    memset(e, 0, sizeof *e);
    if (!params_from_value(v, k_slot_fields, N_SLOT_FIELDS, e))
        return false;
    const value_t *o = value_map_get(v, "options");
    if (!o || o->kind != VK_MAP || o->map.len > SLOT_OPTIONS_MAX)
        return false;
    for (size_t i = 0; i < o->map.len; i++) {
        const value_t *x = &o->map.entries[i].val;
        const char *k = o->map.entries[i].key;
        if (x->kind != VK_STRING || !x->s || strlen(k) >= SLOT_OPTION_KEY_MAX || strlen(x->s) >= SLOT_OPTION_VALUE_MAX)
            return false;
        memcpy(e->options[i].key, k, strlen(k) + 1);
        memcpy(e->options[i].value, x->s, strlen(x->s) + 1);
    }
    e->n_options = (int)o->map.len;
    return true;
}

bool machine_desc_slots(const machine_desc_t *d, const machine_resources_t *res, machine_slots_t *out) {
    machine_slots_init(out);
    const desc_node_t *root = desc_root(d);
    // The range test before the narrowing (259 must not pass as 3)
    int64_t sense = desc_int(root, "builtin_sense", MACHINE_SENSE_NONE);
    if (sense < 0 || sense > 14)
        return false;
    out->builtin_sense = (uint8_t)sense;
    out->builtin_connected = desc_bool(root, "builtin_connected", false);
    snprintf(out->builtin_monitor, sizeof out->builtin_monitor, "%s", desc_str(root, "builtin_monitor", ""));
    // The resolver made every seat definite: the build takes them as they
    // stand
    const value_t *list = desc_get(root, "slots");
    out->slots_definite = true;
    if (!list || list->kind != VK_LIST || list->list.len > MACHINE_SLOTS_MAX)
        return false;
    for (size_t i = 0; i < list->list.len; i++) {
        const value_t *x = &list->list.items[i];
        slot_opts_t *e = &out->slots[out->n_slots];
        if (!slot_opts_from_value(x, e) || e->slot <= 0 || e->slot >= MACHINE_SLOTS_MAX ||
            machine_slots_find(out, e->slot) != NULL)
            return false;
        out->n_slots++;
        // A definite card's ROM: its content, which the resources resolved
        const value_t *id = value_map_get(x, "rom_content");
        if (id && id->kind == VK_STRING) {
            const rom_image_t *img = machine_resources_card(res, id->s);
            if (!img)
                return false;
            out->slot_rom[e->slot] = *img;
        }
    }
    return true;
}

// --- Bays -----------------------------------------------------------------------

static const char *const k_bay_types[] = {"", "hd", "cd"};

struct bays_walk {
    machine_storage_dev_t *out;
    int max, n;
};

static unsigned bay_type_of(const desc_node_t *n) {
    const char *t = desc_str(n, "type", NULL);
    for (unsigned i = 1; t && i < sizeof k_bay_types / sizeof k_bay_types[0]; i++)
        if (strcmp(t, k_bay_types[i]) == 0)
            return i;
    return 0;
}

static void bays_visit(desc_node_t *n, const char *path, void *ud) {
    struct bays_walk *w = ud;
    unsigned type = bay_type_of(n);
    if (!type)
        return;
    if (w->n < w->max) {
        machine_storage_dev_t *b = &w->out[w->n];
        memset(b, 0, sizeof *b);
        snprintf(b->bay, sizeof b->bay, "%s", path);
        b->type = type;
        snprintf(b->model, sizeof b->model, "%s", desc_str(n, "model", ""));
    }
    w->n++;
}

int machine_desc_bays(const machine_desc_t *d, machine_storage_dev_t *out, int max) {
    struct bays_walk w = {.out = out, .max = max};
    desc_walk(d, bays_visit, &w);
    return w.n < max ? w.n : max;
}

unsigned machine_desc_bay_type(const machine_desc_t *d, const char *path) {
    return bay_type_of(desc_find(d, path));
}

bool machine_desc_add_bay(machine_desc_t *d, const machine_storage_dev_t *bay, const char *label) {
    if (!d || !bay || bay->type == 0 || bay->type >= sizeof k_bay_types / sizeof k_bay_types[0])
        return false;
    desc_node_t *n = desc_find(d, bay->bay);
    if (n && bay_type_of(n))
        return true;
    n = desc_ensure(d, bay->bay);
    if (!n)
        return false;
    desc_set(n, "type", val_str(k_bay_types[bay->type]));
    if (label)
        desc_set(n, "label", val_str(label));
    desc_set(n, "model", val_str(bay->model));
    return true;
}

// --- Startup -----------------------------------------------------------------------

static const param_field_t k_startup_fields[] = {
    PARAM_FIELD(machine_startup_t, none, PARAM_BOOL, "none"),
    PARAM_FIELD(machine_startup_t, bay, PARAM_STR, "bay"),
    PARAM_FIELD(machine_startup_t, type, PARAM_UINT, "type"),
    PARAM_FIELD(machine_startup_t, partition, PARAM_INT, "partition"),
};

value_t machine_startup_value(const machine_startup_t *s) {
    return params_value(k_startup_fields, sizeof k_startup_fields / sizeof k_startup_fields[0], s);
}

bool machine_desc_startup(const machine_desc_t *d, machine_startup_t *out) {
    memset(out, 0, sizeof *out);
    const value_t *v = desc_get(desc_root(d), "startup");
    return v && params_from_value(v, k_startup_fields, sizeof k_startup_fields / sizeof k_startup_fields[0], out);
}

// --- Options, NVRAM, the built-in port ---------------------------------------------

uint32_t machine_desc_clock(const machine_desc_t *d) {
    int64_t s = desc_int(desc_root(d), "clock", 0);
    return s > 0 && s <= (int64_t)UINT32_MAX ? (uint32_t)s : 0;
}

const char *machine_desc_option(const machine_desc_t *d, const char *id) {
    const value_t *v = value_map_get(desc_get(desc_root(d), "options"), id);
    return v && v->kind == VK_STRING ? v->s : NULL;
}

int machine_desc_of_vars(const machine_desc_t *d, char *buf, size_t cap) {
    const value_t *m = desc_get(desc_root(d), "nvram");
    if (!m || m->kind != VK_MAP)
        return 0;
    size_t at = 0;
    int n = 0;
    for (size_t i = 0; i < m->map.len; i++) {
        const char *k = m->map.entries[i].key;
        const value_t *v = &m->map.entries[i].val;
        if (v->kind != VK_STRING || !v->s)
            return 0;
        size_t lk = strlen(k) + 1, lv = strlen(v->s) + 1;
        if (at + lk + lv > cap)
            return 0;
        memcpy(buf + at, k, lk);
        memcpy(buf + at + lk, v->s, lv);
        at += lk + lv;
        n++;
    }
    return n;
}

bool machine_desc_builtin_startup(const machine_desc_t *d, int *slot, uint8_t record[8]) {
    const value_t *v = desc_get(desc_root(d), "builtin_startup");
    const value_t *s = value_map_get(v, "slot");
    const value_t *r = value_map_get(v, "record");
    *slot = 0;
    if (!s || s->kind != VK_INT || !r || r->kind != VK_STRING || !r->s || strlen(r->s) != 16)
        return false;
    for (int i = 0; i < 8; i++) { // two hex digits each: no sign, no space
        int hi = hex_digit((unsigned char)r->s[2 * i]), lo = hex_digit((unsigned char)r->s[2 * i + 1]);
        if (hi < 0 || lo < 0)
            return false;
        record[i] = (uint8_t)(hi << 4 | lo);
    }
    *slot = (int)s->i;
    return true;
}

// --- Resources -------------------------------------------------------------------------

const rom_image_t *machine_resources_card(const machine_resources_t *r, const char *id) {
    for (int i = 0; r && id && i < r->n_cards; i++)
        if (strcmp(r->card[i].id, id) == 0)
            return &r->card[i].image;
    return NULL;
}

bool machine_resources_add_card(machine_resources_t *r, const char *id, uint8_t *data, size_t size, const char *path) {
    if (machine_resources_card(r, id)) {
        free(data);
        return true;
    }
    if (r->n_cards >= MACHINE_SLOTS_MAX || strlen(id) >= ROM_CONTENT_ID_MAX) {
        free(data); // taken either way
        return false;
    }
    char *p = path && *path ? strdup(path) : NULL;
    snprintf(r->card[r->n_cards].id, sizeof r->card[0].id, "%s", id);
    r->card[r->n_cards].image = (rom_image_t){.data = data, .size = size, .path = p};
    r->n_cards++;
    return true;
}

void machine_resources_free_cards(machine_resources_t *r) {
    for (int i = 0; r && i < r->n_cards; i++) {
        free((void *)r->card[i].image.data);
        free((void *)r->card[i].image.path);
    }
    if (r)
        r->n_cards = 0;
}
