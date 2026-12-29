// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// cpu_68020.c
// Motorola 68020 instruction decoder instantiation.
// The 68020's integer unit is the op-set cpu_ops.h implements for the 68030
// (the 030 removed CALLM/RTM and moved a PMMU on-chip; nothing else in the
// user model changed), so, like cpu_68040.c, this file defines
// CPU_DECODER_IS_68030 to inherit it and CPU_DECODER_IS_68020 for what differs:
//   - CALLM/RTM are real instructions (the 030 and 040 take illegal
//     instruction), with type $00 module descriptors; a type $01 descriptor,
//     which needs external access-level hardware, takes the format error the
//     68020 takes when that hardware refuses (MC68020UM 9.7-9.8)
//   - there is no on-chip MMU: coprocessor ID 0 is an MC68851 on the
//     coprocessor interface when the board fits one (cpu->mmu an 851-model
//     mmu_state_t), and otherwise answers nothing, so its instructions take
//     the F-line exception (MC68020UM 7.5.2.2, 7.5.2.8).  With an 851 the
//     instruction set is the 851's (M68000PRM section 6): PMOVE over its
//     registers, PVALID, PFLUSHS/PFLUSHR, PBcc/PDBcc/PScc/PTRAPcc and
//     PSAVE/PRESTORE, on the walker and register steps the 030 shares
//     (cpu_pmmu.h, mmu.c, mmu851.c)
//   - CACR has only the instruction cache's E, F, CE and C bits (MC68020UM
//     4.3.1); the MOVEC register set is otherwise the 030's
//   - the FPU is a 68881/68882 on the coprocessor interface, exactly as on
//     the 030 (cpu_ops.h's FPU ops, cpu->fpu NULL when the board has none)

// CPU_MODEL_* are defined in cpu.h (included via cpu_internal.h).
#define CPU_DECODER_IS_68030 1
#define CPU_DECODER_IS_68020 1

#include "cpu_internal.h"
#include "fpu.h"
#include "gs_assert.h"
#include "mmu.h"
#include "mmu851.h"
#include "pmmu_ext.h"

#include "log.h"
#include "system.h"
LOG_CLASS(m68020);

// Operand/memory/flag/exception macros shared by the 68K decoders
#include "cpu_decoder_macros.h"
#include "cpu_sprint.h"

#include "cpu_ops.h"

// MOVEC and the PMMU instruction steps the 68030 shares (cpu_pmmu.h).  The
// 68020 CACR stores E and F; C and CE are write-only clears (MC68020UM 4.3.1).
// There is no cache model, so neither clear has anything to do.
#define CPU_CACR_WRITABLE 0x0003u
#include "cpu_pmmu.h"

// The MC68851 on the coprocessor interface, or NULL for an empty socket (no
// MMU: the CPU makes one only where the board fits an 851).
#define CPU_MMU851(cpu_) (mmu_is_68851((mmu_state_t *)(cpu_)->mmu) ? (mmu_state_t *)(cpu_)->mmu : NULL)

// True when <ea> (mode, reg) is one of the addressing modes in `modes` (an
// ea_mode_t mask, the bit layout of VALID_EA)
static bool ea_allowed(uint32_t mode, uint32_t reg, uint32_t modes) {
    if (mode == 7 && reg > 4)
        return false;
    return (modes & (1u << (mode + (mode == 7 ? reg : 0)))) != 0;
}

// ============================================================================
// MC68851 instructions (M68000PRM section 6, MC68851UM 6.2)
// ============================================================================
// The 68020 passes each one to the 851 over the coprocessor interface; the
// 851 answers an unrecognised command, condition or operand mode with the
// F-line exception and any but PVALID in the user state with privilege
// violation (MC68851UM 6.2, 6.3.2.1), both pre-instruction.

