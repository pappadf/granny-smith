// SPDX-License-Identifier: MIT
// Copyright (c) pappadf
// A machine's checkpoint blocks (checkpoint_blocks.h) over the real stream
// reader.
//
// Nothing registers a block: the save walks a tree of objects and writes the
// block of every object whose lifecycle has one, under its path; a restore
// walks the tree as built and each such object reads its own block by its
// path.  What the walk owes a restore: each object reads its own block
// whatever order the tree was built in; a tree that does not match the file
// fails at the object that differs, BEFORE it reads anything -- no object is
// handed another's bytes -- and a file with a block no object reads is
// caught; an object loads after its whole subtree; a checkpoint cut short is
// refused.  Each test writes a valid stream through the walk itself, then
// restores it into a tree that differs, or from a file that was cut.

#include "build_id.h"
#include "checkpoint.h"
#include "checkpoint_blocks.h"
#include "object.h"
#include "platform_hooks.h"
#include "status.h"
#include "test_assert.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CP_PATH "_checkpoint_blocks_test.checkpoint"

// === Stubs for what checkpoint.c reaches outside its module ==================

const char *build_id_get(void) {
    return "unit-test-build-0001";
}
int system_checkpoint_load(const char *filename) {
    (void)filename;
    return 1;
}
status_t system_checkpoint(const char *filename, checkpoint_kind_t kind) {
    (void)filename;
    (void)kind;
    return STATUS_ERROR;
}
bool system_checkpoint_probe(void) {
    return false;
}
const char *find_valid_checkpoint_path(void) {
    return NULL;
}
int system_background_checkpoint(const char *label) {
    (void)label;
    return -1;
}
bool platform_checkpoint_auto_get(void) {
    return false;
}
int platform_checkpoint_auto_set(bool on) {
    (void)on;
    return -2;
}
int system_checkpoint_clear(void) {
    return 0;
}

// === A toy machine ===========================================================
//
// Each "device" is one uint32_t, an object of a class whose lifecycle saves
// and loads it; the loads are recorded in order.

static char s_order[256];

static void save_u32(void *self, checkpoint_t *cp) {
    system_write_checkpoint_data(cp, self, sizeof(uint32_t));
}
static void load_u32(void *self, checkpoint_t *cp) {
    system_read_checkpoint_data(cp, self, sizeof(uint32_t));
    char tag[16];
    snprintf(tag, sizeof tag, "%08x,", (unsigned)*(uint32_t *)self);
    strncat(s_order, tag, sizeof s_order - strlen(s_order) - 1);
}
static const object_life_t u32_life = {.save = save_u32, .load = load_u32};
static const class_desc_t u32_class = {.name = "u32_device", .life = &u32_life};
// A node with no block of its own (a namespace)
static const class_desc_t plain_class = {.name = "plain_node"};

// A tree: a root and up to eight devices, each under the root or under
// another device (`parent[i]` = -1 for the root).
typedef struct {
    struct object *root;
    struct object *node[8];
    uint32_t dev[8];
    int n;
} tree_t;

static void tree_build(tree_t *t, const char *const *names, const int *parent, const uint32_t *values, int n) {
    memset(t, 0, sizeof *t);
    t->root = object_new(&plain_class, NULL, "machine");
    t->n = n;
    for (int i = 0; i < n; i++) {
        t->dev[i] = values ? values[i] : 0;
        t->node[i] = object_new(&u32_class, &t->dev[i], names[i]);
        object_attach(parent && parent[i] >= 0 ? t->node[parent[i]] : t->root, t->node[i]);
    }
}

static void tree_free(tree_t *t) {
    for (int i = t->n - 1; i >= 0; i--)
        object_delete(t->node[i]);
    object_delete(t->root);
}

