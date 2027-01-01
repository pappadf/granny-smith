// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// image_kind.c
// The image kinds and the one open path every device uses -- see image_kind.h
// and docs/internals/core/storage/image_kind.md.

#include "image_kind.h"

#include "checkpoint_machine.h"
#include "host_file.h"
#include "image.h"
#include "image_internal.h"
#include "image_wrap.h"
#include "log.h"
#include "platform_hooks.h"
#include "source.h"
#include "status.h"
#include "storage.h"
#include "value.h"
#include "value_format.h"

#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

LOG_USE_CLASS(image);

// One row per kind: everything a kind decides about the media it opens.
typedef struct image_kind_desc {
    image_geometry_t geom; // the tags its sectors carry
    bool read_only; // never writable, whatever the caller asks
    bool floppy_sizes; // accepts only the four floppy sizes
} image_kind_desc_t;

static const image_kind_desc_t k_kinds[IMAGE_KIND_COUNT] = {
    [IMAGE_KIND_NONE] = {.read_only = false},
    [IMAGE_KIND_FLOPPY] = {.geom = {.gcr_tags = true}, .floppy_sizes = true},
    [IMAGE_KIND_HD] = {.read_only = false},
    [IMAGE_KIND_CD] = {.read_only = true},
    [IMAGE_KIND_PROFILE] = {.geom = {.tag_bytes = 20}},
};

// The wire names (the image node's `kind`).
static const char *const k_kind_names[IMAGE_KIND_COUNT] = IMAGE_KIND_NAME_LIST;

// The row for `kind` (IMAGE_KIND_NONE's for a value out of range).
static const image_kind_desc_t *kind_desc(image_kind_t kind) {
    return (kind >= IMAGE_KIND_NONE && kind < IMAGE_KIND_COUNT) ? &k_kinds[kind] : &k_kinds[IMAGE_KIND_NONE];
}

// The smallest disk taken as a hard disk: the smallest floppy's size.
#define FITS_HD_MIN_BYTES (400u * 1024u)

bool image_kind_fits(image_kind_t kind, const image_facts_t *f) {
    bool floppy_sized = f->opens && image_layout_of_size(f->size) != IMAGE_LAYOUT_NONE;
    switch (kind) {
    case IMAGE_KIND_FLOPPY:
        return floppy_sized;
    case IMAGE_KIND_HD:
        // A known ROM is never a disk, whatever its size (the 512 KB IIci ROM
        // and every larger one pass the size floor).
        return f->opens && !floppy_sized && f->size >= FITS_HD_MIN_BYTES && !f->rom;
    case IMAGE_KIND_CD:
        return f->opens && !floppy_sized && (f->iso || f->disk_contents);
    case IMAGE_KIND_PROFILE:
        return f->profile_layout;
    default:
        return false;
    }
}

const char *image_kind_name(image_kind_t kind) {
    return (kind >= IMAGE_KIND_NONE && kind < IMAGE_KIND_COUNT) ? k_kind_names[kind] : k_kind_names[IMAGE_KIND_NONE];
}

image_kind_t image_kind_by_name(const char *name) {
    for (int k = IMAGE_KIND_NONE + 1; name && k < IMAGE_KIND_COUNT; k++)
        if (strcmp(name, k_kind_names[k]) == 0)
            return (image_kind_t)k;
    return IMAGE_KIND_NONE;
}

// The largest blank hard disk files.create makes.
#define CREATE_HD_MAX_BYTES (2ULL * 1024 * 1024 * 1024)

