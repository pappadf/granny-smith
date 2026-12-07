// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// description.c
// The machine's description -- see description.h.

#include "description.h"

#include "json_value.h"
#include "value_format.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct desc_node {
    char *name; // the path segment ("machine", "scsi", "device[3]")
    char *cls; // "" for a node that only leads to entries below it
    value_t params; // VK_MAP
    desc_node_t **kids;
    int n_kids, cap_kids;
};

struct machine_desc {
    desc_node_t *root;
};

// --- Nodes ---------------------------------------------------------------------

static desc_node_t *node_new(const char *name, size_t len) {
    desc_node_t *n = calloc(1, sizeof *n);
    if (!n)
        return NULL;
    n->name = malloc(len + 1);
    n->cls = strdup("");
    n->params = val_map(NULL, 0);
    if (!n->name || !n->cls) {
        free(n->name);
        free(n->cls);
        free(n);
        return NULL;
    }
    memcpy(n->name, name, len);
    n->name[len] = '\0';
    return n;
}

static void node_free(desc_node_t *n) {
    if (!n)
        return;
    for (int i = 0; i < n->n_kids; i++)
        node_free(n->kids[i]);
    free(n->kids);
    value_free(&n->params);
    free(n->name);
    free(n->cls);
    free(n);
}

static bool node_add(desc_node_t *parent, desc_node_t *kid) {
    if (parent->n_kids == parent->cap_kids) {
        int cap = parent->cap_kids ? parent->cap_kids * 2 : 4;
        desc_node_t **p = realloc(parent->kids, (size_t)cap * sizeof *p);
        if (!p)
            return false;
        parent->kids = p;
        parent->cap_kids = cap;
    }
    parent->kids[parent->n_kids++] = kid;
    return true;
}

static desc_node_t *node_child_n(const desc_node_t *n, const char *name, size_t len) {
    for (int i = 0; n && i < n->n_kids; i++)
        if (strlen(n->kids[i]->name) == len && memcmp(n->kids[i]->name, name, len) == 0)
            return n->kids[i];
    return NULL;
}

static desc_node_t *node_dup(const desc_node_t *n) {
    desc_node_t *c = node_new(n->name, strlen(n->name));
    if (!c)
        return NULL;
    desc_set_class(c, n->cls);
    value_free(&c->params);
    c->params = value_dup(&n->params);
    bool ok = c->params.kind == VK_MAP;
    for (int i = 0; ok && i < n->n_kids; i++) {
        desc_node_t *k = node_dup(n->kids[i]);
        ok = k && node_add(c, k);
        if (!ok)
            node_free(k);
    }
    if (!ok) {
        node_free(c);
        return NULL;
    }
    return c;
}

// --- The tree ----------------------------------------------------------------------

machine_desc_t *desc_new(void) {
    machine_desc_t *d = calloc(1, sizeof *d);
    if (!d)
        return NULL;
    d->root = node_new("machine", 7);
    if (!d->root) {
        free(d);
        return NULL;
    }
    desc_set_class(d->root, "machine");
    return d;
}

void desc_free(machine_desc_t *d) {
    if (!d)
        return;
    node_free(d->root);
    free(d);
}

machine_desc_t *desc_dup(const machine_desc_t *d) {
    if (!d)
        return NULL;
    machine_desc_t *c = calloc(1, sizeof *c);
    if (!c)
        return NULL;
    c->root = node_dup(d->root);
    if (!c->root) {
        free(c);
        return NULL;
    }
    return c;
}

desc_node_t *desc_root(const machine_desc_t *d) {
    return d ? d->root : NULL;
}

// Walk `path` from the root, making missing entries when `make`.
static desc_node_t *resolve(const machine_desc_t *d, const char *path, bool make) {
    if (!d || !path)
        return NULL;
    const char *p = path;
    const char *dot = strchr(p, '.');
    size_t len = dot ? (size_t)(dot - p) : strlen(p);
    if (len != strlen(d->root->name) || memcmp(p, d->root->name, len) != 0)
        return NULL;
    desc_node_t *n = d->root;
    while (dot) {
        p = dot + 1;
        dot = strchr(p, '.');
        len = dot ? (size_t)(dot - p) : strlen(p);
        if (len == 0)
            return NULL;
        desc_node_t *k = node_child_n(n, p, len);
        if (!k && make) {
            k = node_new(p, len);
            if (k && !node_add(n, k)) {
                node_free(k);
                k = NULL;
            }
        }
        if (!k)
            return NULL;
        n = k;
    }
    return n;
}

desc_node_t *desc_find(const machine_desc_t *d, const char *path) {
    return resolve(d, path, false);
}

desc_node_t *desc_ensure(machine_desc_t *d, const char *path) {
    if (!path || strlen(path) >= DESC_PATH_MAX)
        return NULL;
    return resolve(d, path, true);
}

