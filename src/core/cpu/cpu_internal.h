// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// cpu_internal.h
// CPU struct definition and shared helper functions for decoder instantiation.
// Included by cpu.c (lifecycle), the four decoders (cpu_68000.c,
// cpu_68020.c, cpu_68030.c, cpu_68040.c), the FPU and the sprint/predecode
// headers. All helpers are static inline to ensure inlining within each
// translation unit.

#ifndef CPU_INTERNAL_H
#define CPU_INTERNAL_H

#include "cpu.h"
#include "cpu_ea.h"
#include "debug.h"
#include "memory.h"
#include "mmu.h"
#include "scheduler.h"

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// 68K exception vector offsets from VBR (vector number x 4; MC68030UM Table
// 8-1, MC68040UM Table 8-1).  The FPU's own vectors are FPVEC_* in fpu.c.
#define M68K_VEC_BUS        0x008u // 2: bus error / access fault
#define M68K_VEC_ADDR       0x00Cu // 3: address error
#define M68K_VEC_ILLEGAL    0x010u // 4: illegal instruction (also BKPT)
#define M68K_VEC_ZERODIV    0x014u // 5: integer divide by zero
#define M68K_VEC_CHK        0x018u // 6: CHK, CHK2
#define M68K_VEC_TRAPV      0x01Cu // 7: TRAPV, TRAPcc, cpTRAPcc
#define M68K_VEC_PRIV       0x020u // 8: privilege violation
#define M68K_VEC_TRACE      0x024u // 9: trace
#define M68K_VEC_LINEA      0x028u // 10: line 1010 emulator
#define M68K_VEC_LINEF      0x02Cu // 11: line 1111 emulator
#define M68K_VEC_FORMAT     0x038u // 14: format error
#define M68K_VEC_SPURIOUS   0x060u // 24: spurious interrupt; autovectors 1-7 follow
#define M68K_VEC_TRAP0      0x080u // 32: TRAP #0; TRAP #n follow
#define M68K_VEC_MMU_CONFIG 0x0E0u // 56: MMU configuration error
#define M68K_VEC_MMU_ILLOP  0x0E4u // 57: MC68851 illegal operation (PTEST/PLOAD with TC.E clear)
#define M68K_VEC_MMU_ACCESS 0x0E8u // 58: MC68851 access-level violation (PVALID)

// 68K model predicates.  A decoder translation unit that only ever runs one
// model folds them to constants: the 68000, 68020 and 040 cores.  The 030
// unit (whose reset half also serves the 68000 and the 68020) and the shared
// units (cpu.c, fpu.c) compare the model, relying on
// 68000 < 68020 < 68030 < 68040.
#if defined(CPU_DECODER_IS_68040)
#define CPU_IS_020PLUS(cpu) 1
#define CPU_IS_68040(cpu)   1
#elif defined(CPU_DECODER_IS_68020)
#define CPU_IS_020PLUS(cpu) 1
#define CPU_IS_68040(cpu)   0
#elif defined(CPU_DECODER_IS_68000)
#define CPU_IS_020PLUS(cpu) 0
#define CPU_IS_68040(cpu)   0
#else
#define CPU_IS_020PLUS(cpu) ((cpu)->cpu_model >= CPU_MODEL_68020)
#define CPU_IS_68040(cpu)   ((cpu)->cpu_model >= CPU_MODEL_68040)
#endif

// CPU internal state
struct cpu {

    uint32_t pc;

    uint32_t d[8];
    uint32_t a[8];

    uint32_t ssp;
    uint32_t usp;

    // status register.  The five CCR flags follow one convention: 0 = clear,
    // any non-zero value = set (UPDATE_N stores the operand's sign bit in
    // place, not 1), so test them for truth, never compare them with 1.
    // Z is the exception -- every writer stores exactly 0 or 1.
    uint32_t trace;
    uint32_t supervisor;
    uint32_t interrupt_mask;
    uint32_t extend;
    uint32_t negative;
    uint32_t zero;
    uint32_t carry;
    uint32_t overflow;

    // Interrupt priority level (from PAL to CPU)
    uint32_t ipl;
    // Level 7 is edge-sensitive: the 68000 family takes it once each time
    // the request rises to 7 from a lower level, whatever the mask.  Set by
    // cpu_set_ipl on that rising transition, consumed when the level-7
    // exception is taken.
    uint32_t nmi_edge;

    // CPU model (CPU_MODEL_68000 / 68020 / 68030 / 68040)
    int cpu_model;

    // CPU halted (double bus error on 68030, double bus fault on 68000).
    // On real hardware, the CPU asserts the HALT pin and stops executing.
    // The machine's GLU/PAL detects HALT and asserts RESET.
    uint32_t halted;

    // CPU stopped by the STOP instruction: it has loaded SR and suspended
    // instruction fetch until an interrupt of level > the mask arrives (or a
    // reset).  The scheduler fast-forwards to the next event instead of
    // executing instructions while this is set.  Cleared when an interrupt is
    // taken (cpu_check_interrupt) or on reset.
    uint32_t stopped;

    // A power-on's reset not yet taken: set by the CPU's power_on, which
    // fetches nothing, and taken when the CPU next runs (cpu_take_reset):
    // the CPU half of a reset, the vector fetch from $0/$4 included, against
    // the machine as power-on and the /RESET net left it.  Saved, so a
    // checkpoint taken before the first instruction resumes the same way.
    uint32_t reset_pending;

    // Last bus error PC: used to detect double bus error (same instruction
    // faulting twice = format $B retry failed).  On real 68030, RTE from a
    // bus error retries the faulting instruction; if the retry faults, the
    // CPU halts.  We detect this by comparing the faulting PC.
    uint32_t last_bus_error_pc;

    // 68030-specific control registers (zero/unused on 68000)
    uint32_t vbr; // Vector Base Register
    uint32_t cacr; // Cache Control Register
    uint32_t caar; // Cache Address Register
    uint32_t sfc; // Source Function Code
    uint32_t dfc; // Destination Function Code
    uint32_t msp; // Master Stack Pointer (M=1 supervisor stack)
    uint32_t m; // M bit: 0=ISP active, 1=MSP active (supervisor only)
    uint32_t instruction_pc; // address of current instruction (for Format $2 frames)
    uint16_t ir; // instruction register: opcode of the last successfully-fetched
                 // instruction.  On a code-fetch bus error the faulting fetch does
                 // NOT overwrite it, so it holds the control-transfer op (JMP/JSR/
                 // RTS/...) that branched into the absent page — the MC68000 group-0
                 // frame's instruction-register word, which the Lisa OS BUS_ERR
                 // handler reads to classify a recoverable demand-segment fault.
    uint32_t ir_pc; // address of the instruction whose opcode is in `ir` (latched
                    // alongside it).  When a control transfer prefetches its target
                    // into an absent segment, the faulting fetch keeps `ir`/`ir_pc`
                    // pointing at the *transfer instruction*, not the target — needed
                    // to build the group-0 frame for the one case the Lisa OS recovers
                    // by RE-EXECUTING the instruction (RTS: it backs USP up 4 and the
                    // PC by 2, so the saved PC must point at the RTS, not the target).

    // 68030 deferred bus error: set by memory slow paths, checked after each instruction
    uint32_t bus_error_pending; // 0=none, 1=pending
    uint32_t bus_error_address; // faulting logical address
    uint32_t bus_error_rw; // 1=read, 0=write

    // 68030-specific: MMU state pointer (NULL for 68000)
    void *mmu;

    // 68030-specific: FPU state pointer (NULL for 68000 or if no FPU)
    void *fpu;

    // Object-tree binding — lifetime tied to cpu_init / cpu_delete.
    // The cpu_object is overwritten when the checkpoint read above
    // copies the entire struct; cpu_init replants the real pointer
    // after reading.
    struct object *cpu_object;
    struct object *fpu_object;
    struct object *mmu_object;
};

// Read the condition code register from CPU flags
static inline uint8_t read_ccr(cpu_t *restrict cpu) {
    uint8_t ccr = 0;

    if (cpu->extend)
        ccr |= 1 << 4;
    if (cpu->negative)
        ccr |= 1 << 3;
    if (cpu->zero)
        ccr |= 1 << 2;
    if (cpu->overflow)
        ccr |= 1 << 1;
    if (cpu->carry)
        ccr |= 1;

    return ccr;
}

// Update condition code register flags from 16-bit value
static inline void write_ccr(cpu_t *restrict cpu, uint16_t ccr) {
    cpu->extend = ccr >> 4 & 1;
    cpu->negative = ccr >> 3 & 1;
    cpu->zero = ccr >> 2 & 1;
    cpu->overflow = ccr >> 1 & 1;
    cpu->carry = ccr & 1;
}

// Fetch a 16-bit word from PC, optionally advancing PC
static inline uint16_t fetch_16(cpu_t *restrict cpu, bool increment) {
    uint16_t w = memory_read_uint16(cpu->pc);
    if (increment)
        cpu->pc += 2;
    return w;
}

// Fetch a 32-bit long word from PC, optionally advancing PC
static inline uint32_t fetch_32(cpu_t *restrict cpu, bool increment) {
    uint32_t l = memory_read_uint32(cpu->pc);
    if (increment)
        cpu->pc += 4;
    return l;
}

// Helper: extract and sign-extend index register value for indexed modes
static inline uint32_t ea_index_value(cpu_t *restrict cpu, uint16_t ext_word) {
    uint32_t v = (ext_word & 0x8000) ? cpu->a[(ext_word >> 12) & 7] : cpu->d[(ext_word >> 12) & 7];
    if ((ext_word & 0x0800) == 0) // word-sized index
        v = (int32_t)(int16_t)v; // sign extend
    // Apply scale factor (68020+): bits 10-9 encode shift count 0-3.  The
    // shift is deliberately unsigned: scaling the two's-complement index
    // modulo 2^32 is exactly the hardware's address arithmetic, with no
    // signed-overflow question for a large negative index.
    if (CPU_IS_020PLUS(cpu)) {
        int scale = (ext_word >> 9) & 3;
        v <<= scale;
    }
    return v;
}

