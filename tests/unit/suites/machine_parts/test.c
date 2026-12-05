// SPDX-License-Identifier: MIT
// Copyright (c) pappadf
// The checkpoint parts list (machine_parts.h) over the real stream reader.
//
// A machine's checkpoint is its parts, each found by name through the file's
// index.  What the list owes a restore: each constructor reads its own part
// whatever order the machine is built in; a checkpoint that does not match
// the machine fails at the part that differs, BEFORE that part's constructor
// reads anything -- no constructor is handed another part's bytes -- and so
// does one with a part the machine never opens; a checkpoint cut short is
// refused.  Each test writes a valid stream through the list itself, then
// restores it into a machine that differs, or from a file that was cut.

#include "build_id.h"
#include "checkpoint.h"
#include "machine_parts.h"
#include "platform_hooks.h"
#include "status.h"
#include "system_internal.h"
#include "test_assert.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CP_PATH "_machine_parts_test.checkpoint"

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
// Each "device" is one uint32_t; its constructor reads its block on a restore,
// the way every real constructor does.

static void save_u32(void *obj, checkpoint_t *cp) {
    system_write_checkpoint_data(cp, obj, sizeof(uint32_t));
}

static config_t *machine_new(void) {
    return (config_t *)calloc(1, sizeof(config_t));
}

static void machine_free(config_t *cfg) {
    machine_parts_free(cfg);
    free(cfg);
}

// Build one device as the part `name`: open the part, construct (reading the
// block on a restore), register.
static void build_device(config_t *cfg, checkpoint_t *cp, const char *name, uint32_t *dev, uint32_t power_on) {
    machine_part_begin(cfg, cp, name);
    if (cp)
        system_read_checkpoint_data(cp, dev, sizeof *dev);
    else
        *dev = power_on;
    machine_part(cfg, cp, name, save_u32, dev);
}

// Save a machine of parts `names` holding `values`.
static void save_machine(const char *const *names, const uint32_t *values, int n) {
    remove(CP_PATH);
    config_t *cfg = machine_new();
    uint32_t devs[8];
    for (int i = 0; i < n; i++)
        build_device(cfg, NULL, names[i], &devs[i], values[i]);
    checkpoint_t *cp = checkpoint_open_write(CP_PATH, CHECKPOINT_KIND_CONSOLIDATED);
    ASSERT_TRUE(cp != NULL);
    machine_parts_save(cfg, cp);
    ASSERT_EQ_INT(checkpoint_has_error(cp), 0);
    checkpoint_close(cp);
    machine_free(cfg);
}