// The 851's commands, from the extension word of a cpID 0, type 0 instruction
enum {
    P851_INVALID,
    P851_PLOAD,
    P851_PFLUSH, // PFLUSHA, PFLUSH(S) FC,#mask[,<ea>]
    P851_PVALID,
    P851_PMOVE, // format 1: TC, DRP, SRP, CRP, CAL, VAL, SCC, AC
    P851_PMOVE_STATUS, // formats 2 and 3: PSR, PCSR, BADx, BACx
    P851_PTEST,
    P851_PFLUSHR,
};

// A function-code operand the 851 accepts (1DDDD, 01RRR, SFC, DFC)
static bool p851_fc_valid(uint32_t fc5) {
    return (fc5 & 0x10u) || (fc5 & 0x18u) == 0x08u || fc5 <= 1u;
}

// The size in bytes of PMMU register `preg` in PMOVE format 1
static uint32_t p851_preg_size(uint32_t preg) {
    static const uint8_t size[8] = {4, 8, 8, 8, 1, 1, 1, 2}; // TC DRP SRP CRP CAL VAL SCC AC
    return size[preg & 7u];
}

// Classify a cpID 0 type 0 command word and check its operand mode: the
// command, or P851_INVALID when the 851 would return F-line for it.
static int p851_classify(uint16_t ext, uint32_t mode, uint32_t reg) {
    const uint32_t ctl_alt = ea_control & ea_alterable;
    pmmu_ext_t x = pmmu_ext_decode(ext);
    switch (x.op) {
    case 1: // PLOAD, PFLUSH, PVALID
        switch (x.sel) {
        case 0:
            return (ext & 0x01E0u) == 0 && p851_fc_valid(x.fc5) && ea_allowed(mode, reg, ctl_alt) ? P851_PLOAD
                                                                                                  : P851_INVALID;
        case 1:
            return ext == 0x2400u ? P851_PFLUSH : P851_INVALID; // PFLUSHA
        case 2:
            return ext == 0x2800u && ea_allowed(mode, reg, ctl_alt) ? P851_PVALID : P851_INVALID;
        case 3:
            return (ext & 0xFFF8u) == 0x2C00u && ea_allowed(mode, reg, ctl_alt) ? P851_PVALID : P851_INVALID;
        case 4:
        case 5: // PFLUSH(S) FC,#mask
            return !x.rw && p851_fc_valid(x.fc5) ? P851_PFLUSH : P851_INVALID;
        default: // PFLUSH(S) FC,#mask,<ea>
            return !x.rw && p851_fc_valid(x.fc5) && ea_allowed(mode, reg, ctl_alt) ? P851_PFLUSH : P851_INVALID;
        }
    case 2: { // PMOVE format 1 (no FD bit: the 68030's PMOVEFD has no 851 form)
        if (ext & 0x01FFu)
            return P851_INVALID;
        bool quad = p851_preg_size(x.sel) == 8;
        uint32_t modes = x.rw ? ea_alterable : ea_any;
        if (quad)
            modes &= ~(uint32_t)(ea_dn | ea_an); // "PMOVE to CRP, SRP, and DMA root pointer not allowed"
        return ea_allowed(mode, reg, modes) ? P851_PMOVE : P851_INVALID;
    }
    case 3: { // PMOVE formats 2 and 3
        if (ext & 0x01E3u)
            return P851_INVALID;
        uint32_t num = (ext >> 2) & 7u;
        bool ok = (x.sel == 0 && num == 0) || (x.sel == 1 && num == 0 && x.rw) || x.sel == 4 || x.sel == 5;
        return ok && ea_allowed(mode, reg, x.rw ? ea_alterable : ea_any) ? P851_PMOVE_STATUS : P851_INVALID;
    }
    case 4: // PTEST (level 0 names no descriptor: the A field must be clear)
        return p851_fc_valid(x.fc5) && !(x.sel == 0 && x.fd) && ea_allowed(mode, reg, ctl_alt) ? P851_PTEST
                                                                                               : P851_INVALID;
    case 5:
        return ext == 0xA000u && ea_allowed(mode, reg, ea_memory) ? P851_PFLUSHR : P851_INVALID;
    default:
        return P851_INVALID;
    }
}