// 68020+ full extension word EA calculation (bit 8 = 1)
static __attribute__((noinline)) uint32_t calculate_ea_full(cpu_t *restrict cpu, uint16_t ext, uint32_t base_reg,
                                                            bool increment) {
    // The extension word (ext) was already fetched by the caller via fetch_16(cpu, increment).
    // With increment=true, cpu->pc now points past the ext word (correct for BD/OD reads).
    // With increment=false, cpu->pc still points AT the ext word (not yet advanced).
    // Use a local 'pos' to sequence through BD and OD bytes correctly in both cases.
    //
    // A fault on a BD/OD fetch or the indirect read does not abort here: in
    // the deferred-bus-error model the instruction always completes and the
    // epilogue raises the fault.  Committing the full instruction length is
    // what that needs -- Format $A (skip) resumes at cpu->pc, and Format $B
    // (retry) restarts from cpu->instruction_pc regardless of cpu->pc.
    uint32_t pos = cpu->pc;
    if (!increment)
        pos += 2; // skip the ext word we already read without advancing cpu->pc
    // Base register suppressed? (bit 7)
    uint32_t base = (ext & 0x0080) ? 0 : base_reg;
    // Index suppressed? (bit 6)
    uint32_t index = (ext & 0x0040) ? 0 : ea_index_value(cpu, ext);
    // Base displacement size (bits 5-4): 00=reserved, 01=null, 10=word, 11=long
    int32_t bd = 0;
    int bd_size = (ext >> 4) & 3;
    if (bd_size == 2) {
        bd = (int32_t)(int16_t)memory_read_uint16(pos);
        pos += 2;
    } else if (bd_size == 3) {
        bd = (int32_t)memory_read_uint32(pos);
        pos += 4;
    }
    // I/IS (bits 2-0 + bit 6): determine indirect mode
    int iis = ext & 7;
    uint32_t result;
    if ((ext & 0x0040) == 0 && iis == 0) {
        // No memory indirect: (bd,An,Xn)
        result = base + index + (uint32_t)bd;
    } else if (ext & 0x0040) {
        // Index suppressed: memory indirect without index
        uint32_t intermediate = base + (uint32_t)bd;
        if (iis >= 1 && iis <= 3) {
            // Memory indirect: ([bd,An])
            intermediate = memory_read_uint32(intermediate);
        }
        // Outer displacement
        int32_t od = 0;
        if (iis == 2) {
            od = (int32_t)(int16_t)memory_read_uint16(pos);
            pos += 2;
        } else if (iis == 3) {
            od = (int32_t)memory_read_uint32(pos);
            pos += 4;
        }
        result = intermediate + (uint32_t)od;
    } else {
        // Index not suppressed
        if (iis >= 1 && iis <= 3) {
            // Pre-indexed: ([bd,An,Xn],od)
            uint32_t inner_addr = base + index + (uint32_t)bd;
            uint32_t intermediate = memory_read_uint32(inner_addr);
            int32_t od = 0;
            if (iis == 2) {
                od = (int32_t)(int16_t)memory_read_uint16(pos);
                pos += 2;
            } else if (iis == 3) {
                od = (int32_t)memory_read_uint32(pos);
                pos += 4;
            }
            result = intermediate + (uint32_t)od;
        } else if (iis >= 5 && iis <= 7) {
            // Post-indexed: ([bd,An],Xn,od)
            uint32_t intermediate = memory_read_uint32(base + (uint32_t)bd);
            int32_t od = 0;
            if (iis == 6) {
                od = (int32_t)(int16_t)memory_read_uint16(pos);
                pos += 2;
            } else if (iis == 7) {
                od = (int32_t)memory_read_uint32(pos);
                pos += 4;
            }
            result = intermediate + index + (uint32_t)od;
        } else {
            // iis=4 (reserved): treat as no-memory-indirect.  MC68030UM lists
            // the encoding as reserved without defining what the CPU does with
            // it, so we keep the harmless reading rather than invent an
            // exception; the disassembler shows it as <illegal>.
            result = base + index + (uint32_t)bd;
        }
    }
    // Commit the new PC only if the caller wants increment
    if (increment)
        cpu->pc = pos;
    return result;
}

// Cold tail of calculate_ea: the less-frequent EA modes (indexed/extension,
// absolute, PC-relative, immediate).  Kept out of line so the force-inlined
// hot switch below stays small at each of the decoder's several hundred call
// sites (full inlining of every mode measured flat: the saved call overhead
// was paid back in I-cache pressure — the -O3 lesson in miniature).
static __attribute__((noinline)) uint32_t calculate_ea_slow(cpu_t *restrict cpu, int size, int mode, int reg,
                                                            bool increment) {
    switch (mode) {
    case 6: // (d8,An,Xn) or 68020+ full extension word
    {
        uint16_t ext = fetch_16(cpu, increment);
        if ((ext & 0x0100) && CPU_IS_020PLUS(cpu)) {
            // Full extension word (bit 8 = 1): 68020+ complex addressing
            return calculate_ea_full(cpu, ext, cpu->a[reg], increment);
        }
        // Brief extension word: (d8,An,Xn) with optional scale on 68020+
        int32_t disp = (int32_t)(int8_t)(ext & 0xFF);
        return cpu->a[reg] + disp + ea_index_value(cpu, ext);
    }
    case 7:
        switch (reg) {
        case 0: // (xxx).W
            return (uint32_t)(int32_t)(int16_t)fetch_16(cpu, increment);
        case 1: // (xxx).L
            return fetch_32(cpu, increment);
        case 2: // (d16,PC)
        {
            uint32_t pc = cpu->pc;
            int16_t disp = fetch_16(cpu, increment);
            return pc + (int32_t)disp;
        }
        case 3: // (d8,PC,Xn) or 68020+ full extension word
        {
            uint32_t pc = cpu->pc;
            uint16_t ext = fetch_16(cpu, increment);
            if ((ext & 0x0100) && CPU_IS_020PLUS(cpu)) {
                // Full extension word (bit 8 = 1): 68020+ PC-relative complex addressing
                return calculate_ea_full(cpu, ext, pc, increment);
            }
            // Brief extension word: (d8,PC,Xn) with optional scale on 68020+
            int32_t disp = (int32_t)(int8_t)(ext & 0xFF);
            return pc + disp + ea_index_value(cpu, ext);
        }
        case 4: // immediate (#<data>)
        {
            uint32_t ea = (size == 1) ? cpu->pc + 1 : cpu->pc;
            if (increment)
                cpu->pc += (size == 1) ? 2 : size;
            return ea;
        }
        default:
            // Invalid EA mode 7 register (5-7): cannot occur in valid code
            return 0;
        }
    default:
        break;
    }
    // Modes 0/1 (register direct) have no address; the read/write helpers
    // dispatch them before getting here, and a caller that computes an
    // address directly must validate the mode first.  One that does not lands
    // its access at the top of the address space rather than on the vector
    // table at 0, which is why this is not the mode-7 default's 0.
    return (uint32_t)-1;
}

// Calculate the effective address for an operand based on mode and register.
// `size` is the operand size in bytes: it sets the (An)+/-(An) step and the
// immediate length -- 1/2/4 for integer ops, 8 for PMOVE's 64-bit root
// pointers, 12 for FPU extended -- and only size 1 gets the A7 byte-to-word
// adjustment.  Callers validate mode/reg first (VALID_EA); an invalid
// encoding yields a fixed dummy address (see calculate_ea_slow) rather than
// a check here.
// Force-inlined hot switch covering the frequent register-indirect modes
// (An)/(An)+/-(An)/(d16,An); everything else takes the out-of-line cold tail
// above.  Out-of-line entirely, these helpers measured ~11% of gameplay
// runtime in call overhead.
static inline __attribute__((always_inline)) uint32_t calculate_ea(cpu_t *restrict cpu, int size, int mode, int reg,
                                                                   bool increment) {
    switch (mode) {
    case 2: // (An)
        return cpu->a[reg];
    case 3: // (An)+
    {
        uint32_t ea = cpu->a[reg];
        if (increment)
            cpu->a[reg] += (reg == 7 && size == 1) ? 2 : size; // stack byte adjust
        return ea;
    }
    case 4: // -(An)
    {
        uint32_t ea = cpu->a[reg] - ((reg == 7 && size == 1) ? 2 : size);
        if (increment)
            cpu->a[reg] = ea;
        return ea;
    }
    case 5: // (d16,An)
    {
        int16_t disp = fetch_16(cpu, increment);
        return cpu->a[reg] + (int32_t)disp;
    }
    default:
        return calculate_ea_slow(cpu, size, mode, reg, increment);
    }
}

// === Operand data accesses ==================================================
// The 68000 takes an address error (group-0, vector 3) for a word or long
// operand access at an odd address.  Its core raises that here like a
// deferred data bus error — first fault of the instruction wins, the sprint
// ends after the instruction, exception_bus_error builds the frame — so the
// switch core and the predecoded executor share one delivery path.  The
// access itself is suppressed (a read yields 0).  The 68020+ cores map these
// straight to the accessors: they handle misalignment in hardware.
// Only the 68000 core's own translation unit compiles the check
// unconditionally; the shared units (fpu.c, cpu.c) test the model, since the
// same helpers serve every core there.
// Set by the raisers of the exceptions of an instruction that was not
// executed (illegal, line A, line F, privilege violation, FPU pre-instruction):
// such an instruction is not traced.  Cleared at the start of a traced sprint
// (cpu_sprint.h, which explains the rule).
extern bool g_trace_cancel;
extern bool g_trace_armed; // this sprint's instruction began with T1 set (cpu_sprint.h)
extern uint32_t g_m68k_fault_regs[16]; // the 68000 register file at an address error
extern uint8_t g_m68k_fault_ccr;
#if defined(CPU_DECODER_IS_68030)
#define cpu_dread16(cpu, addr)     memory_read_uint16(addr)
#define cpu_dread32(cpu, addr)     memory_read_uint32(addr)
#define cpu_dwrite16(cpu, addr, x) memory_write_uint16(addr, x)
#define cpu_dwrite32(cpu, addr, x) memory_write_uint32(addr, x)
#else
#ifdef CPU_DECODER_IS_68000
#define CPU_IS_68000(cpu) 1
#else
#define CPU_IS_68000(cpu) ((cpu)->cpu_model == CPU_MODEL_68000)
#endif
// The register file and CCR as they stood at the fault: the instruction
// stops there on hardware, but our op bodies run on (the suppressed read
// yields 0), so delivery restores this snapshot and discards what the body
// did after the fault — including the bus-error rollbacks, which are
// 68030 retry semantics, not the 68000's.
static inline void m68k_raise_address_error(cpu_t *restrict cpu, uint32_t addr, bool rw, uint32_t fc) {
    g_bus_error_pending = true;
    g_bus_error_is_address = true;
    g_bus_error_address = addr; // the full 32-bit access address, as the frame reports it
    g_bus_error_rw = rw;
    g_bus_error_fc = fc;
    memcpy(g_m68k_fault_regs, cpu->d, sizeof g_m68k_fault_regs); // d[8] then a[8]
    g_m68k_fault_ccr = read_ccr(cpu);
    memory_end_sprint(g_bus_error_instr_ptr); // end the sprint after this instruction
}
static inline bool m68k_address_error(cpu_t *restrict cpu, uint32_t addr, bool rw) {
    if (__builtin_expect(!CPU_IS_68000(cpu), 0))
        return false;
    // Once an address error is pending the instruction has stopped: its
    // later accesses (a store after a faulting read, the second operand of
    // SUBX/CMPM) must not reach memory either.
    if (__builtin_expect(g_bus_error_is_address, 0))
        return true;
    if (__builtin_expect(!(addr & 1u), 1))
        return false;
    if (!g_bus_error_pending)
        m68k_raise_address_error(cpu, addr, rw, cpu->supervisor ? 5u : 1u);
    return true;
}
// An instruction fetch at an odd PC (a control transfer to an odd address):
// the frame carries the opcode that transferred (cpu->ir) and PC + 2, as
// for the Lisa's fetch bus errors; the instruction at PC never starts.
static inline void m68k_fetch_address_error(cpu_t *restrict cpu) {
    cpu->instruction_pc = cpu->pc;
    if (!g_bus_error_pending)
        m68k_raise_address_error(cpu, cpu->pc, true, cpu->supervisor ? 6u : 2u);
    cpu->pc += 2;
}
static inline uint16_t cpu_dread16(cpu_t *restrict cpu, uint32_t addr) {
    return m68k_address_error(cpu, addr, true) ? 0 : memory_read_uint16(addr);
}
static inline uint32_t cpu_dread32(cpu_t *restrict cpu, uint32_t addr) {
    return m68k_address_error(cpu, addr, true) ? 0 : memory_read_uint32(addr);
}
static inline void cpu_dwrite16(cpu_t *restrict cpu, uint32_t addr, uint16_t x) {
    if (!m68k_address_error(cpu, addr, false))
        memory_write_uint16(addr, x);
}
static inline void cpu_dwrite32(cpu_t *restrict cpu, uint32_t addr, uint32_t x) {
    if (!m68k_address_error(cpu, addr, false))
        memory_write_uint32(addr, x);
}
#endif

