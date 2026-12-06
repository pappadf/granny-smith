// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// checkpoint_blocks.c
// A machine's checkpoint blocks, by object path (checkpoint_blocks.h).

#include "checkpoint_blocks.h"

#include "gs_assert.h"
#include "log.h"
#include "object.h"

#include <stdlib.h>
#include <string.h>

LOG_USE_CATEGORY_NAME("ckpt");

// One object of the walk: its node and its canonical path.
typedef struct {
    struct object *o;
    char path[CHECKPOINT_PART_NAME_MAX];
} block_node_t;

typedef struct {
    block_node_t *v;
    int n, cap;
    bool failed;
} block_list_t;

// Each object once, in the walk's order (parents before their children).
static bool collect_visit(struct object *o, const member_t *via, const char *path, bool basic, bool first, void *ud) {
    (void)via, (void)path, (void)basic, (void)first;
    block_list_t *l = ud;
    if (l->failed)
        return false;
    if (l->n == l->cap) {
        int cap = l->cap ? l->cap * 2 : 128;
        block_node_t *p = realloc(l->v, (size_t)cap * sizeof *p);
        if (!p) {
            l->failed = true;
            return false;
        }
        l->v = p;
        l->cap = cap;
    }
    block_node_t *b = &l->v[l->n++];
    b->o = o;
    object_compute_path(o, b->path, sizeof b->path);
    return true;
}

// Whether `path` is under `anc` (a descendant's path continues the
// ancestor's with '.' or '[').
static bool path_under(const char *path, const char *anc) {
    size_t n = strlen(anc);
    return strncmp(path, anc, n) == 0 && (path[n] == '.' || path[n] == '[');
}

// The objects under `root`, children first: an object follows its whole
// subtree, siblings in the walk's order.  NULL (logged) when out of memory.
static block_node_t *children_first(struct object *root, int *count) {
    block_list_t l = {0};
    object_walk(root, &(object_visitor_t){.object = collect_visit}, &l);
    block_node_t *out = l.n ? malloc((size_t)l.n * sizeof *out) : NULL;
    int *stack = l.n ? malloc((size_t)l.n * sizeof *stack) : NULL;
    if (l.failed || (l.n && (!out || !stack))) {
        LOG(0, "Error: out of memory walking the machine's objects");
        free(l.v);
        free(out);
        free(stack);
        *count = -1;
        return NULL;
    }
    int top = 0, k = 0;
    for (int i = 0; i < l.n; i++) {
        // Every object on the stack that is not an ancestor of this one has
        // its whole subtree behind it
        while (top > 0 && !path_under(l.v[i].path, l.v[stack[top - 1]].path))
            out[k++] = l.v[stack[--top]];
        stack[top++] = i;
    }
    while (top > 0)
        out[k++] = l.v[stack[--top]];
    free(stack);
    free(l.v);
    *count = k;
    return out;
}

// The life that saves `o`'s block, and its instance.
static const object_life_t *block_life(struct object *o, checkpoint_block_life_fn fn, void *ctx, void **self) {
    *self = NULL;
    const object_life_t *life = NULL;
    if (fn)
        life = fn(ctx, o, self);
    else {
        const class_desc_t *cls = object_class(o);
        life = cls ? cls->life : NULL;
        *self = object_data(o);
    }
    if (!life || !life->save || !life->load || !*self)
        return NULL;
    return life;
}

void checkpoint_blocks_save(struct object *root, checkpoint_t *cp, checkpoint_block_life_fn fn, void *ctx) {
    int n = 0;
    block_node_t *v = children_first(root, &n);
    if (n < 0)
        checkpoint_set_error(cp);
    for (int i = 0; i < n && !checkpoint_has_error(cp); i++) {
        void *self;
        const object_life_t *life = block_life(v[i].o, fn, ctx, &self);
        if (!life)
            continue;
        GS_ASSERTF(v[i].path[0], "an object with a block has no path");
        checkpoint_part_begin(cp, v[i].path);
        life->save(self, cp);
    }
    free(v);
}

void checkpoint_blocks_load(struct object *root, checkpoint_t *cp, checkpoint_block_life_fn fn, void *ctx) {
    int n = 0;
    block_node_t *v = children_first(root, &n);
    if (n < 0)
        checkpoint_set_error(cp);
    for (int i = 0; i < n && !checkpoint_has_error(cp); i++) {
        void *self;
        const object_life_t *life = block_life(v[i].o, fn, ctx, &self);
        if (!life)
            continue;
        if (!checkpoint_part_open(cp, v[i].path))
            break; // the checkpoint has its error, naming the block
        life->load(self, cp);
        checkpoint_part_end(cp);
    }
    free(v);
}
