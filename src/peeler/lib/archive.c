// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// archive.c
// Structure-first archive access (peeler.h): the format registry, peel_open,
// the entry accessors, and peel_open_fork with its two shapes -- a stored
// fork is a view of the archive's source, a compressed one a decode-through
// source that fills the caller's sink only as far as reads reach.

#include "internal.h"

#include <inttypes.h>

// ============================================================================
// Registry
// ============================================================================

// Detection order: wrappers first, so an outer encoding is stripped before
// anything probes for archive signatures inside it.  Then the formats
// anchored at a fixed place (StuffIt at byte 0, zip's end record, tar's
// checksummed first header, Compact Pro's header), and last StuffIt's scan
// for an archive embedded further in (a self-extractor): a zip or tar whose
// first member is a .sit is the zip or tar, not that .sit (fmt_for_probe).
static const peel_fmt_t *const s_fmts[] = {
    &peel_fmt_hqx, &peel_fmt_bin, &peel_fmt_gz, &peel_fmt_sit, &peel_fmt_zip, &peel_fmt_tar, &peel_fmt_cpt,
};
#define N_FMTS ((int)(sizeof(s_fmts) / sizeof(s_fmts[0])))

static peel_format_desc_t s_descs[N_FMTS];

const peel_format_desc_t *peel_formats(int *count) {
    for (int i = 0; i < N_FMTS; i++)
        s_descs[i] = s_fmts[i]->desc;
    if (count)
        *count = N_FMTS;
    return s_descs;
}

// The vtable whose detect() accepts `p`, or NULL.
// StuffIt is taken in the list only when it starts at byte 0; its full scan
// runs after every other format has declined.
static const peel_fmt_t *fmt_for_probe(const peel_probe_t *p) {
    for (int i = 0; i < N_FMTS; i++) {
        if (s_fmts[i] == &peel_fmt_sit) {
            if (sit_detect_at_start(p->head, p->head_len))
                return s_fmts[i];
        } else if (s_fmts[i]->desc.detect(p))
            return s_fmts[i];
    }
    return peel_fmt_sit.desc.detect(p) ? &peel_fmt_sit : NULL;
}

const peel_format_desc_t *peel_identify(const peel_probe_t *p) {
    const peel_fmt_t *f = fmt_for_probe(p);
    if (!f)
        return NULL;
    int n = 0;
    const peel_format_desc_t *d = peel_formats(&n);
    for (int i = 0; i < n; i++)
        if (s_fmts[i] == f)
            return &d[i];
    return NULL;
}

// ============================================================================
// Open / close
// ============================================================================

static peel_archive_t *open_with(const peel_fmt_t *fmt, peel_source_t *src, const peel_probe_t *p,
                                 const peel_sink_ops_t *sink, void *sink_ctx, peel_err_t **err) {
    peel_archive_t *a = calloc(1, sizeof(*a));
    if (!a) {
        *err = make_err("out of memory opening an archive");
        return NULL;
    }
    a->fmt = fmt;
    a->src = peel_source_retain(src);
    a->sink = sink ? sink : peel_heap_sink();
    a->sink_ctx = sink_ctx;
    a->refs = 1;
    if (fmt->open(a, p, err) != 0) {
        if (!*err)
            *err = make_err("%s: cannot parse the archive", fmt->desc.name);
        peel_close(a);
        return NULL;
    }
    return a;
}

peel_archive_t *peel_open(peel_source_t *src, const peel_sink_ops_t *sink, void *sink_ctx, peel_err_t **err) {
    *err = NULL;
    peel_probe_t p;
    if (peel_probe_init(&p, src) != 0) {
        *err = make_err("cannot read '%s'", peel_source_key(src));
        return NULL;
    }
    const peel_fmt_t *fmt = fmt_for_probe(&p);
    peel_archive_t *a = NULL;
    if (!fmt)
        *err = make_err("not a recognised archive");
    else
        a = open_with(fmt, src, &p, sink, sink_ctx, err);
    peel_probe_free(&p);
    return a;
}

peel_archive_t *peel_open_as(const char *format, peel_source_t *src, const peel_sink_ops_t *sink, void *sink_ctx,
                             peel_err_t **err) {
    *err = NULL;
    const peel_fmt_t *fmt = NULL;
    for (int i = 0; i < N_FMTS && !fmt; i++)
        if (strcmp(s_fmts[i]->desc.name, format) == 0)
            fmt = s_fmts[i];
    if (!fmt) {
        *err = make_err("unknown format '%s'", format);
        return NULL;
    }
    peel_probe_t p;
    if (peel_probe_init(&p, src) != 0) {
        *err = make_err("cannot read '%s'", peel_source_key(src));
        return NULL;
    }
    peel_archive_t *a = open_with(fmt, src, &p, sink, sink_ctx, err);
    peel_probe_free(&p);
    return a;
}