// Read an 8-bit value from the effective address specified in the opcode.
// The read_ea_* helpers trust the caller's VALID_EA check (an unvalidated
// mode would read a dummy address); validating again here would put a
// second test on every operand read of the hot path.
static inline __attribute__((always_inline)) uint8_t read_ea_8(cpu_t *restrict cpu, uint16_t opcode, bool increment) {
    uint16_t mode = opcode >> 3 & 7;
    uint16_t reg = opcode & 7;

    if (mode == 0)
        return cpu->d[opcode & 7];
    else if (mode == 1)
        return cpu->a[opcode & 7];
    else
        return memory_read_uint8(calculate_ea(cpu, 1, mode, reg, increment));
}

// Read a 16-bit value from the effective address specified in the opcode
static inline __attribute__((always_inline)) uint16_t read_ea_16(cpu_t *restrict cpu, uint16_t opcode, bool increment) {
    uint16_t mode = opcode >> 3 & 7;
    uint16_t reg = opcode & 7;

    if (mode == 0)
        return cpu->d[opcode & 7];
    else if (mode == 1)
        return cpu->a[opcode & 7];
    else
        return cpu_dread16(cpu, calculate_ea(cpu, 2, mode, reg, increment));
}

// Read a 32-bit value from the effective address specified in the opcode
static inline __attribute__((always_inline)) uint32_t read_ea_32(cpu_t *restrict cpu, uint16_t opcode, bool increment) {
    uint16_t mode = opcode >> 3 & 7;
    uint16_t reg = opcode & 7;

    if (mode == 0)
        return cpu->d[opcode & 7];
    else if (mode == 1)
        return cpu->a[opcode & 7];
    else
        return cpu_dread32(cpu, calculate_ea(cpu, 4, mode, reg, increment));
}

// Write an 8-bit value to the effective address specified by mode and register
// Write EA helpers must leave An unchanged if the memory write faults, so
// the Format $B RTE retry re-executes with the original (An)+ / -(An) base.
// MC68030UM §8 specifies that on retry all instruction-visible state is
// restored to pre-instruction values.  Our calculate_ea pre-increments /
// pre-decrements An for modes 3/4; we snapshot An on entry and roll it back
// in the slow path if the write faults.  See also movem_from_register.
static inline __attribute__((always_inline)) void write_ea_8(cpu_t *restrict cpu, uint16_t mode, uint16_t reg,
                                                             uint8_t value) {
    if (mode == 0)
        cpu->d[reg] = (cpu->d[reg] & 0xFFFFFF00) | value;
    else if (mode == 1)
        cpu->a[reg] = (cpu->a[reg] & 0xFFFFFF00) | value;
    else {
        uint32_t saved_an = (mode == 3 || mode == 4) ? cpu->a[reg] : 0;
        uint32_t ea = calculate_ea(cpu, 1, mode, reg, true);
        // Extension-word fetch fault: abort before the data cycle. Real
        // hardware bus-errors on the prefetch and never runs the write;
        // the Format $B retry re-executes the whole instruction.
        if (__builtin_expect(g_bus_error_pending, 0)) {
            if (mode == 3 || mode == 4)
                cpu->a[reg] = saved_an;
            return;
        }
        memory_write_uint8(ea, value);
        if (__builtin_expect(g_bus_error_pending, 0) && (mode == 3 || mode == 4))
            cpu->a[reg] = saved_an;
    }
}

// Write a 16-bit value to the effective address specified by mode and register
static inline __attribute__((always_inline)) void write_ea_16(cpu_t *restrict cpu, uint16_t mode, uint16_t reg,
                                                              uint16_t value) {
    if (mode == 0)
        cpu->d[reg] = (cpu->d[reg] & 0xFFFF0000) | value;
    else if (mode == 1)
        cpu->a[reg] = (cpu->a[reg] & 0xFFFF0000) | value;
    else {
        uint32_t saved_an = (mode == 3 || mode == 4) ? cpu->a[reg] : 0;
        uint32_t ea = calculate_ea(cpu, 2, mode, reg, true);
        // Extension-word fetch fault: abort before the data cycle (see write_ea_8).
        if (__builtin_expect(g_bus_error_pending, 0)) {
            if (mode == 3 || mode == 4)
                cpu->a[reg] = saved_an;
            return;
        }
        cpu_dwrite16(cpu, ea, value);
        if (__builtin_expect(g_bus_error_pending, 0) && (mode == 3 || mode == 4))
            cpu->a[reg] = saved_an;
    }
}

// Write a 32-bit value to the effective address specified by mode and register
static inline __attribute__((always_inline)) void write_ea_32(cpu_t *restrict cpu, uint16_t mode, uint16_t reg,
                                                              uint32_t value) {
    if (mode == 0)
        cpu->d[reg] = value;
    else if (mode == 1)
        cpu->a[reg] = value;
    else {
        uint32_t saved_an = (mode == 3 || mode == 4) ? cpu->a[reg] : 0;
        uint32_t ea = calculate_ea(cpu, 4, mode, reg, true);
        // Extension-word fetch fault: abort before the data cycle (see write_ea_8).
        if (__builtin_expect(g_bus_error_pending, 0)) {
            if (mode == 3 || mode == 4)
                cpu->a[reg] = saved_an;
            return;
        }
        cpu_dwrite32(cpu, ea, value);
        if (__builtin_expect(g_bus_error_pending, 0) && (mode == 3 || mode == 4))
            cpu->a[reg] = saved_an;
    }
}

// The MOVEM transfers, shared by the switch core (movem_to_register /
// movem_from_register below) and the predecoded executor's MOVEM cases,
// which pass the mask and the resolved address.  Mask bit i is register i of
// the register file D0-D7 then A0-A7 (contiguous in cpu_t: d[8] then a[8]);
// the loops visit only the set bits (__builtin_ctz), lowest register first,
// which is the transfer order.

// The register file as one array of 16: a[] follows d[] in cpu_t.
#define MOVEM_REG(cpu, i) (*(uint32_t *)((uint8_t *)(cpu) + offsetof(cpu_t, d) + 4u * (unsigned)(i)))
_Static_assert(offsetof(cpu_t, a) == offsetof(cpu_t, d) + 32, "MOVEM_REG: d[8] and a[8] must be contiguous");

// Load the `mask` registers from *ea on, staged so a mid-instruction bus
// error leaves every register untouched (real hardware restarts MOVEM from
// scratch via RTE format $B).  True with *ea past the last operand when
// every load succeeded and the registers are written; false on a fault.
static inline bool movem_load(cpu_t *restrict cpu, unsigned mask, uint32_t *ea, int bits) {
    uint32_t staged[16];
    uint32_t addr = *ea;
    for (unsigned m = mask; m; m &= m - 1) {
        unsigned i = (unsigned)__builtin_ctz(m);
        uint32_t v = bits == 16 ? (uint32_t)(int32_t)(int16_t)cpu_dread16(cpu, addr) : cpu_dread32(cpu, addr);
        addr += (uint32_t)bits >> 3;
        if (g_bus_error_pending)
            return false;
        staged[i] = v;
    }
    // Every transfer succeeded (a fault returned above): commit them all
    for (unsigned m = mask; m; m &= m - 1) {
        unsigned i = (unsigned)__builtin_ctz(m);
        MOVEM_REG(cpu, i) = staged[i];
    }
    *ea = addr;
    return true;
}

// Store the `mask` registers from ea on (a control mode), stopping at the
// first fault.
static inline void movem_store(cpu_t *restrict cpu, unsigned mask, uint32_t ea, int bits) {
    for (unsigned m = mask; m; m &= m - 1) {
        unsigned i = (unsigned)__builtin_ctz(m);
        if (bits == 16)
            cpu_dwrite16(cpu, ea, (uint16_t)MOVEM_REG(cpu, i));
        else
            cpu_dwrite32(cpu, ea, MOVEM_REG(cpu, i));
        ea += (uint32_t)bits >> 3;
        if (g_bus_error_pending)
            return;
    }
}