bool desc_remove(machine_desc_t *d, const char *path) {
    const char *last = path ? strrchr(path, '.') : NULL;
    if (!last)
        return false; // the root stays
    char parent[DESC_PATH_MAX];
    size_t pl = (size_t)(last - path);
    if (pl >= sizeof parent)
        return false;
    memcpy(parent, path, pl);
    parent[pl] = '\0';
    desc_node_t *p = desc_find(d, parent);
    for (int i = 0; p && i < p->n_kids; i++) {
        if (strcmp(p->kids[i]->name, last + 1) != 0)
            continue;
        node_free(p->kids[i]);
        memmove(&p->kids[i], &p->kids[i + 1], (size_t)(p->n_kids - i - 1) * sizeof p->kids[0]);
        p->n_kids--;
        return true;
    }
    return false;
}

desc_node_t *desc_child(const desc_node_t *n, const char *name) {
    return name ? node_child_n(n, name, strlen(name)) : NULL;
}

int desc_child_count(const desc_node_t *n) {
    return n ? n->n_kids : 0;
}

desc_node_t *desc_child_at(const desc_node_t *n, int i) {
    return n && i >= 0 && i < n->n_kids ? n->kids[i] : NULL;
}

const char *desc_name(const desc_node_t *n) {
    return n ? n->name : "";
}

const char *desc_class(const desc_node_t *n) {
    return n ? n->cls : "";
}

void desc_set_class(desc_node_t *n, const char *cls) {
    char *c = strdup(cls ? cls : "");
    if (!n || !c) {
        free(c);
        return;
    }
    free(n->cls);
    n->cls = c;
}

static void walk_node(desc_node_t *n, char *path, size_t len, desc_visit_fn fn, void *ud) {
    fn(n, path, ud);
    for (int i = 0; i < n->n_kids; i++) {
        size_t kl = strlen(n->kids[i]->name);
        if (len + 1 + kl >= DESC_PATH_MAX)
            continue;
        path[len] = '.';
        memcpy(path + len + 1, n->kids[i]->name, kl + 1);
        walk_node(n->kids[i], path, len + 1 + kl, fn, ud);
        path[len] = '\0';
    }
}

void desc_walk(const machine_desc_t *d, desc_visit_fn fn, void *ud) {
    if (!d || !fn)
        return;
    char path[DESC_PATH_MAX];
    snprintf(path, sizeof path, "%s", d->root->name);
    walk_node(d->root, path, strlen(path), fn, ud);
}

// --- Parameters ----------------------------------------------------------------------

const value_t *desc_params(const desc_node_t *n) {
    return n ? &n->params : NULL;
}

const value_t *desc_get(const desc_node_t *n, const char *key) {
    return n ? value_map_get(&n->params, key) : NULL;
}

void desc_unset(desc_node_t *n, const char *key) {
    if (!n || !key)
        return;
    for (size_t i = 0; i < n->params.map.len; i++) {
        struct value_entry *e = &n->params.map.entries[i];
        if (strcmp(e->key, key) != 0)
            continue;
        free(e->key);
        value_free(&e->val);
        memmove(e, e + 1, (n->params.map.len - i - 1) * sizeof *e);
        n->params.map.len--;
        return;
    }
}

void desc_set(desc_node_t *n, const char *key, value_t v) {
    if (!n || !key) {
        value_free(&v);
        return;
    }
    for (size_t i = 0; i < n->params.map.len; i++) {
        struct value_entry *e = &n->params.map.entries[i];
        if (strcmp(e->key, key) == 0) {
            value_free(&e->val);
            e->val = v;
            return;
        }
    }
    char *k = strdup(key);
    struct value_entry *p =
        k ? realloc(n->params.map.entries, (n->params.map.len + 1) * sizeof *n->params.map.entries) : NULL;
    if (!p) {
        free(k);
        value_free(&v);
        return;
    }
    n->params.map.entries = p;
    p[n->params.map.len].key = k;
    p[n->params.map.len].val = v;
    n->params.map.len++;
}

void desc_set_params(desc_node_t *n, value_t params) {
    if (!n || params.kind != VK_MAP) {
        value_free(&params);
        return;
    }
    value_free(&n->params);
    n->params = params;
}

int64_t desc_int(const desc_node_t *n, const char *key, int64_t def) {
    const value_t *v = desc_get(n, key);
    if (!v || (v->kind != VK_INT && v->kind != VK_UINT))
        return def;
    return v->kind == VK_INT ? v->i : (int64_t)v->u;
}

bool desc_bool(const desc_node_t *n, const char *key, bool def) {
    const value_t *v = desc_get(n, key);
    return v && v->kind == VK_BOOL ? v->b : def;
}

const char *desc_str(const desc_node_t *n, const char *key, const char *def) {
    const value_t *v = desc_get(n, key);
    return v && v->kind == VK_STRING && v->s ? v->s : def;
}

