// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// cpu_68030.c
// Motorola 68030 instruction decoder instantiation.
// Follows the same template pattern as cpu_68000.c: takes the shared macro
// set, includes cpu_ops.h (which #ifdef CPU_DECODER_IS_68030 overrides apply),
// then includes cpu_decode.h to generate cpu_run_68030().

// CPU_MODEL_68030 is defined in cpu.h (included via cpu_internal.h).
#define CPU_DECODER_IS_68030 1

#include "cpu_internal.h"
#include "fpu.h"
#include "gs_assert.h"
#include "mmu.h"
#include "mmu851.h"
#include "pmmu_ext.h"

#include "log.h"
#include "system.h"
LOG_CLASS(m68030);

// Operand/memory/flag/exception macros shared by all three 68K decoders
#include "cpu_decoder_macros.h"
#include "cpu_sprint.h"

#include "cpu_ops.h"

// MOVEC and the PMMU instruction steps the 68020 shares (cpu_pmmu.h).  The
// 68030 CACR stores EI, FI, IBE, ED, FD, DBE and WA; CI/CEI/CD/CED are
// write-only clears (MC68030UM 6.4.2).
#define CPU_CACR_WRITABLE 0x3313u
#include "cpu_pmmu.h"

// ============================================================================
// 68030 MMU instruction dispatcher (PMOVE/PFLUSH/PTEST/PLOAD)
// ============================================================================
// Decodes the extension word to determine the MMU operation.
// Called from OP_PMMU_GENERAL (F-line CpID=0 type=0).
// Extension word bits [15:13] select the operation (per M68000PRM / MC68030UM):
//   000 = PMOVE TT0/TT1   (bits[12:10]: 010=TT0, 011=TT1)
//   001 = PLOAD / PFLUSH  (bits[12:10]: 000=PLOAD, 001=PFLUSHA, 100=PFLUSH FC#mask,
//                                       110=PFLUSH FC#mask+EA)
//   010 = PMOVE (TC, SRP, CRP)
//   011 = PMOVE (MMUSR)
//   100 = PTEST

// PMOVE of a 32-bit transparent-translation register: to <ea> (rw = 1) or
// from it, then flush the ATC.  TT ignores FD: over-flushing is
// architecturally invisible (MC68030UM 9.4).  field is NULL with no MMU.
static void pmove_tt(cpu_t *cpu, mmu_state_t *mmu, uint32_t ea_mode, uint32_t ea_reg, uint32_t rw, uint32_t *field) {
    uint32_t ea = calculate_ea(cpu, 4, ea_mode, ea_reg, true);
    if (rw) {
        memory_write_uint32(ea, field ? *field : 0);
        return;
    }
    uint32_t val = memory_read_uint32(ea);
    if (g_bus_error_pending)
        return; // a faulted operand read commits nothing
    if (field) {
        *field = val;
        mmu_invalidate_tlb(mmu);
    }
}

