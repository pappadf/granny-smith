// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// format_registry.c
// The format table: wrappers (built in) and namespace formats (registered).
// See format_registry.h.

#include "format_registry.h"

#include "common.h"
#include "image_cdraw.h"
#include "image_dc42.h"
#include "image_moof.h"
#include "image_ndif.h"
#include "image_qcow2.h"
#include "image_udif.h"
#include "log.h"
#include "vbuf.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

LOG_USE_CLASS(image);

// How many wrapper layers are peeled before giving up (a file that detects
// as a wrapper of itself, forever): peeler's one cap.
#define MAX_UNWRAP PEEL_MAX_WRAP_DEPTH

// ============================================================================
// Peeler's wrappers (BinHex, MacBinary, gzip)
// ============================================================================

// A peeler wrapper's detect, by name.
static bool peeler_detect(const format_probe_t *p, const char *name) {
    int n = 0;
    const peel_format_desc_t *d = peel_formats(&n);
    for (int i = 0; i < n; i++)
        if (strcmp(d[i].name, name) == 0)
            return d[i].detect(&p->p);
    return false;
}

static bool hqx_detect_probe(const format_probe_t *p) {
    return peeler_detect(p, "hqx");
}
static bool bin_detect_probe(const format_probe_t *p) {
    return peeler_detect(p, "bin");
}
static bool gz_detect_probe(const format_probe_t *p) {
    return peeler_detect(p, "gz");
}

// The one file's forks.  Decoding ones fill the scratch sink; each is
// wrapped in a lock, since peeler's sources are not thread-safe.
static int peeler_unwrap(const format_probe_t *p, const char *name, source_t **data, source_t **rsrc) {
    *data = *rsrc = NULL;
    peel_err_t *err = NULL;
    peel_archive_t *a = peel_open_as(name, p->data, source_scratch_sink(), NULL, &err);
    if (!a) {
        LOG(1, "%s wrapper '%s' did not open: %s", name, source_key(p->data), peel_err_msg(err));
        peel_err_free(err);
        return -EINVAL;
    }
    const peel_entry_t *e = peel_entry(a, 0);
    int rc = -EINVAL;
    if (e && !e->is_dir) {
        source_t *d = peel_open_fork(a, 0, PEEL_FORK_DATA, &err);
        source_t *r = (d && e->rsrc_len) ? peel_open_fork(a, 0, PEEL_FORK_RSRC, &err) : NULL;
        if (d) {
            *data = source_locked(d);
            *rsrc = r ? source_locked(r) : NULL;
            rc = *data ? 0 : -ENOMEM;
        }
        source_release(d);
        source_release(r);
    }
    peel_err_free(err);
    peel_close(a);
    return rc;
}

static int hqx_unwrap(const format_probe_t *p, source_t **d, source_t **r) {
    return peeler_unwrap(p, "hqx", d, r);
}
static int bin_unwrap(const format_probe_t *p, source_t **d, source_t **r) {
    return peeler_unwrap(p, "bin", d, r);
}
static int gz_unwrap(const format_probe_t *p, source_t **d, source_t **r) {
    return peeler_unwrap(p, "gz", d, r);
}

// ============================================================================
// The table
// ============================================================================

// Order: the trailer-identified container first (a UDIF's payload may
// begin with anything), then the fork-identified one, then header formats
// -- QCOW2 and MOOF by their magic, and the LisaEm ProFile image before the
// plain DiskCopy 4.2 it refines.  A MOOF unwraps to a DiskCopy 4.2 image,
// which the next round peels as dc42 ("moof+dc42").
static const format_t hqx_format = {"hqx",      GS_FMT_WRAPPER, "BinHex 4.0",  hqx_detect_probe,
                                    hqx_unwrap, NULL,           GS_FMT_PEELER, "BinHex"};
static const format_t bin_format = {"bin",      GS_FMT_WRAPPER, "MacBinary",   bin_detect_probe,
                                    bin_unwrap, NULL,           GS_FMT_PEELER, "MacBinary"};
static const format_t gz_format = {"gz",      GS_FMT_WRAPPER, "gzip",        gz_detect_probe,
                                   gz_unwrap, NULL,           GS_FMT_PEELER, "gzip"};

