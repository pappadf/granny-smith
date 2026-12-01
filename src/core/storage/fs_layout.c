// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// fs_layout.c
// The disk-block-to-file index.  See fs_layout.h.

#include "fs_layout.h"

#include "image_apm.h"
#include "image_hfs.h"
#include "image_volume.h"
#include "source.h"

#include <stdlib.h>
#include <string.h>

// The index while it is built.
typedef struct {
    fs_layout_t *l;
    size_t ext_cap, file_cap;
    uint32_t last_cnid; // the file the previous extent belonged to (this volume)
    uint8_t last_fork;
    bool any; // an extent of this volume seen
    bool failed; // out of memory
} build_t;

static bool grow(void **v, size_t *cap, size_t need, size_t elem) {
    if (need <= *cap)
        return true;
    size_t n = *cap ? *cap * 2 : 256;
    while (n < need)
        n *= 2;
    void *p = realloc(*v, n * elem);
    if (!p)
        return false;
    *v = p;
    *cap = n;
    return true;
}

// hfs_extent_fn: append one extent, opening a new file when the cnid
// changes (hfs_foreach_extent reports a file's extents together).
static void add_extent(void *ctx, uint32_t cnid, uint32_t parent, uint8_t fork, uint64_t logical_off, uint64_t disk_off,
                       uint64_t len) {
    build_t *b = ctx;
    fs_layout_t *l = b->l;
    if (b->failed || len == 0 || fork > LAYOUT_META)
        return;
    bool new_file = !b->any || cnid != b->last_cnid || (fork == LAYOUT_META && b->last_fork != LAYOUT_META);
    if (new_file) {
        if (!grow((void **)&l->files, &b->file_cap, l->n_files + 1, sizeof(*l->files))) {
            b->failed = true;
            return;
        }
        layout_file_t *f = &l->files[l->n_files++];
        memset(f, 0, sizeof(*f));
        f->dir = fork == LAYOUT_META ? 0 : parent;
    }
    b->any = true;
    b->last_cnid = cnid;
    b->last_fork = fork;
    if (!grow((void **)&l->ext, &b->ext_cap, l->n_ext + 1, sizeof(*l->ext))) {
        b->failed = true;
        return;
    }
    uint32_t file = (uint32_t)(l->n_files - 1);
    layout_file_t *f = &l->files[file];
    if (f->count[fork] == 0)
        f->first[fork] = (uint32_t)l->n_ext;
    f->count[fork]++;
    l->ext[l->n_ext++] = (layout_extent_t){disk_off, len, logical_off, file, fork};
}

// Index the HFS / HFS+ volume at [off, off + size) of `src`, if there is one.
static void add_volume(build_t *b, source_t *src, uint64_t off, uint64_t size) {
    hfs_volume_t *vol = hfs_open_source(src, off, size);
    if (!vol)
        return;
    b->any = false; // a new volume: its first extent opens a file
    hfs_foreach_extent(vol, add_extent, b);
    hfs_close(vol);
    b->l->volumes++;
}

// An extent's place on the disk, for sorting the index by it.
typedef struct {
    uint64_t disk_off;
    uint32_t ext;
} by_disk_t;

static int cmp_disk(const void *a, const void *b) {
    const by_disk_t *x = a, *y = b;
    return x->disk_off < y->disk_off ? -1 : x->disk_off > y->disk_off;
}

fs_layout_t *fs_layout_build(source_t *src) {
    if (!src)
        return NULL;
    fs_layout_t *l = calloc(1, sizeof(*l));
    if (!l)
        return NULL;
    build_t b = {.l = l};
    uint64_t size = source_size(src);
    volume_sniff_t v = volume_sniff_source(src, 0, size);
    if (v.kind == VOL_APM) {
        apm_table_t *t = image_apm_parse_source(src, NULL);
        for (uint32_t i = 0; t && i < t->n_partitions; i++) {
            const apm_partition_t *p = &t->partitions[i];
            uint64_t at = p->start_block * 512, len = p->size_blocks * 512;
            if (p->fs_kind == APM_FS_HFS && at < size)
                add_volume(&b, src, at, len < size - at ? len : size - at);
        }
        image_apm_free(t);
    } else if (volume_kind_is_hfs(v.kind)) {
        add_volume(&b, src, 0, size);
    }
    if (b.failed || l->n_ext == 0) {
        fs_layout_free(l);
        return NULL;
    }
    by_disk_t *sort = malloc(l->n_ext * sizeof(*sort));
    l->by_disk = malloc(l->n_ext * sizeof(*l->by_disk));
    if (!sort || !l->by_disk) {
        free(sort);
        fs_layout_free(l);
        return NULL;
    }
    for (size_t i = 0; i < l->n_ext; i++)
        sort[i] = (by_disk_t){l->ext[i].disk_off, (uint32_t)i};
    qsort(sort, l->n_ext, sizeof(*sort), cmp_disk);
    for (size_t i = 0; i < l->n_ext; i++)
        l->by_disk[i] = sort[i].ext;
    free(sort);
    return l;
}

void fs_layout_free(fs_layout_t *l) {
    if (!l)
        return;
    free(l->ext);
    free(l->by_disk);
    free(l->files);
    free(l);
}

const layout_extent_t *fs_layout_find(const fs_layout_t *l, uint64_t off) {
    if (!l || !l->n_ext)
        return NULL;
    // The last extent starting at or before `off`
    size_t lo = 0, hi = l->n_ext;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (l->ext[l->by_disk[mid]].disk_off <= off)
            lo = mid + 1;
        else
            hi = mid;
    }
    if (lo == 0)
        return NULL;
    const layout_extent_t *e = &l->ext[l->by_disk[lo - 1]];
    return off < e->disk_off + e->len ? e : NULL;
}

void fs_layout_fork_ranges(const fs_layout_t *l, uint32_t file, uint8_t fork, uint64_t from, uint64_t window,
                           layout_range_fn fn, void *ctx) {
    if (!l || file >= l->n_files || fork > LAYOUT_META || window == 0)
        return;
    const layout_file_t *f = &l->files[file];
    uint64_t end = from + window;
    for (uint32_t k = 0; k < f->count[fork]; k++) {
        const layout_extent_t *e = &l->ext[f->first[fork] + k];
        uint64_t lo = e->logical_off, hi = e->logical_off + e->len;
        if (hi <= from)
            continue;
        if (lo >= end)
            break;
        uint64_t a = from > lo ? from : lo, z = end < hi ? end : hi;
        fn(ctx, e->disk_off + (a - lo), z - a);
    }
}