// PMOVE format 1 of a register narrower than TC: CAL, VAL, SCC (bytes) and AC
// (a word).  CAL and VAL implement bits 7:5 only (MC68851UM 6.1.4-6.1.5).
static void pmove851_narrow(cpu_t *cpu, mmu_state_t *mmu, uint32_t preg, uint32_t mode, uint32_t reg, uint32_t rw) {
    uint8_t *byte_reg = preg == 4 ? &mmu->cal : preg == 5 ? &mmu->val : preg == 6 ? &mmu->scc : NULL;
    uint8_t byte_mask = preg == 6 ? 0xFFu : 0xE0u;
    if (rw) {
        if (byte_reg)
            write_ea_8(cpu, (uint16_t)mode, (uint16_t)reg, *byte_reg);
        else
            write_ea_16(cpu, (uint16_t)mode, (uint16_t)reg, mmu->ac);
        return;
    }
    uint16_t opword = (uint16_t)((mode << 3) | reg);
    uint32_t val = byte_reg ? read_ea_8(cpu, opword, true) : read_ea_16(cpu, opword, true);
    if (g_bus_error_pending)
        return; // a faulted operand read commits nothing
    if (byte_reg)
        *byte_reg = (uint8_t)(val & byte_mask);
    else
        mmu->ac = (uint16_t)(val & AC851_WRITABLE);
}

// PMOVE formats 2 and 3: the PSR, the read-only PCSR, BADx and BACx (words)
static void pmove851_status(cpu_t *cpu, mmu_state_t *mmu, uint16_t ext, uint32_t mode, uint32_t reg) {
    pmmu_ext_t x = pmmu_ext_decode(ext);
    uint32_t num = (ext >> 2) & 7u;
    uint16_t *field = x.sel == 0 ? &mmu->mmusr : x.sel == 1 ? &mmu->pcsr : x.sel == 4 ? &mmu->bad[num] : &mmu->bac[num];
    if (x.rw) {
        write_ea_16(cpu, (uint16_t)mode, (uint16_t)reg, *field);
        return;
    }
    uint16_t val = read_ea_16(cpu, (uint16_t)((mode << 3) | reg), true);
    if (g_bus_error_pending)
        return;
    *field = x.sel == 5 ? (uint16_t)(val & BAC851_WRITABLE) : val;
}

// PVALID: the access-level bits of <ea> must not be more privileged
// (numerically lower) than VAL's, or An's; AC.ALC says how many leading bits
// are compared, and with module operations disabled (AC.MC clear) PVALID
// always takes the access-level exception (M68000PRM PVALID).
static void pvalid851(cpu_t *cpu, mmu_state_t *mmu, uint16_t ext, uint32_t mode, uint32_t reg) {
    uint32_t ea = calculate_ea(cpu, 4, mode, reg, true);
    if (!(mmu->ac & AC851_MC)) {
        pmmu_post_exception(cpu, M68K_VEC_MMU_ACCESS);
        return;
    }
    unsigned bits = (mmu->ac & AC851_ALC_MASK) >> 4;
    if (bits == 0)
        return; // access levels off: nothing to compare
    uint32_t src = (ext & 0x0400u) ? cpu->a[ext & 7u] >> (32 - bits) : (uint32_t)mmu->val >> (8 - bits);
    if (src > (ea >> (32 - bits)))
        pmmu_post_exception(cpu, M68K_VEC_MMU_ACCESS);
}

