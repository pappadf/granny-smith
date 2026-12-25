// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// image_medium.c
// A medium's parameters as a value (image.h): the map a machine's
// description holds for a bay's medium and for an ejected one, and the one
// stream an image writes of itself outside a machine (image_checkpoint).
// Apart from image.c so that a drive's unit suite, which links the image
// layer, need not link the value layer.

#include "image.h"

#include "checkpoint.h"
#include "image_kind.h"
#include "image_wrap.h"
#include "status.h"
#include "storage.h"
#include "value.h"
#include "value_format.h"

#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// === A medium's parameters as a value =======================================
//
// The map a description holds for an image (its entry's parameters) and for
// an ejected medium: source, key, whole, kind, writable, sectors, tag_bytes,
// units_in_file, wrap {kind, base, volume_blocks, entry}, instance,
// generation, capture_crc.  An absent string is "".

#define MEDIUM_STRING_MAX CHECKPOINT_MAX_PATH

static value_t str_or_empty(const char *s) {
    return val_str(s ? s : "");
}

value_t image_medium_value(const image_medium_t *m) {
    value_map_builder_t *w = val_map_new();
    val_map_put(w, "kind", val_int(m->wrap.kind));
    val_map_put(w, "base", val_int((int64_t)m->wrap.base));
    val_map_put(w, "volume_blocks", val_int((int64_t)m->wrap.volume_blocks));
    char entry[2 * sizeof m->wrap.hfs_entry + 1];
    entry[0] = '\0';
    if (m->wrap.has_entry)
        for (size_t i = 0; i < sizeof m->wrap.hfs_entry; i++)
            snprintf(entry + 2 * i, 3, "%02x", m->wrap.hfs_entry[i]);
    val_map_put(w, "entry", val_str(entry));
    value_map_builder_t *b = val_map_new();
    val_map_put(b, "source", str_or_empty(m->name));
    val_map_put(b, "key", str_or_empty(m->key));
    val_map_put(b, "whole", val_bool(m->whole));
    val_map_put(b, "kind", val_str(image_kind_name((image_kind_t)m->kind)));
    val_map_put(b, "writable", val_bool(m->writable));
    val_map_put(b, "sectors", val_int((int64_t)m->sectors));
    val_map_put(b, "tag_bytes", val_int(m->tag_bytes));
    val_map_put(b, "units_in_file", val_bool(m->units_in_file));
    val_map_put(b, "wrap", val_map_finish(w));
    val_map_put(b, "instance", str_or_empty(m->instance));
    val_map_put(b, "generation", val_int((int64_t)m->generation));
    val_map_put(b, "capture_crc", val_int(m->capture_crc));
    return val_map_finish(b);
}

// A string field: NULL for "" (none); false when it is not a string or is
// longer than a path.
static bool medium_str(const value_t *map, const char *key, char **out) {
    const value_t *v = value_map_get(map, key);
    *out = NULL;
    if (!v || v->kind != VK_STRING || !v->s || strlen(v->s) >= MEDIUM_STRING_MAX)
        return false;
    if (!*v->s)
        return true;
    *out = strdup(v->s);
    return *out != NULL;
}

static bool medium_int(const value_t *map, const char *key, int64_t lo, int64_t hi, int64_t *out) {
    const value_t *v = value_map_get(map, key);
    if (!v || v->kind != VK_INT || v->i < lo || v->i > hi)
        return false;
    *out = v->i;
    return true;
}

static bool medium_bool(const value_t *map, const char *key, bool *out) {
    const value_t *v = value_map_get(map, key);
    if (!v || v->kind != VK_BOOL)
        return false;
    *out = v->b;
    return true;
}

