// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// consistency.c
// The debug-build consistency pass (consistency.h).

#include "consistency.h"

#include "gs_assert.h"
#include "log.h"
#include "system_internal.h"

#include <stdio.h>
#include <stdlib.h>

struct consistency_entry {
    const line_t *line; // a watched line, or NULL for an invariant
    consistency_fn fn;
    void *ctx;
    const char *name;
};

struct consistency {
    struct consistency_entry *e;
    int n, cap;
};

#ifndef GS_FAST
LOG_USE_CATEGORY_NAME("ckpt");

static void add(struct config *cfg, struct consistency_entry entry) {
    if (!cfg)
        return;
    if (!cfg->consistency) {
        cfg->consistency = calloc(1, sizeof *cfg->consistency);
        if (!cfg->consistency)
            return;
    }
    struct consistency *c = cfg->consistency;
    if (c->n == c->cap) {
        int cap = c->cap ? c->cap * 2 : 16;
        struct consistency_entry *p = realloc(c->e, (size_t)cap * sizeof *p);
        if (!p)
            return; // a check lost to memory pressure, not machine state
        c->e = p;
        c->cap = cap;
    }
    c->e[c->n++] = entry;
}
#endif

void line_connect_watched(struct config *cfg, line_t *l, void (*on_change)(void *, bool), void *rx, const bool *rx_copy,
                          const char *name) {
    if (!l)
        return;
    line_connect(l, on_change, rx, rx_copy);
#ifndef GS_FAST
    if (rx_copy)
        add(cfg, (struct consistency_entry){.line = l, .name = name});
#else
    (void)cfg;
    (void)name;
#endif
}

void consistency_add_check(struct config *cfg, consistency_fn fn, void *ctx, const char *name) {
#ifndef GS_FAST
    if (fn)
        add(cfg, (struct consistency_entry){.fn = fn, .ctx = ctx, .name = name});
#else
    (void)cfg;
    (void)fn;
    (void)ctx;
    (void)name;
#endif
}

int consistency_check(struct config *cfg, const char *when) {
#ifndef GS_FAST
    struct consistency *c = cfg ? cfg->consistency : NULL;
    int failed = 0;
    for (int i = 0; c && i < c->n; i++) {
        const struct consistency_entry *e = &c->e[i];
        char why[160] = "";
        bool ok;
        if (e->line) {
            bool level = line_get(e->line);
            ok = !e->line->rx_copy || *e->line->rx_copy == level;
            if (!ok)
                snprintf(why, sizeof why, "the driver's level is %d, the receiver's copy %d", level, *e->line->rx_copy);
        } else
            ok = e->fn(e->ctx, why, sizeof why);
        if (!ok) {
            failed++;
            GS_ASSERTF(false, "consistency after %s: %s: %s", when ? when : "?", e->name ? e->name : "?", why);
        }
    }
    if (c)
        LOG(2, "consistency after %s: %d checks, %d failed", when ? when : "?", c->n, failed);
    return failed;
#else
    (void)cfg;
    (void)when;
    return 0;
#endif
}

void consistency_free(struct config *cfg) {
    if (!cfg || !cfg->consistency)
        return;
    free(cfg->consistency->e);
    free(cfg->consistency);
    cfg->consistency = NULL;
}
