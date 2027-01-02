// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// ns_archive.c
// A peeler archive as a namespace: its member tree, listed from the
// archive's headers and directory alone; a member opens as a source (a
// view of the archive when stored, a decode-through fork when compressed),
// with its resource fork and Finder info when it has them.  A one-file
// wrapper (MacBinary, BinHex, gzip) is the same with one member.
// Peeler hands out names as the archive stores them; this is where a Mac
// format's MacRoman names become the VFS's UTF-8 ones.
// See namespace.h.

#include "common.h"
#include "namespace.h"

#include "macroman.h"
#include "vbuf.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// A member's VFS path: peeler's entry path (up to 512 bytes) with each
// MacRoman byte now up to three UTF-8 ones.
#define ARC_PATH_MAX (3 * 512)

// One node of the member tree: a member, or a folder only implied by the
// paths of members under it (a zip that lists only files).  Node 0 is the
// root.
typedef struct {
    int entry; // the peeler entry (the first with this path), or -1 when implied
    const char *name; // its last component: into the first path that named it
    size_t name_len;
    char *key; // its path's lookup key (arc_key), owned
    int *kids; // child nodes, in the order the archive first names them
    int nkids, capkids;
} arc_node_t;

typedef struct {
    peel_archive_t *a;
    const char *format; // peeler's name for it (static)
    bool mac; // member names are MacRoman: shown as UTF-8, matched as the Finder would
    char **paths; // each entry's VFS path (ns_archive_member_path)
    arc_node_t *nodes;
    int nnodes, capnodes;
    int *hash; // open addressing over the nodes' keys: node index + 1, 0 empty
    int hash_cap;
} arc_ns_t;

bool ns_archive_names_are_macroman(const char *format) {
    // The Mac formats store names as the Finder does; zip names are UTF-8
    // (or CP437), tar's and gzip's whatever bytes the host had.
    static const char *const mac_formats[] = {"sit", "cpt", "hqx", "bin"};
    for (size_t i = 0; format && i < GS_ARRAY_LEN(mac_formats); i++)
        if (strcmp(format, mac_formats[i]) == 0)
            return true;
    return false;
}

void ns_archive_member_path(const char *format, const char *raw, char *out, size_t cap) {
    if (!cap)
        return;
    if (!ns_archive_names_are_macroman(format)) {
        snprintf(out, cap, "%s", raw);
        return;
    }
    // One component at a time: peeler has already spelled a '/' inside a
    // name ':', so every '/' left is a separator.
    size_t o = 0;
    out[0] = '\0';
    for (const char *c = raw;;) {
        const char *slash = strchr(c, '/');
        size_t n = slash ? (size_t)(slash - c) : strlen(c);
        if (o && o + 1 < cap)
            out[o++] = '/';
        mac_name_to_vfs((const uint8_t *)c, n, out + o, cap - o);
        o += strlen(out + o);
        if (!slash || o + 1 >= cap)
            return;
        c = slash + 1;
    }
}

// Whether component `a` (`al` bytes) names component `b` (`bl` bytes).
static bool comp_eq(const char *a, size_t al, const char *b, size_t bl, bool mac) {
    if (!mac)
        return al == bl && memcmp(a, b, al) == 0;
    return mac_name_eqn(a, al, b, bl); // per component, so a ':' in a name is no separator
}

// `path` past the leading components that are `prefix` (non-empty): "" when
// `path` is `prefix`, "/rest" when it lies under it, NULL otherwise.
static const char *path_after(const char *path, const char *prefix, bool mac) {
    for (;;) {
        const char *ps = strchr(prefix, '/'), *es = strchr(path, '/');
        size_t pn = ps ? (size_t)(ps - prefix) : strlen(prefix);
        size_t en = es ? (size_t)(es - path) : strlen(path);
        if (!comp_eq(path, en, prefix, pn, mac))
            return NULL;
        if (!ps)
            return path + en; // "" or "/rest"
        if (!es)
            return NULL; // `prefix` goes deeper than `path`
        prefix = ps + 1;
        path = es + 1;
    }
}

bool ns_archive_member_eq(const char *format, const char *vpath, const char *want) {
    if (!want[0])
        return !vpath[0];
    const char *rest = path_after(vpath, want, ns_archive_names_are_macroman(format));
    return rest && !*rest;
}

// ---- The member tree --------------------------------------------------------