// Drop one reference; the last frees everything.
static void archive_unref(peel_archive_t *a) {
    if (!a || --a->refs > 0)
        return;
    if (a->fmt && a->fmt->close)
        a->fmt->close(a);
    peel_source_release(a->src);
    free(a->entries);
    free(a->hash);
    free(a);
}

void peel_close(peel_archive_t *a) {
    archive_unref(a);
}

// The payload of wrapper `a` (its one entry's fork `fork`) when it is
// non-empty and opens as an archive itself; NULL otherwise.
static peel_source_t *wrapper_archive_payload(peel_archive_t *a, int fork) {
    peel_err_t *e = NULL;
    peel_source_t *payload = peel_open_fork(a, 0, fork, &e);
    peel_err_free(e);
    if (!payload)
        return NULL;
    peel_archive_t *inner = NULL;
    if (peel_source_size(payload) > 0) {
        e = NULL;
        inner = peel_open(payload, NULL, NULL, &e);
        peel_err_free(e);
    }
    if (!inner) {
        peel_source_release(payload);
        return NULL;
    }
    peel_close(inner);
    return payload;
}

peel_source_t *peel_innermost_source(peel_source_t *src, int flags, peel_err_t **err) {
    peel_archive_t *a = peel_open(src, NULL, NULL, err);
    if (!a)
        return NULL;
    peel_source_t *cur = peel_source_retain(src);
    for (int depth = 0; depth < PEEL_MAX_WRAP_DEPTH && peel_is_wrapper(a) && peel_count(a) == 1; depth++) {
        // The data fork first; the resource fork only when asked and the
        // data fork holds no archive.
        peel_source_t *payload = wrapper_archive_payload(a, PEEL_FORK_DATA);
        if (!payload && (flags & PEEL_UNWRAP_RSRC))
            payload = wrapper_archive_payload(a, PEEL_FORK_RSRC);
        peel_close(a);
        a = NULL;
        if (!payload)
            break; // the wrapper's one file is what there is
        peel_source_release(cur);
        cur = payload;
        peel_err_t *e = NULL;
        a = peel_open(cur, NULL, NULL, &e);
        peel_err_free(e);
        if (!a)
            break; // opened once already; cannot fail short of memory
    }
    if (a)
        peel_close(a);
    return cur;
}

// ============================================================================
// Accessors
// ============================================================================

const char *peel_format(const peel_archive_t *a) {
    return a ? a->fmt->desc.name : NULL;
}

bool peel_is_wrapper(const peel_archive_t *a) {
    return a && a->fmt->desc.is_wrapper;
}

int peel_count(const peel_archive_t *a) {
    return a ? a->count : 0;
}

const peel_entry_t *peel_entry(const peel_archive_t *a, int i) {
    return (a && i >= 0 && i < a->count) ? &a->entries[i] : NULL;
}

// FNV-1a of `n` bytes of `s`.
static uint32_t path_hash(const char *s, size_t n) {
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; i++)
        h = (h ^ (uint8_t)s[i]) * 16777619u;
    return h;
}

// True when entry `i`'s path is the `pl` bytes at `path`.
static bool path_is(const peel_archive_t *a, int i, const char *path, size_t pl) {
    const char *p = a->entries[i].path;
    return strncmp(p, path, pl) == 0 && p[pl] == '\0';
}

// Index entries [hashed, count): each path's first entry is the one found,
// as the linear scan it replaces found it.  False when out of memory.
static bool index_entries(peel_archive_t *a) {
    if (a->hashed == a->count)
        return true;
    if ((int64_t)a->count * 2 > a->hash_cap) {
        int ncap = a->hash_cap ? a->hash_cap : 64;
        while ((int64_t)a->count * 2 > ncap)
            ncap *= 2;
        int *nh = calloc((size_t)ncap, sizeof(*nh));
        if (!nh)
            return false;
        free(a->hash);
        a->hash = nh;
        a->hash_cap = ncap;
        a->hashed = 0; // rehash everything into the larger table
    }
    for (int i = a->hashed; i < a->count; i++) {
        const char *p = a->entries[i].path;
        size_t pl = strlen(p);
        uint32_t m = (uint32_t)a->hash_cap - 1;
        for (uint32_t k = path_hash(p, pl) & m;; k = (k + 1) & m) {
            if (a->hash[k] == 0) {
                a->hash[k] = i + 1;
                break;
            }
            if (path_is(a, a->hash[k] - 1, p, pl))
                break; // an earlier entry has this path
        }
    }
    a->hashed = a->count;
    return true;
}

