// SPDX-License-Identifier: MIT
// Copyright (c) pappadf
// The MC68000's PC is a 32-bit register; only its address bus drops
// A24-A31 (MC68000 User's Manual, programming model; MAME's microcoded
// 68000 and the single-step tests generated from it end JSR/JMP at 32-bit
// PCs).  Code entered through a pointer whose high byte is a tag (a Mac
// Memory Manager master pointer with its lock bit set, $80xxxxxx) runs at
// the bus address, but the PC, PC-relative effective addresses and the
// return addresses it pushes keep the tag.  Software relies on that: a
// routine that LEAs a label of its own into an address register and hands
// it back gets a tagged (negative) value, and the caller tells it from a
// plain pointer by its sign.  The emulator used to mask the PC to 24 bits
// on every instruction, so such a value came back untagged and positive.

#include "cpu.h"
#include "cpu_internal.h"
#include "harness.h"
#include "memory.h"
#include "predecode.h"
#include "test_assert.h"

#include <stdint.h>
#include <stdio.h>

#define CALLER  0x1000u
#define ROUTINE 0x2000u
#define TAG     0x80000000u
#define STACK   0x3000u

static void put16(uint8_t *ram, uint32_t a, uint16_t v) {
    ram[a] = (uint8_t)(v >> 8);
    ram[a + 1] = (uint8_t)v;
}

static uint32_t get32(const uint8_t *ram, uint32_t a) {
    return (uint32_t)ram[a] << 24 | (uint32_t)ram[a + 1] << 16 | (uint32_t)ram[a + 2] << 8 | ram[a + 3];
}

// JSR (A3) with A3 tagged; at the routine: LEA d16(PC),A4; BSR.S; NOP.
static cpu_t *setup(uint8_t **ram_out) {
    cpu_t *cpu = test_get_cpu(test_get_active_context());
    memory_map_t *mem = test_get_memory(test_get_active_context());
    uint8_t *ram = ram_native_pointer(mem, 0);
    cpu->cpu_model = CPU_MODEL_68000;
    put16(ram, CALLER, 0x4E93); // JSR (A3)
    put16(ram, CALLER + 2, 0x4E71); // NOP
    put16(ram, ROUTINE, 0x49FA); // LEA $000E(PC),A4  -> ROUTINE+2+$E
    put16(ram, ROUTINE + 2, 0x000E);
    put16(ram, ROUTINE + 4, 0x6102); // BSR.S ROUTINE+8   (pushes ROUTINE+6)
    put16(ram, ROUTINE + 6, 0x4E71); // NOP
    put16(ram, ROUTINE + 8, 0x4E71); // NOP
    put16(ram, ROUTINE + 10, 0x4E71); // NOP
    cpu->supervisor = 1;
    cpu->halted = 0;
    cpu->a[3] = TAG | ROUTINE;
    cpu->a[7] = STACK;
    cpu->pc = CALLER;
    *ram_out = ram;
    return cpu;
}

static void check(cpu_t *cpu, const uint8_t *ram) {
    // JSR's own return address: the caller's PC, untagged
    ASSERT_EQ_INT((int)get32(ram, STACK - 4), (int)(CALLER + 2));
    // the PC-relative LEA keeps the tag
    ASSERT_EQ_INT((int)cpu->a[4], (int)(TAG | (ROUTINE + 2 + 0x0E)));
    // BSR pushes a tagged return address
    ASSERT_EQ_INT((int)get32(ram, STACK - 8), (int)(TAG | (ROUTINE + 6)));
    // and the PC itself is still tagged after the NOP that follows
    ASSERT_EQ_INT((int)cpu->pc, (int)(TAG | (ROUTINE + 10)));
}

// One instruction per sprint (the switch core's prologue between each)
TEST(tagged_pc_survives_single_steps) {
    uint8_t *ram;
    cpu_t *cpu = setup(&ram);
    for (int i = 0; i < 4; i++) {
        uint32_t one = 1;
        cpu_run_sprint(cpu, &one);
    }
    check(cpu, ram);
}

// All four in one sprint (the predecoded tier and its page relookup)
TEST(tagged_pc_survives_one_sprint) {
    uint8_t *ram;
    cpu_t *cpu = setup(&ram);
    uint32_t n = 4;
    cpu_run_sprint(cpu, &n);
    check(cpu, ram);
}

int main(void) {
    test_context_t *ctx = test_harness_init();
    if (!ctx) {
        fprintf(stderr, "Failed to initialize test harness\n");
        return 1;
    }
    predecode_set_thrash_ratio(0);
    RUN(tagged_pc_survives_single_steps);
    RUN(tagged_pc_survives_one_sprint);
    test_harness_destroy(ctx);
    return 0;
}
