// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// namespace.c
// Namespace lifecycle, helpers, and registration of the namespace formats
// with the format registry.  See namespace.h.

#include "namespace.h"

#include "common.h"
#include "format_registry.h"
#include "image_recover.h"
#include "image_volume.h"
#include "vbuf.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// ============================================================================
// Lifecycle
// ============================================================================

ns_t *ns_new(const ns_ops_t *ops, void *ctx, source_t *src) {
    ns_t *ns = calloc(1, sizeof(*ns));
    if (!ns)
        return NULL;
    ns->ops = ops;
    ns->ctx = ctx;
    ns->src = source_retain(src);
    atomic_init(&ns->refs, 1);
    return ns;
}

ns_t *ns_retain(ns_t *ns) {
    if (ns)
        atomic_fetch_add_explicit(&ns->refs, 1, memory_order_relaxed);
    return ns;
}

void ns_release(ns_t *ns) {
    // The 1 -> 0 transition frees: acq_rel so every use before another
    // thread's release happens before the free.
    if (!ns || atomic_fetch_sub_explicit(&ns->refs, 1, memory_order_acq_rel) > 1)
        return;
    if (ns->ops && ns->ops->close)
        ns->ops->close(ns);
    source_release(ns->src);
    free(ns);
}

void ns_close(ns_t *ns) {
    ns_release(ns);
}

// ============================================================================
// Wrappers
// ============================================================================

int ns_list(ns_t *ns, const char *path, ns_dirent_t **out, int *count) {
    *out = NULL;
    *count = 0;
    int cap = 64;
    for (;;) {
        ns_dirent_t *buf = malloc((size_t)cap * sizeof(*buf));
        if (!buf)
            return -ENOMEM;
        int n = 0;
        int rc = ns->ops->list(ns, path ? path : "", buf, cap, &n);
        if (rc < 0) {
            free(buf);
            return rc;
        }
        if (n <= cap) {
            *out = buf;
            *count = n;
            return 0;
        }
        free(buf);
        cap = n; // the whole listing did not fit: again, at its size
    }
}

int ns_stat(ns_t *ns, const char *path, ns_dirent_t *out) {
    memset(out, 0, sizeof(*out));
    return ns->ops->stat(ns, path ? path : "", out);
}

source_t *ns_open(ns_t *ns, const char *path, source_fork_t fork, int *err) {
    int e = 0;
    if (!err)
        err = &e;
    *err = 0;
    return ns->ops->open(ns, path ? path : "", fork, err);
}

// ============================================================================
// Helpers
// ============================================================================

int ns_split(const char *path, char *buf, size_t buf_cap, const char **comps, int max) {
    size_t n = strlen(path);
    if (n >= buf_cap)
        return -ENAMETOOLONG;
    memcpy(buf, path, n + 1);
    int count = 0;
    char *p = buf;
    while (*p) {
        while (*p == '/')
            *p++ = '\0';
        if (!*p)
            break;
        if (count == max)
            return -ENAMETOOLONG;
        comps[count++] = p;
        while (*p && *p != '/')
            p++;
    }
    return count;
}

void ns_finder_info(uint32_t type, uint32_t creator, uint16_t flags, uint8_t out[GS_FINDER_INFO_SIZE]) {
    memset(out, 0, GS_FINDER_INFO_SIZE);
    for (int i = 0; i < 4; i++) {
        out[i] = (uint8_t)(type >> (24 - 8 * i));
        out[4 + i] = (uint8_t)(creator >> (24 - 8 * i));
    }
    out[8] = (uint8_t)(flags >> 8);
    out[9] = (uint8_t)flags;
}

// ============================================================================
// Registration
// ============================================================================

// A disk: an Apple Partition Map at block 1, or a bare HFS/HFS+, MFS, UFS
// or ISO 9660 volume.  From the probe's head alone (the ISO descriptor at
// 32 KiB is inside it), by the classifier ns_open_disk opens with, so a disk
// claimed here is one it accepts.
// === One host file and its forks ============================================