// Store the `mask` registers to -(An), An = A`an`: the mask is reversed (bit
// i selects A(7-i), bit 8+i D(7-i)) and An moves only once every store has
// succeeded, so the retry finds the original An.  The 68020 and later store
// An - size when An is the base register and in the list; the 68000 stores
// the initial An.
static inline void movem_store_predec(cpu_t *restrict cpu, unsigned mask, int an, int bits) {
    uint32_t step = (uint32_t)bits >> 3;
    uint32_t addr = cpu->a[an];
    for (unsigned m = mask & 0xFFu; m; m &= m - 1) {
        int r = 7 - __builtin_ctz(m); // bit i selects A(7-i)
        addr -= step;
        uint32_t val = cpu->a[r];
        if (CPU_IS_020PLUS(cpu) && r == an)
            val -= step;
        if (bits == 16)
            cpu_dwrite16(cpu, addr, (uint16_t)val);
        else
            cpu_dwrite32(cpu, addr, val);
        if (g_bus_error_pending)
            return; // leave cpu->a[an] unchanged so RTE-retry sees the original An
    }
    for (unsigned m = mask >> 8; m; m &= m - 1) {
        int r = 7 - __builtin_ctz(m); // bit 8+i selects D(7-i)
        addr -= step;
        if (bits == 16)
            cpu_dwrite16(cpu, addr, (uint16_t)cpu->d[r]);
        else
            cpu_dwrite32(cpu, addr, cpu->d[r]);
        if (g_bus_error_pending)
            return;
    }
    // An empty mask leaves addr == An, so this store is a harmless no-op
    cpu->a[an] = addr;
}

// Execute MOVEM instruction: load multiple registers from memory.
//
// If any access faults, `g_bus_error_pending` is set by the memory slow path
// and the instruction will be retried via exception_bus_error_retry (Format $B
// frame).  The retry re-executes from scratch, so we must abort cleanly and
// leave the architectural state (Dn/An, including An for post-increment mode)
// unchanged — otherwise the retry restarts with already-incremented registers.
//
// The caller has validated the EA (control modes or (An)+, never -(An)); the
// helper does not re-check it.
static inline void movem_to_register(cpu_t *restrict cpu, uint16_t opcode, int bits) {
    uint16_t register_mask = fetch_16(cpu, true);
    if (__builtin_expect(g_bus_error_pending, 0))
        return; // opcode-fetch fault: bail before touching memory or registers
    // calculate_ea bumps An by 4 in (An)+ mode; the success path overwrites it
    // with the final address below, but a fault return must put it back.
    uint32_t saved_an = cpu->a[opcode & 7];
    uint32_t ea = calculate_ea(cpu, 4, opcode >> 3 & 7, opcode & 7, true);
    if (!movem_load(cpu, register_mask, &ea, bits)) {
        cpu->a[opcode & 7] = saved_an;
        return;
    }

    // Postincrement mode writes the incremented address back, and it does so
    // even when the base register is ALSO in the transfer list -- the loaded
    // value is discarded.  M68000PRM MOVEM: "When the instruction has completed,
    // the incremented address register contains the address of the last operand
    // loaded plus the operand length.  If the addressing register is also
    // loaded from memory, the memory value is ignored and the register is
    // written with the postincremented effective address."
    //
    // That paragraph is on the family-wide page, so unlike the predecrement
    // store side -- where movem_store_predec gates the base-in-list case on
    // the 68020 and later, because the 68000 and 68020+ genuinely differ
    // there -- this side needs NO model gate.  The asymmetry with the
    // neighbouring function is correct, not an oversight; it was simply
    // undocumented, which is what made it read as one.
    if ((opcode & 0x38) == 0x18)
        cpu->a[opcode & 7] = ea;
}

// Same retry-safety concern as movem_to_register: on a mid-instruction bus
// error the predecrement base register must keep its original value
// (movem_store_predec).
static inline void movem_from_register(cpu_t *restrict cpu, uint16_t opcode, int bits) {
    uint16_t register_mask = fetch_16(cpu, true);
    if (__builtin_expect(g_bus_error_pending, 0))
        return; // opcode-fetch fault: bail before touching memory or registers
    if ((opcode & 0x38) == 0x20) { // predecrement mode: -(An)
        movem_store_predec(cpu, register_mask, opcode & 7, bits);
        return;
    }
    uint32_t ea = calculate_ea(cpu, 4, opcode >> 3 & 7, opcode & 7, true);
    // The address word's own fetch may fault (the mask is the last word of the
    // page): no store may run, or the first register lands at the address the
    // fill value makes and the retry never repairs it.  movem_store tests only
    // after its first store.
    if (__builtin_expect(g_bus_error_pending, 0))
        return;
    movem_store(cpu, register_mask, ea, bits);
}

// ABCD: add decimal with extend (based on research at https://gendev.spritesmind.net/forum/viewtopic.php?t=1964)
static inline uint8_t abcd(cpu_t *restrict cpu, uint8_t xx, uint8_t yy) {
    uint8_t ss = xx + yy + !!cpu->extend;
    uint8_t dc = ((ss + 0x66) ^ ss) >> 1;
    uint8_t bc = (xx & yy) | ((xx | yy) & ~ss);
    uint8_t corr = (bc | dc) & 0x88;
    uint8_t rr = ss + corr - (corr >> 2);
    // V is "undefined" per PRM; 68030+ clears it, 68000 computes from result (Spritesmind formula)
    cpu->overflow = CPU_IS_020PLUS(cpu) ? 0 : (~ss & rr & 0x80) >> 7;
    cpu->extend = cpu->carry = ((bc | (ss & ~rr)) & 0x80) >> 7;
    cpu->negative = rr >> 7;
    // Z is sticky across a multi-precision chain: cleared by any non-zero
    // byte, never set.  A logical AND, so it holds for any truthy Z value.
    cpu->zero = cpu->zero && rr == 0;
    return rr;
}

// SBCD: subtract decimal with extend (based on research at https://gendev.spritesmind.net/forum/viewtopic.php?t=1964)
static inline uint8_t sbcd(cpu_t *restrict cpu, uint8_t xx, uint8_t yy) {
    uint8_t dd = xx - yy - !!cpu->extend;
    uint8_t bc = ((~xx & yy) | ((~xx | yy) & dd)) & 0x88;
    uint8_t rr = dd - bc + (bc >> 2);
    // V is "undefined" per PRM; 68030+ clears it, 68000 computes from result (Spritesmind formula)
    cpu->overflow = CPU_IS_020PLUS(cpu) ? 0 : (dd & ~rr & 0x80) >> 7;
    cpu->extend = cpu->carry = ((bc | (~dd & rr)) & 0x80) >> 7;
    cpu->negative = rr >> 7;
    // Sticky Z, as in abcd
    cpu->zero = cpu->zero && rr == 0;
    return rr;
}

// Test CPU condition codes (M68000PRM table 3-19)
static inline __attribute__((always_inline)) bool conditional_test(cpu_t *restrict cpu, uint8_t test) {
    assert(test < 16);

    switch (test) {
    case 0x0:
        return true;
    case 0x1:
        return false;
    case 0x2:
        return !cpu->carry && !cpu->zero;
    case 0x3:
        return cpu->carry || cpu->zero;
    case 0x4:
        return !cpu->carry;
    case 0x5:
        return cpu->carry;
    case 0x6:
        return !cpu->zero;
    case 0x7:
        return cpu->zero;
    case 0x8:
        return !cpu->overflow;
    case 0x9:
        return cpu->overflow;
    case 0xA:
        return !cpu->negative;
    case 0xB:
        return cpu->negative;
    case 0xC: // GE
        return (cpu->negative && cpu->overflow) || (!cpu->negative && !cpu->overflow);
    case 0xD: // LT
        return (cpu->negative && !cpu->overflow) || (!cpu->negative && cpu->overflow);
    case 0xE: // GT
        return (cpu->negative && cpu->overflow && !cpu->zero) || (!cpu->negative && !cpu->overflow && !cpu->zero);
    case 0xF: // LE
        return cpu->zero || (cpu->negative && !cpu->overflow) || (!cpu->negative && cpu->overflow);
    default:
        // assert(test < 16) above pins the contract; reaching the default
        // means a caller violated it. Return false defensively rather than
        // hitting an unreachable warning.
        return false;
    }
}

// Point the active SoA tables at the supervisor or the user view of memory.
// The one place the active view follows SR.S: write_sr (every SR write,
// including RTE) and enter_exception_supervisor call it on a mode change, and
// the decoders re-derive it from cpu->supervisor where state may have moved
// outside those paths (sprint entry, after delivering a deferred bus error).
static inline void cpu_select_soa(bool supervisor) {
    g_active_read = supervisor ? g_supervisor_read : g_user_read;
    g_active_write = supervisor ? g_supervisor_write : g_user_write;
}

// Enter supervisor mode for exception processing.  The frame goes on the
// active supervisor stack (MC68030UM 8.1): from user mode, save A7 to USP and
// load the stack SR.M selects (MSP with M set on the 68020+, the interrupt
// stack otherwise), set S, and repoint the active SoA so the frame push and
// vector fetch walk the supervisor MMU view; in supervisor mode A7 already is
// that stack.  M is left as it is: only an interrupt clears it, after its
// frame (exception_interrupt).  The way back is write_sr, which RTE goes
// through.
static inline void enter_exception_supervisor(cpu_t *restrict cpu) {
    if (!cpu->supervisor) {
        cpu->usp = cpu->a[7];
        cpu->a[7] = (cpu->m && CPU_IS_020PLUS(cpu)) ? cpu->msp : cpu->ssp;
        cpu->supervisor = 1;
        cpu_select_soa(true);
    }
}

// Raise a CPU exception by pushing state and loading exception vector.
// On the 68020+ the frame is Format `format` ($0, or $2/$3, which add the
// instruction address); exception() below picks it from the vector: 5
// (divide by zero), 6 (CHK/CHK2), 7 (TRAPV/TRAPcc) and 9 (trace) take $2,
// all others $0.  Uses VBR on the 68020+.
//
// Neither the frame push nor the vector fetch is checked for a fault here
// (a VBR or SSP pointing at unmapped memory).  Such a fault leaves
// g_bus_error_pending set like any other access and is delivered through the
// deferred-bus-error path as an ordinary bus error.  Only the bus-error entry
// points (exception_bus_error_retry and exception_bus_error) treat a fault
// during their own frame push or vector fetch as the double fault that halts
// the CPU (M68000PRM / MC68030UM: a bus error while processing a bus error,
// address error or reset).
static inline void exception_format(cpu_t *restrict cpu, uint32_t vector, uint32_t pc, uint16_t sr, int format) {
    // A 68000 address error is pending: the instruction stopped at the
    // faulting access, so whatever it would have raised after it (CHK, a
    // divide by zero from the suppressed operand, TRAPV) never happens.
    if (__builtin_expect(g_bus_error_is_address, 0))
        return;
    // Trace all exceptions (bus errors have their own dedicated path with richer info;
    // this records generic exceptions — illegal instruction, privilege violation,
    // trace, TRAPs, FPU, interrupts, etc. — that otherwise go untracked).
    if (vector != M68K_VEC_BUS)
        exc_trace_record(vector, cpu->instruction_pc, pc, 0, 0, cpu->vbr, sr, 0, 0);
    enter_exception_supervisor(cpu);

    if (CPU_IS_020PLUS(cpu)) {
        if (format == 2 || format == 3) {
            // Format $2/$3: push instruction address (4 bytes) before format word
            cpu->a[7] -= 4;
            memory_write_uint32(cpu->a[7], cpu->instruction_pc);
        }

        // Format/vector word with format code in upper nibble
        cpu->a[7] -= 2;
        memory_write_uint16(cpu->a[7], (uint16_t)((format << 12) | (vector & 0x0FFF)));
        cpu->a[7] -= 4;
        memory_write_uint32(cpu->a[7], pc);
        cpu->a[7] -= 2;
        memory_write_uint16(cpu->a[7], sr);
        cpu->pc = memory_read_uint32(cpu->vbr + vector);
        // Exception processing clears T1/T0 per M68000 PRM
        cpu->trace = 0;
    } else {
        // 68000 frame: PC then SR (6 bytes, no format word)
        cpu->a[7] -= 4;
        memory_write_uint32(cpu->a[7], pc);
        cpu->a[7] -= 2;
        memory_write_uint16(cpu->a[7], sr);
        cpu->pc = memory_read_uint32(vector);
        cpu->trace = 0;
    }
}