int image_create_file_kind(const char *path, image_kind_t kind, uint64_t size, char *err, size_t err_cap) {
    bool floppy_sized = image_layout_of_size(size) != IMAGE_LAYOUT_NONE;
    const char *why = NULL;
    switch (kind) {
    case IMAGE_KIND_FLOPPY:
        if (!floppy_sized)
            why = "a floppy is 400K, 800K, 720K or 1440K (409600, 819200, 737280 or 1474560 bytes)";
        break;
    case IMAGE_KIND_HD:
        if (floppy_sized)
            why = "that is a floppy's size: create it as kind \"floppy\"";
        else if (size < FITS_HD_MIN_BYTES || size > CREATE_HD_MAX_BYTES || size % 512)
            why = "a hard disk is a whole number of 512-byte sectors, from 400K to 2 GiB";
        break;
    case IMAGE_KIND_PROFILE:
        if (size == 0 || size % 512)
            why = "a ProFile is a whole number of 512-byte sectors (the 5 MB ProFile: 9728, 4980736 bytes)";
        break;
    case IMAGE_KIND_CD:
        why = "a CD-ROM is read-only: there is no blank one";
        break;
    default:
        why = "the kind is floppy, hd or profile";
        break;
    }
    if (why) {
        if (err && err_cap)
            snprintf(err, err_cap, "%s", why);
        return -EINVAL;
    }
    int rc;
    if (kind == IMAGE_KIND_HD && path_has_ext(path, ".dmg")) {
        // A UDIF of one zero run: a couple of KB however large the disk.
        FILE *f = fopen(path, "rb");
        if (f) {
            fclose(f);
            rc = IMAGE_CREATE_EXISTS;
        } else
            rc = image_create_empty_udif(path, size);
    } else
        rc = image_create_zeros(path, image_kind_file_bytes(kind, size)); // the kind's tags in-band
    if (rc != 0 && err && err_cap)
        snprintf(err, err_cap,
                 rc == IMAGE_CREATE_EXISTS ? "'%s' exists (it is never overwritten)" : "cannot write '%s'", path);
    return rc;
}

uint64_t image_kind_file_bytes(image_kind_t kind, uint64_t data_bytes) {
    uint32_t t = kind_desc(kind)->geom.tag_bytes; // in-band in the kind's files
    return data_bytes / 512 * (512 + t);
}

const char *image_delta_dir(const char *path) {
    // A base on volatile scratch storage keeps its delta in the image layer's
    // scratch root too (NULL); everything else lives with the machine.
    if (platform_path_is_volatile(path))
        return NULL;
    return checkpoint_machine_dir();
}

// Write the reason into `err` when the caller gave room for one.
static void set_err(char *err, size_t cap, const char *fmt, const char *path) {
    if (err && cap)
        snprintf(err, cap, fmt, path ? path : "");
}

image_t *image_open_kind(const char *path, const image_open_opts_t *o, char *err, size_t err_cap) {
    set_err(err, err_cap, "%s", "");
    if (!o || !path || !*path) {
        set_err(err, err_cap, "no image path%s", "");
        return NULL;
    }
    const image_kind_desc_t *d = kind_desc(o->kind);
    image_geometry_t geom = d->geom;
    geom.honour_media_lock = o->honour_media_lock;
    bool writable = o->writable && !d->read_only;
    image_t *img = NULL;
    if (!writable)
        img = image_open_readonly_with_geometry(path, geom);
    else if (o->instance && *o->instance)
        img = image_open_with_geometry(path, o->instance, geom);
    else
        img = image_create_with_geometry(path, o->delta_dir ? o->delta_dir : image_delta_dir(path), geom);
    if (!img) {
        const char *why = image_open_error();
        if (why && *why) {
            if (err && err_cap)
                snprintf(err, err_cap, "'%s' is %s", path, why);
        } else {
            set_err(err, err_cap, "cannot open '%s'", path);
        }
        return NULL;
    }
    // A floppy drive presents only the four floppy sizes.
    if (d->floppy_sizes && image_layout_of_size(img->raw_size) == IMAGE_LAYOUT_NONE) {
        set_err(err, err_cap, "'%s' is not a floppy-sized image", path);
        image_close(img);
        return NULL;
    }
    img->kind = o->kind;
    return img;
}