// --- Field tables ----------------------------------------------------------------------

static value_t field_value(const param_field_t *f, const void *s) {
    const uint8_t *at = (const uint8_t *)s + f->offset;
    switch (f->kind) {
    case PARAM_BOOL:
        return val_bool(*(const bool *)at);
    case PARAM_STR:
        return val_str((const char *)at);
    case PARAM_CSTR:
        return val_str(*(const char *const *)at ? *(const char *const *)at : "");
    case PARAM_BYTES: {
        static const char hex[] = "0123456789abcdef";
        char *t = malloc(f->size * 2 + 1);
        if (!t)
            return val_none();
        for (size_t i = 0; i < f->size; i++) {
            t[2 * i] = hex[at[i] >> 4];
            t[2 * i + 1] = hex[at[i] & 15];
        }
        t[f->size * 2] = '\0';
        value_t v = val_str(t);
        free(t);
        return v;
    }
    case PARAM_INT: {
        int64_t v = 0;
        if (f->size == 1)
            v = *(const int8_t *)at;
        else if (f->size == 2)
            v = *(const int16_t *)at;
        else if (f->size == 4)
            v = *(const int32_t *)at;
        else
            v = *(const int64_t *)at;
        return val_int(v);
    }
    case PARAM_UINT: {
        uint64_t v = 0;
        if (f->size == 1)
            v = *(const uint8_t *)at;
        else if (f->size == 2)
            v = *(const uint16_t *)at;
        else if (f->size == 4)
            v = *(const uint32_t *)at;
        else
            v = *(const uint64_t *)at;
        // A description holds integers JSON reads back exactly
        return val_int((int64_t)v);
    }
    }
    return val_none();
}

static bool field_store(const param_field_t *f, const value_t *v, void *s) {
    uint8_t *at = (uint8_t *)s + f->offset;
    if (!v)
        return false;
    switch (f->kind) {
    case PARAM_BOOL:
        if (v->kind != VK_BOOL)
            return false;
        *(bool *)at = v->b;
        return true;
    case PARAM_STR: {
        if (v->kind != VK_STRING || !v->s || strlen(v->s) >= f->size)
            return false;
        memcpy(at, v->s, strlen(v->s) + 1);
        return true;
    }
    case PARAM_CSTR:
        return false; // a static string: nothing to point at
    case PARAM_BYTES: {
        if (v->kind != VK_STRING || !v->s || strlen(v->s) != f->size * 2)
            return false;
        for (size_t i = 0; i < f->size * 2; i++) {
            char c = v->s[i];
            int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
            if (d < 0)
                return false;
            at[i / 2] = (uint8_t)(i & 1 ? (at[i / 2] & 0xF0) | d : d << 4);
        }
        return true;
    }
    case PARAM_INT:
    case PARAM_UINT: {
        if (v->kind != VK_INT && v->kind != VK_UINT)
            return false;
        int64_t x = v->kind == VK_INT ? v->i : (int64_t)v->u;
        unsigned bits = (unsigned)f->size * 8u;
        if (f->kind == PARAM_UINT) {
            if (x < 0 || (bits < 64 && (uint64_t)x >> bits))
                return false;
        } else if (bits < 64 && (x < -((int64_t)1 << (bits - 1)) || x >= ((int64_t)1 << (bits - 1)))) {
            return false;
        }
        if (f->size == 1)
            *(uint8_t *)at = (uint8_t)x;
        else if (f->size == 2)
            *(uint16_t *)at = (uint16_t)x;
        else if (f->size == 4)
            *(uint32_t *)at = (uint32_t)x;
        else
            *(uint64_t *)at = (uint64_t)x;
        return true;
    }
    }
    return false;
}

void params_put(desc_node_t *n, const param_field_t *fields, size_t n_fields, const void *s) {
    for (size_t i = 0; n && i < n_fields; i++)
        desc_set(n, fields[i].name, field_value(&fields[i], s));
}

bool params_get(const desc_node_t *n, const param_field_t *fields, size_t n_fields, void *s) {
    return n && params_from_value(&n->params, fields, n_fields, s);
}

value_t params_value(const param_field_t *fields, size_t n_fields, const void *s) {
    value_map_builder_t *b = val_map_new();
    for (size_t i = 0; i < n_fields; i++)
        val_map_put(b, fields[i].name, field_value(&fields[i], s));
    return val_map_finish(b);
}