void peel_archive_reindex(peel_archive_t *a) {
    if (a->hash)
        memset(a->hash, 0, (size_t)a->hash_cap * sizeof(*a->hash));
    a->hashed = 0;
    a->parents_done[0] = '\0';
}

int peel_lookup(const peel_archive_t *a, const char *path) {
    if (!a || !path)
        return PEEL_LOOKUP_NONE;
    while (*path == '/')
        path++;
    size_t pl = strlen(path);
    while (pl > 0 && path[pl - 1] == '/')
        pl--;
    // The index is a cache: building it does not change what is found.
    peel_archive_t *w = (peel_archive_t *)a;
    if (index_entries(w)) {
        if (!a->hash)
            return PEEL_LOOKUP_NONE; // no entries yet
        uint32_t m = (uint32_t)a->hash_cap - 1;
        for (uint32_t k = path_hash(path, pl) & m; a->hash[k]; k = (k + 1) & m)
            if (path_is(a, a->hash[k] - 1, path, pl))
                return a->hash[k] - 1;
        return PEEL_LOOKUP_NONE;
    }
    for (int i = 0; i < a->count; i++) // no memory for the index
        if (path_is(a, i, path, pl))
            return i;
    return PEEL_LOOKUP_NONE;
}

peel_entry_t *peel_archive_add(peel_archive_t *a) {
    if (a->count == a->cap) {
        int ncap = a->cap ? a->cap * 2 : 16;
        peel_entry_t *ne = realloc(a->entries, (size_t)ncap * sizeof(*ne));
        if (!ne)
            return NULL;
        a->entries = ne;
        a->cap = ncap;
    }
    peel_entry_t *e = &a->entries[a->count++];
    memset(e, 0, sizeof(*e));
    e->data_off = e->rsrc_off = UINT64_MAX;
    return e;
}

int peel_archive_ensure_parents(peel_archive_t *a, const char *path, int (*on_add)(void *ctx), void *ctx) {
    char buf[512];
    snprintf(buf, sizeof(buf), "%s", path);
    // Members usually come folder by folder: one in the same folder as the
    // last has all its ancestors listed already.
    char *last = strrchr(buf, '/');
    if (!last)
        return 0;
    size_t dl = (size_t)(last - buf);
    if (strncmp(a->parents_done, buf, dl) == 0 && a->parents_done[dl] == '\0' && a->parents_done[0])
        return 0;
    for (char *slash = strchr(buf, '/'); slash; slash = strchr(slash + 1, '/')) {
        *slash = '\0'; // buf is now this ancestor's path
        if (peel_lookup(a, buf) < 0) {
            peel_entry_t *d = peel_archive_add(a);
            if (!d)
                return -EINVAL;
            snprintf(d->path, sizeof(d->path), "%s", buf);
            d->is_dir = true;
            if (on_add && on_add(ctx) != 0)
                return -EINVAL;
        }
        *slash = '/';
    }
    if (dl < sizeof(a->parents_done)) {
        memcpy(a->parents_done, buf, dl);
        a->parents_done[dl] = '\0';
    }
    return 0;
}

void peel_archive_fold_appledouble(peel_archive_t *a, const peel_fold_ops_t *ops) {
    for (int i = 0; i < a->count; i++) {
        peel_entry_t *e = &a->entries[i];
        char target[512];
        if (e->is_dir || e->data_len > PEEL_MAX_APPLEDOUBLE || !ops->target(e, target, sizeof(target)))
            continue;
        int t = peel_lookup(a, target);
        if (t < 0 || a->entries[t].is_dir)
            continue;
        size_t len = 0;
        uint8_t *buf = ops->read(a, i, &len);
        if (!buf)
            continue;
        ad_file_t ad;
        if (!ad_detect(buf, len) || ad_parse(buf, len, &ad) != 0) {
            free(buf);
            continue;
        }
        peel_entry_set_finder(&a->entries[t], &ad);
        if (!ops->attach(a, t, i, buf, &ad))
            free(buf);
        a->entries[i].path[0] = '\0'; // folded
    }
}