image_t *image_create_blank_kind(image_kind_t kind, uint64_t blocks, const char *instance) {
    image_t *img = image_create_blank(blocks, kind_desc(kind)->geom, image_delta_dir(NULL), instance, false);
    if (img)
        img->kind = kind;
    return img;
}

// === A medium from its parameters ==========================================

// An image with no base, of the medium's geometry: over its existing
// `instance` (`resume`: where it was cleanly closed, else at its last
// commit), or a fresh one in `delta_dir`.  It keeps the medium's name as
// a hint (what it is shown as) and whether it is writable.
static image_t *blank_of(const image_medium_t *m, const char *instance, const char *delta_dir, bool resume) {
    image_t *img =
        image_create_blank(m->sectors, (image_geometry_t){.tag_bytes = m->tag_bytes}, delta_dir, instance, resume);
    if (!img)
        return NULL;
    img->units_in_file = m->units_in_file;
    img->writable = m->writable; // a blank is never on the open-writable list
    // Rebuilt without its base, it continues that source: its delta is the
    // whole disk (image_medium_t.whole)
    if (m->key && *m->key) {
        img->source_key = strdup(m->key);
        if (!img->source_key) {
            image_close(img);
            return NULL;
        }
        img->whole_in_delta = true;
    }
    if (m->name && *m->name) {
        img->filename = strdup(m->name);
        if (!img->filename) {
            image_close(img);
            return NULL;
        }
    }
    return img;
}

// Close an image just made and remove its fresh delta and journal.
static void discard(image_t *img) {
    char *delta = img->writable && img->delta_path ? strdup(img->delta_path) : NULL;
    char *journal = img->writable && img->journal_path ? strdup(img->journal_path) : NULL;
    image_close(img);
    if (delta)
        unlink(delta);
    if (journal)
        unlink(journal);
    free(delta);
    free(journal);
}

// Whether an opened image has the geometry the medium records.
static bool same_geometry(const image_t *img, const image_medium_t *m) {
    return img->raw_size / STORAGE_BLOCK_SIZE == m->sectors && img->tag_bytes == m->tag_bytes;
}