static void cpu_pmmu_general(cpu_t *cpu, uint16_t opcode) {
    uint16_t ext = fetch_16(cpu, true);
    mmu_state_t *mmu = (mmu_state_t *)cpu->mmu;
    pmmu_ext_t x = pmmu_ext_decode(ext); // the fields, decoded once (shared with the disassembler)

    // Compute EA from the opcode's lower 6 bits (modes that are valid for PMOVE)
    uint32_t ea_mode = (opcode >> 3) & 7u;
    uint32_t ea_reg = opcode & 7u;

    // The MC68030 implements a subset of the MC68851's PMMU instructions; the
    // rest -- PMOVE of the registers it does not have (DRP, CAL, VAL, SCC,
    // AC, BAD, BACx, PCSR), and the op classes it does not define -- take
    // the F-line exception (MC68030UM 9.6), so that an OS can emulate them or
    // tell a 68030 from a 68020 + 68851 by the trap.  A PMOVE operand is in
    // memory: a register-direct one (Dn/An) is no encoding.  The manual lists
    // control alterable modes only, but the 68030 runs postincrement too: the
    // Mac II-family ROMs probe the MMU with PMOVE TC,(A7)+ under a temporary
    // F-line handler and take a trap to mean "no PMMU" (the IIx/IIcx/SE/30
    // ROM then Sad-Macs in POST), so every memory mode is accepted.
    bool pmove = x.op == PMMU_OP_PMOVE_TT || x.op == PMMU_OP_PMOVE_ROOT || x.op == PMMU_OP_PMOVE_MMUSR;
    bool supported;
    switch (x.op) {
    case PMMU_OP_PMOVE_TT:
        supported = x.sel == 2 || x.sel == 3; // TT0, TT1
        break;
    case PMMU_OP_PMOVE_ROOT:
        supported = x.sel == 0 || x.sel == 2 || x.sel == 3; // TC, SRP, CRP
        break;
    case PMMU_OP_PMOVE_MMUSR:
        supported = x.sel == 0; // MMUSR
        break;
    case PMMU_OP_PLOAD_PFLUSH:
    case PMMU_OP_PTEST:
        supported = true; // their unsupported modes are refused below
        break;
    default:
        supported = false; // op classes 5-7 (PFLUSHR is class 5)
        break;
    }
    if (supported && pmove)
        supported = ea_mode >= 2;
    if (!supported) {
        f_trap(cpu, opcode);
        return;
    }

    switch (x.op) {

    case PMMU_OP_PMOVE_TT: {
        // PMOVE TT0/TT1 (bits[12:10]: 010=TT0, 011=TT1)
        uint32_t reg_select = x.sel;
        uint32_t rw = x.rw; // 0=ea→reg, 1=reg→ea

        // PMOVE TT0 / TT1 (the other selectors took the F-line exception)
        uint32_t *tt = !mmu ? NULL : reg_select == 2 ? &mmu->tt0 : &mmu->tt1;
        pmove_tt(cpu, mmu, ea_mode, ea_reg, rw, tt);
        break;
    }

    case PMMU_OP_PLOAD_PFLUSH: {
        // PLOAD or PFLUSH (bits[12:10] = mode)
        uint32_t flush_mode = x.sel;
        if (flush_mode == 0) {
            // PLOAD — force a table walk and load the ATC entry
            pmmu_pload(cpu, mmu, &x, ea_mode, ea_reg);
        } else if (flush_mode == 1u || flush_mode == 4u || flush_mode == 6u) {
            // The only three PFLUSH modes the MC68030 implements (M68000PRM
            // PFLUSH, "Mode field"): 001 PFLUSHA, 100 PFLUSH FC,#mask,
            // 110 PFLUSH FC,#mask,<ea>.  All three take the full flush --
            // over-flushing is architecturally invisible, because MC68030UM
            // 9.4 lets the replacement algorithm discard any valid entry at
            // any time, so a guest cannot tell a selective flush from a total
            // one.
            if (mmu)
                mmu_invalidate_tlb(mmu);
        } else {
            // Modes 010/011/101/111 are not MC68030 encodings; 101/111 are the
            // 68851's PFLUSHS and 010/011 its PVALID (M68000PRM).  MC68030UM
            // 10.3 lists PFLUSHS among the
            // instructions that "must be avoided or emulated in the exception
            // routine for F-line unimplemented instructions".  Flushing the
            // whole ATC instead hid them completely.
            f_trap(cpu, opcode);
            return;
        }
        break;
    }

    case PMMU_OP_PMOVE_ROOT: {
        // PMOVE (TC, SRP, CRP)
        uint32_t reg_select = x.sel;
        uint32_t rw = x.rw; // 0=ea→reg, 1=reg→ea

        if (reg_select == 0) {
            // TC (Translation Control) — 32-bit
            pmove_tc(cpu, mmu, ea_mode, ea_reg, rw, x.fd);
            break;
        }

        // SRP (Supervisor Root Pointer) / CRP (CPU Root Pointer) -- 64-bit
        uint32_t fd = x.fd; // FD: suppress ATC flush (see TC case above)
        uint64_t *root = !mmu ? NULL : reg_select == 2 ? &mmu->srp : &mmu->crp;
        pmove_root(cpu, mmu, ea_mode, ea_reg, rw, fd, root);
        break;
    }

    case PMMU_OP_PMOVE_MMUSR: {
        // PMOVE MMUSR — 16-bit
        uint32_t rw = x.rw;
        if (rw) {
            // MMUSR → EA (read)
            uint32_t ea = calculate_ea(cpu, 2, ea_mode, ea_reg, true);
            memory_write_uint16(ea, mmu ? mmu->mmusr : 0);
        } else {
            // EA → MMUSR (write) — some systems allow writing MMUSR
            uint32_t ea = calculate_ea(cpu, 2, ea_mode, ea_reg, true);
            uint16_t val = memory_read_uint16(ea);
            if (g_bus_error_pending)
                break; // a faulted operand read commits nothing
            if (mmu)
                mmu->mmusr = val;
        }
        break;
    }

    case PMMU_OP_PTEST:
        // PTEST (shared with the 68851: cpu_pmmu.h)
        if (!pmmu_ptest(cpu, mmu, &x, opcode, ea_mode, ea_reg))
            return;
        break;

    default:
        break; // unreachable: refused above
    }
}

// ============================================================================

