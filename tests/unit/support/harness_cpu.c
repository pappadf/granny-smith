// SPDX-License-Identifier: MIT
// Copyright (c) pappadf
// CPU harness - initializes real CPU and memory subsystems
// Used for tests that need CPU emulation with memory access (disasm).

#include "cpu.h"
#include "harness.h"
#include "memory.h"
#include "predecode.h"
#include <stdlib.h>
#include <string.h>

// Initialize a CPU test context with real memory and CPU
test_context_t *test_harness_init(void) {
    test_context_t *ctx = calloc(1, sizeof(test_context_t));
    if (!ctx)
        return NULL;

    // Initialize memory map: 24-bit address space, 4 MB RAM, 128 KB ROM, no checkpoint restore
    ctx->memory = memory_map_init(NULL, 24, 0x400000, 0x020000, MEMORY_BUS_ERR_NONE, NULL);
    memory_map_power_on(ctx->memory); // RAM comes up uncleared
    if (!ctx->memory) {
        free(ctx);
        return NULL;
    }

    // Populate Plus memory layout (RAM/ROM pages + Phase Read) for CPU tests
    // The CPU test harness emulates the Plus, so we use Plus-specific layout constants.
    memory_populate_pages(ctx->memory, 0x400000, 0x580000);

    // Set as active context BEFORE cpu_init (CPU may call system_memory())
    test_set_active_context(ctx);

    // Initialize CPU (no checkpoint restore).  CPU_TEST_MODEL=68030 (or 68020) points the
    // same conformance vectors at the 68030 core, which is a separate
    // implementation from the 68000 one and is otherwise untested for the
    // instructions the two share.
    int model = CPU_MODEL_68000;
    const char *model_env = getenv("CPU_TEST_MODEL");
    if (model_env && strcmp(model_env, "68030") == 0)
        model = CPU_MODEL_68030;
    else if (model_env && strcmp(model_env, "68020") == 0)
        model = CPU_MODEL_68020; // the 68020 core: no PMMU, CALLM/RTM
    // CPU_TEST_PREDECODE=1 routes every sprint through the predecoded
    // executor (CI runs the conformance suites both ways); CPU_TEST_ELIDE
    // picks the flag-liveness level (0/1/2) for that run.
    const char *pd_env = getenv("CPU_TEST_PREDECODE");
    predecode_set_enabled(pd_env && pd_env[0] == '1');
    const char *el_env = getenv("CPU_TEST_ELIDE");
    if (el_env && el_env[0])
        predecode_set_elide(atoi(el_env));
    ctx->cpu = cpu_init(model);
    if (!ctx->cpu) {
        memory_map_delete(ctx->memory);
        test_set_active_context(NULL);
        free(ctx);
        return NULL;
    }

    // No framebuffer in CPU-only mode
    ctx->framebuffer = NULL;

    return ctx;
}

// Destroy the CPU test context
void test_harness_destroy(test_context_t *ctx) {
    if (!ctx)
        return;

    // Clear active context if it points to us
    if (test_get_active_context() == ctx) {
        test_set_active_context(NULL);
    }

    // Destroy in reverse order of creation
    if (ctx->cpu) {
        cpu_delete(ctx->cpu);
    }
    if (ctx->memory) {
        memory_map_delete(ctx->memory);
    }

    free(ctx);
}