bool params_match(const desc_node_t *n, const param_field_t *fields, size_t n_fields, const void *s,
                  const char **field) {
    for (size_t i = 0; i < n_fields; i++) {
        const param_field_t *f = &fields[i];
        const value_t *have = n ? desc_get(n, f->name) : NULL;
        value_t want = field_value(f, s);
        bool same = have && have->kind == want.kind;
        if (same && want.kind == VK_STRING)
            same = have->s && want.s && strcmp(have->s, want.s) == 0;
        else if (same && want.kind == VK_BOOL)
            same = have->b == want.b;
        else if (same && want.kind == VK_INT)
            same = have->i == want.i;
        value_free(&want);
        if (!same) {
            if (field)
                *field = f->name;
            return false;
        }
    }
    return true;
}

bool params_from_value(const value_t *map, const param_field_t *fields, size_t n_fields, void *s) {
    if (!map || map->kind != VK_MAP)
        return false;
    for (size_t i = 0; i < n_fields; i++)
        if (!field_store(&fields[i], value_map_get(map, fields[i].name), s))
            return false;
    return true;
}

// --- Text ------------------------------------------------------------------------------

static value_t node_value(const desc_node_t *n) {
    value_map_builder_t *b = val_map_new();
    if (n->cls[0])
        val_map_put(b, "class", val_str(n->cls));
    if (n->params.map.len)
        val_map_put(b, "params", value_dup(&n->params));
    if (n->n_kids) {
        value_map_builder_t *k = val_map_new();
        for (int i = 0; i < n->n_kids; i++)
            val_map_put(k, n->kids[i]->name, node_value(n->kids[i]));
        val_map_put(b, "children", val_map_finish(k));
    }
    return val_map_finish(b);
}

value_t desc_value(const machine_desc_t *d) {
    return d ? node_value(d->root) : val_none();
}

char *desc_encode(const machine_desc_t *d, size_t *len) {
    value_t v = desc_value(d);
    if (v.kind != VK_MAP) {
        value_free(&v);
        return NULL;
    }
    vbuf_t b = {0};
    value_format(&v, VFMT_JSON, &b);
    value_free(&v);
    if (b.oom) {
        vbuf_free(&b);
        return NULL;
    }
    if (len)
        *len = b.len;
    return vbuf_take(&b);
}

// A path segment: a name, optionally with one [index].
static bool segment_ok(const char *s) {
    if (!s || !*s || strlen(s) >= 64 || strchr(s, '.'))
        return false;
    const char *br = strchr(s, '[');
    if (!br)
        return true;
    char *end = NULL;
    long i = strtol(br + 1, &end, 10);
    return br > s && i >= 0 && end && end[0] == ']' && end[1] == '\0';
}

static desc_node_t *node_from_value(const char *name, const value_t *v, int depth, char *err, size_t cap) {
    if (depth > 32 || !v || v->kind != VK_MAP || !segment_ok(name)) {
        snprintf(err, cap, "the entry '%s' is malformed", name ? name : "?");
        return NULL;
    }
    desc_node_t *n = node_new(name, strlen(name));
    if (!n) {
        snprintf(err, cap, "out of memory");
        return NULL;
    }
    for (size_t i = 0; i < v->map.len; i++) {
        const char *k = v->map.entries[i].key;
        const value_t *x = &v->map.entries[i].val;
        if (strcmp(k, "class") == 0 && x->kind == VK_STRING) {
            desc_set_class(n, x->s);
        } else if (strcmp(k, "params") == 0 && x->kind == VK_MAP) {
            desc_set_params(n, value_dup(x));
        } else if (strcmp(k, "children") == 0 && x->kind == VK_MAP) {
            for (size_t j = 0; j < x->map.len; j++) {
                desc_node_t *kid = node_from_value(x->map.entries[j].key, &x->map.entries[j].val, depth + 1, err, cap);
                if (!kid || node_child_n(n, kid->name, strlen(kid->name)) || !node_add(n, kid)) {
                    if (kid)
                        snprintf(err, cap, "the entry '%s' is malformed", kid->name);
                    node_free(kid);
                    node_free(n);
                    return NULL;
                }
            }
        } else {
            snprintf(err, cap, "the entry '%s' has a member '%s' a description does not", name, k);
            node_free(n);
            return NULL;
        }
    }
    return n;
}

machine_desc_t *desc_decode(const char *text, size_t len, char *err, size_t err_cap) {
    char *t = malloc(len + 1);
    if (!t) {
        snprintf(err, err_cap, "out of memory");
        return NULL;
    }
    memcpy(t, text, len);
    t[len] = '\0';
    value_t v;
    char why[160] = "";
    bool ok = strlen(t) == len && json_value_parse(t, &v, why, sizeof why);
    free(t);
    if (!ok) {
        snprintf(err, err_cap, "it is not a description (%s)", strlen(why) ? why : "not text");
        return NULL;
    }
    machine_desc_t *d = calloc(1, sizeof *d);
    if (d)
        d->root = node_from_value("machine", &v, 0, err, err_cap);
    value_free(&v);
    if (d && !d->root) {
        free(d);
        return NULL;
    }
    return d;
}
