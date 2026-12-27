// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// check_facts.h
// Facts and invariants across checkpoint blocks: what a class's `check`
// emits and what its invariants test (check_facts.c).
//
// A block's `check` sees one block.  Some conditions span two: a 53C8xx's
// "start pending" flag holds only if exactly one script-start event of that
// chip is in the scheduler's queue.  So a check may emit named facts about
// what it read -- a number, keyed by an object's path and a name -- and a
// class may list invariants: pure functions over every fact the checks of a
// restore emitted, run after the per-block checks and before the running
// machine is touched (machine_validate).  A file that violates one is
// refused there; a load never tidies.

#ifndef CHECK_FACTS_H
#define CHECK_FACTS_H

#include "object.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Add `delta` to the fact (`path`, `name`) (absent: 0), or set it.
void check_fact_add(check_facts_t *f, const char *path, const char *name, int64_t delta);
void check_fact_set(check_facts_t *f, const char *path, const char *name, int64_t value);
// The fact's value (0: no check emitted it), and whether one did.
int64_t check_fact_get(const check_facts_t *f, const char *path, const char *name);
// Every fact, in the order first emitted.
int check_facts_count(const check_facts_t *f);
const char *check_fact_path_at(const check_facts_t *f, int i);
const char *check_fact_name_at(const check_facts_t *f, int i);
int64_t check_fact_value_at(const check_facts_t *f, int i);
// The store a validation fills (check_facts_new), and its end.
check_facts_t *check_facts_new(void);
void check_facts_free(check_facts_t *f);

// An invariant across blocks: true when it holds over `facts`, else false
// with the reason in `why`.
struct check_invariant {
    const char *name;
    bool (*holds)(const check_facts_t *facts, char *why, size_t why_size);
};

#endif // CHECK_FACTS_H