// exception_format with the format the vector implies.  The coprocessor
// interface's post-instruction exceptions (an MC68851's configuration error,
// for one) choose Format $2 themselves through exception_format.
static inline void exception(cpu_t *restrict cpu, uint32_t vector, uint32_t pc, uint16_t sr) {
    int format = 0;
    if (CPU_IS_020PLUS(cpu)) {
        // Determine frame format from exception vector number
        uint32_t vec_num = vector / 4;
        // Vectors 5,6,7,9 and FPU exceptions (48-54) use Format $2 on 68020+.
        // On the 68040, FP post-instruction exceptions use Format $3 instead —
        // same 6-word size, but the extra long is the effective address.  Our
        // synchronous FPU model has no pending mid-instruction EA, so the
        // instruction address stands in for it (documented divergence).
        if (vec_num == 5 || vec_num == 6 || vec_num == 7 || vec_num == 9 || (vec_num >= 48 && vec_num <= 54)) {
            format = 2;
            if (CPU_IS_68040(cpu) && vec_num >= 48 && vec_num <= 54)
                format = 3;
        }
    }
    exception_format(cpu, vector, pc, sr, format);
}

// Take an interrupt (68000-68040).  The format $0 frame goes on the active
// supervisor stack like any exception's.  On the 68020+ with SR.M set that is
// the master stack, and the processor then clears M and pushes a format $1
// throwaway frame on the interrupt stack: the same PC and vector, and the
// same SR with S set (MC68030UM 8.1.9).  RTE of the throwaway frame pops it
// and continues with the frame on the stack its SR selects.
static inline void exception_interrupt(cpu_t *restrict cpu, uint32_t vector, uint32_t pc, uint16_t sr) {
    exception_format(cpu, vector, pc, sr, 0);
    if (__builtin_expect(CPU_IS_020PLUS(cpu) && cpu->m, 0)) {
        cpu->msp = cpu->a[7];
        cpu->a[7] = cpu->ssp;
        cpu->m = 0;
        cpu->a[7] -= 2;
        memory_write_uint16(cpu->a[7], (uint16_t)((1u << 12) | (vector & 0x0FFF)));
        cpu->a[7] -= 4;
        memory_write_uint32(cpu->a[7], pc);
        cpu->a[7] -= 2;
        memory_write_uint16(cpu->a[7], (uint16_t)(sr | 0x2000));
    }
}

// Push the MC68040 format $7 access-error frame (30 words, MC68040UM §8.4.4).
// Our memory model completes or aborts each access atomically, so there is
// never a pending writeback to expose: WB1S/WB2S/WB3S are pushed invalid
// (V=0) and a handler that fixes the fault has nothing to complete — its RTE
// simply resumes at the stacked PC.  SSW carries ATC (MMU descriptor fault vs
// bus timeout), the read/write direction, and the transfer-modifier field
// (the FC the access was issued with, same source as the $B frame's SSW).
static inline void push_access_error_frame_040(cpu_t *restrict cpu, uint32_t saved_pc, uint16_t saved_sr,
                                               uint32_t fault_addr, uint32_t rw, uint16_t fc, bool atc) {
    cpu->a[7] -= 60;
    uint32_t frame = cpu->a[7];
    for (int i = 0; i < 60; i += 4)
        memory_write_uint32(frame + i, 0);
    memory_write_uint16(frame + 0x00, saved_sr);
    memory_write_uint32(frame + 0x02, saved_pc);
    memory_write_uint16(frame + 0x06, 0x7008); // format $7, vector 2 (access error)
    memory_write_uint32(frame + 0x08, fault_addr); // effective address
    uint16_t ssw = (uint16_t)((atc ? (1u << 10) : 0) | ((rw ? 1u : 0) << 8) | (fc & 7u));
    memory_write_uint16(frame + 0x0C, ssw);
    memory_write_uint32(frame + 0x14, fault_addr); // fault address
}

// Size of the MC68030 Format $B (long bus cycle fault) frame: 46 words.
#define FRAME_B_BYTES 92

// Push the MC68000 group-0 bus-error frame: 7 words = 14 bytes.  The 68000
// has no format word; its frame is { status word, access address,
// instruction register, SR, PC }.  The Lisa OS's segment-fault / BUS_ERR
// handler reads the access address (+$2) to locate the faulting segment to
// demand-load and the saved SR (+$8) to tell a user fault (recoverable
// segment swap-in) from a system fault (fatal e_hardsyscode).  Pushing the
// 68030 Format-$B frame instead made that handler read the SR from the wrong
// offset → it mis-classified the user-mode installer-segment fault as
// e_hardsyscode and never loaded the segment, and the 92-byte frame
// overflowed the 14-byte-expecting supervisor stack.
// An address error (addr_err) clears I/N: it is not an instruction fetch fault.
static inline void push_group0_frame_68000(cpu_t *restrict cpu, uint32_t saved_pc, uint16_t saved_sr,
                                           uint32_t fault_addr, uint32_t rw, uint16_t fc, bool addr_err) {
    uint16_t ssw0 = (uint16_t)(((rw ? 1 : 0) << 4) | ((addr_err ? 0 : 1) << 3) | fc); // R/W, I/N, FC
    cpu->a[7] -= 14;
    uint32_t f0 = cpu->a[7];
    memory_write_uint16(f0 + 0x00, ssw0);
    memory_write_uint32(f0 + 0x02, fault_addr);
    memory_write_uint16(f0 + 0x06, cpu->ir); // instruction register (faulting/branching opcode)
    memory_write_uint16(f0 + 0x08, saved_sr);
    memory_write_uint32(f0 + 0x0A, saved_pc);
}

// Push the MC68030 Format $B (long bus cycle fault) frame.  We model none of
// the internal pipeline state, so every field we do not set is pushed as zero
// -- written once each rather than zeroing the whole frame and overwriting.
//
// SSW: FC comes from g_bus_error_fc (set by the slow path when raising the
// fault) so the frame reflects the FC the access was actually issued with —
// vital for MOVES from kernel mode with DFC=1 (A/UX copyin/copyout): the
// kernel's page-fault arbiter uses SSW[2:0] to decide whether the fault was
// against the user or kernel address space.  Bit 8 is DF (data fault), bit 6
// RW (1 = read), bits 5:4 SIZE.  SIZE is always reported as byte (01): the
// memory layer does not record the width of the faulting access, so a
// handler that decodes SIZE sees byte for every fault.
static inline void push_bus_fault_frame_b(cpu_t *restrict cpu, uint32_t saved_pc, uint16_t saved_sr,
                                          uint32_t fault_addr, uint32_t rw, uint16_t fc) {
    uint16_t ssw = (uint16_t)((1 << 8) | ((rw ? 1 : 0) << 6) | (0x01 << 4) | fc);
    cpu->a[7] -= FRAME_B_BYTES;
    uint32_t frame = cpu->a[7];
    memory_write_uint16(frame + 0x00, saved_sr);
    memory_write_uint32(frame + 0x02, saved_pc);
    memory_write_uint16(frame + 0x06, 0xB008); // format $B, vector 2 (bus error)
    memory_write_uint16(frame + 0x08, 0); // internal register
    memory_write_uint16(frame + 0x0A, ssw);
    memory_write_uint32(frame + 0x0C, 0); // instruction pipe stages C and B
    memory_write_uint32(frame + 0x10, fault_addr); // data cycle fault address
    for (uint32_t off = 0x14; off < FRAME_B_BYTES; off += 4)
        memory_write_uint32(frame + off, 0); // buffers and internal registers
}

// Halt on a double bus error: a fault while pushing a bus-error frame or
// fetching its vector.  Records the event (kind 1 = frame push, 2 = vector
// fetch) and ends the sprint; the next sprint's prologue performs the reset.
static inline void bus_error_double_fault(cpu_t *restrict cpu, uint32_t faulting_pc, uint32_t saved_pc,
                                          uint32_t fault_addr, uint32_t rw, uint16_t saved_sr, uint16_t format,
                                          int kind) {
    cpu->halted = 1;
    g_bus_error_pending = false;
    memory_end_sprint(g_bus_error_instr_ptr);
    exc_trace_record(M68K_VEC_BUS, faulting_pc, saved_pc, fault_addr, rw, cpu->vbr, saved_sr, format, kind);
}