void peel_entry_set_finder(peel_entry_t *e, const ad_file_t *ad) {
    if (ad->finder && ad->finder_len >= 10) {
        e->mac_type = codec_be32(ad->finder);
        e->mac_creator = codec_be32(ad->finder + 4);
        e->finder_flags = codec_be16(ad->finder + 8);
    }
}

uint8_t *peel_archive_read(peel_archive_t *a, uint64_t off, uint64_t len, const char *what, peel_err_t **err) {
    uint64_t size = peel_source_size(a->src);
    if (off > size || len > size - off) {
        *err = make_err("%s extends past archive end", what);
        return NULL;
    }
    if (len > PEEL_MAX_INPUT) {
        *err = make_err("%s is %" PRIu64 " bytes, over the %u MiB limit", what, len, (unsigned)(PEEL_MAX_INPUT >> 20));
        return NULL;
    }
    uint8_t *buf = malloc(len ? (size_t)len : 1);
    if (!buf) {
        *err = make_err("out of memory reading %s", what);
        return NULL;
    }
    if (len && peel_source_read_exact(a->src, off, buf, (size_t)len) != 0) {
        free(buf);
        *err = make_err("cannot read %s", what);
        return NULL;
    }
    return buf;
}

void peel_fork_key(peel_archive_t *a, int i, int fork, char *out, size_t cap) {
    snprintf(out, cap, "%s/%s%s", peel_source_key(a->src), a->entries[i].path, fork == PEEL_FORK_RSRC ? "/rsrc" : "");
}

// ============================================================================
// Draining a decoder into a buffer
// ============================================================================

peel_buf_t peel_decoder_drain(codec_dec_t *d, uint64_t len, const char *what, peel_drain_describe_fn describe,
                              void *ctx, peel_err_t **err) {
    *err = NULL;
    const char *sep = what ? ": " : "";
    what = what ? what : "";
    if (len > PEEL_MAX_FORK) {
        codec_dec_free(d);
        *err = make_err("%s%sfork declares %llu bytes, over the %u MiB limit", what, sep, (unsigned long long)len,
                        (unsigned)(PEEL_MAX_FORK >> 20));
        return (peel_buf_t){0};
    }
    uint8_t *out = malloc(len ? (size_t)len : 1);
    if (!out) {
        codec_dec_free(d);
        *err = make_err("out of memory allocating %llu bytes", (unsigned long long)len);
        return (peel_buf_t){0};
    }
    int64_t n = codec_dec_read(d, out, (size_t)len);
    if (n != (int64_t)len) {
        peel_err_t *named = (n < 0 && describe) ? describe(n, d, ctx) : NULL; // in the format's words
        if (named)
            *err = named;
        else if (n >= 0)
            *err = make_err("%s%sfork decoded to %lld of %llu bytes", what, sep, (long long)n, (unsigned long long)len);
        else if (n == CODEC_ERR_OVERFLOW && !*codec_dec_message(d))
            *err = make_err("%s%sfork decodes to more than its %llu bytes", what, sep, (unsigned long long)len);
        else
            *err = make_err("%s%s%s", what, sep, *codec_dec_message(d) ? codec_dec_message(d) : codec_strerror(n));
        codec_dec_free(d);
        free(out);
        return (peel_buf_t){0};
    }
    codec_dec_free(d);
    if (len == 0) {
        free(out);
        return (peel_buf_t){0};
    }
    return (peel_buf_t){.data = out, .size = (size_t)len, .owned = true};
}

// ============================================================================
// Decode-through source
// ============================================================================

// A fork's bytes, decoded into the archive's sink as far as reads reach:
// by a streaming decoder, or -- for a format without one -- by decode()
// once, on the first read.
typedef struct {
    peel_archive_t *a; // for the sink ops (and decode()); retained
    codec_dec_t *dec; // NULL for a whole-decoded fork, and once finished
    int entry, fork; // the fork, for decode()
    peel_source_t *sink; // created on first read
    char *key;
    uint64_t len; // declared unpacked length (a hint until committed when !exact)
    uint64_t produced; // bytes written to the sink so far
    bool exact; // len is the fork's true length
    peel_tier_t tier; // until committed
    bool committed;
    bool failed;
} decode_src_t;