// cpID 0 type 0 with an MC68851 fitted: decode the command and run it
static void cpu_pmmu851_general(cpu_t *cpu, uint16_t opcode, mmu_state_t *mmu) {
    uint16_t ext = fetch_16(cpu, true);
    uint32_t mode = (opcode >> 3) & 7u;
    uint32_t reg = opcode & 7u;
    int cmd = p851_classify(ext, mode, reg);
    if (cmd == P851_INVALID) {
        f_trap(cpu, opcode);
        return;
    }
    if (cmd != P851_PVALID && !cpu->supervisor) {
        privilege_violation(cpu);
        return;
    }
    pmmu_ext_t x = pmmu_ext_decode(ext);
    switch (cmd) {
    case P851_PLOAD:
        pmmu_pload(cpu, mmu, &x, mode, reg);
        break;
    case P851_PFLUSH:
        // Every PFLUSH form flushes everything: the ATC may drop any unlocked
        // entry at any time (MC68851UM 5.2.1.3), so a guest cannot tell a
        // selective flush from a total one.  The <ea> forms still consume
        // their extension words.
        if (x.sel >= 6)
            (void)calculate_ea(cpu, 4, mode, reg, true);
        mmu_invalidate_tlb(mmu);
        break;
    case P851_PVALID:
        pvalid851(cpu, mmu, ext, mode, reg);
        break;
    case P851_PMOVE:
        if (x.sel == 0)
            pmove_tc(cpu, mmu, mode, reg, x.rw, 0);
        else if (x.sel <= 3)
            pmove_root(cpu, mmu, mode, reg, x.rw, 0, x.sel == 1 ? &mmu->drp : x.sel == 2 ? &mmu->srp : &mmu->crp);
        else
            pmove851_narrow(cpu, mmu, x.sel, mode, reg, x.rw);
        break;
    case P851_PMOVE_STATUS:
        pmove851_status(cpu, mmu, ext, mode, reg);
        break;
    case P851_PTEST:
        (void)pmmu_ptest(cpu, mmu, &x, opcode, mode, reg);
        break;
    case P851_PFLUSHR: {
        uint32_t ea = calculate_ea(cpu, 8, mode, reg, true);
        uint32_t hi = memory_read_uint32(ea);
        uint32_t lo = memory_read_uint32(ea + 4);
        if (!g_bus_error_pending)
            mmu851_pflushr(mmu, ((uint64_t)hi << 32) | lo);
        break;
    }
    default:
        break;
    }
}

// PBcc.W / PBcc.L (cpID 0, types 2 and 3).  The decode tree already sends the
// conditions above $0F to the F-line.  The displacement is relative to the
// address of its first word.
static void cpu_pbcc851(cpu_t *cpu, mmu_state_t *mmu, uint16_t opcode, bool long_disp) {
    if (!cpu->supervisor) {
        privilege_violation(cpu);
        return;
    }
    int32_t disp = long_disp ? (int32_t)fetch_32(cpu, true) : (int32_t)(int16_t)fetch_16(cpu, true);
    if (mmu851_condition(mmu, opcode & 0x3Fu))
        cpu->pc = cpu->instruction_pc + 2 + (uint32_t)disp;
}

// PDBcc / PTRAPcc / PScc (cpID 0, type 1): the condition is in the word after
// the opcode, as in the FPU's FDBcc/FTRAPcc/FScc.
static void cpu_psccdbcc851(cpu_t *cpu, mmu_state_t *mmu, uint16_t opcode) {
    uint32_t mode = (opcode >> 3) & 7u;
    uint32_t reg = opcode & 7u;
    bool dbcc = mode == 1;
    bool trapcc = mode == 7 && reg >= 2 && reg <= 4;
    if (!dbcc && !trapcc && !ea_allowed(mode, reg, ea_data & ea_alterable)) {
        f_trap(cpu, opcode);
        return;
    }
    uint16_t cond = fetch_16(cpu, true);
    if (cond > 0x0Fu) {
        f_trap(cpu, opcode); // conditions $00-$0F only
        return;
    }
    if (!cpu->supervisor) {
        privilege_violation(cpu);
        return;
    }
    bool cc = mmu851_condition(mmu, cond);
    if (dbcc) {
        // PDBcc: decrement Dn.W, branch if the condition is false and Dn != -1
        int16_t disp = (int16_t)fetch_16(cpu, true);
        if (!cc) {
            int16_t count = (int16_t)((uint16_t)cpu->d[reg] - 1u);
            cpu->d[reg] = (cpu->d[reg] & 0xFFFF0000u) | (uint16_t)count;
            if (count != -1)
                cpu->pc = cpu->instruction_pc + 4 + (uint32_t)(int32_t)disp;
        }
    } else if (trapcc) {
        // PTRAPcc: the optional operand, then the TRAPcc trap (Format $2)
        if (reg == 2)
            (void)fetch_16(cpu, true);
        else if (reg == 3)
            (void)fetch_32(cpu, true);
        if (cc)
            trapv(cpu);
    } else {
        write_ea_8(cpu, (uint16_t)mode, (uint16_t)reg, cc ? 0xFFu : 0x00u);
    }
}