// Save a tree of devices `names` (under `parent`) holding `values`.
static void save_tree(const char *const *names, const int *parent, const uint32_t *values, int n) {
    remove(CP_PATH);
    tree_t t;
    tree_build(&t, names, parent, values, n);
    checkpoint_t *cp = checkpoint_open_write(CP_PATH, CHECKPOINT_KIND_CONSOLIDATED);
    ASSERT_TRUE(cp != NULL);
    checkpoint_blocks_save(t.root, cp, NULL, NULL);
    ASSERT_EQ_INT(checkpoint_has_error(cp), 0);
    checkpoint_close(cp);
    tree_free(&t);
}

// Restore into a tree of devices `names`; returns whether the checkpoint
// opened and ended without error with every block read (system_checkpoint_load's
// test), and what each device read.
static bool restore_tree(const char *const *names, const int *parent, uint32_t *out, int n) {
    checkpoint_t *cp = checkpoint_open_read(CP_PATH);
    if (!cp)
        return false;
    tree_t t;
    tree_build(&t, names, parent, NULL, n);
    s_order[0] = '\0';
    checkpoint_blocks_load(t.root, cp, NULL, NULL);
    bool ok = !checkpoint_has_error(cp) && checkpoint_unread_part(cp) == NULL;
    checkpoint_close(cp);
    for (int i = 0; i < n; i++)
        out[i] = t.dev[i];
    tree_free(&t);
    return ok;
}

static long file_size(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f)
        return -1;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fclose(f);
    return n;
}

static void truncate_to(const char *path, long bytes) {
    long n = file_size(path);
    if (n < 0 || bytes >= n)
        return;
    uint8_t *buf = (uint8_t *)malloc((size_t)bytes);
    FILE *f = fopen(path, "rb");
    size_t got = fread(buf, 1, (size_t)bytes, f);
    fclose(f);
    f = fopen(path, "wb");
    fwrite(buf, 1, got, f);
    fclose(f);
    free(buf);
}

static const char *const ABC[] = {"a", "b", "c"};
static const uint32_t VALUES[] = {0x11111111u, 0x22222222u, 0x33333333u};

// === Tests ===================================================================

// The tree that saved restores exactly; so the rejections below cannot pass
// vacuously.
TEST(same_tree_round_trips) {
    save_tree(ABC, NULL, VALUES, 3);
    uint32_t got[3];
    ASSERT_TRUE(restore_tree(ABC, NULL, got, 3));
    for (int i = 0; i < 3; i++)
        ASSERT_TRUE(got[i] == VALUES[i]);
    remove(CP_PATH);
}

// A tree whose second object differs fails there, and that object is not
// handed the saved second block's bytes: the path is looked up first, and
// the loads stop at the error.
TEST(mismatched_object_fails_before_its_block_is_read) {
    save_tree(ABC, NULL, VALUES, 3);
    static const char *const AXC[] = {"a", "x", "c"};
    uint32_t got[3];
    ASSERT_TRUE(!restore_tree(AXC, NULL, got, 3));
    ASSERT_TRUE(got[0] == VALUES[0]); // the matching object before it restored
    ASSERT_TRUE(got[1] == 0); // not 0x22222222: "x" never saw b's block
    ASSERT_TRUE(got[2] == 0);
    remove(CP_PATH);
}

// Equal-sized objects built in the other order: each finds its own block by
// path, so the tree restores exactly.
TEST(reordered_construction_restores_by_path) {
    save_tree(ABC, NULL, VALUES, 3);
    static const char *const CBA[] = {"c", "b", "a"};
    uint32_t got[3];
    ASSERT_TRUE(restore_tree(CBA, NULL, got, 3));
    ASSERT_TRUE(got[0] == VALUES[2] && got[1] == VALUES[1] && got[2] == VALUES[0]);
    remove(CP_PATH);
}

// A tree with an object the file has no block for.
TEST(extra_object_fails) {
    save_tree(ABC, NULL, VALUES, 2);
    uint32_t got[3];
    ASSERT_TRUE(!restore_tree(ABC, NULL, got, 3));
    remove(CP_PATH);
}