// Write `n` decoded bytes to the sink; the fork has ended when `done`.
// 0, or -EIO (the fork is longer or shorter than it declared, or the sink
// failed).
static int decode_put(decode_src_t *d, const uint8_t *buf, size_t n, bool done) {
    if (d->exact && n > d->len - d->produced)
        return -EIO; // longer than it declared
    if (n && d->a->sink->write(d->sink, d->produced, buf, n) != (int64_t)n)
        return -EIO;
    d->produced += n;
    if (done) {
        if (!d->exact)
            d->len = d->produced; // the size, earned
        else if (d->produced != d->len)
            return -EIO; // the fork ran dry before its declared length
        d->a->sink->commit(d->sink);
        d->committed = true;
    }
    return 0;
}

// A fork without a streaming decoder: decode() it whole, into the sink.
static int decode_whole(decode_src_t *d) {
    peel_err_t *err = NULL;
    peel_buf_t b = d->a->fmt->decode(d->a, d->entry, d->fork, &err);
    if (err) {
        peel_err_free(err);
        return -EIO;
    }
    int rc = decode_put(d, b.data, b.size, true);
    peel_free(&b);
    return rc;
}

// Drive the decoder until the sink holds `want` bytes or the fork ends.
static int decode_fill(decode_src_t *d, uint64_t want) {
    if (d->failed)
        return -EIO;
    if (!d->sink) {
        d->sink = d->a->sink->create(d->a->sink_ctx, d->key, d->exact ? d->len : PEEL_SIZE_UNKNOWN);
        if (!d->sink) {
            d->failed = true;
            return -ENOMEM;
        }
    }
    if (!d->committed && !d->dec && decode_whole(d) != 0) {
        d->failed = true;
        return -EIO;
    }
    uint8_t chunk[65536];
    while (!d->committed && d->produced < want) {
        // A run returns 0 only with the chunk full, so every pass progresses.
        size_t n = 0;
        int rc = codec_dec_run(d->dec, chunk, sizeof(chunk), &n);
        if (rc < 0 || decode_put(d, chunk, n, rc == 1) != 0) {
            d->failed = true; // a corrupt fork, one that is not the size it declared, or the sink failed
            return -EIO;
        }
    }
    if (d->committed && d->dec) {
        codec_dec_free(d->dec);
        d->dec = NULL;
    }
    return 0;
}

static int64_t decode_read(peel_source_t *s, uint64_t off, void *buf, size_t len) {
    decode_src_t *d = s->ctx;
    if (!d->exact && !d->committed) {
        // The length is not known yet: decode as far as the read reaches.
        uint64_t want = len > UINT64_MAX - off ? UINT64_MAX : off + len;
        int rc = decode_fill(d, want);
        if (rc != 0)
            return rc;
        if (!d->committed) {
            if (off >= d->produced)
                return 0;
            if (len > d->produced - off)
                len = (size_t)(d->produced - off);
            return peel_source_read(d->sink, off, buf, len);
        }
    }
    if (off >= d->len)
        return 0;
    if (len > d->len - off)
        len = (size_t)(d->len - off);
    int rc = decode_fill(d, off + len);
    if (rc != 0)
        return rc;
    return peel_source_read(d->sink, off, buf, len);
}

static uint64_t decode_size(peel_source_t *s) {
    decode_src_t *d = s->ctx;
    // An unsized fork earns its length with one full pass; a failed one
    // reports what it produced, and its reads fail.
    if (!d->exact && !d->committed && decode_fill(d, UINT64_MAX) != 0)
        return d->produced;
    return d->len;
}

static const char *decode_key(peel_source_t *s) {
    return ((decode_src_t *)s->ctx)->key;
}

static peel_tier_t decode_tier(peel_source_t *s) {
    decode_src_t *d = s->ctx;
    return d->committed ? PEEL_TIER_RANDOM : d->tier;
}

static void decode_close(peel_source_t *s) {
    decode_src_t *d = s->ctx;
    if (!d)
        return;
    codec_dec_free(d->dec);
    peel_source_release(d->sink);
    archive_unref(d->a);
    free(d->key);
    free(d);
}

static const peel_source_ops_t decode_ops = {decode_read,  decode_size, decode_key, decode_tier,
                                             decode_close, NULL,        NULL};

// A decode-through source for fork `fork` of entry `i`: through `dec`
// (owned), or decode() when it is NULL.  Retains `a`.
static peel_source_t *decode_source_new(peel_archive_t *a, int i, int fork, const char *key, uint64_t len, bool exact,
                                        peel_tier_t tier, codec_dec_t *dec) {
    decode_src_t *d = calloc(1, sizeof(*d));
    size_t kl = strlen(key);
    char *k = malloc(kl + 1);
    if (!d || !k) {
        free(d);
        free(k);
        codec_dec_free(dec);
        return NULL;
    }
    memcpy(k, key, kl + 1);
    a->refs++;
    d->a = a;
    d->dec = dec;
    d->entry = i;
    d->fork = fork;
    d->key = k;
    d->len = len;
    d->exact = exact;
    d->tier = tier;
    return peel_source_new(&decode_ops, d, NULL);
}