// The lookup key of the `len`-byte VFS path at `p` into `out` (`len` + 1
// bytes): the path itself, each component folded as mac_name_eq compares
// for a Mac format, so paths that name the same member share a key.
static void arc_key(const arc_ns_t *an, const char *p, size_t len, char *out) {
    if (!an->mac) {
        memcpy(out, p, len);
    } else {
        for (size_t i = 0; i < len;) { // per component: a '/' stays a separator
            const char *slash = memchr(p + i, '/', len - i);
            size_t n = slash ? (size_t)(slash - (p + i)) : len - i;
            mac_name_fold_into(p + i, n, out + i);
            i += n;
            if (slash)
                out[i++] = '/';
        }
    }
    out[len] = '\0';
}

// FNV-1a of a key.
static uint32_t arc_hash(const char *k) {
    uint32_t h = 2166136261u;
    for (; *k; k++)
        h = (h ^ (uint8_t)*k) * 16777619u;
    return h;
}

// What arc_find returns when no node has the key.
#define ARC_NODE_NONE (-1)

// The node whose key is `key`, or -1.
static int arc_find(const arc_ns_t *an, const char *key) {
    if (!an->hash_cap)
        return ARC_NODE_NONE;
    uint32_t m = (uint32_t)an->hash_cap - 1;
    for (uint32_t i = arc_hash(key) & m; an->hash[i]; i = (i + 1) & m)
        if (strcmp(an->nodes[an->hash[i] - 1].key, key) == 0)
            return an->hash[i] - 1;
    return ARC_NODE_NONE;
}

// Put node `n` in the hash, growing it to keep it at most half full.
static bool arc_hash_add(arc_ns_t *an, int n) {
    if ((an->nnodes) * 2 > an->hash_cap) {
        int ncap = an->hash_cap ? an->hash_cap * 2 : 64;
        int *nh = calloc((size_t)ncap, sizeof(*nh));
        if (!nh)
            return false;
        free(an->hash);
        an->hash = nh;
        an->hash_cap = ncap;
        for (int k = 0; k < an->nnodes; k++)
            if (k != n)
                arc_hash_add(an, k); // fits: the table is new and large enough
    }
    uint32_t m = (uint32_t)an->hash_cap - 1, i = arc_hash(an->nodes[n].key) & m;
    while (an->hash[i])
        i = (i + 1) & m;
    an->hash[i] = n + 1;
    return true;
}

// A new node keyed `key` (owned on success), named by `name`, under
// `parent` (-1 for the root).  Its index, or a negative errno when out of memory.
static int arc_node_new(arc_ns_t *an, char *key, const char *name, size_t name_len, int parent) {
    if (an->nnodes == an->capnodes) {
        arc_node_t *nn = gs_grow(an->nodes, &an->capnodes, (size_t)an->nnodes + 1, sizeof(*nn), 64);
        if (!nn)
            return -ENOMEM;
        an->nodes = nn;
    }
    if (parent >= 0) {
        arc_node_t *pn = &an->nodes[parent];
        if (pn->nkids == pn->capkids) {
            int *nk = gs_grow(pn->kids, &pn->capkids, (size_t)pn->nkids + 1, sizeof(*nk), 4);
            if (!nk)
                return -ENOMEM;
            pn->kids = nk;
        }
        pn->kids[pn->nkids++] = an->nnodes;
    }
    int n = an->nnodes++;
    an->nodes[n] = (arc_node_t){.entry = -1, .name = name, .name_len = name_len, .key = key};
    if (!arc_hash_add(an, n)) {
        an->nodes[n].key = NULL; // the caller still owns it
        an->nnodes--;
        if (parent >= 0)
            an->nodes[parent].nkids--;
        return -EINVAL;
    }
    return n;
}

// Build the tree from the members' VFS paths: every ancestor folder a node
// (implied when the archive does not list it), each member the node of its
// path, the first of several with one path the one found.  False when out
// of memory.
static bool arc_build_tree(arc_ns_t *an) {
    char *root = gs_strdup("");
    if (!root || arc_node_new(an, root, "", 0, -1) != 0) {
        free(root);
        return false;
    }
    char key[ARC_PATH_MAX];
    for (int k = 0; k < peel_count(an->a); k++) {
        const char *p = an->paths[k];
        size_t len = strlen(p);
        if (!len || len >= sizeof(key))
            continue; // nothing to name it by
        int parent = 0;
        for (size_t i = 0; i <= len; i++) {
            if (i < len && p[i] != '/')
                continue;
            // p[0, i) is an ancestor folder's path, or the member's own.
            size_t start = i;
            while (start > 0 && p[start - 1] != '/')
                start--;
            if (i == start)
                break; // an empty component: not a path the tree can hold
            arc_key(an, p, i, key);
            int n = arc_find(an, key);
            if (n < 0) {
                char *kc = gs_strdup(key);
                if (!kc || (n = arc_node_new(an, kc, p + start, i - start, parent)) < 0) {
                    free(kc);
                    return false;
                }
            }
            if (i == len && an->nodes[n].entry < 0) {
                an->nodes[n].entry = k; // the member itself, named as it names itself
                an->nodes[n].name = p + start;
                an->nodes[n].name_len = i - start;
            }
            parent = n;
        }
    }
    return true;
}