// Bus error with retry semantics for MMU-enabled OS kernels (A/UX).
// Saves faulting PC (instruction_pc) so the handler's RTE restarts the
// instruction after mapping the page.  The instruction has already completed
// with garbage data, but the restarted execution overwrites all results.
// Detects double bus error if the frame push or vector read faults.
static __attribute__((noinline, cold)) void exception_bus_error_retry(cpu_t *restrict cpu, uint32_t fault_addr,
                                                                      uint32_t rw) {
    uint32_t faulting_pc = cpu->instruction_pc;
    // The retry restarts the instruction, so it must find the registers as
    // they were when the instruction began.  On hardware the 68030 suspends
    // the instruction at the fault and continues the bus cycle after RTE
    // (Linux's bus_error030 relies on that), and the 68040 restarts one whose
    // results were never written.  Here the op body has run on with a garbage
    // operand (all ones), so put back what it overwrote, from the copy taken
    // when the fault latched (memory.c):
    //   - every data register: an effective address never changes one, so
    //     the copy holds the pre-instruction value (A/UX 1.1's stdio retried
    //     MOVE.L $4019E4(,D0.L*4),D0 with D0 = $FFFFFFFF, the fill value);
    //   - the destination of MOVEA/ADDA/SUBA, which ld.so and libc read in
    //     their own effective address or sum (SUBA.L 32(A5),A0 left A0 one
    //     off; MOVEA.L (0,A0,D2.L*4),A0 retried from A0 = $FFFFFFFF).
    //   - an address register the instruction stepped or moved before the
    //     faulting access, recognised by its value in the copy against the
    //     faulting address and the access width:
    //       the <ea> operand's (An)+ (An = addr + size) or -(An) (An = addr)
    //       on a data read;
    //       RTS/RTD's pop (SP = addr; the op went on to SP += 4 and jumped to
    //       the fill value, which the decoders never execute: the fault ends
    //       the sprint before the next instruction);
    //       RTR's two pops (the CCR word at SP = addr, or the PC long at
    //       SP = addr - 2; the retried RTR rewrites the CCR);
    //       LINK's push (SP = addr + 4 after the push's own rollback; the op
    //       then set An = SP and added the displacement);
    //       UNLK's pop (An = addr, read before SP moves; the op then set
    //       SP = An + 4 and loaded An with the fill value).
    // All of it is done here, on the cold path, so the decoders run these
    // instructions with no "did the access fault" test: one after every
    // operand read cost them 1-3 % of their host instructions (the bench
    // gate's metric A).  The write_ea_* helpers still roll back their own
    // destination step.
    if (g_bus_fault_regs_valid) {
        g_bus_fault_regs_valid = false;
        const uint32_t *snap = g_bus_fault_regs; // d[8] then a[8], at the fault
        memcpy(cpu->d, snap, 8 * sizeof(uint32_t));
        uint16_t op = memory_debug_read_uint16(faulting_pc);
        unsigned an = (op >> 9) & 7u;
        bool movea = (op & 0xE1C0u) == 0x2040u; // 0010/0011 rrr 001 <ea>: MOVEA.L / MOVEA.W
        bool adda_suba = (op & 0xB0C0u) == 0x90C0u; // 1101/1001 rrr s11 <ea>
        if (movea || adda_suba)
            cpu->a[an] = snap[8 + an];
        unsigned r = op & 7u;
        if (op == 0x4E75u || op == 0x4E74u) { // RTS / RTD
            if (snap[15] == fault_addr)
                cpu->a[7] = fault_addr;
        } else if (op == 0x4E77u) { // RTR: CCR word, then PC long
            if (snap[15] == fault_addr)
                cpu->a[7] = g_bus_fault_size == 4 ? fault_addr - 2 : fault_addr;
        } else if ((op & 0xFFF8u) == 0x4E58u) { // UNLK An
            if (r != 7 && snap[8 + r] == fault_addr) {
                cpu->a[r] = fault_addr;
                cpu->a[7] = snap[15];
            }
        } else if ((op & 0xFFF8u) == 0x4E50u || (op & 0xFFF8u) == 0x4808u) { // LINK.W / LINK.L An
            if (snap[15] == fault_addr + 4) {
                cpu->a[r] = snap[8 + r];
                cpu->a[7] = fault_addr + 4;
            }
        } else if (rw && fault_addr - faulting_pc >= 22u) { // a data read through <ea>'s (An)+ / -(An)
            unsigned mode = (op >> 3) & 7u;
            uint32_t step = (g_bus_fault_size == 1 && r == 7) ? 2 : g_bus_fault_size;
            if (mode == 3 && snap[8 + r] - fault_addr == step)
                cpu->a[r] = fault_addr;
            else if (mode == 4 && snap[8 + r] == fault_addr)
                cpu->a[r] = fault_addr + step;
        }
    }
    uint16_t saved_sr = cpu_get_sr(cpu);
    uint32_t saved_pc = faulting_pc; // retry: RTE restarts the instruction

    enter_exception_supervisor(cpu);
    uint16_t fc = (uint16_t)(g_bus_error_fc & 0x7);

    // Frame per model: 68000 group-0, 68040 format $7, 68030 format $B.  The
    // 040 frame has retry semantics here (saved_pc = faulting instruction;
    // the handler fixes the mapping and its RTE restarts the instruction).
    uint16_t format;
    if (cpu->cpu_model == CPU_MODEL_68000) {
        format = 0;
        push_group0_frame_68000(cpu, saved_pc, saved_sr, fault_addr, rw, fc, false);
    } else if (CPU_IS_68040(cpu)) {
        format = 0x7;
        push_access_error_frame_040(cpu, saved_pc, saved_sr, fault_addr, rw, fc, g_bus_error_is_pmmu);
    } else {
        format = 0xB;
        push_bus_fault_frame_b(cpu, saved_pc, saved_sr, fault_addr, rw, fc);
    }
    if (g_bus_error_pending) {
        bus_error_double_fault(cpu, faulting_pc, saved_pc, fault_addr, rw, saved_sr, format, 1);
        return;
    }
    cpu->pc = memory_read_uint32(cpu->vbr + M68K_VEC_BUS);
    if (g_bus_error_pending) {
        bus_error_double_fault(cpu, faulting_pc, saved_pc, fault_addr, rw, saved_sr, format, 2);
        return;
    }
    cpu->trace = 0;
    // (Retry: saved_pc == faulting_pc always, so the 68000 path's same-PC
    // tracking reset in exception_bus_error never applies here.)
    exc_trace_record(M68K_VEC_BUS, faulting_pc, saved_pc, fault_addr, rw, cpu->vbr, saved_sr, format, 0);
}

// Raise a bus error with skip semantics (68030 Format $B frame, 68040 format
// $7, 68000 group-0).  Called when a deferred bus error is detected after
// instruction completion, so `saved_pc` normally points past the faulting
// instruction and the handler's RTE skips it; f_trap passes the faulting
// instruction itself for an instruction-fetch fault.
static __attribute__((noinline, cold)) void exception_bus_error(cpu_t *restrict cpu, uint32_t fault_addr, uint32_t rw,
                                                                uint32_t saved_pc) {
    // Double bus error detection: on the real 68030, RTE from a bus error
    // (format $B) retries the faulting instruction.  If the retry faults at
    // the same PC, the CPU halts (MC68030UM §8.3.3).  We detect this by
    // comparing the faulting PC with the last bus error's saved PC.
    // For Format $A (skip) bus errors we clear last_bus_error_pc at the
    // end of the handler if saved_pc != faulting_pc — so same-PC halt
    // only triggers on instruction-fetch faults (saved_pc == faulting_pc
    // via f_trap), where a tight fetch loop genuinely makes no progress.
    // A data fault at that PC is progress: the fetch came good, and the
    // instruction then ran (the Lisa Office System maps in a code segment, and
    // the routine's first instruction probes the stack for more room).
    // The faulting instruction's address (before PC was advanced by the decoder)
    uint32_t faulting_pc = cpu->instruction_pc;
    // A 68000 address error (cpu_68000.c) is not a bus timeout: vector 3,
    // I/N clear in the special status word, and no same-PC halt heuristic --
    // its handler may legitimately retry the instruction.
    bool addr_err = g_bus_error_is_address;
    g_bus_error_is_address = false;
    g_bus_fault_regs_valid = false; // skip semantics: nothing restarts, the copy is moot
    if (addr_err) {
        // Back to the state at the fault (see m68k_raise_address_error).
        memcpy(cpu->d, g_m68k_fault_regs, sizeof g_m68k_fault_regs);
        write_ccr(cpu, g_m68k_fault_ccr);
    }
    if (!addr_err && saved_pc == faulting_pc && cpu->last_bus_error_pc != 0 && cpu->last_bus_error_pc == faulting_pc) {
        cpu->last_bus_error_pc = 0;
        bus_error_double_fault(cpu, faulting_pc, saved_pc, fault_addr, rw, cpu_get_sr(cpu), 0xB, 1);
        return;
    }
    if (!addr_err)
        cpu->last_bus_error_pc = faulting_pc;

    uint16_t saved_sr = cpu_get_sr(cpu);

    enter_exception_supervisor(cpu);
    uint16_t fc = (uint16_t)(g_bus_error_fc & 0x7);

    if (cpu->cpu_model == CPU_MODEL_68000) {
        uint32_t vec = addr_err ? M68K_VEC_ADDR : M68K_VEC_BUS;
        push_group0_frame_68000(cpu, saved_pc, saved_sr, fault_addr, rw, fc, addr_err);
        if (g_bus_error_pending) {
            bus_error_double_fault(cpu, faulting_pc, saved_pc, fault_addr, rw, saved_sr, 0, 1);
            return;
        }
        cpu->pc = memory_read_uint32(cpu->vbr + vec);
        if (g_bus_error_pending) {
            bus_error_double_fault(cpu, faulting_pc, saved_pc, fault_addr, rw, saved_sr, 0, 2);
            return;
        }
        cpu->trace = 0;
        if (saved_pc != faulting_pc)
            cpu->last_bus_error_pc = 0;
        exc_trace_record(vec, faulting_pc, saved_pc, fault_addr, rw, cpu->vbr, saved_sr, 0, 0);
        return;
    }

    // MC68040 access error: format $7 frame with skip semantics (saved_pc =
    // next instruction; the deferred fault is delivered after the faulting
    // instruction completed, matching the $B path below).
    uint16_t format;
    if (CPU_IS_68040(cpu)) {
        format = 0x7;
        push_access_error_frame_040(cpu, saved_pc, saved_sr, fault_addr, rw, fc, g_bus_error_is_pmmu);
    } else {
        format = 0xB;
        push_bus_fault_frame_b(cpu, saved_pc, saved_sr, fault_addr, rw, fc);
    }
    // A fault while stacking the frame or fetching the vector is a double
    // fault: the processor halts (MC68030UM 8.3, MC68040UM 8.4), as on the
    // 68000 path above.
    if (g_bus_error_pending) {
        bus_error_double_fault(cpu, faulting_pc, saved_pc, fault_addr, rw, saved_sr, format, 1);
        return;
    }

    cpu->pc = memory_read_uint32(cpu->vbr + M68K_VEC_BUS);
    if (g_bus_error_pending) {
        bus_error_double_fault(cpu, faulting_pc, saved_pc, fault_addr, rw, saved_sr, format, 2);
        return;
    }
    cpu->trace = 0;

    // Clear last_bus_error_pc for "skip" scenarios (normal data bus errors where
    // saved_pc = next instruction).  Keep it for "retry" scenarios (f_trap
    // converted instruction fetch bus errors where saved_pc = faulting address).
    // This prevents false double-bus-error detection when the same instruction
    // causes bus errors in a loop (e.g., ROM RAM sizing probes).
    if (saved_pc != faulting_pc)
        cpu->last_bus_error_pc = 0;

    exc_trace_record(M68K_VEC_BUS, faulting_pc, saved_pc, fault_addr, rw, cpu->vbr, saved_sr, format, 0);
}