image_t *image_medium_open(const image_medium_t *m, image_medium_how_t how, const char *delta_dir, bool *from_base,
                           char *err, size_t err_cap) {
    set_err(err, err_cap, "%s", "");
    if (from_base)
        *from_base = false;
    const char *what = m->name && *m->name ? m->name : "a blank disk";
    if (m->kind >= IMAGE_KIND_COUNT || m->sectors == 0) {
        set_err(err, err_cap, "%s is not a medium this build knows", what);
        return NULL;
    }
    image_geometry_t geom = kind_desc((image_kind_t)m->kind)->geom;
    // A disk whose delta is all of it never asks for its base
    bool has_base = m->key && *m->key && m->name && *m->name && !m->whole;
    image_t *img = NULL;
    if (how == IMAGE_MEDIUM_FRESH) {
        // The base when it is still the same source and geometry (its blocks
        // then stay out of the new delta), else no base at all: the caller
        // fills the image, so the file is never needed.
        if (has_base) {
            img = m->writable ? image_create_with_geometry(m->name, delta_dir, geom)
                              : image_open_readonly_with_geometry(m->name, geom);
            if (img && (!img->source_key || !source_key_same_source(m->key, img->source_key) || img->wrap_prefix ||
                        !same_geometry(img, m))) {
                LOG(1, "'%s' is no longer the disk the checkpoint was saved from; rebuilding it from the checkpoint",
                    m->name);
                discard(img);
                img = NULL;
            }
            if (img && from_base)
                *from_base = true;
        }
        if (!img)
            img = blank_of(m, NULL, delta_dir, false);
        if (!img) {
            set_err(err, err_cap, "cannot build %s again", what);
            return NULL;
        }
    } else if (has_base) {
        if (!m->writable)
            img = image_open_readonly_with_geometry(m->name, geom);
        else if (m->instance && *m->instance)
            img = how == IMAGE_MEDIUM_RESUME ? image_resume_with_geometry(m->name, m->instance, geom)
                                             : image_open_with_geometry(m->name, m->instance, geom);
        if (!img) {
            set_err(err, err_cap, "cannot open '%s' again", m->name);
            return NULL;
        }
        if (!img->source_key || !source_key_same_source(m->key, img->source_key)) {
            if (err && err_cap)
                snprintf(err, err_cap, "%s is not the image it was (it was %s, it is now %s)", m->name, m->key,
                         img->source_key ? img->source_key : "?");
            image_close(img);
            return NULL;
        }
    } else if (m->instance && *m->instance) {
        img = blank_of(m, m->instance, NULL, how == IMAGE_MEDIUM_RESUME);
        if (!img) {
            set_err(err, err_cap, "cannot open the delta of %s again", what);
            return NULL;
        }
    } else {
        set_err(err, err_cap, "%s has neither a base nor a delta to open", what);
        return NULL;
    }
    if (!same_geometry(img, m)) {
        if (err && err_cap)
            snprintf(err, err_cap, "%s is %llu sectors of %u tag bytes, not the %llu of %u it was", what,
                     (unsigned long long)(img->raw_size / STORAGE_BLOCK_SIZE), img->tag_bytes,
                     (unsigned long long)m->sectors, m->tag_bytes);
        image_close(img);
        return NULL;
    }
    // A quick checkpoint's disk is the delta at the commit it recorded
    if (how == IMAGE_MEDIUM_AT_COMMIT && m->writable) {
        status_t rc = storage_rollback_to(img->storage, m->generation);
        if (rc != STATUS_OK) {
            if (err && err_cap) {
                if (rc != STATUS_E_INVAL)
                    snprintf(err, err_cap, "the delta of %s cannot be rolled back (%d)", what, rc);
                else
                    snprintf(err, err_cap,
                             "the delta of %s is at commit %llu, and does not keep the %llu it was saved at", what,
                             (unsigned long long)storage_generation(img->storage), (unsigned long long)m->generation);
            }
            image_close(img);
            return NULL;
        }
    }
    img->kind = (image_kind_t)m->kind;
    img->laid_format = m->laid_format;
    img->base_crc = m->base_crc;
    // The wrapper again, from what the attach found: the disk is not read.
    if (m->wrap.kind != IMAGE_WRAP_NONE && image_wrap_apply(img, &m->wrap) != 0) {
        set_err(err, err_cap, "cannot wrap %s again", what);
        image_close(img);
        return NULL;
    }
    return img;
}

// === A medium's parameters as a value =======================================
//
// The map a description holds for an image (its entry's parameters) and for
// an ejected medium: source, key, whole, kind, writable, sectors, tag_bytes,
// units_in_file, wrap {kind, base, volume_blocks, entry}, instance,
// generation, capture_crc, base_crc (absent: 0), laid_format (absent: -1).
// An absent string is "".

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
    // Each only when it says something: a CD's wrapper, and a whole disk's
    // partitions, 16 hex digits (start, blocks) each.
    if (m->wrap.cd)
        val_map_put(w, "cd", val_bool(true));
    if (m->wrap.n_parts) {
        char parts[16 * IMAGE_WRAP_MAX_PARTS + 1];
        for (size_t i = 0; i < m->wrap.n_parts; i++)
            snprintf(parts + 16 * i, 17, "%08x%08x", m->wrap.parts[i].start, m->wrap.parts[i].blocks);
        val_map_put(w, "parts", val_str(parts));
    }
    value_map_builder_t *b = val_map_new();
    val_map_put(b, "source", str_or_empty(m->name));
    val_map_put(b, "key", str_or_empty(m->key));
    val_map_put(b, "whole", val_bool(m->whole));
    val_map_put(b, "base_crc", val_int((int64_t)m->base_crc));
    val_map_put(b, "kind", val_str(image_kind_name((image_kind_t)m->kind)));
    val_map_put(b, "writable", val_bool(m->writable));
    val_map_put(b, "sectors", val_int((int64_t)m->sectors));
    val_map_put(b, "tag_bytes", val_int(m->tag_bytes));
    val_map_put(b, "units_in_file", val_bool(m->units_in_file));
    val_map_put(b, "wrap", val_map_finish(w));
    val_map_put(b, "instance", str_or_empty(m->instance));
    val_map_put(b, "generation", val_int((int64_t)m->generation));
    val_map_put(b, "capture_crc", val_int(m->capture_crc));
    val_map_put(b, "laid_format", val_int(m->laid_format));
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