// ============================================================================
// Forks
// ============================================================================

peel_source_t *peel_open_fork(peel_archive_t *a, int i, int fork, peel_err_t **err) {
    *err = NULL;
    const peel_entry_t *e = peel_entry(a, i);
    if (!e || e->is_dir) {
        *err = make_err("no such file in the archive");
        return NULL;
    }
    if (a->fmt->prepare && a->fmt->prepare(a, i, fork, err) != 0)
        return NULL;
    char key[1024];
    peel_fork_key(a, i, fork, key, sizeof(key));
    uint64_t len = fork == PEEL_FORK_RSRC ? e->rsrc_len : e->data_len;
    uint64_t off = fork == PEEL_FORK_RSRC ? e->rsrc_off : e->data_off;
    peel_tier_t tier = fork == PEEL_FORK_RSRC ? e->rsrc_tier : e->data_tier;
    bool exact = !a->fmt->len_exact || a->fmt->len_exact(a, i, fork);
    if (len == 0 && exact)
        return peel_source_memory_keyed(NULL, 0, false, key);
    if (a->fmt->open_fork) {
        peel_source_t *own = a->fmt->open_fork(a, i, fork, err);
        if (own || *err)
            return own;
    }
    // A stored fork is a window of the archive: nothing to decode.
    if (tier == PEEL_TIER_RANDOM && off != UINT64_MAX)
        return peel_source_view_keyed(a->src, off, len, key);
    codec_dec_t *dec = NULL;
    if (a->fmt->decoder) {
        dec = a->fmt->decoder(a, i, fork, err);
        if (!dec && *err)
            return NULL;
    }
    peel_source_t *s = decode_source_new(a, i, fork, key, len, exact, tier, dec);
    if (!s)
        *err = make_err("out of memory opening a fork");
    return s;
}

peel_source_t *peel_open_fork_verified(peel_archive_t *a, int i, int fork, peel_err_t **err) {
    *err = NULL;
    const peel_entry_t *e = peel_entry(a, i);
    if (!e || e->is_dir) {
        *err = make_err("no such file in the archive");
        return NULL;
    }
    // Only a stored fork differs: peel_open_fork would give a view of it
    // (prepare may fill in its offset first, as peel_open_fork's does)
    if (a->fmt->prepare && a->fmt->prepare(a, i, fork, err) != 0)
        return NULL;
    uint64_t off = fork == PEEL_FORK_RSRC ? e->rsrc_off : e->data_off;
    peel_tier_t tier = fork == PEEL_FORK_RSRC ? e->rsrc_tier : e->data_tier;
    uint64_t len = fork == PEEL_FORK_RSRC ? e->rsrc_len : e->data_len;
    bool stored = tier == PEEL_TIER_RANDOM && off != UINT64_MAX && len > 0;
    if (!stored || !a->fmt->decoder)
        return peel_open_fork(a, i, fork, err); // decoded (and checked) already, or nothing to check against
    // The stored bytes through the format's decoder, which copies them and
    // checks the container's checksum (zip's CRC-32, StuffIt's CRC-16) at
    // the end: a decode-through source, as for a compressed fork.
    codec_dec_t *dec = a->fmt->decoder(a, i, fork, err);
    if (!dec)
        return *err ? NULL : peel_open_fork(a, i, fork, err);
    char key[1024];
    peel_fork_key(a, i, fork, key, sizeof(key));
    bool exact = !a->fmt->len_exact || a->fmt->len_exact(a, i, fork);
    peel_source_t *src = decode_source_new(a, i, fork, key, len, exact, PEEL_TIER_EARNED, dec);
    if (!src)
        *err = make_err("out of memory opening a fork");
    return src;
}

peel_buf_t peel_read_fork(peel_archive_t *a, int i, int fork, peel_err_t **err) {
    *err = NULL;
    const peel_entry_t *e = peel_entry(a, i);
    if (!e || e->is_dir) {
        *err = make_err("no such file in the archive");
        return (peel_buf_t){0};
    }
    if ((fork == PEEL_FORK_RSRC ? e->rsrc_len : e->data_len) == 0)
        return (peel_buf_t){0};
    return a->fmt->decode(a, i, fork, err);
}