// MC68020/68030/68040: an instruction prefetch from an odd address (a control
// transfer to an odd target) takes the address error exception, vector 3,
// before the instruction at that address starts (MC68030UM 8.1.3, MC68040UM
// 8.2.2).  Called from the decoders' per-instruction prologue and from the
// predecoded executor's generic step, which every odd PC reaches (no block
// covers an odd address), so the predecoded hot path pays nothing.
//   - 68040: a format $2 frame holding the PC of the instruction that caused
//     it and the referenced address with bit 0 cleared (MC68040UM 8.4.2).
//   - 68020/68030: the bus fault frame (format $B) with vector 3 and the odd
//     address as the fault address.  Its SSW reports no data cycle to rerun:
//     an address error is repaired in software, not by a rerun.
// "The instruction that caused it" is the one that transferred control, which
// cpu->instruction_pc still holds here.  The odd instruction is not executed,
// so it is not traced.  An odd handler address would fault again during the
// exception's own processing: a double fault, so the CPU halts.
static __attribute__((noinline, cold, unused)) void m68k_odd_pc_address_error(cpu_t *restrict cpu) {
    uint32_t odd = cpu->pc;
    uint32_t prev = cpu->instruction_pc;
    uint16_t sr = cpu_get_sr(cpu);
    g_trace_cancel = true;
    if (CPU_IS_68040(cpu)) {
        cpu->instruction_pc = odd & ~1u; // the format $2 frame's address field
        exception_format(cpu, M68K_VEC_ADDR, prev, sr, 2);
        cpu->instruction_pc = prev;
    } else {
        uint16_t fc = cpu->supervisor ? 6u : 2u; // program space
        exc_trace_record(M68K_VEC_ADDR, prev, prev, odd, 1, cpu->vbr, sr, 0xB, 0);
        enter_exception_supervisor(cpu);
        push_bus_fault_frame_b(cpu, prev, sr, odd, 1, fc);
        memory_write_uint16(cpu->a[7] + 0x06, 0xB000 | M68K_VEC_ADDR); // format $B, vector 3
        memory_write_uint16(cpu->a[7] + 0x0A, fc); // SSW: no data fault, no stage fault to rerun
        cpu->pc = memory_read_uint32(cpu->vbr + M68K_VEC_ADDR);
        cpu->trace = 0;
    }
    if (cpu->pc & 1u) {
        cpu->halted = 1; // double fault: the next sprint resets
        memory_end_sprint(g_bus_error_instr_ptr);
    }
}

// Check if a pending interrupt should be serviced.  Level 7 is non-maskable on
// the 68000 family (taken even when the interrupt mask is 7) — the Lisa's
// parity-error NMI relies on this — but it is also edge-sensitive: it is taken
// once per rise to level 7 (nmi_edge), not again at every boundary while the
// request stays at 7.  A level-7 handler that runs with the line still high
// (it clears the source part-way through, as MacTest Pro's Quadra YANCC
// error-interrupt test does) must not be re-entered.  Levels 1-6 are gated by
// the mask as usual.  Called at sprint boundaries and from write_sr; almost
// always false.
static inline void cpu_check_interrupt(cpu_t *restrict cpu) {
    if (__builtin_expect(cpu->ipl > cpu->interrupt_mask || (cpu->ipl == 7 && cpu->nmi_edge), 0)) {
        uint16_t sr = cpu_get_sr(cpu);
        cpu->stopped = 0; // an interrupt resumes a STOP-halted CPU
        if (cpu->ipl == 7)
            cpu->nmi_edge = 0;
        cpu->interrupt_mask = cpu->ipl;
        exception_interrupt(cpu, M68K_VEC_SPURIOUS + 4 * cpu->ipl, cpu->pc, sr); // vector includes VBR on 68030
    }
}

// Update full status register including supervisor mode, M bit, and interrupt mask.
// On 68030/68040, handles ISP/MSP switching when M bit changes and updates SoA
// active pointers.
// The same-PC retry latch (last_bus_error_pc, see exception_bus_error) is
// cleared once the CPU runs a user-mode instruction at a PC other than the
// latched one: a retry that faults again at the same PC is a true double
// fault, but a different process faulting later at the same VA (two execs of
// A/UX's /etc/init, both with crt0 at $148) is not.  Supervisor instructions
// between the fault and the RTE retry never clear it.  Instead of testing that on every instruction, it is decided
// where user mode can begin: at sprint entry, and in write_sr -- the one seam
// that leaves supervisor mode -- after the interrupt check, given the PC of
// the next instruction.  A return to the latched PC is the RTE retry: the
// sprint is cut to that one instruction, so the next sprint entry decides
// again once it has run (or a repeat fault at the same PC has halted).
static inline void m68k_bus_error_latch_settle(cpu_t *restrict cpu, uint32_t *instructions) {
    if (cpu->supervisor || g_bus_error_pending)
        return;
    uint32_t pc = CPU_IS_020PLUS(cpu) ? cpu->pc : (cpu->pc & 0x00FFFFFFu);
    if (pc != cpu->last_bus_error_pc)
        cpu->last_bus_error_pc = 0;
    else if (instructions && *instructions > 1) {
        g_sprint_io.unrun_slots += *instructions - 1; // the rest of the plan is not run
        *instructions = 1;
    }
}

// The three stack pointers. The active one lives in A7 and its register
// holds a stale copy until the next mode change (write_sr, exception entry);
// the other two live in their registers. USP is active in user mode, ISP
// (cpu->ssp) in supervisor mode with M = 0, MSP with M = 1. Every reader
// and writer of a stack pointer by name (MOVEC, the debugger) goes through
// these two, so none of them sees or writes the stale copy.
typedef enum { CPU_SP_USP, CPU_SP_ISP, CPU_SP_MSP } cpu_sp_t;

static inline bool cpu_sp_is_active(const cpu_t *cpu, cpu_sp_t which) {
    if (which == CPU_SP_USP)
        return !cpu->supervisor;
    return cpu->supervisor && (which == CPU_SP_MSP) == (cpu->m != 0);
}

static inline uint32_t cpu_sp_read(const cpu_t *cpu, cpu_sp_t which) {
    if (cpu_sp_is_active(cpu, which))
        return cpu->a[7];
    return which == CPU_SP_USP ? cpu->usp : which == CPU_SP_MSP ? cpu->msp : cpu->ssp;
}

static inline void cpu_sp_write(cpu_t *cpu, cpu_sp_t which, uint32_t val) {
    if (cpu_sp_is_active(cpu, which))
        cpu->a[7] = val;
    else if (which == CPU_SP_USP)
        cpu->usp = val;
    else if (which == CPU_SP_MSP)
        cpu->msp = val;
    else
        cpu->ssp = val;
}

// The state half of an SR write: the stack switch the S and M bits imply, the
// trace bits, the SoA view, the mask and the CCR.  write_sr adds what follows
// an SR write at an instruction boundary; RTE of a throwaway frame uses this
// half alone, since it pops another frame before the instruction ends.
static inline void write_sr_state(cpu_t *restrict cpu, uint16_t sr) {
    bool new_s = (sr >> 13) & 1;

    if (CPU_IS_020PLUS(cpu)) {
        bool old_s = cpu->supervisor;
        bool new_m = (sr >> 12) & 1;
        if (cpu->supervisor) {
            // Save current A7 to the active supervisor stack register
            if (cpu->m)
                cpu->msp = cpu->a[7];
            else
                cpu->ssp = cpu->a[7];
            if (new_s) {
                // Staying in supervisor: load the newly-selected stack
                if (new_m)
                    cpu->a[7] = cpu->msp;
                else
                    cpu->a[7] = cpu->ssp;
            } else {
                cpu->a[7] = cpu->usp; // leaving supervisor
            }
        } else if (new_s) {
            cpu->usp = cpu->a[7]; // save USP
            if (new_m)
                cpu->a[7] = cpu->msp;
            else
                cpu->a[7] = cpu->ssp;
        }
        cpu->m = new_m;
        // T1 in bit 1, T0 in bit 0.  Documented divergence: T0 (trace on change
        // of flow, MC68030UM 8.1.7) is stored so SR reads back what was written,
        // but nothing acts on it -- every trace decision tests T1 (bit 1) only,
        // so T0-only mode never traces.  Implementing it needs a flow-change
        // hook in every branch/jump/return/SR-write op.
        cpu->trace = ((sr >> 14) & 3);
        // Switch SoA active pointers when supervisor bit changes
        if ((bool)new_s != old_s) {
            cpu_select_soa(new_s);
            // On supervisor→user, snapshot the CRP that the kernel just
            // loaded for the about-to-run user process.  A/UX swaps CRP
            // per context switch, so this pins the most recently
            // scheduled user process (typically the foreground MAE app)
            // for `set-mouse --aux` to translate Toolbox globals into.
            // This is the only place to do it: the CPU can leave supervisor
            // mode only through an SR write (RTE, MOVE/ANDI/EORI to SR),
            // and exception entry only ever goes the other way.
            if (!new_s && g_mmu)
                g_mmu->last_user_crp = g_mmu->crp;
        }
    } else {
        // 68000: no M bit, no T0
        bool old_s = cpu->supervisor;
        if (new_s && !cpu->supervisor) {
            cpu->usp = cpu->a[7];
            cpu->a[7] = cpu->ssp;
        } else if (!new_s && cpu->supervisor) {
            cpu->ssp = cpu->a[7];
            cpu->a[7] = cpu->usp;
        }
        // T1 in bit 1, matching the 030 encoding above.  M68000PRM 1.3.2: below
        // the 68030 "only one trace mode [is] supported, where T0 is always
        // zero", so the single bit these models have IS T1.  Storing it in bit 0
        // made cpu->trace mean two different things by model, and left every
        // `cpu->trace & 2` test silently false on the 68000.
        cpu->trace = ((sr >> 15) & 1) << 1;
        // Repoint the SoA active tables on a supervisor-bit change (e.g. RTE back
        // to user, or MOVE/ANDI to SR).  The Lisa segment MMU keys the active
        // translation context off whether g_active_read is the supervisor table
        // (supervisor mode forces context 0) or the user table (use the latched
        // process context).  The 68030 path switches these above.  Without the
        // switch, user code resumed after an RTE keeps running through the
        // supervisor view — forced to context 0 — and a process's private code
        // segment (mapped only in its own domain) faults forever (e.g.
        // SYSTEM.SHELL's segment 24).  For machines with no MMU the two
        // tables hold identical entries, so this is a no-op there.
        if ((bool)new_s != old_s)
            cpu_select_soa(new_s);
    }

    cpu->supervisor = new_s;
    cpu->interrupt_mask = (sr >> 8) & 7;
    write_ccr(cpu, sr);
}