// The node whose VFS path is `p` (trimmed; "" the root), or -1.
static int arc_node(const arc_ns_t *an, const char *p) {
    char key[ARC_PATH_MAX];
    size_t len = strlen(p);
    if (len >= sizeof(key))
        return -EINVAL;
    arc_key(an, p, len, key);
    return arc_find(an, key);
}

// The entry whose VFS path is `p` (trimmed, non-empty), or -1.
static int arc_lookup(const arc_ns_t *an, const char *p) {
    int n = arc_node(an, p);
    return n >= 0 ? an->nodes[n].entry : -1;
}

// `path` without leading or trailing slashes, into `buf`.
static const char *trim(const char *path, char *buf, size_t cap) {
    while (*path == '/')
        path++;
    snprintf(buf, cap, "%s", path);
    size_t n = strlen(buf);
    while (n > 0 && buf[n - 1] == '/')
        buf[--n] = '\0';
    return buf;
}

// Fill a dirent from entry `e`, named by the `len` bytes at `name`.
static void entry_dirent(const peel_entry_t *e, const char *name, size_t len, ns_dirent_t *out) {
    memset(out, 0, sizeof(*out));
    snprintf(out->name, sizeof(out->name), "%.*s", (int)len, name);
    out->is_dir = e->is_dir;
    if (e->is_dir)
        return;
    out->data_size = e->data_len;
    out->rsrc_size = e->rsrc_len;
    out->mtime = e->mtime;
    out->type = e->mac_type;
    out->creator = e->mac_creator;
    out->finder_flags = e->finder_flags;
    out->has_finder_info = e->mac_type || e->mac_creator || e->finder_flags;
    out->tier = e->data_tier;
}

// A folder with no entry of its own (a zip that lists only files), named
// by the `len` bytes at `name`.
static void dir_dirent(const char *name, size_t len, ns_dirent_t *out) {
    memset(out, 0, sizeof(*out));
    snprintf(out->name, sizeof(out->name), "%.*s", (int)len, name);
    out->is_dir = true;
}

// Fill a dirent for node `n`: its member's, or a folder's when implied.
static void node_dirent(const arc_ns_t *an, int n, ns_dirent_t *out) {
    const arc_node_t *nd = &an->nodes[n];
    if (nd->entry >= 0)
        entry_dirent(peel_entry(an->a, nd->entry), nd->name, nd->name_len, out);
    else
        dir_dirent(nd->name, nd->name_len, out);
}

static int arc_stat(ns_t *ns, const char *path, ns_dirent_t *out) {
    arc_ns_t *an = ns->ctx;
    char p[ARC_PATH_MAX];
    trim(path, p, sizeof(p));
    // Named as the archive names it, whatever case the path asked in.
    int n = arc_node(an, p);
    if (n < 0)
        return -ENOENT;
    node_dirent(an, n, out);
    return 0;
}

static int arc_list(ns_t *ns, const char *path, ns_dirent_t *out, int cap, int *count) {
    arc_ns_t *an = ns->ctx;
    char p[ARC_PATH_MAX];
    trim(path, p, sizeof(p));
    *count = 0;
    int n = arc_node(an, p);
    if (n < 0)
        return -ENOENT;
    const arc_node_t *nd = &an->nodes[n];
    if (nd->entry >= 0 && !peel_entry(an->a, nd->entry)->is_dir)
        return -ENOTDIR;
    // Each child once, folders de-duplicated as names are matched (one
    // folder for "Foo/a" and "foo/b" in a Mac archive).  A name too long for
    // a dirent is left out: cut short, it would name nothing (vfs.h).
    for (int k = 0; k < nd->nkids; k++) {
        const arc_node_t *kid = &an->nodes[nd->kids[k]];
        if (kid->name_len >= sizeof(out->name))
            continue;
        if (*count < cap)
            node_dirent(an, nd->kids[k], &out[*count]);
        (*count)++;
    }
    return 0;
}