// The file's leaf name within its host path (the namespace's ctx).
static const char *host_forks_leaf(const ns_t *ns) {
    const char *path = ns->ctx, *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

static int host_forks_stat(ns_t *ns, const char *path, ns_dirent_t *out) {
    memset(out, 0, sizeof(*out));
    while (*path == '/')
        path++;
    if (!*path) {
        out->is_dir = true;
        return 0;
    }
    if (strcmp(path, host_forks_leaf(ns)) != 0)
        return -ENOENT;
    snprintf(out->name, sizeof(out->name), "%s", path);
    source_t *data = source_open_host_path(ns->ctx, GS_FORK_DATA, NULL);
    out->data_size = data ? source_size(data) : 0;
    source_release(data);
    out->rsrc_size = source_size(ns->src);
    source_t *finfo = source_open_host_path(ns->ctx, GS_FORK_FINFO, NULL);
    out->has_finder_info = finfo != NULL;
    source_release(finfo);
    return 0;
}

static int host_forks_list(ns_t *ns, const char *path, ns_dirent_t *out, int cap, int *count) {
    while (*path == '/')
        path++;
    if (*path)
        return strcmp(path, host_forks_leaf(ns)) == 0 ? -ENOTDIR : -ENOENT;
    *count = 1;
    return cap > 0 ? host_forks_stat(ns, host_forks_leaf(ns), out) : 0;
}

static source_t *host_forks_open(ns_t *ns, const char *path, source_fork_t fork, int *err) {
    while (*path == '/')
        path++;
    if (strcmp(path, host_forks_leaf(ns)) != 0) {
        *err = -ENOENT;
        return NULL;
    }
    return source_open_host_path(ns->ctx, fork, err);
}

static void host_forks_close(ns_t *ns) {
    free(ns->ctx);
}

static const ns_ops_t host_forks_ops = {"file", host_forks_list, host_forks_stat, host_forks_open, host_forks_close};

ns_t *ns_open_host_forks(const char *path, source_t *rsrc) {
    char *copy = gs_strdup(path);
    ns_t *ns = copy ? ns_new(&host_forks_ops, copy, rsrc) : NULL;
    if (!ns)
        free(copy);
    return ns;
}

static bool disk_detect(const format_probe_t *p) {
    return volume_sniff(p->p.head, p->p.head_len, p->p.size).kind != VOL_NONE;
}

static struct ns *disk_open(source_t *data, source_t *rsrc) {
    (void)rsrc;
    return ns_open_disk(data);
}

// One registry row per peeler archive format.  A row accepts what peeler's
// own detection order picks (peel_identify), so a zip whose first member is
// a .sit is the zip here as it is in peel_open.
#define ARCHIVE_ROW(fmt, what)                                                                                         \
    static bool fmt##_detect(const format_probe_t *p) {                                                                \
        const peel_format_desc_t *d = peel_identify(&p->p);                                                            \
        return d && strcmp(d->name, #fmt) == 0;                                                                        \
    }                                                                                                                  \
    static struct ns *fmt##_open(source_t *data, source_t *rsrc) {                                                     \
        (void)rsrc;                                                                                                    \
        return ns_open_archive(data, #fmt);                                                                            \
    }                                                                                                                  \
    static const format_t fmt##_format = {#fmt, GS_FMT_NAMESPACE, what, fmt##_detect, NULL, fmt##_open};

ARCHIVE_ROW(sit, "StuffIt archive")
ARCHIVE_ROW(cpt, "Compact Pro archive")
ARCHIVE_ROW(zip, "Zip archive")
ARCHIVE_ROW(tar, "tar archive")

static const format_t disk_format = {"disk", GS_FMT_NAMESPACE, "disk image (partition map or bare volume)", disk_detect,
                                     NULL,   disk_open};

void ns_register_formats(void) {
    format_register(&disk_format);
    format_register(&sit_format);
    format_register(&cpt_format);
    format_register(&zip_format);
    format_register(&tar_format);
    format_set_wrapper_namespace(ns_open_archive);
    format_set_recovery(image_recover);
}
