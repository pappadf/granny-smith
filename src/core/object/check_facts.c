// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// check_facts.c
// The facts a block's check emits, for the invariants across blocks
// (object.h, "Facts and invariants across blocks").

#include "object.h"

#include <stdlib.h>
#include <string.h>

typedef struct {
    char *path;
    char *name;
    int64_t value;
} check_fact_t;

struct check_facts {
    check_fact_t *v;
    int n, cap;
};

check_facts_t *check_facts_new(void) {
    return calloc(1, sizeof(check_facts_t));
}

void check_facts_free(check_facts_t *f) {
    for (int i = 0; f && i < f->n; i++) {
        free(f->v[i].path);
        free(f->v[i].name);
    }
    if (f)
        free(f->v);
    free(f);
}

static check_fact_t *fact_find(const check_facts_t *f, const char *path, const char *name) {
    for (int i = 0; f && path && name && i < f->n; i++)
        if (strcmp(f->v[i].path, path) == 0 && strcmp(f->v[i].name, name) == 0)
            return &f->v[i];
    return NULL;
}

static check_fact_t *fact_make(check_facts_t *f, const char *path, const char *name) {
    check_fact_t *e = fact_find(f, path, name);
    if (e || !f || !path || !name)
        return e;
    if (f->n == f->cap) {
        int cap = f->cap ? f->cap * 2 : 32;
        check_fact_t *p = realloc(f->v, (size_t)cap * sizeof *p);
        if (!p)
            return NULL;
        f->v = p;
        f->cap = cap;
    }
    char *pa = strdup(path), *na = strdup(name);
    if (!pa || !na) {
        free(pa);
        free(na);
        return NULL;
    }
    f->v[f->n] = (check_fact_t){.path = pa, .name = na};
    return &f->v[f->n++];
}

void check_fact_add(check_facts_t *f, const char *path, const char *name, int64_t delta) {
    check_fact_t *e = fact_make(f, path, name);
    if (e)
        e->value += delta;
}

void check_fact_set(check_facts_t *f, const char *path, const char *name, int64_t value) {
    check_fact_t *e = fact_make(f, path, name);
    if (e)
        e->value = value;
}

int64_t check_fact_get(const check_facts_t *f, const char *path, const char *name) {
    const check_fact_t *e = fact_find(f, path, name);
    return e ? e->value : 0;
}

bool check_fact_has(const check_facts_t *f, const char *path, const char *name) {
    return fact_find(f, path, name) != NULL;
}

int check_facts_count(const check_facts_t *f) {
    return f ? f->n : 0;
}

const char *check_fact_path_at(const check_facts_t *f, int i) {
    return f && i >= 0 && i < f->n ? f->v[i].path : NULL;
}

const char *check_fact_name_at(const check_facts_t *f, int i) {
    return f && i >= 0 && i < f->n ? f->v[i].name : NULL;
}

int64_t check_fact_value_at(const check_facts_t *f, int i) {
    return f && i >= 0 && i < f->n ? f->v[i].value : 0;
}
