// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// description.h
// The machine's description: what the machine IS, as a tree of
// (name, class, parameters) nested as its objects are.  An entry is found by
// the canonical path of the object it describes ("machine",
// "machine.scsi.bus.device[3]", "machine.scsi.bus.device[3].image"), and
// its parameters are a map of plain values (numbers, strings, booleans,
// lists and maps of them; never a host pointer).
//
// It is the one authoritative copy of every construction parameter: the
// resolver produces it from a boot document (machine_config.c) or reads it
// from a checkpoint, the build reads each object's parameters from it, a
// run-time attach or eject edits it, a checkpoint writes it, and each
// object's parameters read back from it as attributes of the object
// (object_set_params_provider).  See docs/internals/core/checkpointing.md.
//
// Family-agnostic: core, no machine header.

#ifndef GS_CORE_DESCRIPTION_H
#define GS_CORE_DESCRIPTION_H

#include "value.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct machine_desc machine_desc_t;
typedef struct desc_node desc_node_t;

// The longest path an entry may have (as a checkpoint's index holds them).
#define DESC_PATH_MAX 128

// --- The tree ----------------------------------------------------------------

// A description with only its root entry, "machine" (class "machine", no
// parameters).  NULL when out of memory.
machine_desc_t *desc_new(void);
void desc_free(machine_desc_t *d);
// A deep copy (NULL when out of memory).
machine_desc_t *desc_dup(const machine_desc_t *d);

desc_node_t *desc_root(const machine_desc_t *d);

// The entry at `path` (NULL: none).  `path` starts with "machine".
desc_node_t *desc_find(const machine_desc_t *d, const char *path);
// The entry at `path`, made (with the entries between) when absent.  NULL
// for a path that does not start at the root, or when out of memory.
desc_node_t *desc_ensure(machine_desc_t *d, const char *path);
// Drop the entry at `path` and everything under it.  False: none there.
bool desc_remove(machine_desc_t *d, const char *path);

// The entry `name` directly under `n` (NULL: none).
desc_node_t *desc_child(const desc_node_t *n, const char *name);
int desc_child_count(const desc_node_t *n);
desc_node_t *desc_child_at(const desc_node_t *n, int i);
const char *desc_name(const desc_node_t *n);

// The class the entry is an object of ("" when the entry only holds the
// way to an entry below it).
const char *desc_class(const desc_node_t *n);
void desc_set_class(desc_node_t *n, const char *cls);

// Every entry, parents before children, in the order they were made:
// `fn(node, path, ud)`.
typedef void (*desc_visit_fn)(desc_node_t *n, const char *path, void *ud);
void desc_walk(const machine_desc_t *d, desc_visit_fn fn, void *ud);

// --- Parameters ----------------------------------------------------------------

// The entry's parameters: a VK_MAP (empty when it has none).  Borrowed.
const value_t *desc_params(const desc_node_t *n);
// One parameter (NULL: absent).  Borrowed.
const value_t *desc_get(const desc_node_t *n, const char *key);
// Set a parameter, taking ownership of `v` (replacing any value it had).
void desc_set(desc_node_t *n, const char *key, value_t v);
void desc_unset(desc_node_t *n, const char *key);
// Replace every parameter with the map `params` (taken).
void desc_set_params(desc_node_t *n, value_t params);

// Typed reads: the value, or `def` when the parameter is absent or of
// another kind.
int64_t desc_int(const desc_node_t *n, const char *key, int64_t def);
bool desc_bool(const desc_node_t *n, const char *key, bool def);
const char *desc_str(const desc_node_t *n, const char *key, const char *def);

// --- Parameter field tables ------------------------------------------------------
//
// How a class's parameter struct and its entry's parameters correspond:
// each field a name, a kind and the struct member it is.  A class whose
// parameters are a plain struct describes them once with a table, and the
// two directions below move them between the struct and the description.

// PARAM_BYTES: a byte array, written as lowercase hex.  PARAM_CSTR: a
// `const char *` member naming a static string (written, and compared by
// params_match, but never read back into the struct: params_get refuses it).
typedef enum { PARAM_INT, PARAM_UINT, PARAM_BOOL, PARAM_STR, PARAM_BYTES, PARAM_CSTR } param_kind_t;

typedef struct param_field {
    const char *name;
    param_kind_t kind;
    size_t offset;
    size_t size; // the member's size (a string: its buffer's)
} param_field_t;

#define PARAM_FIELD(type, member, k, key)                                                                              \
    {.name = (key), .kind = (k), .offset = offsetof(type, member), .size = sizeof(((type *)0)->member)}

// Write the struct `s`'s fields to the entry's parameters.
void params_put(desc_node_t *n, const param_field_t *fields, size_t n_fields, const void *s);
// Read the entry's parameters into the struct `s`: every field the table
// names must be present and of its kind, a string must fit its buffer and
// a number its member.  False (`s` partly written) when one does not.
bool params_get(const desc_node_t *n, const param_field_t *fields, size_t n_fields, void *s);
// The same over a VK_MAP value (an element of a list parameter).
value_t params_value(const param_field_t *fields, size_t n_fields, const void *s);
bool params_from_value(const value_t *map, const param_field_t *fields, size_t n_fields, void *s);
// Whether the entry holds exactly the struct `s`'s fields: each the table
// names present, of its kind and equal.  On a mismatch `*field` (non-NULL)
// is the first field that differs.
bool params_match(const desc_node_t *n, const param_field_t *fields, size_t n_fields, const void *s,
                  const char **field);

// --- Text -------------------------------------------------------------------------

// The description as one JSON document: each entry
// {"class": …, "params": {…}, "children": {name: entry, …}}, the root's at
// the top.  Malloc'd, NUL-terminated (*len without the NUL); NULL when out
// of memory.
char *desc_encode(const machine_desc_t *d, size_t *len);
// Parse what desc_encode wrote: NULL (the reason in `err`) when it is not a
// description -- a node that is not an object, a name that is not a path
// segment, a class that is not a string, or nesting deeper than a path.
machine_desc_t *desc_decode(const char *text, size_t len, char *err, size_t err_cap);
// The description as a value (the same shape as desc_encode's document).
value_t desc_value(const machine_desc_t *d);

#endif // GS_CORE_DESCRIPTION_H