// Hardware reset: emulates the RESET line being asserted by the GLU after a
// double bus error halt.  The sequence matches real hardware:
//   1. RESET asserts → peripherals reset (VIA re-enables ROM overlay at $0)
//   2. CPU reads SSP from $00000000 (ROM via overlay) and PC from $00000004
//   3. SR = $2700, VBR = 0, caches/MMU cleared
// The CPU half of a reset, and only that half: everything inside the package.
// MC68030 User's Manual §5.2.1.  Exported because level 2 -- machine.reset(),
// the reset button, Cuda CMD_RESET -- is "bus_reset plus this", and the Cuda
// path used to do neither on a 68k machine.
//
// The caller must have asserted the bus reset FIRST: the vectors are read from
// $00000000, which is ROM only while the overlay is armed, and re-arming the
// overlay is the bus half's job.
void cpu_reset_to_vector_68030(cpu_t *restrict cpu) {
    // CPU hardware reset sequence (MC68030 User's Manual §5.2.1)
    cpu->supervisor = 1;
    // The access pair follows the mode.  The 68030 decoder re-picks it every
    // sprint, but the 68000 (which shares this reset) only on a mode change,
    // so a reset taken in user mode kept the user pair: the Lisa boot ROM
    // then ran its MMU tests through the user context and bus-faulted on its
    // own I/O strobes once it selected context 1 (boot error 40).
    cpu_select_soa(true);
    cpu->interrupt_mask = 7;
    cpu->trace = 0;
    cpu->vbr = 0;
    cpu->cacr = 0;
    // Clear pre-halt latches so the reset doesn't inherit the state that
    // caused the double-bus-error halt in the first place.  Clearing `halted`
    // here is the other half of MC68030UM 7.5.4's rule -- "Only an external
    // reset operation can restart a halted processor" -- and it is what lets
    // the 68000 simply STAY halted rather than resuming on its own.
    cpu->reset_pending = 0; // the reset a power-on left pending is this one
    cpu->halted = 0;
    // A reset also ends a STOP: the core resumes only on an interrupt, and the
    // mask is 7 from here on, so a CPU left stopped would sleep forever.
    cpu->stopped = 0;
    cpu->ipl = 0;
    cpu->nmi_edge = 0;
    cpu->last_bus_error_pc = 0;
    g_bus_error_pending = false;
    // The PMMU is INSIDE the 68030, so its reset belongs here and not on the
    // board's /RESET net.  The family bus_reset handlers used to clear it --
    // the 68k board reset took an `mmu` argument for exactly this -- which put
    // CPU-internal state on the wrong side of the package boundary, the only
    // line the hardware actually draws.  The 68040 equivalent was already on
    // this side, in cpu_hardware_reset_040.
    //
    // MC68030 UM 3rd ed. §9.2.2: "When the MC68030 is reset by the assertion
    // of the RESET signal, the E bits of the TC and TTx registers are
    // cleared, disabling address translation."  TT0/TT1 used to survive: a
    // guest that had set up transparent translation (System 7 in 32-bit mode
    // on a IIci) kept it across a reset, so the ROM's next pass ran with I/O
    // windows mapped that a cold machine does not have, jumped through a word
    // of RAM-test fill ($AAAAAAAA) and double-faulted into a reset loop.
    mmu_state_t *mmu = (mmu_state_t *)cpu->mmu;
    if (mmu_is_68851(mmu)) {
        // A 68020's MC68851 sits on the same reset as the CPU; its own rules
        // (MC68851UM 4.1.1) clear TC.E, every BACx.E and AC.ALC.
        mmu851_reset(mmu);
    } else if (mmu) {
        mmu->enabled = false;
        mmu->tc = 0;
        mmu->tt0 &= ~0x8000u; // TTx.E, bit 15
        // ...except where the board holds TT1 at a value of its own from
        // power-on: a reset brings back the machine as it powers on.
        mmu->tt1 = mmu->tt1_board ? mmu->tt1_board : (mmu->tt1 & ~0x8000u);
        mmu_invalidate_tlb(mmu);
    }

    // The vectors are fetched once translation is off: the reset disables it
    // before the first bus cycle, so logical 0 is physical 0 (ROM via the
    // overlay).  Fetched with the PMMU still on, a guest's tables would
    // answer for the vectors (machine.reset on a IIci running 32-bit).
    cpu->ssp = memory_read_uint32(0x00000000); // SSP from vector 0 (ROM via overlay)
    cpu->a[7] = cpu->ssp;
    cpu->pc = memory_read_uint32(0x00000004); // PC from vector 1 (ROM via overlay)
}

// Generate the cpu_run_68030 decoder function using the shared template
#define CPU_DECODER_NAME        cpu_run_68030_switch
#define CPU_DECODER_ARGS        cpu_t *restrict cpu, uint32_t *instructions
#define CPU_DECODER_RETURN_TYPE void
#define CPU_DECODER_PROLOGUE                                                                                           \
    /* Sprint entry (cpu_sprint.h): reset after a double bus fault, T1 sampling */                                     \
    uint32_t saved_trace = m68k_sprint_enter(cpu, instructions);                                                       \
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
    m68k_sprint_exit(cpu, saved_trace)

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
#define PD_RUN_NAME      cpu_pd_run_68030
#define PD_STEP_NAME     cpu_pd_step_68030
#define PD_DECODE_NAME   cpu_pd_decode_68030
#define PD_TREE_NAME     cpu_pd_tree_68030
#define PD_CLASSIFY_NAME cpu_pd_classify_68030
#include "cpu_pd_run.h"

// The core's entry point: the predecoded executor when enabled, else the
// switch core (kept for A/B from the shell: machine.cpu.predecode = 0).
void cpu_run_68030(cpu_t *restrict cpu, uint32_t *instructions) {
    if (predecode_enabled())
        cpu_pd_run_68030(cpu, instructions);
    else
        cpu_run_68030_switch(cpu, instructions);
}