// PSAVE <ea> (cpSAVE, cpID 0): store the 851's state frame.  The CPU checks
// the mode and the privilege itself before it asks the coprocessor
// (MC68020UM 7.2.3, 7.5.2.3); -(An) moves An by the frame's length.
static void cpu_psave851(cpu_t *cpu, mmu_state_t *mmu, uint16_t opcode) {
    uint32_t mode = (opcode >> 3) & 7u;
    uint32_t reg = opcode & 7u;
    uint32_t frame[MMU851_FRAME_MAX_LONGS];
    uint32_t bytes = mmu851_psave(mmu, frame);
    uint32_t addr = mode == 4 ? cpu->a[reg] - bytes : calculate_ea(cpu, 4, mode, reg, true);
    if (g_bus_error_pending)
        return; // the address word's fetch faulted: no store
    for (uint32_t i = 0; i < bytes / 4; i++)
        memory_write_uint32(addr + 4 * i, frame[i]);
    if (mode == 4 && !g_bus_error_pending)
        cpu->a[reg] = addr; // a faulted save leaves An for the retry
}

// PRESTORE <ea> (cpRESTORE, cpID 0): load a state frame the 851 recognises,
// or take the format error (pre-instruction, PC at the PRESTORE) for one it
// does not; (An)+ moves An by the frame's length.
static void cpu_prestore851(cpu_t *cpu, mmu_state_t *mmu, uint16_t opcode) {
    uint32_t mode = (opcode >> 3) & 7u;
    uint32_t reg = opcode & 7u;
    uint32_t addr = mode == 3 ? cpu->a[reg] : calculate_ea(cpu, 4, mode, reg, true);
    uint32_t frame[MMU851_FRAME_MAX_LONGS];
    frame[0] = memory_read_uint32(addr);
    if (g_bus_error_pending)
        return;
    uint32_t bytes = mmu851_frame_bytes(frame[0]);
    if (bytes == 0) {
        exception(cpu, M68K_VEC_FORMAT, cpu->instruction_pc, cpu_get_sr(cpu));
        return;
    }
    for (uint32_t i = 1; i < bytes / 4; i++)
        frame[i] = memory_read_uint32(addr + 4 * i);
    if (g_bus_error_pending)
        return; // a faulted restore commits nothing
    mmu851_prestore(mmu, frame, bytes);
    if (mode == 3)
        cpu->a[reg] += bytes;
}

// PSAVE/PRESTORE's own checks, in the CPU's order: an operand mode the
// instruction cannot take is the F-line, the user state is privilege
// violation, and only then is the coprocessor asked -- an empty socket
// answers the F-line (the generic OP_FTRAP does all three).
static bool cp_state_op_allowed(cpu_t *cpu, uint16_t opcode, uint32_t modes) {
    if (!ea_allowed((opcode >> 3) & 7u, opcode & 7u, modes)) {
        f_trap(cpu, opcode);
        return false;
    }
    if (!cpu->supervisor) {
        privilege_violation(cpu);
        return false;
    }
    return true;
}