// Each container format's row is its own module's (image_udif.c, image_ndif.c,
// image_qcow2.c, image_moof.c, image_dc42.c); peeler's one-file wrappers
// are the registry's.
static const format_t *const s_wrappers[] = {&udif_format, &ndif_format, &qcow2_format, &moof_format, &lisaem_format,
                                             &dc42_format, &hqx_format,  &bin_format,   &gz_format,   &cdraw_format};
#define N_WRAPPERS (sizeof(s_wrappers) / sizeof(s_wrappers[0]))

#define MAX_FORMATS 32

// The smallest file a listing looks into for a damaged disk: a 400K floppy, a little cut off.
#define RECOVER_LISTING_MIN (300u * 1024u)
static const format_t *s_all[MAX_FORMATS];
static int s_n_all;

static void table_fill(void) {
    for (size_t i = 0; i < N_WRAPPERS; i++)
        s_all[s_n_all++] = s_wrappers[i];
}

// The wrappers, once: the emulator thread and an I/O worker may both be the
// first to detect.
static void table_init(void) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, table_fill);
}

// Namespace formats register at start-up, before any detection runs.
void format_register(const format_t *f) {
    table_init();
    for (int i = 0; i < s_n_all; i++)
        if (strcmp(s_all[i]->name, f->name) == 0)
            return;
    if (s_n_all < MAX_FORMATS)
        s_all[s_n_all++] = f;
}

static struct ns *(*s_wrapper_ns)(source_t *src, const char *format);

void format_set_wrapper_namespace(struct ns *(*open)(source_t *src, const char *format)) {
    s_wrapper_ns = open;
}

static source_t *(*s_recover)(source_t *disk, char *note, size_t note_cap);

void format_set_recovery(source_t *(*recover)(source_t *disk, char *note, size_t note_cap)) {
    s_recover = recover;
}

// ============================================================================
// Detection and unwrapping
// ============================================================================

int format_probe_init(format_probe_t *p, source_t *data, source_t *rsrc) {
    memset(p, 0, sizeof(*p));
    int rc = peel_probe_init(&p->p, data);
    if (rc != 0)
        return rc; // a negative errno (peeler.h)
    p->data = data;
    p->rsrc = rsrc;
    return 0;
}

void format_probe_free(format_probe_t *p) {
    peel_probe_free(&p->p);
}

const format_t *format_detect(const format_probe_t *p, format_kind_t kind) {
    table_init();
    for (int i = 0; i < s_n_all; i++)
        if (s_all[i]->kind == kind && s_all[i]->detect(p))
            return s_all[i];
    return NULL;
}

// Append `name` to the chain.
static void chain_add(char *chain, size_t cap, const char *name) {
    size_t n = strlen(chain);
    snprintf(chain + n, cap - n, "%s%s", n ? "+" : "", name);
}

static bool is_peeler_wrapper(const format_t *f) {
    return (f->flags & GS_FMT_PEELER) != 0;
}

// The disk `src` repaired when it is a damaged one (a new reference), else
// NULL, with the recovery's note.  An archive is not searched for disks: a
// member stored uncompressed is no disk of its own here.
static source_t *recover_disk(source_t *src, source_t *rsrc, char *note, size_t cap) {
    note[0] = '\0';
    format_probe_t p;
    if (!s_recover || !src || format_probe_init(&p, src, rsrc) != 0)
        return NULL;
    const format_t *f = format_detect(&p, GS_FMT_NAMESPACE);
    format_probe_free(&p);
    if (f && strcmp(f->name, "disk") != 0)
        return NULL;
    return s_recover(src, note, cap);
}

int format_unwrap(source_t *data, source_t *rsrc, format_unwrapped_t *out) {
    return format_unwrap_opts(data, rsrc, NULL, out);
}