bool image_medium_from_value(const value_t *v, image_medium_t *m) {
    memset(m, 0, sizeof *m);
    if (!v || v->kind != VK_MAP)
        return false;
    const value_t *kind = value_map_get(v, "kind");
    const value_t *wrap = value_map_get(v, "wrap");
    const value_t *entry = value_map_get(wrap, "entry");
    int64_t sectors = 0, tags = 0, gen = 0, crc = 0, wk = 0, wbase = 0, wblocks = 0;
    bool ok = medium_str(v, "source", &m->name) && medium_str(v, "key", &m->key) &&
              medium_str(v, "instance", &m->instance) && kind && kind->kind == VK_STRING && kind->s &&
              medium_bool(v, "writable", &m->writable) && medium_bool(v, "units_in_file", &m->units_in_file) &&
              medium_bool(v, "whole", &m->whole) && medium_int(v, "sectors", 1, UINT32_MAX, &sectors) &&
              medium_int(v, "tag_bytes", 0, STORAGE_MAX_BLOCK_SIZE - STORAGE_BLOCK_SIZE, &tags) && tags % 4 == 0 &&
              medium_int(v, "generation", 0, INT64_MAX, &gen) && medium_int(v, "capture_crc", 0, UINT32_MAX, &crc) &&
              medium_int(wrap, "kind", 0, IMAGE_WRAP_DRIVERLESS, &wk) &&
              medium_int(wrap, "base", 0, INT64_MAX, &wbase) &&
              medium_int(wrap, "volume_blocks", 0, INT64_MAX, &wblocks) && entry && entry->kind == VK_STRING &&
              entry->s && (!*entry->s || strlen(entry->s) == 2 * sizeof m->wrap.hfs_entry);
    if (ok) {
        m->kind = (uint8_t)image_kind_by_name(kind->s);
        ok = m->kind != IMAGE_KIND_NONE;
    }
    if (ok && *entry->s) {
        m->wrap.has_entry = true;
        // Exactly two hex digits per byte: sscanf's %2x would also take
        // leading white space or a sign.
        for (size_t i = 0; ok && i < sizeof m->wrap.hfs_entry; i++) {
            const char *h = entry->s + 2 * i;
            ok = isxdigit((unsigned char)h[0]) && isxdigit((unsigned char)h[1]);
            if (ok) {
                char hex[3] = {h[0], h[1], 0};
                m->wrap.hfs_entry[i] = (uint8_t)strtoul(hex, NULL, 16);
            }
        }
    }
    if (!ok) {
        image_medium_clear(m);
        return false;
    }
    m->sectors = (uint64_t)sectors;
    m->tag_bytes = (uint32_t)tags;
    m->generation = (uint64_t)gen;
    m->capture_crc = (uint32_t)crc;
    m->wrap.kind = (uint8_t)wk;
    m->wrap.base = (uint64_t)wbase;
    m->wrap.volume_blocks = (uint64_t)wblocks;
    return true;
}

void image_checkpoint_header(const image_t *image, checkpoint_t *checkpoint) {
    if (!image || !checkpoint)
        return;
    image_medium_t m;
    value_t v = image_medium_of(image, &m) ? image_medium_value(&m) : val_none();
    image_medium_clear(&m);
    vbuf_t b = {0};
    if (v.kind == VK_MAP)
        value_format(&v, VFMT_JSON, &b);
    value_free(&v);
    if (!b.len || b.oom || b.len > UINT32_MAX) {
        vbuf_free(&b);
        checkpoint_set_error(checkpoint);
        return;
    }
    checkpoint_write_blob(checkpoint, b.p, (uint32_t)b.len, "image_medium");
    vbuf_free(&b);
}

void image_checkpoint(const image_t *image, checkpoint_t *checkpoint) {
    // A quick checkpoint commits first, so the parameters name the commit
    // the storage's own record does.
    if (image && image_is_writable(image) && checkpoint && checkpoint_get_kind(checkpoint) == CHECKPOINT_KIND_QUICK &&
        storage_clear_rollback(image_get_storage(image)) != STATUS_OK)
        checkpoint_set_error(checkpoint);
    image_checkpoint_header(image, checkpoint);
    image_checkpoint_storage(image, checkpoint);
}