// ============================================================================
// CALLM / RTM (MC68020UM 9.7-9.8; M68000PRM CALLM, RTM)
// ============================================================================
// The module stack frame CALLM builds and RTM removes (MC68020UM Figure 9-12):
//   +$00 opt (15:13), type (12:8), saved access level (7:0)
//   +$02 the caller's CCR        +$04 argument count     +$06 reserved
//   +$08 module descriptor       +$0C return PC
//   +$10 saved module data area pointer
//   +$14 saved stack pointer (the SP CALLM started with)
// Only type $00 descriptors are executed.  A type $01 descriptor asks
// external hardware (an 851 with module operations enabled) to change access
// levels through CPU-space registers; that handshake is not modelled, so it
// takes the format error the 68020 takes when the hardware refuses.  The
// format errors stack the CALLM/RTM address in the four-word frame the RTE
// and PRESTORE format errors use (MC68020UM 6.1.8 calls for the short bus
// fault frame).
#define MODULE_FRAME_BYTES 0x18u

// Raise the format error for a CALLM or RTM that may not run
static void module_format_error(cpu_t *cpu) {
    exception(cpu, M68K_VEC_FORMAT, cpu->instruction_pc, cpu_get_sr(cpu));
}

// True when opt and type name a module call this model executes
static bool module_kind_ok(uint32_t opt, uint32_t type) {
    return (opt == 0 || opt == 4) && type == 0;
}

// CALLM #<count>,<ea>: <ea> (a control mode, checked by the caller) is the
// module descriptor.
static void cpu_callm(cpu_t *cpu, uint16_t opcode) {
    uint32_t argc = fetch_16(cpu, true) & 0xFFu;
    uint32_t desc = calculate_ea(cpu, 4, (opcode >> 3) & 7u, opcode & 7u, true);
    uint32_t ctl = memory_read_uint32(desc);
    uint32_t entry = memory_read_uint32(desc + 4);
    uint32_t data_area = memory_read_uint32(desc + 8);
    if (g_bus_error_pending)
        return;
    uint32_t opt = ctl >> 29;
    uint32_t type = (ctl >> 24) & 0x1Fu;
    if (!module_kind_ok(opt, type)) {
        module_format_error(cpu);
        return;
    }
    // The module entry word names the register that carries the module data
    // area pointer (D/A in bit 15, the number in 14:12); code starts after it.
    uint16_t entry_word = memory_read_uint16(entry);
    if (g_bus_error_pending)
        return;
    uint32_t rn = (entry_word >> 12) & 7u;
    uint32_t *data_reg = (entry_word & 0x8000u) ? &cpu->a[rn] : &cpu->d[rn];
    uint32_t sp = cpu->a[7];
    uint32_t frame = sp - MODULE_FRAME_BYTES;
    memory_write_uint16(frame + 0x00, (uint16_t)((opt << 13) | (type << 8)));
    memory_write_uint16(frame + 0x02, read_ccr(cpu));
    memory_write_uint16(frame + 0x04, (uint16_t)argc);
    memory_write_uint16(frame + 0x06, 0);
    memory_write_uint32(frame + 0x08, desc);
    memory_write_uint32(frame + 0x0C, cpu->pc);
    memory_write_uint32(frame + 0x10, *data_reg);
    memory_write_uint32(frame + 0x14, sp);
    if (g_bus_error_pending)
        return; // nothing committed: the retry builds the frame again
    // The data area pointer is loaded after the frame exists; naming A7
    // leaves A7 at the frame, as the manual says ("overwritten with the
    // correct stack pointer value").
    *data_reg = data_area;
    cpu->a[7] = frame;
    cpu->pc = entry + 2;
}