int format_unwrap_opts(source_t *data, source_t *rsrc, const format_unwrap_opts_t *opts, format_unwrapped_t *out) {
    memset(out, 0, sizeof(*out));
    out->data = source_retain(data);
    out->rsrc = source_retain(rsrc);
    for (int depth = 0; depth < MAX_UNWRAP; depth++) {
        format_probe_t p;
        if (format_probe_init(&p, out->data, out->rsrc) != 0)
            break;
        p.udif_max_chunk = opts ? opts->udif_max_chunk : 0;
        const format_t *f = format_detect(&p, GS_FMT_WRAPPER);
        source_t *nd = NULL, *nr = NULL;
        int rc = f ? f->unwrap(&p, &nd, &nr) : -ENOENT;
        format_probe_free(&p);
        if (rc != 0) {
            if (f) {
                out->failed = f;
                out->failed_rc = rc;
            }
            break;
        }
        chain_add(out->chain, sizeof(out->chain), f->name);
        out->last = f;
        if (f->flags & GS_FMT_KEEPS_DC42_IDENTITY) {
            source_release(out->dc42);
            out->dc42 = source_retain(out->data);
        }
        if (f->flags & GS_FMT_IS_CAPTURE) {
            source_release(out->capture);
            out->capture = source_retain(out->data);
        }
        if (is_peeler_wrapper(f)) {
            source_release(out->peeler_outer);
            out->peeler_outer = source_retain(out->data);
            out->peeler_format = f->name;
        }
        source_release(out->data);
        source_release(out->rsrc);
        out->data = nd;
        out->rsrc = nr;
    }
    // A payload that is no disk, or one a drive reads bit by bit, is not repaired.
    if (!out->failed && !out->capture && !(opts && opts->no_recovery)) {
        source_t *sound = recover_disk(out->data, out->rsrc, out->note, sizeof out->note);
        if (sound) {
            chain_add(out->chain, sizeof(out->chain), "repaired");
            source_release(out->data);
            out->data = sound;
        }
    }
    return 0;
}

void format_unwrapped_free(format_unwrapped_t *u) {
    if (!u)
        return;
    source_release(u->data);
    source_release(u->rsrc);
    source_release(u->dc42);
    source_release(u->capture);
    source_release(u->peeler_outer);
    memset(u, 0, sizeof(*u));
}

struct ns *format_open_namespace(source_t *data, source_t *rsrc, const char **format, int *err) {
    int e = 0;
    if (!err)
        err = &e;
    *err = -ENOTDIR;
    if (format)
        *format = NULL;
    format_unwrapped_t u;
    format_unwrap(data, rsrc, &u);
    struct ns *ns = NULL;
    format_probe_t p;
    if (format_probe_init(&p, u.data, u.rsrc) == 0) {
        const format_t *f = format_detect(&p, GS_FMT_NAMESPACE);
        format_probe_free(&p);
        if (f) {
            ns = f->open_namespace(u.data, u.rsrc);
            if (ns && format)
                *format = f->name;
        }
    }
    // A wrapper around a file that is no tree: the wrapper is the tree, its
    // one file inside (an application in a .bin, a document in a .hqx).
    if (!ns && u.peeler_outer && s_wrapper_ns) {
        ns = s_wrapper_ns(u.peeler_outer, u.peeler_format);
        if (ns && format)
            *format = u.peeler_format;
    }
    format_unwrapped_free(&u);
    if (ns)
        *err = 0;
    return ns;
}

bool format_is_namespace(source_t *data, source_t *rsrc) {
    format_probe_t p;
    if (format_probe_init(&p, data, rsrc) != 0)
        return false;
    // A peeler wrapper always opens as at least its one file; a disk
    // wrapper (dc42, udif, ndif, qcow2) is a tree when its disk is.  Checking the
    // outermost layer keeps this cheap: no wrapper is decoded to answer.
    const format_t *w = format_detect(&p, GS_FMT_WRAPPER);
    bool yes = false;
    if (w)
        yes = is_peeler_wrapper(w) ? s_wrapper_ns != NULL : true;
    else
        yes = format_detect(&p, GS_FMT_NAMESPACE) != NULL;
    format_probe_free(&p);
    if (!yes && !w && source_size(data) >= RECOVER_LISTING_MIN) {
        // A damaged disk opens as a tree once it is repaired.
        char note[FORMAT_NOTE_MAX];
        source_t *sound = recover_disk(data, rsrc, note, sizeof note);
        yes = sound != NULL;
        source_release(sound);
    }
    return yes;
}

const format_t *format_contents(source_t *data, source_t *rsrc) {
    format_probe_t p;
    if (!data || format_probe_init(&p, data, rsrc) != 0)
        return NULL;
    const format_t *f = format_detect(&p, GS_FMT_NAMESPACE);
    format_probe_free(&p);
    return f;
}