// Restore into a machine of parts `names`; returns whether the checkpoint
// opened and ended without error with every part read (system_checkpoint_load's
// test), and what each device read.
static bool restore_machine(const char *const *names, uint32_t *out, int n) {
    checkpoint_t *cp = checkpoint_open_read(CP_PATH);
    if (!cp)
        return false;
    config_t *cfg = machine_new();
    for (int i = 0; i < n; i++) {
        out[i] = 0xDEADBEEFu;
        build_device(cfg, cp, names[i], &out[i], 0);
    }
    bool ok = !checkpoint_has_error(cp) && checkpoint_unread_part(cp) == NULL;
    checkpoint_close(cp);
    machine_free(cfg);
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

// The machine that saved restores exactly; so the rejections below cannot
// pass vacuously.
TEST(same_machine_round_trips) {
    save_machine(ABC, VALUES, 3);
    uint32_t got[3];
    ASSERT_TRUE(restore_machine(ABC, got, 3));
    for (int i = 0; i < 3; i++)
        ASSERT_TRUE(got[i] == VALUES[i]);
    remove(CP_PATH);
}

// A machine whose second part differs fails there, and that part's constructor
// is not handed the saved second part's bytes: the name is looked up first,
// and after the error every read returns zeros.
TEST(mismatched_part_fails_before_its_block_is_read) {
    save_machine(ABC, VALUES, 3);
    static const char *const AXC[] = {"a", "x", "c"};
    uint32_t got[3];
    ASSERT_TRUE(!restore_machine(AXC, got, 3));
    ASSERT_TRUE(got[0] == VALUES[0]); // the matching part before it restored
    ASSERT_TRUE(got[1] == 0); // not 0x22222222: "x" never saw b's block
    ASSERT_TRUE(got[2] == 0);
    remove(CP_PATH);
}

// Two equal-sized parts built in the other order: each constructor finds its
// own part by name, so the machine restores exactly.  (Positional parts once
// made a machine that built its image list after the floppy that resolved
// media out of it restore wrongly.)
TEST(reordered_construction_restores_by_name) {
    save_machine(ABC, VALUES, 3);
    static const char *const CBA[] = {"c", "b", "a"};
    uint32_t got[3];
    ASSERT_TRUE(restore_machine(CBA, got, 3));
    ASSERT_TRUE(got[0] == VALUES[2] && got[1] == VALUES[1] && got[2] == VALUES[0]);
    remove(CP_PATH);
}

// A machine with a part the file does not have.
TEST(extra_part_fails) {
    save_machine(ABC, VALUES, 2);
    uint32_t got[3];
    ASSERT_TRUE(!restore_machine(ABC, got, 3));
    remove(CP_PATH);
}

// A file with a part the machine does not have: the build reads every part
// it has, cleanly, and still did not build the machine that was saved.
TEST(missing_part_fails) {
    save_machine(ABC, VALUES, 3);
    uint32_t got[2];
    ASSERT_TRUE(!restore_machine(ABC, got, 2));
    remove(CP_PATH);
}

// A checkpoint cut anywhere in its last 48 bytes -- inside the index, or
// inside the blocks -- fails.
TEST(truncated_checkpoint_fails) {
    save_machine(ABC, VALUES, 3);
    long full = file_size(CP_PATH);
    ASSERT_TRUE(full > 0);
    for (long cut = 1; cut <= 48; cut += 1) {
        save_machine(ABC, VALUES, 3);
        truncate_to(CP_PATH, full - cut);
        uint32_t got[3];
        ASSERT_TRUE(!restore_machine(ABC, got, 3));
    }
    remove(CP_PATH);
}

// === Parts loaded over the machine as built =================================

// The part-load half of a uint32_t device.
static void load_u32(void *obj, checkpoint_t *cp) {
    system_read_checkpoint_data(cp, obj, sizeof(uint32_t));
}

// A device's power-on step: its power-on value.
static void power_on_u32(void *obj) {
    *(uint32_t *)obj = 0x50505050u;
}

// What a step saw: the two devices around it, and how often it ran.
static uint32_t *s_step_a, *s_step_b;
static uint32_t s_step_saw_a, s_step_saw_b;
static int s_step_runs, s_restored_runs;

// A step between two parts: records what it sees of both.
static void step_probe(void *ctx) {
    (void)ctx;
    s_step_saw_a = *s_step_a;
    s_step_saw_b = *s_step_b;
    s_step_runs++;
}

// A restore-only step.
static void restored_probe(void *ctx) {
    (void)ctx;
    s_restored_runs++;
}

// Build devices "a", a step, "b" and a restore-only step; with `cp`, load
// them after the build as system_create does.
static bool build_deferred(checkpoint_t *cp, uint32_t *a, uint32_t *b, bool *loaded_during_build) {
    config_t *cfg = machine_new();
    s_step_a = a;
    s_step_b = b;
    *a = 0xAAAA0000u; // as built
    *b = 0xBBBB0000u;
    machine_part_device(cfg, cp, "a", save_u32, load_u32, power_on_u32, a);
    machine_part_step(cfg, cp, step_probe, NULL);
    machine_part_obj(cfg, cp, "b", save_u32, load_u32, b);
    machine_part_restored(cfg, cp, restored_probe, NULL);
    *loaded_during_build = cp && (*a != 0xAAAA0000u || *b != 0xBBBB0000u);
    bool ok = true;
    if (cp) {
        machine_parts_load(cfg, cp);
        ok = !checkpoint_has_error(cp) && checkpoint_unread_part(cp) == NULL;
    }
    if (!cp) {
        // A fresh machine saves its parts, its steps not among them
        checkpoint_t *w = checkpoint_open_write(CP_PATH, CHECKPOINT_KIND_CONSOLIDATED);
        ASSERT_TRUE(w != NULL);
        *a = VALUES[0];
        *b = VALUES[1];
        machine_parts_save(cfg, w);
        ASSERT_EQ_INT(checkpoint_has_error(w), 0);
        checkpoint_close(w);
    }
    machine_free(cfg);
    return ok;
}

// A fresh build runs the power-on step and the step in place, never the
// restore-only one; a restore loads nothing while building, then loads the
// parts in order with the step between them: it sees "a" loaded and "b" as
// built; the restore-only step runs once, after both.
TEST(restore_loads_after_the_build_with_steps_between) {
    remove(CP_PATH);
    uint32_t a, b;
    bool during = false;
    s_step_runs = s_restored_runs = 0;
    ASSERT_TRUE(build_deferred(NULL, &a, &b, &during));
    ASSERT_EQ_INT(s_step_runs, 1);
    ASSERT_EQ_INT(s_restored_runs, 0);
    ASSERT_TRUE(s_step_saw_a == 0x50505050u); // the power-on step ran first
    ASSERT_TRUE(s_step_saw_b == 0xBBBB0000u);

    s_step_runs = s_restored_runs = 0;
    checkpoint_t *cp = checkpoint_open_read(CP_PATH);
    ASSERT_TRUE(cp != NULL);
    ASSERT_TRUE(build_deferred(cp, &a, &b, &during));
    checkpoint_close(cp);
    ASSERT_TRUE(!during);
    ASSERT_TRUE(a == VALUES[0] && b == VALUES[1]);
    ASSERT_EQ_INT(s_step_runs, 1);
    ASSERT_TRUE(s_step_saw_a == VALUES[0]); // loaded before the step
    ASSERT_TRUE(s_step_saw_b == 0xBBBB0000u); // not yet: registered after it
    ASSERT_EQ_INT(s_restored_runs, 1);
    remove(CP_PATH);
}

int main(void) {
    remove(CP_PATH);
    RUN(same_machine_round_trips);
    RUN(mismatched_part_fails_before_its_block_is_read);
    RUN(reordered_construction_restores_by_name);
    RUN(extra_part_fails);
    RUN(missing_part_fails);
    RUN(truncated_checkpoint_fails);
    RUN(restore_loads_after_the_build_with_steps_between);
    remove(CP_PATH);
    return 0;
}