// RTM Rn: restore the caller's CCR, PC and module data area pointer (into
// Rn) from the module frame on the stack, remove the frame and the
// arguments.  Naming A7 leaves A7 at the caller's stack.
static void cpu_rtm(cpu_t *cpu, uint16_t opcode) {
    uint32_t sp = cpu->a[7];
    uint16_t kind = memory_read_uint16(sp + 0x00);
    uint16_t ccr = memory_read_uint16(sp + 0x02);
    uint32_t argc = memory_read_uint16(sp + 0x04) & 0xFFu;
    uint32_t pc = memory_read_uint32(sp + 0x0C);
    uint32_t data_area = memory_read_uint32(sp + 0x10);
    uint32_t saved_sp = memory_read_uint32(sp + 0x14);
    if (g_bus_error_pending)
        return;
    uint32_t opt = (uint32_t)kind >> 13;
    if (!module_kind_ok(opt, ((uint32_t)kind >> 8) & 0x1Fu)) {
        module_format_error(cpu);
        return;
    }
    uint32_t rn = opcode & 7u;
    if (opcode & 8u)
        cpu->a[rn] = data_area;
    else
        cpu->d[rn] = data_area;
    write_ccr(cpu, ccr & CPU_CCR_MASK);
    // Arguments passed on the stack (opt 000) sit right above the frame; with
    // opt 100 the saved SP marks the caller's stack.  A type $00 call never
    // changes stacks, so the two agree.
    cpu->a[7] = (opt == 4 ? saved_sp : sp + MODULE_FRAME_BYTES) + argc;
    cpu->pc = pc;
}

// ============================================================================
// 68020-specific operation overrides
// ============================================================================

// --- CALLM / RTM: real on the 68020 alone ---
#undef OP_CALLM_DATA_EA
#define OP_CALLM_DATA_EA OP(VALID_EA(ea_control); cpu_callm(cpu, opcode))
#undef OP_RTM_RN
#define OP_RTM_RN OP(cpu_rtm(cpu, opcode))

// --- cpID 0: the MC68851, or an empty socket (F-line) ---
#undef OP_PMMU_GENERAL
#define OP_PMMU_GENERAL                                                                                                \
    OP({                                                                                                               \
        mmu_state_t *mmu851_ = CPU_MMU851(cpu);                                                                        \
        if (mmu851_)                                                                                                   \
            cpu_pmmu851_general(cpu, opcode, mmu851_);                                                                 \
        else                                                                                                           \
            EXC_FTRAP();                                                                                               \
    })
#undef OP_PMMU_SCCDBCC
#define OP_PMMU_SCCDBCC                                                                                                \
    OP({                                                                                                               \
        mmu_state_t *mmu851_ = CPU_MMU851(cpu);                                                                        \
        if (mmu851_)                                                                                                   \
            cpu_psccdbcc851(cpu, mmu851_, opcode);                                                                     \
        else                                                                                                           \
            EXC_FTRAP();                                                                                               \
    })
#undef OP_PBCC_W
#define OP_PBCC_W                                                                                                      \
    OP({                                                                                                               \
        mmu_state_t *mmu851_ = CPU_MMU851(cpu);                                                                        \
        if (mmu851_)                                                                                                   \
            cpu_pbcc851(cpu, mmu851_, opcode, false);                                                                  \
        else                                                                                                           \
            EXC_FTRAP();                                                                                               \
    })
#undef OP_PBCC_L
#define OP_PBCC_L                                                                                                      \
    OP({                                                                                                               \
        mmu_state_t *mmu851_ = CPU_MMU851(cpu);                                                                        \
        if (mmu851_)                                                                                                   \
            cpu_pbcc851(cpu, mmu851_, opcode, true);                                                                   \
        else                                                                                                           \
            EXC_FTRAP();                                                                                               \
    })
#undef OP_PSAVE_EA
#define OP_PSAVE_EA                                                                                                    \
    OP({                                                                                                               \
        if (cp_state_op_allowed(cpu, opcode, (ea_control & ea_alterable) | ea_min_an)) {                               \
            mmu_state_t *mmu851_ = CPU_MMU851(cpu);                                                                    \
            if (mmu851_)                                                                                               \
                cpu_psave851(cpu, mmu851_, opcode);                                                                    \
            else                                                                                                       \
                EXC_FTRAP();                                                                                           \
        }                                                                                                              \
    })
