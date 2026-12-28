// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// alias.c
// Two-tier alias table. See alias.h for the contract.
//
// Storage: a small dynamic array of (name, path, kind) entries with
// linear lookup. We expect ~500 aliases (471 mac globals + ~30
// CPU/FPU registers); a hash table is overkill at this size and the
// table is mostly populated once at boot, then queried on every
// `$name` resolution. A linear scan over ~500 entries is sub-µs.

#include "alias.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "log.h"
#include "object.h" // object_validate_name
#include "status.h"
#include "vbuf.h"

LOG_CLASS(alias);

typedef struct {
    char *name;
    char *path;
    alias_kind_t kind;
} alias_entry_t;

static alias_entry_t *s_table = NULL;
static size_t s_count = 0;
static size_t s_capacity = 0;

static void set_err(char *err_buf, size_t err_size, const char *fmt, ...) {
    if (!err_buf || !err_size)
        return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(err_buf, err_size, fmt, ap);
    va_end(ap);
}

// What find_index returns when no alias has the name.
#define ALIAS_INDEX_NONE (-1)

// Linear lookup. Returns the index in s_table or ALIAS_INDEX_NONE if not found.
// Case-sensitive — member names (and so aliases) are
// pure identifiers in [A-Za-z_][A-Za-z0-9_]* with case-sensitive match.
static int find_index(const char *name) {
    if (!name)
        return ALIAS_INDEX_NONE;
    for (size_t i = 0; i < s_count; i++) {
        if (s_table[i].name && strcmp(s_table[i].name, name) == 0)
            return (int)i;
    }
    return ALIAS_INDEX_NONE;
}

static int grow(size_t need) {
    if (need <= s_capacity)
        return 0;
    size_t old = s_capacity;
    alias_entry_t *t = (alias_entry_t *)gs_grow(s_table, &s_capacity, need, sizeof(alias_entry_t), 64);
    if (!t)
        return -ENOMEM;
    memset(t + old, 0, (s_capacity - old) * sizeof(alias_entry_t));
    s_table = t;
    return 0;
}

static void free_entry(alias_entry_t *e) {
    if (!e)
        return;
    free(e->name);
    free(e->path);
    e->name = NULL;
    e->path = NULL;
}

status_t alias_register_builtin(const char *name, const char *path, char *err_buf, size_t err_size) {
    if (!path) {
        set_err(err_buf, err_size, "null path for alias '$%s'", name ? name : "?");
        return STATUS_E_INVAL;
    }
    status_t rc = object_validate_name(name, err_buf, err_size);
    if (rc != STATUS_OK)
        return rc;

    int idx = find_index(name);
    if (idx >= 0) {
        alias_entry_t *e = &s_table[idx];
        if (e->kind == AK_BUILTIN && e->path && strcmp(e->path, path) == 0)
            return STATUS_OK; // idempotent re-registration with same target
        if (e->kind == AK_BUILTIN) {
            set_err(err_buf, err_size, "built-in alias '%s' already maps to '%s'", name, e->path);
            return STATUS_E_INVAL;
        }
        // Replacing a user alias with a built-in is fine — built-ins
        // win when both are registered (the framework registers them
        // before user aliases can be added). Log so a user who added
        // `$x` with shell.alias.add and then a subsystem registered `$x`
        // as a built-in to a different target can see what happened.
        LOG(1, "user alias '$%s' (→ %s) replaced by built-in (→ %s)", name, e->path ? e->path : "?", path);
        free_entry(e);
        e->name = strdup(name);
        e->path = strdup(path);
        e->kind = AK_BUILTIN;
        return STATUS_OK;
    }

    if (grow(s_count + 1) < 0) {
        set_err(err_buf, err_size, "out of memory");
        return STATUS_E_NOMEM;
    }
    alias_entry_t *e = &s_table[s_count++];
    e->name = strdup(name);
    e->path = strdup(path);
    e->kind = AK_BUILTIN;
    return STATUS_OK;
}