// Write SR (every SR write: MOVE/ANDI/EORI/ORI to SR, STOP, RTE): the state
// change, then the trace arming, a newly unmasked interrupt and the bus-error
// latch.
static inline void write_sr(cpu_t *restrict cpu, uint16_t sr) {
    write_sr_state(cpu, sr);
    // Arm tracing at the right instruction.  The decoders sample T1
    // once per SPRINT, so an instruction that SETS T1 mid-sprint would not
    // start tracing until the next sprint -- potentially thousands of
    // instructions later.  Ending the sprint here makes the next one sample T1
    // at its top and trace exactly the instruction that follows, which is what
    // MC68030UM 8.1.7 requires: "the state of these bits when an instruction
    // begins execution determines whether the instruction generates a trace
    // exception after the instruction completes".  The SR writer itself began
    // with T1 clear and is therefore correctly NOT traced.
    //
    // write_sr is the single seam for every SR write (TO_SR, MOVE to SR, STOP,
    // both RTE forms), so this one test covers them all -- and it costs
    // nothing per instruction, unlike re-sampling cpu->trace inside the decoder
    // loop, which measured +2 instructions in the 68030 loop header and +2.17%
    // on the SE/30 row.  OP_STOP_DATA already uses the same idiom.
    if (__builtin_expect((cpu->trace & 2) != 0, 0))
        memory_end_sprint(g_bus_error_instr_ptr);
    cpu_check_interrupt(cpu);
    if (__builtin_expect(cpu->last_bus_error_pc != 0, 0))
        m68k_bus_error_latch_settle(cpu, g_bus_error_instr_ptr);
}

// Exception helpers
static inline void exception_divide_by_zero(cpu_t *restrict cpu) {
    exception(cpu, M68K_VEC_ZERODIV, cpu->pc, cpu_get_sr(cpu));
}
static inline void chk_exception(cpu_t *restrict cpu) {
    exception(cpu, M68K_VEC_CHK, cpu->pc, cpu_get_sr(cpu));
}
static inline void trapv(cpu_t *restrict cpu) {
    exception(cpu, M68K_VEC_TRAPV, cpu->pc, cpu_get_sr(cpu));
}
static inline void privilege_violation(cpu_t *restrict cpu) {
    // MC68030UM 8.1.6: the saved PC is the first word of the violating instruction.
    g_trace_cancel = true; // not executed: no trace (cpu_sprint.h)
    exception(cpu, M68K_VEC_PRIV, cpu->instruction_pc, cpu_get_sr(cpu));
}
static inline void trap(cpu_t *restrict cpu, int trap_num) {
    exception(cpu, M68K_VEC_TRAP0 + trap_num * 4, cpu->pc, cpu_get_sr(cpu));
}
static inline void a_trap(cpu_t *restrict cpu) {
    // MC68030UM 8.1.5: the saved PC is the address of the unimplemented instruction.
    g_trace_cancel = true; // not executed: no trace (cpu_sprint.h)
    exception(cpu, M68K_VEC_LINEA, cpu->instruction_pc, cpu_get_sr(cpu));
}
// MC68000 code-fetch bus error: the prefetch that faulted left the PC advanced
// past the start of the control-transfer instruction that branched into the
// absent page.  The Lisa OS BUS_ERR handler (SOURCE-EXCEPASM.TEXT) reads the
// instruction-register word, recognises a recoverable JMP/JSR/RTS/RTE/TST, backs
// the saved PC up by a per-opcode amount (SUBQ), then RTEs to re-enter the
// now-demand-loaded target.  Reproduce that advance from the opcode so that
// (pushed_PC - OS SUBQ) lands on the fault target — the per-opcode prefetch
// advance the MC68000 makes on a group-0 fault.
static inline uint32_t m68k_fetch_fault_pc_advance(uint16_t ir) {
    if ((ir & 0xFF00) == 0x4A00)
        return 2; // TST <ea>
    if ((ir & 0xFF00) == 0x4E00) {
        if ((ir & 0x00F8) == 0x00D0)
            return 2; // JMP (An)
        if ((ir & 0x00F8) == 0x00A8)
            return 4; // JSR d16(An)
        if ((ir & 0x00F8) == 0x0090)
            return 2; // JSR (An)
        switch (ir & 0x00FF) {
        case 0x75:
            return 2; // RTS
        case 0x73:
            return 0; // RTE (handler overwrites PC with the access address)
        case 0xF9:
            return 2; // JMP.L abs
        case 0xB9:
            return 6; // JSR.L abs
        }
    }
    return 2; // best-effort default (non-recoverable opcode → handler aborts anyway)
}
// Line-F exception for `opcode`, or the bus error an unmapped fetch disguised
// as one (see below).
static inline void f_trap(cpu_t *restrict cpu, uint16_t opcode) {
    // Check for spurious F-line from unmapped instruction fetch.
    // When the MMU page table is corrupted, instruction fetches to garbage
    // addresses return $FF (unmapped physical) which decodes as $FFFF = F-line.
    // On real hardware, the fetch would bus error (no device at the physical
    // address).  Detect this by checking:
    //   1. Bus error already pending from the fetch, OR
    //   2. The instruction page has no SoA read entry (unmapped after MMU walk)
    // Convert to a bus error.  CRITICAL: distinguish a PMMU descriptor fault
    // (the instruction page is demand-pageable — the kernel will map it and the
    // RTE re-fetches the SAME PC) from a genuine bus timeout (unmapped physical,
    // e.g. ROM RAM-sizing probes with the MMU off).
    //
    //   - PMMU fault  → exception_bus_error_RETRY (Format $B retry).  A demand-
    //     page fetch legitimately faults at the same PC repeatedly until the
    //     page is paged in (e.g. A/UX exec'ing /etc/init: its text page at
    //     VA 0 is read from disk, and the fetch at crt0 $148 re-faults until the
    //     read completes).  The retry path does NOT treat a same-PC re-fault as
    //     a double bus error, so a not-yet-ready page just retries — matching a
    //     real 68030, which only halts on a fault DURING exception processing.
    //   - Bus timeout → exception_bus_error (the same-PC-halt heuristic, which
    //     genuine stuck fetch loops / RAM probes rely on for double-fault→reset).
    //
    // Routing PMMU instruction-fetch faults through the non-retry path would
    // hang a timing-dependent boot: if the page is not resident on the first
    // RTE retry, the second same-PC fetch fault is mis-detected as a double
    // bus error → HALT → reset (the IIfx at 8 bpp under the browser's VBL
    // timing).
    // A PMMU fault on a LATER word of the instruction -- an extension word on
    // the next, not-yet-mapped page -- also wins over the line-F trap: the
    // decoder saw the faulted fetch's all-ones word and took it for an
    // invalid encoding.  Taking the trap anyway would enter supervisor state
    // with the fault still pending, and the epilogue would deliver it as a
    // supervisor fault at a user PC (Linux's "Bad PC value" on an FPU
    // instruction straddling a page boundary on a 68040).
    if (__builtin_expect(g_bus_error_pending, 0) && g_bus_error_is_pmmu && g_bus_error_address != cpu->instruction_pc &&
        g_bus_error_address - cpu->instruction_pc < 22u) {
        g_bus_error_pending = false;
        exception_bus_error_retry(cpu, g_bus_error_address, 1);
        return;
    }
    if (__builtin_expect(g_bus_error_pending, 0) && g_bus_error_address == cpu->instruction_pc) {
        bool is_pmmu = g_bus_error_is_pmmu;
        g_bus_error_pending = false;
        // Retry: the saved PC is the faulting instruction itself
        if (is_pmmu) {
            exception_bus_error_retry(cpu, cpu->instruction_pc, 1);
            return;
        }
        uint32_t saved_pc = cpu->instruction_pc;
        // 68000 group-0 (skip) bus error: advance the saved PC by the faulting
        // control-transfer instruction's prefetch amount so the Lisa OS handler's
        // SUBQ back-up resumes on the fault target.  The PMMU retry path (68030
        // A/UX) above restarts at the faulting PC instead.
        if (cpu->cpu_model == CPU_MODEL_68000) {
            // RTS is the one transfer the Lisa OS recovers by RE-EXECUTING it: its
            // BUS_ERR handler does USP -= 4 (undo the pop) then PC -= 2, so the saved
            // PC must point at the RTS instruction, not its (absent-segment) target —
            // otherwise the OS backs USP up by 4 but resumes at the target without
            // re-executing the pop, leaving the stack one long too low (a stale word
            // shows up as the next routine's first argument).  For every other
            // transfer (JMP/JSR/...) the OS continues at the target with the stack
            // intact, so the target-relative advance is correct.
            if (cpu->ir == 0x4E75) // RTS
                saved_pc = cpu->ir_pc + 2;
            else
                saved_pc += m68k_fetch_fault_pc_advance(cpu->ir);
        }
        exception_bus_error(cpu, cpu->instruction_pc, 1, saved_pc);
        return;
    }
    // Only the all-ones word an unmapped fetch returns qualifies: a genuine
    // line-F opcode on a page that merely has no SoA fast-path entry (a page
    // covered by a memory logpoint, say) is a real line-F exception.
    uint32_t fetch_page = cpu->instruction_pc >> MEM_PAGE_SHIFT;
    if (__builtin_expect(opcode == 0xFFFF && g_active_read && fetch_page < g_page_count &&
                             !MEM_ENTRY_IS_RAM(g_active_read[fetch_page]),
                         0)) {
        // Instruction page has no RAM entry (none, or a device's) — fetch
        // returned $FF from unmapped physical memory.  Treat as bus error
        // (matching real hardware behavior).
        exception_bus_error(cpu, cpu->instruction_pc, 1, cpu->instruction_pc);
        return;
    }
    // MC68030UM 8.1.5: the saved PC is the address of the F-line instruction.
    g_trace_cancel = true; // not executed: no trace (cpu_sprint.h)
    exception(cpu, M68K_VEC_LINEF, cpu->instruction_pc, cpu_get_sr(cpu));
}

// Raise illegal instruction exception (vector 4).
// Stacked PC points to the first word of the illegal instruction (per M68000 PRM).
static inline void illegal_instruction(cpu_t *restrict cpu) {
    g_trace_cancel = true; // not executed: no trace (cpu_sprint.h)
    exception(cpu, M68K_VEC_ILLEGAL, cpu->instruction_pc, cpu_get_sr(cpu));
}

#endif // CPU_INTERNAL_H