#undef OP_PRESTORE_EA
#define OP_PRESTORE_EA                                                                                                 \
    OP({                                                                                                               \
        if (cp_state_op_allowed(cpu, opcode, ea_control | ea_an_plus)) {                                               \
            mmu_state_t *mmu851_ = CPU_MMU851(cpu);                                                                    \
            if (mmu851_)                                                                                               \
                cpu_prestore851(cpu, mmu851_, opcode);                                                                 \
            else                                                                                                       \
                EXC_FTRAP();                                                                                           \
        }                                                                                                              \
    })

// ============================================================================

// Generate the cpu_run_68020 decoder function using the shared template.
// Prologue/epilogue are the 68030's: the deferred bus error takes Format $B
// (retry, when an 851 table walk refused the access) or $A (skip).
#define CPU_DECODER_NAME        cpu_run_68020_switch
#define CPU_DECODER_ARGS        cpu_t *restrict cpu, uint32_t *instructions
#define CPU_DECODER_RETURN_TYPE void
#define CPU_DECODER_PROLOGUE                                                                                           \
    /* Sprint entry (cpu_sprint.h): reset after a double bus fault, T1 sampling */                                     \
    m68k_sprint_enter(cpu, instructions);                                                                              \
    /* Saturating burn-down decrement: see cores.md, "The 68K decoder prologue" */                                     \
    while (*instructions > 0) {                                                                                        \
        if (__builtin_expect(cpu->pc & 1u, 0)) { /* odd PC: address error before the instruction */                    \
            (*instructions)--;                                                                                         \
            m68k_odd_pc_address_error(cpu);                                                                            \
            continue;                                                                                                  \
        }                                                                                                              \
        uint32_t fetch = memory_read_prefetch32(cpu->pc);                                                              \
        uint16_t opcode = fetch >> 16;                                                                                 \
        cpu->instruction_pc = cpu->pc;                                                                                 \
        cpu->pc += 2;                                                                                                  \
        if (*instructions > 0)                                                                                         \
            (*instructions)--;
#define CPU_DECODER_EPILOGUE                                                                                           \
    }                                                                                                                  \
    /* Sprint exit (cpu_sprint.h): deferred bus error (Format $B/$A), trace */                                         \
    m68k_sprint_exit(cpu)

#include "cpu_decode.h"
#undef CPU_DECODER_NAME
#undef CPU_DECODER_ARGS
#undef CPU_DECODER_RETURN_TYPE
#undef CPU_DECODER_PROLOGUE
#undef CPU_DECODER_EPILOGUE

// ============================================================================
// The predecoded executor (docs/internals/core/cpu/predecode.md): the
// one-instruction executor, the sprint loop over predecoded entries, and
// the decode tree in its classifier role — three more instantiations of
// the same template, sharing this file's macro bindings and op bodies.
// ============================================================================
#define PD_RUN_NAME      cpu_pd_run_68020
#define PD_STEP_NAME     cpu_pd_step_68020
#define PD_DECODE_NAME   cpu_pd_decode_68020
#define PD_TREE_NAME     cpu_pd_tree_68020
#define PD_CLASSIFY_NAME cpu_pd_classify_68020
#include "cpu_pd_run.h"

// The core's entry point: the predecoded executor when enabled, else the
// switch core (kept for A/B from the shell: machine.cpu.predecode = 0).  A
// probed sprint always runs in the predecoded loop, which then finds no blocks
// and runs the switch core's steps one by one.
void cpu_run_68020(cpu_t *restrict cpu, uint32_t *instructions) {
    if (predecode_enabled() || g_pd_probe.on)
        cpu_pd_run_68020(cpu, instructions);
    else
        cpu_run_68020_switch(cpu, instructions);
}
