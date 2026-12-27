// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// stub_fake_disk.c
// A drive suite's medium over the real image layer.  See fake_disk.h.

#include "fake_disk.h"

#include "image_kind.h"
#include "source.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FAKE_PREFIX "fake:"
#define FAKE_MAX    8

// One medium's base: its bytes, and the sector its reads fail at.
typedef struct {
    char path[64]; // "fake:<name>", what the image was opened from
    char key[96]; // a key of its own per open, so every image cache starts cold
    const uint8_t *bytes;
    size_t size;
    long bad_sector; // -1: none
    image_t *img;
} fake_t;

static fake_t s_fakes[FAKE_MAX];
static unsigned s_seq;

// The base as a source: the bytes, failing at the bad sector.
static int64_t fake_read(source_t *s, uint64_t off, void *buf, size_t len) {
    fake_t *f = s->ctx;
    if (off >= f->size)
        return 0;
    if (len > f->size - off)
        len = (size_t)(f->size - off);
    if (f->bad_sector >= 0) {
        uint64_t bad = (uint64_t)f->bad_sector * 512u;
        if (off < bad + 512u && off + len > bad)
            return -EIO;
    }
    memcpy(buf, f->bytes + off, len);
    return (int64_t)len;
}

static uint64_t fake_size(source_t *s) {
    return ((fake_t *)s->ctx)->size;
}

static const char *fake_key(source_t *s) {
    return ((fake_t *)s->ctx)->key;
}

static source_tier_t fake_tier(source_t *s) {
    (void)s;
    return GS_TIER_RANDOM;
}

static void fake_src_close(source_t *s) {
    (void)s; // the fake_t is the table's
}

static const source_ops_t fake_ops = {fake_read, fake_size, fake_key, fake_tier, fake_src_close};

// The path opener: "fake:<name>" is a registered medium, anything else a
// host file.
static source_t *fake_opener(const char *path, source_fork_t fork, int *err) {
    if (strncmp(path, FAKE_PREFIX, strlen(FAKE_PREFIX)) != 0)
        return source_open_host_path(path, fork, err);
    for (int i = 0; i < FAKE_MAX; i++) {
        if (s_fakes[i].bytes && strcmp(s_fakes[i].path, path) == 0) {
            if (fork != GS_FORK_DATA)
                break; // no resource fork, no Finder info
            return source_new(&fake_ops, &s_fakes[i], NULL);
        }
    }
    if (err)
        *err = -ENOENT;
    return NULL;
}

// The entry an image was opened from.
static fake_t *fake_of(image_t *img) {
    for (int i = 0; img && i < FAKE_MAX; i++)
        if (s_fakes[i].img == img)
            return &s_fakes[i];
    return NULL;
}

image_t *fake_disk_open(const char *name, const void *bytes, size_t size, image_kind_t kind, bool writable) {
    source_set_path_opener(fake_opener);
    fake_t *f = NULL;
    for (int i = 0; i < FAKE_MAX && !f; i++)
        if (!s_fakes[i].bytes)
            f = &s_fakes[i];
    if (!f)
        return NULL;
    memset(f, 0, sizeof *f);
    snprintf(f->path, sizeof f->path, FAKE_PREFIX "%s", name);
    snprintf(f->key, sizeof f->key, FAKE_PREFIX "%s@%u", name, ++s_seq);
    f->bytes = bytes;
    f->size = size;
    f->bad_sector = -1;
    // The delta in the scratch root (no machine directory here), which
    // image_close removes
    image_open_opts_t o = {.kind = kind, .writable = writable};
    char err[256];
    f->img = image_open_kind(f->path, &o, err, sizeof err);
    if (!f->img) {
        fprintf(stderr, "fake_disk_open: %s\n", err);
        f->bytes = NULL;
    }
    return f->img;
}

void fake_disk_fail_sector(image_t *img, long sector) {
    fake_t *f = fake_of(img);
    if (!f)
        return;
    f->bad_sector = sector;
    // What the image cache holds was read before: forget it, so the next
    // read reaches the base
    char cached[sizeof f->key + 2];
    snprintf(cached, sizeof cached, "%s#c", f->key);
    chunk_cache_drop_key(chunk_cache_images(), cached);
}

int fake_disk_read(image_t *img, uint64_t off, void *buf, size_t n) {
    return image_read_bytes(img, off, buf, n);
}

void fake_disk_close(image_t *img) {
    fake_t *f = fake_of(img);
    image_close(img);
    if (f)
        memset(f, 0, sizeof *f);
}