status_t alias_add_user(const char *name, const char *path, char *err_buf, size_t err_size) {
    if (!path) {
        set_err(err_buf, err_size, "null path for alias '$%s'", name ? name : "?");
        return STATUS_E_INVAL;
    }
    status_t rc = object_validate_name(name, err_buf, err_size);
    if (rc != STATUS_OK)
        return rc;

    int idx = find_index(name);
    if (idx >= 0) {
        alias_entry_t *e = &s_table[idx];
        if (e->kind == AK_BUILTIN) {
            set_err(err_buf, err_size, "'%s' is a built-in alias", name);
            return STATUS_E_INVAL;
        }
        // Replace existing user alias.
        free(e->path);
        e->path = strdup(path);
        return STATUS_OK;
    }

    if (grow(s_count + 1) < 0) {
        set_err(err_buf, err_size, "out of memory");
        return STATUS_E_NOMEM;
    }
    alias_entry_t *e = &s_table[s_count++];
    e->name = strdup(name);
    e->path = strdup(path);
    e->kind = AK_USER;
    return STATUS_OK;
}

status_t alias_remove_user(const char *name, char *err_buf, size_t err_size) {
    int idx = find_index(name);
    if (idx < 0) {
        set_err(err_buf, err_size, "no such alias '%s'", name ? name : "(null)");
        return STATUS_E_NOENT;
    }
    if (s_table[idx].kind == AK_BUILTIN) {
        set_err(err_buf, err_size, "'%s' is a built-in alias and cannot be removed", name);
        return STATUS_E_INVAL;
    }
    free_entry(&s_table[idx]);
    // Close the gap by shifting the tail down one slot, keeping the
    // registration order alias_each promises (removal is a cold path).
    memmove(&s_table[idx], &s_table[idx + 1], (s_count - 1 - (size_t)idx) * sizeof(alias_entry_t));
    memset(&s_table[s_count - 1], 0, sizeof(alias_entry_t));
    s_count--;
    return STATUS_OK;
}

const char *alias_lookup(const char *name, alias_kind_t *kind_out) {
    int idx = find_index(name);
    if (idx < 0)
        return NULL;
    if (kind_out)
        *kind_out = s_table[idx].kind;
    return s_table[idx].path;
}

void alias_each(alias_iter_fn fn, void *ud) {
    if (!fn)
        return;
    for (size_t i = 0; i < s_count; i++) {
        if (!fn(s_table[i].name, s_table[i].path, s_table[i].kind, ud))
            return;
    }
}

size_t alias_count(void) {
    return s_count;
}

void alias_reset(void) {
    for (size_t i = 0; i < s_count; i++)
        free_entry(&s_table[i]);
    free(s_table);
    s_table = NULL;
    s_count = 0;
    s_capacity = 0;
}

void alias_clear_user(void) {
    // Compact in place: copy survivors forward.
    size_t w = 0;
    for (size_t r = 0; r < s_count; r++) {
        if (s_table[r].kind == AK_BUILTIN) {
            if (w != r)
                s_table[w] = s_table[r];
            w++;
        } else {
            free_entry(&s_table[r]);
        }
    }
    // Zero the tail so we don't double-free if the table grows again.
    for (size_t i = w; i < s_count; i++)
        memset(&s_table[i], 0, sizeof(alias_entry_t));
    s_count = w;
}

// === Conveniences =============================================================

void alias_register_builtin_or_log(const char *owner, const char *name, const char *path) {
    char err[160];
    if (alias_register_builtin(name, path, err, sizeof(err)) != STATUS_OK)
        LOG(0, "%s: built-in alias '$%s' → '%s' rejected: %s", owner ? owner : "alias", name, path, err);
}

bool alias_lookup_copy(const char *name, char *buf, size_t size, alias_kind_t *kind_out) {
    const char *r = alias_lookup(name, kind_out);
    bool ok = r && buf && strlen(r) < size;
    if (ok)
        memcpy(buf, r, strlen(r) + 1);
    return ok;
}