// The number in the `n` (at most 8) hex digits at `s`; false when one is no hex digit.
static bool hex_field(const char *s, size_t n, uint32_t *out) {
    char hex[9] = {0};
    for (size_t i = 0; i < n; i++) {
        if (!isxdigit((unsigned char)s[i]))
            return false;
        hex[i] = s[i];
    }
    *out = (uint32_t)strtoul(hex, NULL, 16);
    return true;
}

// The wrapper's optional fields (image_medium_value): absent, they are none.
static bool wrap_extras(const value_t *wrap, image_wrap_params_t *w) {
    const value_t *parts = value_map_get(wrap, "parts");
    if (value_map_get(wrap, "cd") && !medium_bool(wrap, "cd", &w->cd))
        return false;
    if (!parts)
        return true;
    size_t len = parts->kind == VK_STRING && parts->s ? strlen(parts->s) : 1;
    if (len % 16 || len / 16 > IMAGE_WRAP_MAX_PARTS)
        return false;
    w->n_parts = (uint8_t)(len / 16);
    for (size_t i = 0; i < w->n_parts; i++)
        if (!hex_field(parts->s + 16 * i, 8, &w->parts[i].start) ||
            !hex_field(parts->s + 16 * i + 8, 8, &w->parts[i].blocks))
            return false;
    return true;
}

bool image_medium_from_value(const value_t *v, image_medium_t *m) {
    memset(m, 0, sizeof *m);
    m->laid_format = -1;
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
              medium_int(wrap, "kind", 0, IMAGE_WRAP_WHOLE, &wk) && medium_int(wrap, "base", 0, INT64_MAX, &wbase) &&
              medium_int(wrap, "volume_blocks", 0, INT64_MAX, &wblocks) && entry && entry->kind == VK_STRING &&
              entry->s && (!*entry->s || strlen(entry->s) == 2 * sizeof m->wrap.hfs_entry) &&
              wrap_extras(wrap, &m->wrap);
    if (ok) {
        m->kind = (uint8_t)image_kind_by_name(kind->s);
        ok = m->kind != IMAGE_KIND_NONE;
    }
    if (ok && *entry->s) {
        m->wrap.has_entry = true;
        // Exactly two hex digits per byte: sscanf's %2x would also take
        // leading white space or a sign.
        for (size_t i = 0; ok && i < sizeof m->wrap.hfs_entry; i++) {
            uint32_t byte = 0;
            ok = hex_field(entry->s + 2 * i, 2, &byte);
            m->wrap.hfs_entry[i] = (uint8_t)byte;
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
    int64_t base_crc = 0;
    if (value_map_get(v, "base_crc") && !medium_int(v, "base_crc", 0, INT64_MAX, &base_crc)) {
        image_medium_clear(m);
        return false;
    }
    m->base_crc = (uint64_t)base_crc;
    // The format a drive laid down: absent from a medium that never had one
    int64_t laid = -1;
    if (value_map_get(v, "laid_format") && !medium_int(v, "laid_format", -1, 255, &laid)) {
        image_medium_clear(m);
        return false;
    }
    m->laid_format = (int)laid;
    return true;
}