// A file with a block no object of the tree reads: every object reads its
// own cleanly, and the tree is still not the one that was saved.
TEST(missing_object_fails) {
    save_tree(ABC, NULL, VALUES, 3);
    uint32_t got[2];
    ASSERT_TRUE(!restore_tree(ABC, NULL, got, 2));
    remove(CP_PATH);
}

// An object loads after its whole subtree: "b" under "a", "c" under "b".
TEST(children_load_first) {
    static const int CHAIN[] = {-1, 0, 1};
    save_tree(ABC, CHAIN, VALUES, 3);
    uint32_t got[3];
    ASSERT_TRUE(restore_tree(ABC, CHAIN, got, 3));
    ASSERT_TRUE(strcmp(s_order, "33333333,22222222,11111111,") == 0);
    // ...and siblings keep their order: "b" and "c" both under "a"
    static const int FORK[] = {-1, 0, 0};
    save_tree(ABC, FORK, VALUES, 3);
    ASSERT_TRUE(restore_tree(ABC, FORK, got, 3));
    ASSERT_TRUE(strcmp(s_order, "22222222,33333333,11111111,") == 0);
    remove(CP_PATH);
}

// A checkpoint cut anywhere in its last 48 bytes -- inside the index, or
// inside the blocks -- fails.
TEST(truncated_checkpoint_fails) {
    save_tree(ABC, NULL, VALUES, 3);
    long full = file_size(CP_PATH);
    ASSERT_TRUE(full > 0);
    for (long cut = 1; cut <= 48; cut += 1) {
        save_tree(ABC, NULL, VALUES, 3);
        truncate_to(CP_PATH, full - cut);
        uint32_t got[3];
        ASSERT_TRUE(!restore_tree(ABC, NULL, got, 3));
    }
    remove(CP_PATH);
}

// === A block the walk's caller supplies ======================================

// The build engine's case: an object whose class carries no block, saved by
// the life its build operations name, called with their instance.
static uint32_t s_shared;
static const object_life_t *shared_life(void *ctx, struct object *o, void **self) {
    (void)ctx;
    if (object_class(o) == &plain_class && strcmp(object_name(o), "shared") == 0) {
        *self = &s_shared;
        return &u32_life;
    }
    *self = object_data(o);
    return object_class(o)->life;
}

TEST(caller_supplied_life) {
    remove(CP_PATH);
    struct object *root = object_new(&plain_class, NULL, "machine");
    struct object *node = object_new(&plain_class, NULL, "shared");
    object_attach(root, node);
    s_shared = 0x5A5A5A5Au;
    checkpoint_t *cp = checkpoint_open_write(CP_PATH, CHECKPOINT_KIND_CONSOLIDATED);
    ASSERT_TRUE(cp != NULL);
    checkpoint_blocks_save(root, cp, shared_life, NULL);
    ASSERT_EQ_INT(checkpoint_has_error(cp), 0);
    checkpoint_close(cp);
    s_shared = 0;
    cp = checkpoint_open_read(CP_PATH);
    ASSERT_TRUE(cp != NULL);
    ASSERT_TRUE(checkpoint_has_part(cp, "shared"));
    checkpoint_blocks_load(root, cp, shared_life, NULL);
    ASSERT_TRUE(!checkpoint_has_error(cp) && checkpoint_unread_part(cp) == NULL);
    checkpoint_close(cp);
    ASSERT_TRUE(s_shared == 0x5A5A5A5Au);
    object_delete(node);
    object_delete(root);
    remove(CP_PATH);
}

int main(void) {
    remove(CP_PATH);
    RUN(same_tree_round_trips);
    RUN(mismatched_object_fails_before_its_block_is_read);
    RUN(reordered_construction_restores_by_path);
    RUN(extra_object_fails);
    RUN(missing_object_fails);
    RUN(children_load_first);
    RUN(truncated_checkpoint_fails);
    RUN(caller_supplied_life);
    remove(CP_PATH);
    return 0;
}