static source_t *arc_open(ns_t *ns, const char *path, source_fork_t fork, int *err) {
    arc_ns_t *an = ns->ctx;
    char p[ARC_PATH_MAX];
    trim(path, p, sizeof(p));
    int i = p[0] ? arc_lookup(an, p) : -1;
    const peel_entry_t *e = peel_entry(an->a, i);
    if (!e || e->is_dir) {
        *err = e ? -EISDIR : -ENOENT;
        return NULL;
    }
    if (fork == GS_FORK_FINFO) {
        if (!e->mac_type && !e->mac_creator && !e->finder_flags) {
            *err = -ENOENT;
            return NULL;
        }
        uint8_t *fi = malloc(GS_FINDER_INFO_SIZE);
        // Keyed by the entry, as peeler keys its forks (peel_fork_key).
        char *key = str_printf("%s/%s/finf", source_key(ns->src), e->path);
        if (!fi || !key) {
            free(fi);
            free(key);
            *err = -ENOMEM;
            return NULL;
        }
        ns_finder_info(e->mac_type, e->mac_creator, e->finder_flags, fi);
        source_t *s = source_memory(fi, GS_FINDER_INFO_SIZE, true, key);
        free(key);
        *err = s ? 0 : -ENOMEM;
        return s;
    }
    if (fork == GS_FORK_RSRC && e->rsrc_len == 0) {
        *err = -ENOENT;
        return NULL;
    }
    peel_err_t *pe = NULL;
    source_t *raw = peel_open_fork(an->a, i, fork == GS_FORK_RSRC ? PEEL_FORK_RSRC : PEEL_FORK_DATA, &pe);
    if (!raw) {
        peel_err_free(pe);
        *err = -EIO;
        return NULL;
    }
    // Peeler's sources are not thread-safe; this one may be a disk the guest
    // and the I/O worker read at once.
    source_t *s = source_locked(raw);
    source_release(raw);
    *err = s ? 0 : -ENOMEM;
    return s;
}

static void arc_close(ns_t *ns) {
    arc_ns_t *an = ns->ctx;
    if (!an)
        return;
    for (int k = 0; an->paths && k < peel_count(an->a); k++)
        free(an->paths[k]);
    free(an->paths);
    for (int n = 0; n < an->nnodes; n++) {
        free(an->nodes[n].key);
        free(an->nodes[n].kids);
    }
    free(an->nodes);
    free(an->hash);
    peel_close(an->a);
    free(an);
}

static const ns_ops_t arc_ops = {"archive", arc_list, arc_stat, arc_open, arc_close};

ns_t *ns_open_archive(source_t *src, const char *format) {
    peel_err_t *err = NULL;
    peel_archive_t *a = peel_open_as(format, src, source_scratch_sink(), NULL, &err);
    if (!a) {
        peel_err_free(err);
        return NULL;
    }
    arc_ns_t *an = calloc(1, sizeof(*an));
    if (!an) {
        peel_close(a);
        return NULL;
    }
    an->a = a;
    an->format = peel_format(a);
    an->mac = ns_archive_names_are_macroman(an->format);
    // Every member's VFS path, once: listings and lookups use only these.
    an->paths = calloc((size_t)peel_count(a) + 1, sizeof(*an->paths));
    bool ok = an->paths != NULL;
    for (int k = 0; ok && k < peel_count(a); k++) {
        char vp[ARC_PATH_MAX];
        ns_archive_member_path(an->format, peel_entry(a, k)->path, vp, sizeof(vp));
        ok = (an->paths[k] = gs_strdup(vp)) != NULL;
    }
    // The tree, once: lookups by hash, listings from each folder's children.
    ok = ok && arc_build_tree(an);
    if (!ok) {
        arc_close(&(ns_t){.ctx = an});
        return NULL;
    }
    ns_t *ns = ns_new(&arc_ops, an, src);
    if (!ns)
        arc_close(&(ns_t){.ctx = an});
    return ns;
}

// The archive's peeler format name, or NULL when `ns` is no archive.
const char *ns_archive_format(ns_t *ns) {
    return (ns && ns->ops == &arc_ops) ? ((arc_ns_t *)ns->ctx)->format : NULL;
}
