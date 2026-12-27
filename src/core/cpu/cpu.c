// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// cpu.c
// CPU lifecycle, public API, and runtime dispatch for the 68000/020/030/040.

#include "cpu_internal.h"
#include "description.h"

#include "alias.h"
#include "checkpoint.h"
#include "cpu_pd_ids.h"
#include "debug.h"
#include "debug_mmu.h"
#include "fpu.h"
#include "fpu_internal.h"
#include "memory.h"
#include "mmu040.h"
#include "mmu851.h"
#include "object.h"
#include "object_order.h"
#include "predecode.h"
#include "scheduler.h"
#include "status.h"
#include "system.h"
#include "system_internal.h" // config_t: the machine a build constructs into
#include "value.h"

#include <stddef.h>
#include <stdio.h>

// Forward declarations — class descriptors are at the bottom of the file but
// cpu_init / cpu_delete reference them.
const class_desc_t *cpu_class_for(int model);
static const class_desc_t fpu_class;
static const class_desc_t mmu_class;
static const class_desc_t mmu851_class;
static const class_desc_t mmu040_class;

// The checkpointed plain-data prefixes: cpu_t up to its first host pointer,
// and the 68040 MMU register file up to its bus backlink (a host pointer).
CHECKPOINT_PREFIX(cpu_t, mmu);
CHECKPOINT_PREFIX(mmu040_state_t, bus);

// Declare decoder functions (defined in cpu_68000.c, cpu_68020.c, cpu_68030.c, cpu_68040.c)
void cpu_run_68000(cpu_t *restrict cpu, uint32_t *instructions);
void cpu_run_68020(cpu_t *restrict cpu, uint32_t *instructions);
void cpu_run_68030(cpu_t *restrict cpu, uint32_t *instructions);
void cpu_run_68040(cpu_t *restrict cpu, uint32_t *instructions);

// === Predecode id properties (cpu_pd_ids.h) =================================
//
// The flag-liveness pass reads three static facts per id:
// whether it overwrites all of NZVC without reading them, whether it can
// fault or trap before writing them, and whether it has a no-flags twin.
// The bits are derived from the family list so a family added to the id
// space without a rule here defaults to the conservative T1 bits.

uint8_t g_cpu_pd_prop[PD_ID_COUNT];

// One row per family: its id range and its name (classified below).
typedef struct pd_family_desc {
    uint16_t first, last;
    const char *name;
} pd_family_desc_t;

static const pd_family_desc_t pd_families[] = {
#define X(name, slots) {PDF_##name, PDF_##name##_END, #name},
    PD_FAMILIES(X)
#undef X
};

static bool pd_name_starts(const char *s, const char *prefix) {
    return strncmp(s, prefix, strlen(prefix)) == 0;
}

static bool pd_name_ends(const char *s, const char *suffix) {
    size_t n = strlen(s), m = strlen(suffix);
    return n >= m && strcmp(s + n - m, suffix) == 0;
}

// True for a destination-shape suffix that reaches memory (MOVE families).
static bool pd_dst_shape_mem(const char *name) {
    return pd_name_ends(name, "_IND") || pd_name_ends(name, "_INC") || pd_name_ends(name, "_DEC") ||
           pd_name_ends(name, "_D16") || pd_name_ends(name, "_ABS");
}

// Fill a paired family: slot 2k = full (elidable), 2k+1 = its twin.
// mem_shape(k) says whether shape k touches memory.
static void pd_fill_pairs(const pd_family_desc_t *f, uint8_t base, bool (*mem_shape)(int), bool all_mem) {
    int slots = f->last - f->first + 1;
    for (int k = 0; k < slots / 2; k++) {
        uint8_t p = base | PD_P_ELIDABLE;
        if (all_mem || (mem_shape && mem_shape(k)))
            p |= PD_P_CANFAULT | PD_P_MEMDEF;
        g_cpu_pd_prop[f->first + 2 * k] = p;
        g_cpu_pd_prop[f->first + 2 * k + 1] = (uint8_t)((p & ~PD_P_ELIDABLE) | PD_P_TWIN);
    }
}

// Seven source shapes (D, IND, INC, DEC, D16, ABS, IMM): memory for 1..5.
static bool pd_s7_mem(int k) {
    return k >= 1 && k <= 5;
}

// Six destination shapes (D, IND, INC, DEC, D16, ABS): memory for 1..5.
static bool pd_d6_mem(int k) {
    return k >= 1 && k <= 5;
}

#include "cpu_pd_t1_names.h" // generated: leaf names by T1 id

// Handler name for the decode histogram: control, T1 leaf, or T0 family
// (+ shape slot) — a reviewer's view of which shapes the guest executes.
static const char *cpu_pd_id_name(uint16_t id) {
    static char buf[64];
    if (id == PD_UNDECODED)
        return "undecoded";
    if (id == PD_CROSS)
        return "cross";
    if (id == PD_GENERIC)
        return "generic";
    if (id >= T1_FIRST && id < T1_END)
        return cpu_pd_t1_names[id - T1_FIRST];
    for (size_t i = 0; i < sizeof(pd_families) / sizeof(pd_families[0]); i++) {
        const pd_family_desc_t *f = &pd_families[i];
        if (id >= f->first && id <= f->last) {
            int slot = id - f->first;
            snprintf(buf, sizeof(buf), "%s+%d%s", f->name, slot, (g_cpu_pd_prop[id] & PD_P_TWIN) ? " (nf)" : "");
            return buf;
        }
    }
    return "?";
}

void cpu_pd_prop_init(void) {
    static bool done = false;
    if (done)
        return;
    done = true;
    g_pd_id_name[PD_ARCH_68K] = cpu_pd_id_name;
    // Control and T1 ids: never overwriters, always able to fault.
    for (uint32_t i = 0; i < PD_ID_COUNT; i++)
        g_cpu_pd_prop[i] = PD_P_CANFAULT;
    for (size_t i = 0; i < sizeof(pd_families) / sizeof(pd_families[0]); i++) {
        const pd_family_desc_t *f = &pd_families[i];
        const char *n = f->name;
        int slots = f->last - f->first + 1;
        if (pd_name_starts(n, "MOVE_")) {
            pd_fill_pairs(f, PD_P_WNZVC, pd_s7_mem, pd_dst_shape_mem(n));
        } else if (pd_name_starts(n, "MOVEA_") || pd_name_starts(n, "ADDA_") || pd_name_starts(n, "SUBA_")) {
            for (int k = 0; k < slots; k++)
                g_cpu_pd_prop[f->first + k] = pd_s7_mem(k) ? PD_P_CANFAULT : 0;
        } else if (pd_name_starts(n, "DIVU_") || pd_name_starts(n, "DIVS_")) {
            for (int k = 0; k < slots; k++)
                g_cpu_pd_prop[f->first + k] = PD_P_CANFAULT; // the divide can raise
        } else if (pd_name_ends(n, "_EA_DN") || pd_name_starts(n, "TST_") || pd_name_starts(n, "CMPA_") ||
                   pd_name_starts(n, "MULU_") || pd_name_starts(n, "MULS_")) {
            pd_fill_pairs(f, PD_P_WNZVC, pd_s7_mem, false);
        } else if (pd_name_ends(n, "_DN_EA") || pd_name_starts(n, "ADDI_") || pd_name_starts(n, "SUBI_") ||
                   pd_name_starts(n, "ANDI_") || pd_name_starts(n, "ORI_") || pd_name_starts(n, "EORI_") ||
                   pd_name_starts(n, "CMPI_") || pd_name_starts(n, "CLR_") ||
                   ((pd_name_starts(n, "ADDQ_") || pd_name_starts(n, "SUBQ_")) && slots == PD_D6P_SLOTS)) {
            pd_fill_pairs(f, PD_P_WNZVC, pd_d6_mem, false);
        } else if (pd_name_starts(n, "CMPM_")) {
            pd_fill_pairs(f, PD_P_WNZVC, NULL, true);
        } else if (pd_name_starts(n, "BTST_") || pd_name_starts(n, "BCHG_") || pd_name_starts(n, "BCLR_") ||
                   pd_name_starts(n, "BSET_")) {
            pd_fill_pairs(f, 0, NULL, false); // Z only: elidable, never an overwriter
        } else if (slots == 2) {
            pd_fill_pairs(f, PD_P_WNZVC, NULL, false); // NEG/NOT/EXT/SWAP/MOVEQ/shifts
        } else if (pd_name_starts(n, "BSR_") || pd_name_starts(n, "JSR_") || pd_name_starts(n, "RTS") ||
                   pd_name_starts(n, "RTD") || pd_name_starts(n, "UNLK") || pd_name_starts(n, "LINK_") ||
                   pd_name_starts(n, "PEA_") || pd_name_starts(n, "MOVEM_") || pd_name_starts(n, "ATRAP") ||
                   pd_name_starts(n, "TRAP")) {
            for (int k = 0; k < slots; k++)
                g_cpu_pd_prop[f->first + k] = PD_P_CANFAULT;
        } else {
            // ADDQ_AN/SUBQ_AN, EXG, ABCD/SBCD, Bcc/DBcc, JMP, NOP, LEA, Scc:
            // no flag result to elide, never an overwriter, cannot fault.
            for (int k = 0; k < slots; k++)
                g_cpu_pd_prop[f->first + k] = 0;
        }
    }
}

// The traced instruction was not executed (cpu_internal.h, cpu_sprint.h)
bool g_trace_cancel = false;
bool g_trace_armed = false; // a traced sprint is running (cpu_sprint.h)

// The 68000 register file and CCR at an address error (cpu_internal.h).
uint32_t g_m68k_fault_regs[16];
uint8_t g_m68k_fault_ccr;

// === Public Accessors ===

// FPU presence per CPU model (see cpu.h): the machine capability, true for
// the 68K models with a paired or on-chip FPU and for the PowerPC models.
// An explicit switch, so an unknown model never reads as having one.
bool cpu_has_fpu(int cpu_model) {
    switch (cpu_model) {
    case CPU_MODEL_68020: // paired 68881/68882
    case CPU_MODEL_68030: // paired 68882
    case CPU_MODEL_68040: // on-chip FPU
    case CPU_MODEL_PPC601: // on-chip FPU
    case CPU_MODEL_PPC604: // on-chip FPU
    case CPU_MODEL_PPC750: // on-chip FPU
        return true;
    default: // 68000 compacts
        return false;
    }
}

// Get the value of address register An (n=0-7)
uint32_t cpu_get_an(cpu_t *restrict cpu, int n) {
    assert(n >= 0 && n < 8);
    return cpu->a[n];
}

// Get the value of data register Dn (n=0-7)
uint32_t cpu_get_dn(cpu_t *restrict cpu, int n) {
    assert(n >= 0 && n < 8);
    return cpu->d[n];
}

// Get the program counter value
uint32_t cpu_get_pc(cpu_t *restrict cpu) {
    return cpu->pc;
}

// Set the value of address register An (n=0-7)
void cpu_set_an(cpu_t *restrict cpu, int n, uint32_t value) {
    assert(n >= 0 && n < 8);
    cpu->a[n] = value;
}

// Set the value of data register Dn (n=0-7)
void cpu_set_dn(cpu_t *restrict cpu, int n, uint32_t value) {
    assert(n >= 0 && n < 8);
    cpu->d[n] = value;
}

// Set the program counter value
void cpu_set_pc(cpu_t *restrict cpu, uint32_t value) {
    cpu->pc = value;
}

// The stack pointers by name: the active one is A7 (cpu_sp_read/write
// select it from S and M), so these always see and set the live value.

// Get the supervisor (interrupt) stack pointer value
uint32_t cpu_get_ssp(cpu_t *restrict cpu) {
    return cpu_sp_read(cpu, CPU_SP_ISP);
}

// Set the supervisor (interrupt) stack pointer value
void cpu_set_ssp(cpu_t *restrict cpu, uint32_t value) {
    cpu_sp_write(cpu, CPU_SP_ISP, value);
}

// Get the master stack pointer value (68020+)
uint32_t cpu_get_msp(cpu_t *restrict cpu) {
    return cpu_sp_read(cpu, CPU_SP_MSP);
}

// Set the master stack pointer value (68020+)
void cpu_set_msp(cpu_t *restrict cpu, uint32_t value) {
    cpu_sp_write(cpu, CPU_SP_MSP, value);
}

// Get the user stack pointer value
uint32_t cpu_get_usp(cpu_t *restrict cpu) {
    return cpu_sp_read(cpu, CPU_SP_USP);
}

// Set the user stack pointer value
void cpu_set_usp(cpu_t *restrict cpu, uint32_t value) {
    cpu_sp_write(cpu, CPU_SP_USP, value);
}

// Get the interrupt priority level
uint32_t cpu_get_ipl(cpu_t *restrict cpu) {
    return cpu->ipl;
}

// Set the interrupt priority level.
//
// THIS IS A BARE STORE, AND THAT IS THE CONTRACT.  Raising the IPL here does
// not itself wake a STOP-halted CPU; delivery happens when the scheduler's run
// loop next polls, which it does at the top of every iteration and again after
// each event batch (scheduler.c, the `is_stopped` branch).  That is sufficient
// because every caller raises the IPL from one of exactly two places:
//
//   1. inside a scheduler event callback -- every *_update_ipl in
//      m68k_board.c, av.c, iifx.c, lisa.c and compact.c reaches here that way;
//   2. before the run loop starts (the cold-boot `cpu_set_ipl(cpu, 0)` in
//      machine_irq_cold_reset, from each family's connect).
//
// In both, the scheduler polls before the CPU next executes anything.
//
// The five *_update_ipl implementations pair this call with cpu_reschedule(),
// which only reconciles sprint counters -- it is NOT the wake mechanism, and
// reading it as one is the mistake this comment exists to prevent.
//
// DO NOT "fix" this by calling cpu_check_interrupt() from here, even guarded on
// the CPU being stopped.  The guard is sound as far as it goes -- a stopped CPU
// is at a clean instruction boundary.  But the common caller is a device
// callback running inside process_event_queue(), so delivering there would push
// an exception frame and move the PC part-way through an event batch that then
// continues.  That reorders exception delivery against the remaining events for
// no present benefit: no caller today violates the invariant above.
//
// A caller that genuinely cannot satisfy it -- a host-input hook, or the
// `machine.irq.inject` method the interrupt-controller object nodes would add
// -- must drive delivery through the scheduler rather than widen this
// function.  cpu_poll_interrupt() below is the entry point for that.
void cpu_set_ipl(cpu_t *restrict cpu, uint32_t value) {
    if (value == 7 && cpu->ipl != 7)
        cpu->nmi_edge = 1; // level 7 is edge-sensitive (cpu_check_interrupt)
    if (value != cpu->ipl)
        debug_irq_level(value);
    cpu->ipl = value;
}

// True if the CPU is halted by a STOP instruction (awaiting an interrupt).  A
// CPU with a power-on reset pending is not: the reset ends the STOP.
bool cpu_is_stopped(cpu_t *restrict cpu) {
    return cpu->stopped != 0 && !cpu->reset_pending;
}

// The power-on reset, when one is pending (cpu_t.reset_pending): the CPU half
// of a reset, by the model's own sequence, which clears the flag.
static void cpu_take_reset(cpu_t *restrict cpu) {
    if (__builtin_expect(!cpu->reset_pending, 1))
        return;
    if (cpu->cpu_model == CPU_MODEL_68040)
        cpu_reset_to_vector_68040(cpu);
    else
        cpu_reset_to_vector_68030(cpu); // also the 68000's and the 68020's
}

// Service a pending interrupt if one is now eligible.  Used by the scheduler to
// wake a STOP-halted CPU after an event raises the IPL (the check normally runs
// only at instruction boundaries, which a stopped CPU never reaches).  A
// pending power-on reset comes first.
void cpu_poll_interrupt(cpu_t *restrict cpu) {
    cpu_take_reset(cpu);
    cpu_check_interrupt(cpu);
}

void cpu_select_active_view(cpu_t *restrict cpu) {
    cpu_select_soa(cpu->supervisor != 0);
}

void cpu_power_off(cpu_t *restrict cpu) {
    cpu_set_sr(cpu, (uint16_t)(cpu_get_sr(cpu) | 0x0700)); // mask levels 1-6
    cpu->stopped = 1; // nothing executes until a reset clears it
}

// Get the vector base register (68010+)
uint32_t cpu_get_vbr(cpu_t *restrict cpu) {
    return cpu->vbr;
}

// Set the vector base register (68010+)
void cpu_set_vbr(cpu_t *restrict cpu, uint32_t value) {
    cpu->vbr = value;
}

// Get the complete status register (includes CCR and system byte).
// On 68030/68040, includes M bit (bit 12) and T0 bit (bit 14).
uint16_t cpu_get_sr(cpu_t *restrict cpu) {
    uint16_t sr = read_ccr(cpu);

    sr |= (cpu->trace >> 1 & 1) << 15; // T1 -- bit 1 of cpu->trace on every model
    if (CPU_IS_020PLUS(cpu)) {
        sr |= (cpu->trace & 1) << 14; // T0 (does not exist below the 030)
        if (cpu->m)
            sr |= 1 << 12;
    }
    if (cpu->supervisor)
        sr |= 1 << 13;
    sr |= cpu->interrupt_mask << 8;

    return sr;
}

// Set the complete status register
void cpu_set_sr(cpu_t *restrict cpu, uint16_t sr) {
    write_sr(cpu, sr);
}

// Whether the CPU is currently in supervisor mode.
bool cpu_is_supervisor(cpu_t *restrict cpu) {
    return cpu->supervisor != 0;
}

// === Built-in alias registration =============================================
//
// `$pc`, `$d0`, `$fpcr`, etc. are convenience names that resolve through
// the alias table to their typed cpu / cpu.fpu paths. Registration is
// idempotent (alias.c returns 0 on a re-registration with the same
// target), so calling these from every cpu_init is safe.

// Register the 68K `$reg` aliases (alias_register_builtin_or_log logs a rejection)
static void register_cpu_aliases(void) {
    alias_register_builtin_or_log("cpu", "pc", "machine.cpu.pc");
    alias_register_builtin_or_log("cpu", "sr", "machine.cpu.sr");
    alias_register_builtin_or_log("cpu", "ccr", "machine.cpu.ccr");
    alias_register_builtin_or_log("cpu", "ssp", "machine.cpu.ssp");
    alias_register_builtin_or_log("cpu", "usp", "machine.cpu.usp");
    alias_register_builtin_or_log("cpu", "msp", "machine.cpu.msp");
    alias_register_builtin_or_log("cpu", "vbr", "machine.cpu.vbr");
    alias_register_builtin_or_log("cpu", "sp", "machine.cpu.sp");
    static const char *const dnames[] = {"d0", "d1", "d2", "d3", "d4", "d5", "d6", "d7"};
    static const char *const anames[] = {"a0", "a1", "a2", "a3", "a4", "a5", "a6", "a7"};
    for (int i = 0; i < 8; i++) {
        char path[24];
        snprintf(path, sizeof(path), "machine.cpu.%s", dnames[i]);
        alias_register_builtin_or_log("cpu", dnames[i], path);
        snprintf(path, sizeof(path), "machine.cpu.%s", anames[i]);
        alias_register_builtin_or_log("cpu", anames[i], path);
    }
}

static void register_fpu_aliases(void) {
    alias_register_builtin_or_log("cpu", "fpcr", "machine.cpu.fpu.fpcr");
    alias_register_builtin_or_log("cpu", "fpsr", "machine.cpu.fpu.fpsr");
    alias_register_builtin_or_log("cpu", "fpiar", "machine.cpu.fpu.fpiar");
    static const char *const fpnames[] = {"fp0", "fp1", "fp2", "fp3", "fp4", "fp5", "fp6", "fp7"};
    for (int i = 0; i < 8; i++) {
        char path[32];
        snprintf(path, sizeof(path), "machine.cpu.fpu.%s", fpnames[i]);
        alias_register_builtin_or_log("cpu", fpnames[i], path);
    }
}

// === Lifecycle ===

// Create and initialize a CPU instance for the specified model.
cpu_t *cpu_init(int cpu_model) {
    return cpu_init_fpu(cpu_model, cpu_has_fpu(cpu_model));
}

cpu_t *cpu_init_fpu(int cpu_model, bool fpu) {

    cpu_t *cpu = (cpu_t *)malloc(sizeof(cpu_t));
    if (!cpu)
        return NULL;

    memset(cpu, 0, sizeof(cpu_t));

    cpu->cpu_model = cpu_model;
    // Initial PC and SSP will be loaded from reset vectors after ROM is loaded
    cpu->pc = 0;
    cpu->a[7] = 0;
    cpu->supervisor = 1;
    cpu->interrupt_mask = 7;
    // 68030-specific registers default to zero (VBR=0, CACR=0, etc.)

    // The predecoded executors' id property table (once per process).
    cpu_pd_prop_init();

    // Allocate FPU state for the 68K models that carry one (68020/68030
    // paired 68881/68882, 68040 on-chip FPU — the same datapath serves all
    // three, see fpu.c).  cpu_has_fpu is also true for the PowerPC models,
    // whose FPU is not this 68881-format state.
    bool m68k_fpu_model =
        cpu->cpu_model == CPU_MODEL_68020 || cpu->cpu_model == CPU_MODEL_68030 || cpu->cpu_model == CPU_MODEL_68040;
    if (fpu && m68k_fpu_model) {
        cpu->fpu = fpu_init();
    }

    // The 68040 MMU is on-chip: the CPU owns its state (created here, freed
    // in cpu_delete); the 030 PMMU is the CPU's `mmu` child
    // (cpu_build_children).  MOVEC in cpu_68040.c reaches it through
    // cpu->mmu.  On checkpoint restore the register file follows the cpu_t
    // blob in the stream (see cpu_checkpoint).
    if (cpu->cpu_model == CPU_MODEL_68040)
        cpu->mmu = mmu040_init();

    // Object-tree binding — instance_data on the cpu node is the cpu_t
    // itself, on the fpu node it's the fpu_state_t* directly.
    cpu->cpu_object = object_claim(cpu_class_for(cpu->cpu_model), cpu, "cpu", machine_object());
    if (cpu->cpu_object) {
        object_set_label(cpu->cpu_object, "CPU");
        object_set_order(cpu->cpu_object, OBJ_ORDER_CPU);
        if (cpu->fpu) {
            cpu->fpu_object = object_new(&fpu_class, cpu->fpu, "fpu");
            if (cpu->fpu_object)
                object_attach(cpu->cpu_object, cpu->fpu_object);
        }
        // The 040's on-chip MMU binds its inspector here (the 030 PMMU is
        // the CPU's engine-built child).
        if (cpu->cpu_model == CPU_MODEL_68040 && cpu->mmu) {
            cpu->mmu_object = object_new(&mmu040_class, cpu->mmu, "mmu");
            if (cpu->mmu_object)
                object_attach(cpu->cpu_object, cpu->mmu_object);
        }
    }

    // Built-in `$reg` aliases. CPU set is always registered; FPU set
    // only when the model has one. Idempotent, so safe under repeated
    // cpu_init / cpu_delete cycles (e.g. machine.boot).
    register_cpu_aliases();
    if (cpu->fpu)
        register_fpu_aliases();

    return cpu;
}

// Load a saved CPU over one as built, in cpu_checkpoint's order: the
// plain-data prefix (the pointer fields and the bindings built for THIS
// machine stay), the 040's MMU register file without the bus backlink
// (mmu_attach_mmu040 establishes it), then the FP register file.
void cpu_load(cpu_t *cpu, checkpoint_t *checkpoint) {
    checkpoint_load_prefix(checkpoint, cpu, cpu_t);
    if (cpu->cpu_model == CPU_MODEL_68040 && cpu->mmu) {
        mmu040_state_t *m040 = (mmu040_state_t *)cpu->mmu;
        checkpoint_load_prefix(checkpoint, m040, mmu040_state_t);
        // The MMU state takes the loaded enable, and the translations the
        // software TLB holds are stale: the CPU's own cache, dropped here
        if (m040->bus) {
            mmu_attach_mmu040(m040->bus, m040);
            mmu_invalidate_tlb(m040->bus);
        }
    }
    if (cpu->fpu)
        system_read_checkpoint_data(checkpoint, cpu->fpu, sizeof(fpu_state_t));
}

struct mmu_state *cpu_mmu(cpu_t *cpu) {
    if (!cpu || !cpu->mmu)
        return NULL;
    if (cpu->cpu_model == CPU_MODEL_68040)
        return ((mmu040_state_t *)cpu->mmu)->bus;
    return (mmu_state_t *)cpu->mmu;
}

// Attach an MMU instance to a CPU made outside the engine and bind a
// `cpu.mmu` child object.  Idempotent.
void cpu_attach_mmu(cpu_t *cpu, void *mmu) {
    if (!cpu)
        return;
    cpu->mmu = mmu;
    if (!cpu->cpu_object || !mmu)
        return;
    if (cpu->mmu_object)
        return; // already attached (idempotent)
    mmu_state_t *state = (mmu_state_t *)mmu;
    cpu->mmu_object = object_new(state->pmmu_model == MMU_PMMU_68851 ? &mmu851_class : &mmu_class, mmu, "mmu");
    if (cpu->mmu_object)
        object_attach(cpu->cpu_object, cpu->mmu_object);
}

// Free resources associated with a CPU instance
void cpu_delete(cpu_t *cpu) {
    if (!cpu)
        return;
    if (g_bus_fault_regfile == cpu->d)
        g_bus_fault_regfile = NULL; // set per sprint by cpu_run_sprint
    // Set at every sprint entry and never cleared: it points at the old
    // scheduler's sprint counter, which write_sr (a debugger SR write before
    // the next machine's first sprint) would otherwise write through.
    g_bus_error_instr_ptr = NULL;
    object_destroy(&cpu->mmu_object);
    object_destroy(&cpu->fpu_object);
    object_destroy(&cpu->cpu_object);
    if (cpu->fpu) {
        fpu_free((fpu_state_t *)cpu->fpu);
        cpu->fpu = NULL;
    }
    // The 040 MMU is CPU-owned (see cpu_init), with the memory map's MMU
    // state over it (cpu_build_construct); the PMMU is the mmu child's.
    if (cpu->cpu_model == CPU_MODEL_68040 && cpu->mmu) {
        mmu040_state_t *m040 = (mmu040_state_t *)cpu->mmu;
        mmu_delete(m040->bus); // NULL-tolerant; clears g_mmu if it matches
        mmu040_delete(m040);
        cpu->mmu = NULL;
    }
    free(cpu);
}

// Save CPU state to a checkpoint
void cpu_checkpoint(cpu_t *restrict cpu, checkpoint_t *checkpoint) {
    if (!cpu || !checkpoint)
        return;
    // Write the plain-data PREFIX of cpu_t.  sizeof(cpu_t) reached past the
    // last guest-state member and shipped five host pointers -- void *mmu,
    // void *fpu and the three object bindings -- whose bytes are meaningless
    // in a stream and differ run to run, so they also made checkpoints
    // non-deterministic.  offsetof ends the blob at the first of them.
    checkpoint_save_prefix(checkpoint, cpu, cpu_t);
    // 68040: the on-chip MMU register file follows the cpu_t blob (the 030
    // PMMU is the CPU's `mmu` child and saves a block of its own).  Its
    // prefix, not sizeof: the struct ends in the host-side bus backlink,
    // which made every Quadra/AV checkpoint differ run to run.
    if (cpu->cpu_model == CPU_MODEL_68040 && cpu->mmu)
        checkpoint_save_prefix(checkpoint, cpu->mmu, mmu040_state_t);
    // The FP register file is guest state and was never saved at all: every
    // restore silently resumed against a zeroed FPU, so guest arithmetic came
    // back wrong rather than merely non-deterministic.  fpu_state_t is pure
    // POD (eight 80-bit registers plus four words and a flag), so it rides as
    // one blob like the 040 MMU above.  The struct has padding (six bytes
    // after every register's exponent, and after the flag) that register
    // assignments from by-value temporaries leave indeterminate, so the blob
    // is a field-by-field copy into a zeroed struct: same layout, but every
    // byte determined by the guest state.
    if (cpu->fpu) {
        const fpu_state_t *fpu = (const fpu_state_t *)cpu->fpu;
        fpu_state_t blob;
        memset(&blob, 0, sizeof(blob));
        for (int i = 0; i < 8; i++) {
            blob.fp[i].exponent = fpu->fp[i].exponent;
            blob.fp[i].mantissa = fpu->fp[i].mantissa;
        }
        blob.fpcr = fpu->fpcr;
        blob.fpsr = fpu->fpsr;
        blob.fpiar = fpu->fpiar;
        blob.pre_exc_mask = fpu->pre_exc_mask;
        blob.initialized = fpu->initialized;
        blob.exceptional_operand.exponent = fpu->exceptional_operand.exponent;
        blob.exceptional_operand.mantissa = fpu->exceptional_operand.mantissa;
        system_write_checkpoint_data(checkpoint, &blob, sizeof(blob));
    }
}

// === Runtime Dispatch ===

// 68K adapter for the scheduler's main-CPU seam:
// one indirect call per sprint, nothing per instruction.
static void cpu_if_run_sprint(void *ctx, uint32_t *instructions) {
    cpu_run_sprint((cpu_t *)ctx, instructions);
}

static bool cpu_if_is_stopped(void *ctx) {
    return cpu_is_stopped((cpu_t *)ctx);
}

static void cpu_if_poll_interrupt(void *ctx) {
    cpu_poll_interrupt((cpu_t *)ctx);
}

sched_cpu_if_t cpu_sched_if(cpu_t *cpu) {
    sched_cpu_if_t cif = {cpu, cpu_if_run_sprint, cpu_if_is_stopped, cpu_if_poll_interrupt};
    return cif;
}

// === Main-CPU debug interface adapter ===
// Debugger paths (breakpoints, disasm, shell prompt) reach the main CPU
// through this vtable so debug.c stays architecture-neutral.

static uint32_t cpu_dbgif_get_pc(void *ctx) {
    return cpu_get_pc((cpu_t *)ctx);
}

static void cpu_dbgif_set_pc(void *ctx, uint32_t pc) {
    cpu_set_pc((cpu_t *)ctx, pc);
    debug_pc_written(cpu_get_pc((cpu_t *)ctx)); // a redirect, not guest code: drop a stale resume skip
}

// Disassemble one 68K instruction at pc, reading the instruction stream
// through the debug memory view (side-effect-free).  Returns bytes consumed.
static int cpu_dbgif_disasm(void *ctx, uint32_t pc, char *buf, size_t buflen) {
    (void)ctx;
    uint16_t words[16]; // longest 68K instruction is 11 words (68020+); decoder may peek further
    for (int i = 0; i < 16; i++)
        words[i] = memory_debug_read_uint16(pc + (uint32_t)(i * 2));
    return cpu_disasm_n(words, buf, buflen) * 2;
}

// Logical→physical through the current MMU context (identity when off).
static uint32_t cpu_dbgif_translate(void *ctx, uint32_t logical, bool *ok) {
    (void)ctx;
    bool valid = true;
    uint32_t phys = debug_translate_address(logical, NULL, NULL, &valid);
    if (ok)
        *ok = valid;
    return phys;
}

// The 68K register file for debug.frame: D0-D7, A0-A7, PC, SR, USP, SSP.
static void cpu_dbgif_regs(void *ctx, struct value_map_builder *regs) {
    cpu_t *cpu = (cpu_t *)ctx;
    char rname[4];
    for (int i = 0; i < 8; i++) {
        snprintf(rname, sizeof(rname), "d%d", i);
        val_map_put(regs, rname, val_int((int64_t)cpu_get_dn(cpu, i)));
    }
    for (int i = 0; i < 8; i++) {
        snprintf(rname, sizeof(rname), "a%d", i);
        val_map_put(regs, rname, val_int((int64_t)cpu_get_an(cpu, i)));
    }
    val_map_put(regs, "pc", val_int((int64_t)cpu_get_pc(cpu)));
    val_map_put(regs, "sr", val_int((int64_t)cpu_get_sr(cpu)));
    val_map_put(regs, "usp", val_int((int64_t)cpu_get_usp(cpu)));
    val_map_put(regs, "ssp", val_int((int64_t)cpu_get_ssp(cpu)));
}

// Side-effect-free conversion of an 80-bit extended-precision register to
// a host double for display: the FPU's own fpu_to_double (which normalizes
// unnormals and rounds), run on a zeroed scratch state so it rounds to
// nearest whatever the live FPCR says, and the inexact / SNaN bits it sets
// land in the scratch FPSR, not the observed one.
static double fp80_to_display_double(float80_reg_t f) {
    fpu_state_t scratch = {0};
    uint64_t bits = fpu_to_double(&scratch, f);
    double result;
    memcpy(&result, &bits, sizeof(result));
    return result;
}

// The 68881/68882/68040 register file for debug.frame: fp0-fp7 as the raw
// 80-bit value in hex plus a decimal rendering, and FPCR/FPSR/FPIAR.
static bool cpu_dbgif_fpu(void *ctx, struct value_map_builder *fb) {
    fpu_state_t *fpu = (fpu_state_t *)((cpu_t *)ctx)->fpu;
    if (!fpu)
        return false;
    value_t *fps = NULL;
    size_t n_fps = 0, cap_fps = 0;
    char hexbuf[24];
    char valbuf[40];
    for (int i = 0; i < 8; i++) {
        value_map_builder_t *fpb = val_map_new();
        // 4 hex digits of exponent (with sign bit) + underscore + 16 hex
        // digits of mantissa. Underscore makes scanning easier.
        snprintf(hexbuf, sizeof(hexbuf), "%04X_%016llX", fpu->fp[i].exponent, (unsigned long long)fpu->fp[i].mantissa);
        val_map_put(fpb, "hex", val_str(hexbuf));
        // Decimal display — handle special values explicitly and keep the
        // value a string (Inf/NaN aren't legal JSON numbers).
        uint16_t e = fp80_exp(fpu->fp[i]);
        int sign = fp80_sign(fpu->fp[i]);
        if (e == 0 && fpu->fp[i].mantissa == 0)
            snprintf(valbuf, sizeof(valbuf), sign ? "-0" : "0");
        else if (e == 0x7FFF)
            snprintf(valbuf, sizeof(valbuf), "%s",
                     (fpu->fp[i].mantissa == 0 || (fpu->fp[i].mantissa & ~(1ULL << 63)) == 0) ? (sign ? "-Inf" : "Inf")
                                                                                              : "NaN");
        else
            snprintf(valbuf, sizeof(valbuf), "%.17g", fp80_to_display_double(fpu->fp[i]));
        val_map_put(fpb, "val", val_str(valbuf));
        val_list_push(&fps, &n_fps, &cap_fps, val_map_finish(fpb));
    }
    val_map_put(fb, "fp", val_list(fps, n_fps));
    val_map_put(fb, "fpcr", val_int((int64_t)fpu->fpcr));
    val_map_put(fb, "fpsr", val_int((int64_t)fpu->fpsr));
    val_map_put(fb, "fpiar", val_int((int64_t)fpu->fpiar));
    return true;
}

// Supervisor state, from SR.S.
static bool cpu_dbgif_is_supervisor(void *ctx) {
    return cpu_is_supervisor((cpu_t *)ctx);
}

cpu_debug_if_t cpu_debug_if(cpu_t *cpu) {
    // translate_mac is NULL: on 68K machines the mac world is the core's
    // own space (memory_debug_read already applies the 68k MMU).
    // translate_code is NULL: the debug translation serves both sides.
    cpu_debug_if_t dif = {.ctx = cpu,
                          .get_pc = cpu_dbgif_get_pc,
                          .set_pc = cpu_dbgif_set_pc,
                          .disasm = cpu_dbgif_disasm,
                          .translate = cpu_dbgif_translate,
                          .translate_mac = NULL,
                          .arch = "m68k",
                          .regs = cpu_dbgif_regs,
                          .fpu = cpu_dbgif_fpu,
                          .translate_code = NULL,
                          .is_supervisor = cpu_dbgif_is_supervisor};
    return dif;
}

// Run the appropriate decoder for the CPU model.
//
// The PMMU cores' register file is published to the memory slow paths here,
// outside the decoders (exception_bus_error_retry restores from the copy they
// take when a fault latches).  Storing cpu->d into a global inside a decoder
// lets the register file escape there: the compiler then reloads every cached
// register after each opaque call, which cost the decoders 2-5 % of their host
// instructions per guest instruction (the bench gate's metric A).
void cpu_run_sprint(cpu_t *restrict cpu, uint32_t *instructions) {
    cpu_take_reset(cpu); // a power-on's reset, before the first instruction
    g_bus_fault_regfile = cpu->cpu_model == CPU_MODEL_68000 ? NULL : cpu->d; // d[8] then a[8]
    if (cpu->cpu_model == CPU_MODEL_68040)
        cpu_run_68040(cpu, instructions);
    else if (cpu->cpu_model == CPU_MODEL_68030)
        cpu_run_68030(cpu, instructions);
    else if (cpu->cpu_model == CPU_MODEL_68020)
        cpu_run_68020(cpu, instructions);
    else
        cpu_run_68000(cpu, instructions);
}

// === Object-model class descriptors =========================================
//
// instance_data on the cpu node is the cpu_t* itself; lifetime is tied
// to cpu_init / cpu_delete.

// The cpu node is only ever created by cpu_init with a live cpu_t as its
// instance data, so the accessors below take it as given rather than each
// re-checking for NULL.
static cpu_t *cpu_from(struct object *self) {
    cpu_t *cpu = (cpu_t *)object_data(self);
    assert(cpu != NULL);
    return cpu;
}

// The CPU as the debugger reads or writes it: a power-on's pending reset is
// taken first, so a machine that has not yet run shows the registers its
// first instruction will see, and a register written to it is not then
// overwritten by the reset it was still owed.  Taking it early is invisible
// to the guest: the reset comes before any instruction either way.
static cpu_t *cpu_settled(struct object *self) {
    cpu_t *cpu = cpu_from(self);
    cpu_take_reset(cpu);
    return cpu;
}

// === CPU class ==============================================================

static DEF_GETTER(attr_cpu_pc) {
    cpu_t *cpu = cpu_settled(self);
    return val_uint(4, cpu_get_pc(cpu));
}

static DEF_GETTER(attr_cpu_sr) {
    cpu_t *cpu = cpu_settled(self);
    return val_uint(2, cpu_get_sr(cpu));
}

static DEF_GETTER(attr_cpu_ccr) {
    cpu_t *cpu = cpu_settled(self);
    return val_uint(1, cpu_get_sr(cpu) & 0xFFu);
}

static DEF_GETTER(attr_cpu_ssp) {
    cpu_t *cpu = cpu_settled(self);
    return val_uint(4, cpu_get_ssp(cpu));
}

static DEF_GETTER(attr_cpu_usp) {
    cpu_t *cpu = cpu_settled(self);
    return val_uint(4, cpu_get_usp(cpu));
}

static DEF_GETTER(attr_cpu_msp) {
    cpu_t *cpu = cpu_settled(self);
    return val_uint(4, cpu_get_msp(cpu));
}

static DEF_GETTER(attr_cpu_vbr) {
    cpu_t *cpu = cpu_settled(self);
    return val_uint(4, cpu_get_vbr(cpu));
}

static DEF_GETTER(attr_cpu_sp) {
    cpu_t *cpu = cpu_settled(self);
    return val_uint(4, cpu_get_an(cpu, 7));
}

// D0-D7 and A0-A7 share one getter/setter pair: the member's user_data holds
// the register number, with A registers offset by 8 (see CPU_DREG_MEMBER).
static DEF_GETTER(attr_cpu_reg) {
    cpu_t *cpu = cpu_settled(self);
    int n = (int)(uintptr_t)m->attr.user_data;
    return val_uint(4, n < 8 ? cpu_get_dn(cpu, n) : cpu_get_an(cpu, n - 8));
}

static DEF_SETTER(set_cpu_reg) {
    cpu_t *cpu = cpu_settled(self);
    int n = (int)(uintptr_t)m->attr.user_data;
    if (n < 8)
        cpu_set_dn(cpu, n, (uint32_t)in.u);
    else
        cpu_set_an(cpu, n - 8, (uint32_t)in.u);
    return val_none();
}

// === Setters for the named registers and CCR-bit attributes ===

static DEF_SETTER(set_cpu_pc) {
    cpu_t *cpu = cpu_settled(self);
    cpu_set_pc(cpu, (uint32_t)in.u);
    debug_pc_written(cpu_get_pc(cpu)); // an operator write: drop a stale resume skip
    return val_none();
}

// The member's width (2) makes the object layer reject a value wider than SR.
static DEF_SETTER(set_cpu_sr) {
    cpu_t *cpu = cpu_settled(self);
    cpu_set_sr(cpu, (uint16_t)in.u);
    return val_none();
}

static DEF_SETTER(set_cpu_ccr) {
    cpu_t *cpu = cpu_settled(self);
    uint16_t sr = cpu_get_sr(cpu);
    // Bits 5-7 of the CCR byte are unimplemented and read as zero
    sr = (sr & (uint16_t)~CPU_CCR_MASK) | (uint16_t)(in.u & CPU_CCR_MASK);
    cpu_set_sr(cpu, sr);
    return val_none();
}

static DEF_SETTER(set_cpu_ssp) {
    cpu_t *cpu = cpu_settled(self);
    cpu_set_ssp(cpu, (uint32_t)in.u);
    return val_none();
}

static DEF_SETTER(set_cpu_usp) {
    cpu_t *cpu = cpu_settled(self);
    cpu_set_usp(cpu, (uint32_t)in.u);
    return val_none();
}

static DEF_SETTER(set_cpu_msp) {
    cpu_t *cpu = cpu_settled(self);
    cpu_set_msp(cpu, (uint32_t)in.u);
    return val_none();
}

static DEF_SETTER(set_cpu_vbr) {
    cpu_t *cpu = cpu_settled(self);
    cpu_set_vbr(cpu, (uint32_t)in.u);
    return val_none();
}

// `cpu.sp` aliases A7 (the active stack pointer).
static DEF_SETTER(set_cpu_sp) {
    cpu_t *cpu = cpu_settled(self);
    cpu_set_an(cpu, 7, (uint32_t)in.u);
    return val_none();
}

// `cpu.instr_count` — total instructions retired since reset. Read-only;
// the scheduler owns the counter. Mirrors `print instr` from the legacy
// shell.
static DEF_GETTER(attr_cpu_instr_count) {
    return val_uint(8, cpu_instr_count());
}

// `cpu.reset_pending` -- a power-on's reset not yet taken (cpu_t).
static DEF_GETTER(attr_cpu_reset_pending) {
    return val_bool(cpu_from(self)->reset_pending != 0);
}

// `cpu.predecode` — 1 when the predecoded executor runs this CPU, 0 for the
// switch core.  Mirrors `predecode.enabled` (the pool's own node) so a
// reviewer can A/B any row from the shell without rebuilding.
static value_t attr_cpu_predecode(struct object *self, const member_t *m) {
    (void)self;
    (void)m;
    return val_uint(1, predecode_enabled() ? 1u : 0u);
}

static value_t set_cpu_predecode(struct object *self, const member_t *m, value_t in) {
    (void)self;
    (void)m;
    predecode_set_enabled((in.u & 1u) != 0);
    return val_none();
}

// `machine.cpu.frame([addr], [count], [before])` -- this CPU's debug frame,
// the contract every CPU-like object shares (debug_frame_build; debug.frame
// is the same call).
static DEF_METHOD(cpu_method_frame) {
    cpu_t *cpu = cpu_settled(self);
    cpu_debug_if_t dif = cpu_debug_if(cpu);
    return debug_frame_build(&dif, "machine.cpu.frame", argc, argv);
}

// CCR-bit attributes (cpu.c / cpu.v / cpu.z / cpu.n / cpu.x). 1-bit reads
// and writes that round-trip through SR — the legacy `set z 1` interface
// in typed form.  The member's user_data holds the bit's CPU_CCR_* mask.
static DEF_GETTER(attr_cpu_cc_bit) {
    uint16_t mask = (uint16_t)(uintptr_t)m->attr.user_data;
    return val_uint(1, (cpu_get_sr(cpu_settled(self)) & mask) ? 1u : 0u);
}

static DEF_SETTER(set_cpu_cc_bit) {
    cpu_t *cpu = cpu_settled(self);
    uint16_t mask = (uint16_t)(uintptr_t)m->attr.user_data;
    if (in.u > 1u)
        return val_err("must be 0 or 1");
    uint16_t sr = cpu_get_sr(cpu);
    if (in.u & 1u)
        sr |= mask;
    else
        sr &= (uint16_t)~mask;
    cpu_set_sr(cpu, sr);
    return val_none();
}

// A hex register attribute.  `width_` (bytes) makes the object layer reject a
// write that does not fit instead of the setter silently truncating it.
#define ATTR_RW_HEX_FW(name_, get_, set_, doc_, flags_, width_, user_)                                                 \
    {                                                                                                                  \
        .kind = MK_ATTR, .name = name_, .doc = doc_, .flags = flags_, .attr = {                                        \
            .type = VK_UINT,                                                                                           \
            .width = width_,                                                                                           \
            .presentation_flags = VFLAG_HEX,                                                                           \
            .get = get_,                                                                                               \
            .set = set_,                                                                                               \
            .user_data = (const void *)(uintptr_t)(user_)                                                              \
        }                                                                                                              \
    }
#define ATTR_RW_HEX_F(name_, get_, set_, doc_, flags_) ATTR_RW_HEX_FW(name_, get_, set_, doc_, flags_, 4, 0)
#define ATTR_RW_HEX(name_, get_, set_, doc_)           ATTR_RW_HEX_F(name_, get_, set_, doc_, 0)
// The same, shown only under the Advanced toggle.
#define ATTR_RW_HEX_ADV(name_, get_, set_, doc_) ATTR_RW_HEX_F(name_, get_, set_, doc_, M_CAT_ADVANCED)
// A read-only counter, shown only under the Advanced toggle.
#define ATTR_RO_ADV(name_, get_, doc_)                                                                                 \
    {                                                                                                                  \
        .kind = MK_ATTR, .name = name_, .flags = M_CAT_ADVANCED, .doc = doc_, .attr = {                                \
            .type = VK_UINT,                                                                                           \
            .get = get_,                                                                                               \
            .set = NULL                                                                                                \
        }                                                                                                              \
    }
// A condition-code bit: one of the five CCR flags, readable and writable as 0/1
// (Advanced: SR and CCR already show them).
#define ATTR_RW_BIT(name_, mask_, doc_)                                                                                \
    {                                                                                                                  \
        .kind = MK_ATTR, .name = name_, .doc = doc_, .flags = M_CAT_ADVANCED, .attr = {                                \
            .type = VK_UINT,                                                                                           \
            .get = attr_cpu_cc_bit,                                                                                    \
            .set = set_cpu_cc_bit,                                                                                     \
            .user_data = (const void *)(uintptr_t)(mask_)                                                              \
        }                                                                                                              \
    }
// D0..D7 and A0..A7 differ only by number, so generate their doc text too --
// sixteen hand-written strings saying "data register 3" would be sixteen
// chances to write "register 2".
#define CPU_DREG_MEMBER(N) ATTR_RW_HEX_FW("d" #N, attr_cpu_reg, set_cpu_reg, "Data register D" #N " (32-bit)", 0, 4, N)
#define CPU_AREG_MEMBER(N)                                                                                             \
    ATTR_RW_HEX_FW("a" #N, attr_cpu_reg, set_cpu_reg, "Address register A" #N " (32-bit)", 0, 4, 8 + N)

// Static members only: the `fpu` child (and, on the 68040, `mmu`) is attached
// at runtime by cpu_init, and the 030 PMMU's `mmu` by cpu_attach_mmu.
// clang-format off
static const member_t cpu_members[] = {
    ATTR_RW_HEX("pc",  attr_cpu_pc,  set_cpu_pc,  "Program counter — address of the next instruction to execute"),
    ATTR_RW_HEX_FW("sr", attr_cpu_sr, set_cpu_sr, "Status register: the CCR in the low byte, plus the supervisor/trace bits and interrupt mask", 0, 2, 0),
    ATTR_RW_HEX_FW("ccr", attr_cpu_ccr, set_cpu_ccr, "Condition code register — the low byte of SR (X, N, Z, V, C)", M_CAT_ADVANCED, 1, 0),
    ATTR_RW_HEX_ADV("ssp", attr_cpu_ssp, set_cpu_ssp, "Supervisor stack pointer, the A7 seen in supervisor mode"),
    ATTR_RW_HEX_ADV("usp", attr_cpu_usp, set_cpu_usp, "User stack pointer, the A7 seen in user mode"),
    ATTR_RW_HEX_ADV("msp", attr_cpu_msp, set_cpu_msp, "Master stack pointer (68020+); used instead of SSP when SR's M bit is set"),
    ATTR_RW_HEX_ADV("vbr", attr_cpu_vbr, set_cpu_vbr, "Vector base register (68010+) — where the exception vector table starts"),
    ATTR_RW_HEX("sp",  attr_cpu_sp,  set_cpu_sp,  "Whichever stack pointer A7 currently selects, following the SR's S and M bits"),
    CPU_DREG_MEMBER(0), CPU_DREG_MEMBER(1), CPU_DREG_MEMBER(2), CPU_DREG_MEMBER(3),
    CPU_DREG_MEMBER(4), CPU_DREG_MEMBER(5), CPU_DREG_MEMBER(6), CPU_DREG_MEMBER(7),
    CPU_AREG_MEMBER(0), CPU_AREG_MEMBER(1), CPU_AREG_MEMBER(2), CPU_AREG_MEMBER(3),
    CPU_AREG_MEMBER(4), CPU_AREG_MEMBER(5), CPU_AREG_MEMBER(6), CPU_AREG_MEMBER(7),
    ATTR_RW_BIT("c", CPU_CCR_CARRY, "Carry flag"),
    ATTR_RW_BIT("v", CPU_CCR_OVERFLOW, "Overflow flag"),
    ATTR_RW_BIT("z", CPU_CCR_ZERO, "Zero flag"),
    ATTR_RW_BIT("n", CPU_CCR_NEGATIVE, "Negative flag"),
    ATTR_RW_BIT("x", CPU_CCR_EXTEND, "Extend flag — the carry out that multi-precision arithmetic carries in"),
    ATTR_RO_ADV("instr_count", attr_cpu_instr_count, "Instructions retired since the machine was created"),
    {.kind = MK_ATTR, .name = "reset_pending", .flags = M_CAT_ADVANCED,
     .doc = "True from a power-on until the CPU next runs and takes its reset (the vector fetch)",
     .attr = {.type = VK_BOOL, .get = attr_cpu_reset_pending}},
    {.kind = MK_ATTR, .name = "predecode", .flags = M_CAT_ADVANCED,
     .doc = "1 when the predecoded executor runs this CPU, 0 for the switch core (mirrors predecode.enabled)",
     .attr = {.type = VK_UINT, .get = attr_cpu_predecode, .set = set_cpu_predecode}},
    {.kind = MK_METHOD, .name = "frame", .examples = EXAMPLES("machine.cpu.frame", "machine.cpu.frame 0x40800000 16"),
     .doc = "The CPU's debug frame: registers, a disassembly window and per-row translation",
     .method = {.result_doc = "{arch, pc, regs, rows, fpu?}", .args = debug_frame_args, .nargs = DEBUG_FRAME_NARGS, .result = VK_MAP, .fn = cpu_method_frame}},
};
// clang-format on

// The CPU's lifecycle: its block, saved and loaded over it as built.
static void cpu_class_life_save(void *self, checkpoint_t *cp) {
    cpu_checkpoint((cpu_t *)self, cp);
}
static void cpu_class_life_load(void *self, checkpoint_t *cp) {
    cpu_load((cpu_t *)self, cp);
}
// Power-on: the reset is taken when the CPU next runs, against the machine as
// power-on and the board's /RESET net leave it (the vectors at $0/$4 are ROM
// only once the overlay is armed); power_on itself reads nothing.
static void cpu_class_life_power_on(void *self) {
    ((cpu_t *)self)->reset_pending = 1;
}
static const object_life_t cpu_class_life = {
    .save = cpu_class_life_save, .load = cpu_class_life_load, .power_on = cpu_class_life_power_on};

// The CPU's own child: its paged MMU, machine.cpu.mmu -- the 68030's PMMU,
// or the MC68851 in a 68020's socket.  (The 68040's is part of the chip's
// register file: cpu_init makes it.)  A 68020 with an empty socket has none.
static void cpu_build_children(const void *params, struct object_emit *e) {
    const cpu_params_t *p = params;
    if (p->model == CPU_MODEL_68030)
        object_emit_child(e, "mmu", &mmu_class, NULL);
    else if (p->model == CPU_MODEL_68020 && p->mmu851)
        object_emit_child(e, "mmu", &mmu851_class, NULL);
}

// Find the CPU node's `mmu` child (built before the CPU)
static void cpu_mmu_child_visit(struct object *parent, struct object *child, void *ud) {
    (void)parent;
    if (strcmp(object_name(child), "mmu") == 0)
        *(void **)ud = object_data(child);
}

// Built by the engine (machine_build.h): the main 68k CPU, with its MMU, run
// by the scheduler built before it (it attaches itself).
static void *cpu_build_construct(struct object *self, const void *params, struct config *cfg) {
    const cpu_params_t *p = params;
    if (!cfg->scheduler)
        return NULL; // no scheduler was built before it
    cpu_t *cpu = cpu_init_fpu(p->model, p->fpu);
    if (!cpu)
        return NULL;
    if (cpu->cpu_model == CPU_MODEL_68040) {
        // The 040's translation: the memory map's MMU state over the
        // register file cpu_init made
        mmu_state_t *mmu = mmu_init();
        if (!mmu) {
            cpu_delete(cpu);
            return NULL;
        }
        mmu_attach_mmu040(mmu, (mmu040_state_t *)cpu->mmu);
        memory_map_set_pmmu(cfg->memory_map, mmu);
    } else {
        // The 68030's PMMU or the 68020's MC68851: the child, the map's
        // already.  The fault hook runs on the map's PMMU and the 68030
        // bus-error path reads cpu->mmu (asserted equal there).
        void *mmu = NULL;
        object_each_attached(self, cpu_mmu_child_visit, &mmu);
        cpu->mmu = mmu;
    }
    cfg->cpu = cpu;
    sched_cpu_if_t cif = cpu_sched_if(cpu);
    scheduler_attach_cpu(cfg->scheduler, &cif);
    return cpu;
}

static void cpu_build_destroy(void *state, struct config *cfg) {
    cpu_t *cpu = state;
    if (cfg->cpu == state)
        cfg->cpu = NULL;
    if (cfg->scheduler)
        scheduler_attach_cpu(cfg->scheduler, NULL); // the scheduler outlives the core
    if (cpu->cpu_model == CPU_MODEL_68040 && cfg->memory_map)
        memory_map_set_pmmu(cfg->memory_map, NULL); // the 040's MMU state goes with the CPU
    else
        cpu->mmu = NULL; // the PMMU is its child's
    cpu_delete(cpu);
}

// The CPU's entry
static const param_field_t cpu_fields[] = {
    PARAM_FIELD(cpu_params_t, model, PARAM_INT, "model"),
    PARAM_FIELD(cpu_params_t, fpu, PARAM_BOOL, "fpu"),
    PARAM_FIELD(cpu_params_t, mmu851, PARAM_BOOL, "mmu851"),
};
static const object_build_ops_t cpu_build = {.fields = cpu_fields,
                                             .n_fields = sizeof cpu_fields / sizeof cpu_fields[0],
                                             .children = cpu_build_children,
                                             .construct = cpu_build_construct,
                                             .destroy = cpu_build_destroy};

// One class per processor over the same members.
#define CPU_CLASS(var, class_name, class_doc)                                                                          \
    static const class_desc_t var = {                                                                                  \
        .life = &cpu_class_life,                                                                                       \
        .build = &cpu_build,                                                                                           \
        .params_size = sizeof(cpu_params_t),                                                                           \
        .name = class_name,                                                                                            \
        .members = cpu_members,                                                                                        \
        .n_members = sizeof(cpu_members) / sizeof(cpu_members[0]),                                                     \
        .doc = class_doc,                                                                                              \
    }
CPU_CLASS(cpu_class, "m68000", "The main CPU, a 68000: registers and execution state");
CPU_CLASS(cpu_class_68020, "m68020", "The main CPU, a 68020: registers and execution state");
CPU_CLASS(cpu_class_68030, "m68030", "The main CPU, a 68030: registers and execution state");
CPU_CLASS(cpu_class_68040, "m68040", "The main CPU, a 68040: registers and execution state");

// The class of a CPU of `model`.
const class_desc_t *cpu_class_for(int model) {
    switch (model) {
    case CPU_MODEL_68020:
        return &cpu_class_68020;
    case CPU_MODEL_68030:
        return &cpu_class_68030;
    case CPU_MODEL_68040:
        return &cpu_class_68040;
    default:
        return &cpu_class;
    }
}

// === CPU.fpu child class ====================================================
//
// instance_data on the fpu node is the fpu_state_t* itself; lifetime
// is tied to cpu_init / cpu_delete (the parent cpu owns the fpu).

static fpu_state_t *fpu_from(struct object *self) {
    return (fpu_state_t *)object_data(self);
}

// FP0..FP7: 80-bit extended precision. Expose the raw register bytes
// as VK_BYTES (10 bytes) so the formatter can hex-dump it and tests
// can compare bit-for-bit. Conversion to a host double is lossy and
// belongs in a future helper; this keeps the raw payload visible.
static DEF_GETTER(attr_fpu_fpN) {
    fpu_state_t *fpu = fpu_from(self);
    if (!fpu)
        return val_err("fpu not present");
    int n = (int)(uintptr_t)m->attr.user_data;
    if (n < 0 || n > 7)
        return val_err("invalid fp register index %d", n);
    return val_bytes(&fpu->fp[n], sizeof(fpu->fp[n]));
}

#define FP_REG(idx)                                                                                                    \
    {                                                                                                                  \
        .kind = MK_ATTR, .name = "fp" #idx,                                                                            \
        .doc = "Floating-point data register FP" #idx " — 80-bit extended precision, as raw bytes", .attr = {          \
            .type = VK_BYTES,                                                                                          \
            .get = attr_fpu_fpN,                                                                                       \
            .set = NULL,                                                                                               \
            .user_data = (const void *)(uintptr_t)idx                                                                  \
        }                                                                                                              \
    }

static const member_t fpu_members[] = {
    FP_REG(0),
    FP_REG(1),
    FP_REG(2),
    FP_REG(3),
    FP_REG(4),
    FP_REG(5),
    FP_REG(6),
    FP_REG(7),
    {.kind = MK_ATTR,
         .name = "fpcr",
         .flags = M_CAT_ADVANCED,
         .doc = "Floating-point control register: rounding mode, rounding precision, and the exception enables",
         .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, OBJ_U32_GET(fpu_state_t, fpcr), .set = NULL}                                                                                                                   },
    {.kind = MK_ATTR,
         .name = "fpsr",
         .flags = M_CAT_ADVANCED,
         .doc = "Floating-point status register: condition codes, quotient byte, and the accrued/current exception bytes",
         .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, OBJ_U32_GET(fpu_state_t, fpsr), .set = NULL}                                                                                                                   },
    {.kind = MK_ATTR,
         .name = "fpiar",
         .flags = M_CAT_ADVANCED,
         .doc =
         "Address of the last floating-point instruction that could take an exception — where a trap handler resumes",   .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, OBJ_U32_GET(fpu_state_t, fpiar), .set = NULL}},
};

static const class_desc_t fpu_class = {
    .name = "fpu",
    .doc = "The 68881/68882 floating-point unit registers",
    .members = fpu_members,
    .n_members = sizeof(fpu_members) / sizeof(fpu_members[0]),
};

// === CPU.mmu child class ====================================================
//
// On M68030, the PMMU is integrated into the CPU.  Expose the MMU registers
// (TC, CRP, SRP, TT0, TT1, MMUSR) as cpu.mmu.* attributes so debug probes
// can compare translation state across machines without modifying the C
// code.  instance_data on the mmu node is the mmu_state_t* directly.

static mmu_state_t *mmu_from(struct object *self) {
    return (mmu_state_t *)object_data(self);
}

static DEF_GETTER(attr_mmu_crp_hi) {
    mmu_state_t *mmu = mmu_from(self);
    if (!mmu)
        return val_err("mmu not present");
    return val_uint(4, (uint32_t)(mmu->crp >> 32));
}

static DEF_GETTER(attr_mmu_crp_lo) {
    mmu_state_t *mmu = mmu_from(self);
    if (!mmu)
        return val_err("mmu not present");
    return val_uint(4, (uint32_t)(mmu->crp & 0xFFFFFFFF));
}

static DEF_GETTER(attr_mmu_srp_hi) {
    mmu_state_t *mmu = mmu_from(self);
    if (!mmu)
        return val_err("mmu not present");
    return val_uint(4, (uint32_t)(mmu->srp >> 32));
}

static DEF_GETTER(attr_mmu_srp_lo) {
    mmu_state_t *mmu = mmu_from(self);
    if (!mmu)
        return val_err("mmu not present");
    return val_uint(4, (uint32_t)(mmu->srp & 0xFFFFFFFF));
}

static DEF_GETTER(attr_mmu_mmusr) {
    mmu_state_t *mmu = mmu_from(self);
    if (!mmu)
        return val_err("mmu not present");
    return val_uint(2, mmu->mmusr); // a 16-bit register (MMUSR, the 851's PSR)
}

static DEF_GETTER(attr_mmu_drp_hi) {
    mmu_state_t *mmu = mmu_from(self);
    if (!mmu)
        return val_err("mmu not present");
    return val_uint(4, (uint32_t)(mmu->drp >> 32));
}

static DEF_GETTER(attr_mmu_drp_lo) {
    mmu_state_t *mmu = mmu_from(self);
    if (!mmu)
        return val_err("mmu not present");
    return val_uint(4, (uint32_t)(mmu->drp & 0xFFFFFFFF));
}

// The MC68851's narrow registers (PCSR, AC, CAL, VAL, SCC), read through one
// getter per register.
static DEF_GETTER(attr_mmu_pcsr) {
    mmu_state_t *mmu = mmu_from(self);
    if (!mmu)
        return val_err("mmu not present");
    return val_uint(2, mmu->pcsr);
}

static DEF_GETTER(attr_mmu_ac) {
    mmu_state_t *mmu = mmu_from(self);
    if (!mmu)
        return val_err("mmu not present");
    return val_uint(2, mmu->ac);
}

static DEF_GETTER(attr_mmu_cal) {
    mmu_state_t *mmu = mmu_from(self);
    if (!mmu)
        return val_err("mmu not present");
    return val_uint(1, mmu->cal);
}

static DEF_GETTER(attr_mmu_val) {
    mmu_state_t *mmu = mmu_from(self);
    if (!mmu)
        return val_err("mmu not present");
    return val_uint(1, mmu->val);
}

static DEF_GETTER(attr_mmu_scc) {
    mmu_state_t *mmu = mmu_from(self);
    if (!mmu)
        return val_err("mmu not present");
    return val_uint(1, mmu->scc);
}

static DEF_GETTER(attr_mmu_enabled) {
    mmu_state_t *mmu = mmu_from(self);
    if (!mmu)
        return val_err("mmu not present");
    return val_uint(1, mmu->enabled ? 1 : 0);
}

// === Inspection methods, shared by the 030 and 040 nodes ===================
//
// translate, walk, map, descriptor and peek exist on every MMU kind (68030,
// 68040, PowerPC, the Lisa's segment MMU) with the same result shapes
// (debug_mmu.h), so a debugger needs no per-kind code to label an address,
// trace a translation, list the mappings or read memory.  The translation
// itself is mmu_debug_translate, which dispatches to the 68040 walker.

// The 68K MMUs' debugger translation (debug_mmu_xlate_fn).
static void mmu68k_xlate(void *ctx, uint32_t addr, bool supervisor, bool fetch, mmu_xlate_t *out, mmu_trace_t *trace) {
    (void)ctx;
    mmu_debug_translate(g_mmu, addr, supervisor, fetch, out, trace);
}

// translate(addr, [supervisor], [fetch]) -> {phys, valid, via, access}.
// Omitted `supervisor` means the CPU's current state.  `fetch` selects the
// 040's instruction TT registers; the 030 PMMU's TT match does not distinguish.
static DEF_METHOD(mmu68k_method_translate) {
    return debug_mmu_translate(mmu68k_xlate, NULL, debug_cpu_is_supervisor(), argc, argv);
}

// walk(addr, [supervisor], [fetch]) -> translate's map plus the steps: the
// TT check, the root pointer, and every table level the walk read.
static DEF_METHOD(mmu68k_method_walk) {
    return debug_mmu_walk(mmu68k_xlate, NULL, debug_cpu_is_supervisor(), argc, argv);
}

// map([start], [end], [supervisor], [fetch], [limit]) -> the mapped runs.
// The scan steps one page: TC.PS on the 030 PMMU and the 851 (256 bytes to
// 32 KB; below 4 KB a coarser step would call a run linear when the pages
// between two samples map elsewhere), 4 KB otherwise (the 040's 4 or 8 KB).
static DEF_METHOD(mmu68k_method_map) {
    unsigned shift = 12;
    if (g_mmu && !g_mmu->m040 && TC_PS(g_mmu->tc) >= 8 && TC_PS(g_mmu->tc) < 12)
        shift = TC_PS(g_mmu->tc);
    return debug_mmu_map(mmu68k_xlate, NULL, debug_cpu_is_supervisor(), 1ull << 32, shift, argc, argv);
}

// descriptor formats: the 030's two descriptor sizes; the 040's three table
// levels (the level decides how a 4-byte descriptor reads).
static const char *const mmu030_desc_formats[] = {"short", "long", NULL};
static const char *const mmu040_desc_formats[] = {"root", "pointer", "page", NULL};

// Index of the `format` argument (argv[2]) in its enum table; `dflt` when omitted.
static int desc_format(int argc, const value_t *argv, const char *const *table, int dflt) {
    if (argc <= 2)
        return dflt;
    if (argv[2].kind == VK_ENUM)
        return argv[2].enm.idx;
    if (argv[2].kind == VK_STRING && argv[2].s)
        for (int i = 0; table[i]; i++)
            if (strcmp(argv[2].s, table[i]) == 0)
                return i;
    return dflt;
}

// descriptor(addr, [count], [format]) on the 68030 and the MC68851: decode
// short (4-byte) or long (8-byte) descriptors at a physical address.  A
// descriptor's own type field says page or table; at the last level a table
// type means indirect, whose address is bits 31:2 (`indirect`), where a
// table's is bits 31:4 (`next`).  On the 851 a page descriptor also carries
// G and L, and a long one RAL, WAL and SG (MC68851UM 5.1.5.3).
static DEF_METHOD(mmu030_method_descriptor) {
    if (!g_mmu)
        return val_err("mmu not present");
    uint32_t addr = (uint32_t)argv[0].u;
    uint32_t count = debug_mmu_desc_count(argc, argv);
    bool is_long = desc_format(argc, argv, mmu030_desc_formats, 0) == 1;
    uint32_t ps_mask = (1u << TC_PS(g_mmu->tc)) - 1; // page-address bits below the page size are unused
    bool m851 = mmu_is_68851(g_mmu);
    value_t *items = NULL;
    size_t len = 0, cap = 0;
    for (uint32_t i = 0; i < count; i++, addr += is_long ? 8 : 4) {
        uint32_t hi = memory_phys_read32(addr);
        uint32_t lo = is_long ? memory_phys_read32(addr + 4) : hi;
        uint32_t dt = hi & 3;
        value_map_builder_t *b = val_map_new();
        debug_mmu_put_hex(b, "addr", addr);
        debug_mmu_put_hex(b, "desc", hi);
        if (is_long)
            debug_mmu_put_hex(b, "desc_lo", lo);
        val_map_put(b, "dt", val_uint(4, dt));
        val_map_put(b, "type", val_str(dt == DESC_DT_INVALID ? "invalid" : dt == DESC_DT_PAGE ? "page" : "table"));
        if (dt != DESC_DT_INVALID) {
            debug_mmu_put_bool(b, "wp", (hi >> 2) & 1);
            debug_mmu_put_bool(b, "u", (hi >> 3) & 1);
            if (is_long) {
                debug_mmu_put_bool(b, "s", (hi >> 8) & 1);
                // LIMIT and L/U: a long table descriptor and a long
                // (early-termination) page descriptor both carry them
                val_map_put(b, "limit", val_uint(4, (hi >> 16) & 0x7FFF));
                debug_mmu_put_bool(b, "lower_limit", (hi >> 31) & 1);
                if (m851) {
                    val_map_put(b, "ral", val_uint(1, (hi >> 13) & 7));
                    val_map_put(b, "wal", val_uint(1, (hi >> 10) & 7));
                    debug_mmu_put_bool(b, "sg", (hi >> 9) & 1);
                }
            }
        }
        if (dt == DESC_DT_PAGE) {
            debug_mmu_put_bool(b, "m", (hi >> 4) & 1);
            debug_mmu_put_bool(b, "ci", (hi >> 6) & 1);
            if (m851) {
                debug_mmu_put_bool(b, "g", (hi >> 7) & 1);
                debug_mmu_put_bool(b, "l", (hi >> 5) & 1);
            }
            debug_mmu_put_hex(b, "phys", lo & ~ps_mask & 0xFFFFFFFCu);
        } else if (dt != DESC_DT_INVALID) {
            debug_mmu_put_hex(b, "next", lo & 0xFFFFFFF0u);
            debug_mmu_put_hex(b, "indirect", lo & 0xFFFFFFFCu);
            val_map_put(b, "next_format", val_str(dt == DESC_DT_TABLE8 ? "long" : "short"));
        }
        val_list_push(&items, &len, &cap, val_map_finish(b));
    }
    return val_list(items, len);
}

// descriptor(addr, [count], [format]) on the 68040: decode 4-byte root,
// pointer or page descriptors at a physical address.
static DEF_METHOD(mmu040_method_descriptor) {
    if (!g_mmu || !g_mmu->m040)
        return val_err("mmu not present");
    uint32_t addr = (uint32_t)argv[0].u;
    uint32_t count = debug_mmu_desc_count(argc, argv);
    int fmt = desc_format(argc, argv, mmu040_desc_formats, 2);
    bool page8k = (g_mmu->m040->tc & TC040_P) != 0;
    value_t *items = NULL;
    size_t len = 0, cap = 0;
    for (uint32_t i = 0; i < count; i++, addr += 4) {
        uint32_t d = memory_phys_read32(addr);
        uint32_t dt = d & 3;
        value_map_builder_t *b = val_map_new();
        debug_mmu_put_hex(b, "addr", addr);
        debug_mmu_put_hex(b, "desc", d);
        val_map_put(b, "dt", val_uint(4, dt));
        if (fmt != 2) {
            // Root / pointer level: UDT 2 or 3 is resident, pointing at the next table.
            bool resident = dt >= 2;
            val_map_put(b, "type", val_str(resident ? "table" : "invalid"));
            if (resident) {
                debug_mmu_put_bool(b, "wp", (d >> 2) & 1);
                debug_mmu_put_bool(b, "u", (d >> 3) & 1);
                uint32_t mask = fmt == 0 ? 0xFFFFFE00u : page8k ? 0xFFFFFF80u : 0xFFFFFF00u;
                debug_mmu_put_hex(b, "next", d & mask);
            }
        } else if (dt == 2) {
            // Page level, PDT 2: an indirect pointer to the real page descriptor.
            val_map_put(b, "type", val_str("indirect"));
            debug_mmu_put_hex(b, "next", d & 0xFFFFFFFCu);
        } else {
            val_map_put(b, "type", val_str(dt == 0 ? "invalid" : "page"));
            if (dt != 0) {
                debug_mmu_put_bool(b, "wp", (d >> 2) & 1);
                debug_mmu_put_bool(b, "u", (d >> 3) & 1);
                debug_mmu_put_bool(b, "m", (d >> 4) & 1);
                debug_mmu_put_bool(b, "s", (d >> 7) & 1);
                debug_mmu_put_bool(b, "g", (d >> 10) & 1);
                val_map_put(b, "cm", val_uint(4, (d >> 5) & 3));
                debug_mmu_put_hex(b, "phys", d & (page8k ? 0xFFFFE000u : 0xFFFFF000u));
            }
        }
        val_list_push(&items, &len, &cap, val_map_finish(b));
    }
    return val_list(items, len);
}

// One peek read: "logical" reads through the MMU in the CPU's current state;
// "physical" reads the physical address directly.
static value_t mmu68k_peek_read(void *ctx, uint32_t addr, unsigned size, bool physical, uint32_t *out) {
    (void)ctx;
    if (physical) {
        bool ok;
        *out = memory_debug_read_phys(addr, size, &ok);
        return ok ? val_none() : val_err("peek: nothing at physical $%08X", addr);
    }
    *out = size == 1   ? memory_debug_read_uint8(addr)
           : size == 2 ? memory_debug_read_uint16(addr)
                       : memory_debug_read_uint32(addr);
    return val_none();
}

// peek(addr, [size], [space]) -> the value, big-endian (debug_mmu_peek).
static DEF_METHOD(mmu68k_method_peek) {
    return debug_mmu_peek(mmu68k_peek_read, NULL, argc, argv);
}

// descriptor's arguments, one table per descriptor-format vocabulary.
static const arg_decl_t mmu030_desc_args[] = {
    {.name = "addr",
     .kind = VK_UINT,
     .presentation_flags = VFLAG_HEX,
     .doc = "physical address of the first descriptor"},
    {.name = "count",
     .kind = VK_UINT,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .default_value = &debug_mmu_desc_count_default,
     .doc = "how many consecutive descriptors (at most 256)"},
    {.name = "format",
     .kind = VK_ENUM,
     .enum_values = mmu030_desc_formats,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .doc = "\"short\" (4-byte) or \"long\" (8-byte) descriptors",
     .default_doc = "short"},
};
static const arg_decl_t mmu040_desc_args[] = {
    {.name = "addr",
     .kind = VK_UINT,
     .presentation_flags = VFLAG_HEX,
     .doc = "physical address of the first descriptor"},
    {.name = "count",
     .kind = VK_UINT,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .default_value = &debug_mmu_desc_count_default,
     .doc = "how many consecutive descriptors (at most 256)"},
    {.name = "format",
     .kind = VK_ENUM,
     .enum_values = mmu040_desc_formats,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .doc = "the table level the descriptors sit at: \"root\", \"pointer\" or \"page\"",
     .default_doc = "page"},
};
static const arg_decl_t mmu68k_peek_args[DEBUG_MMU_PEEK_NARGS] =
    DEBUG_MMU_PEEK_ARGS("address", "\"logical\" or \"physical\"");

// The methods both 68K mmu member tables share (descriptor differs: each
// table adds its own after this).
// clang-format off
#define MMU68K_METHODS                                                                                                 \
    {.kind = MK_METHOD,                                                                                                 \
     .name = "translate",                                                                                              \
     .examples = EXAMPLES("machine.cpu.mmu.translate 0x40800000", "machine.cpu.mmu.translate 0x2000 supervisor=false"),                     \
     .doc = "Translate an address, side-effect-free (same shape on every MMU kind)",                                   \
     .method = {.result_doc = "{phys, valid, via, access}",                                                            \
                .args = debug_mmu_xlate_args, .nargs = DEBUG_MMU_XLATE_NARGS, .result = VK_MAP,                        \
                .fn = mmu68k_method_translate}},                                                                       \
    {.kind = MK_METHOD,                                                                                                 \
     .name = "walk",                                                                                                   \
     .examples = EXAMPLES("machine.cpu.mmu.walk 0x40800000", "machine.cpu.mmu.walk 0x2000 supervisor=false"),             \
     .doc = "Translate an address and show every step: TT registers, root pointer, each table level read",           \
     .method = {.result_doc = "{phys, valid, via, access, steps: [{step, outcome, ...}]}",                              \
                .args = debug_mmu_xlate_args, .nargs = DEBUG_MMU_XLATE_NARGS, .result = VK_MAP,                        \
                .fn = mmu68k_method_walk}},                                                                            \
    {.kind = MK_METHOD,                                                                                                 \
     .name = "map",                                                                                                    \
     .examples = EXAMPLES("machine.cpu.mmu.map", "machine.cpu.mmu.map 0 0x10000000 supervisor=false"),                 \
     .doc = "List the mapped address ranges: runs that translate linearly with the same via and access",            \
     .method = {.result_doc = "[{start, size, phys, via, access}]",                                             \
                .args = debug_mmu_map_args, .nargs = DEBUG_MMU_MAP_NARGS, .result = VK_LIST,                           \
                .fn = mmu68k_method_map}},                                                                             \
    {.kind = MK_METHOD,                                                                                                 \
     .name = "peek",                                                                                                   \
     .examples = EXAMPLES("machine.cpu.mmu.peek 0x40800000", "machine.cpu.mmu.peek 0x400 2 physical"),                                                                          \
     .doc = "Read memory, logical (through the MMU) or physical; side-effect-free",                                    \
     .method = {METHOD_ARGS(mmu68k_peek_args), .result = VK_UINT, .fn = mmu68k_method_peek}}
// clang-format on

static const member_t mmu_members[] = {
    {.kind = MK_ATTR,
     .name = "tc",
     .flags = M_CAT_ADVANCED,
     .doc = "Translation control: the enable bit, page size, and the initial-shift/table-index split",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, OBJ_U32_GET(mmu_state_t, tc), .set = NULL}},
    {.kind = MK_ATTR,
     .name = "crp_hi",
     .flags = M_CAT_ADVANCED,
     .doc = "CPU root pointer, high longword — descriptor type and limit for the user-space table",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, .get = attr_mmu_crp_hi, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "crp_lo",
     .flags = M_CAT_ADVANCED,
     .doc = "CPU root pointer, low longword — physical address of the user-space root table",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, .get = attr_mmu_crp_lo, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "srp_hi",
     .flags = M_CAT_ADVANCED,
     .doc = "Supervisor root pointer, high longword; used only when TC selects a separate supervisor tree",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, .get = attr_mmu_srp_hi, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "srp_lo",
     .flags = M_CAT_ADVANCED,
     .doc = "Supervisor root pointer, low longword — physical address of the supervisor root table",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, .get = attr_mmu_srp_lo, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "tt0",
     .flags = M_CAT_ADVANCED,
     .doc = "Transparent translation register 0 — an address range that bypasses the page tables entirely",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, OBJ_U32_GET(mmu_state_t, tt0), .set = NULL}},
    {.kind = MK_ATTR,
     .name = "tt1",
     .flags = M_CAT_ADVANCED,
     .doc = "Transparent translation register 1 — the second such range",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, OBJ_U32_GET(mmu_state_t, tt1), .set = NULL}},
    {.kind = MK_ATTR,
     .name = "mmusr",
     .flags = M_CAT_ADVANCED,
     .doc = "Status of the last PTEST: bus error, resident, write-protected, and the level reached",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, .get = attr_mmu_mmusr, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "enabled",
     .doc = "Nonzero when TC's enable bit is set and translation is actually in effect",
     .attr = {.type = VK_UINT, .get = attr_mmu_enabled, .set = NULL}},
    MMU68K_METHODS,
    {.kind = MK_METHOD,
     .name = "descriptor",
     .examples = EXAMPLES("machine.cpu.mmu.descriptor 0x3000 4", "machine.cpu.mmu.descriptor 0x3000 2 long"),
     .doc = "Decode raw PMMU descriptors at a physical address",
     .method = {.result_doc = "[{addr, desc, desc_lo?, dt, type, ...}]",
                .args = mmu030_desc_args,
                .nargs = 3,
                .result = VK_LIST,
                .fn = mmu030_method_descriptor}},
};

// The PMMU's registers as its block, in canonical order, for both
// directions.  tlb_was_enabled drives mmu_invalidate_tlb's disabled ->
// disabled early-out, so a restored machine starts from the saved transition
// state.  The ATC block cache and the instruction-cache hold are guest
// state too: guests rely on ATC residency across a table change (A/UX 3.0.1
// boot) and on the hold across PMOVE TC (the V8-family ROMs), so a
// checkpoint taken inside either window must carry them.  The per-page SoA
// fill is not carried: it refills from the tables.
#define MMU030_CP_FIELDS(OP, cp, mmu)                                                                                  \
    CP_FIELD(OP, cp, (mmu)->tc);                                                                                       \
    CP_FIELD(OP, cp, (mmu)->crp);                                                                                      \
    CP_FIELD(OP, cp, (mmu)->srp);                                                                                      \
    CP_FIELD(OP, cp, (mmu)->tt0);                                                                                      \
    CP_FIELD(OP, cp, (mmu)->tt1);                                                                                      \
    CP_FIELD(OP, cp, (mmu)->mmusr);                                                                                    \
    CP_FIELD(OP, cp, (mmu)->enabled);                                                                                  \
    CP_FIELD(OP, cp, (mmu)->tlb_was_enabled);                                                                          \
    CP_ARRAY(OP, cp, (mmu)->atc);                                                                                      \
    CP_FIELD(OP, cp, (mmu)->atc_next);                                                                                 \
    CP_FIELD(OP, cp, (mmu)->icache_hold);                                                                              \
    CP_FIELD(OP, cp, (mmu)->icache_hold_pc);                                                                           \
    CP_FIELD(OP, cp, (mmu)->icache_hold_log);                                                                          \
    CP_FIELD(OP, cp, (mmu)->icache_hold_phys);                                                                         \
    CP_FIELD(OP, cp, (mmu)->last_user_crp)

// The MC68851's own registers (mmu.h), after the shared block: only an 851
// carries them (the model is a construction fact, the same on both sides of
// a checkpoint).
#define MMU851_CP_FIELDS(OP, cp, mmu)                                                                                  \
    CP_FIELD(OP, cp, (mmu)->drp);                                                                                      \
    CP_FIELD(OP, cp, (mmu)->pcsr);                                                                                     \
    CP_FIELD(OP, cp, (mmu)->ac);                                                                                       \
    CP_FIELD(OP, cp, (mmu)->cal);                                                                                      \
    CP_FIELD(OP, cp, (mmu)->val);                                                                                      \
    CP_FIELD(OP, cp, (mmu)->scc);                                                                                      \
    CP_FIELD(OP, cp, (mmu)->bad);                                                                                      \
    CP_FIELD(OP, cp, (mmu)->bac);                                                                                      \
    CP_FIELD(OP, cp, (mmu)->rpt);                                                                                      \
    CP_FIELD(OP, cp, (mmu)->rpt_valid);                                                                                \
    CP_FIELD(OP, cp, (mmu)->rpt_next)

static void pmmu_life_save(void *self, checkpoint_t *cp) {
    mmu_state_t *mmu = self;
    MMU030_CP_FIELDS(system_write_checkpoint_data, cp, mmu);
    if (mmu_is_68851(mmu)) {
        MMU851_CP_FIELDS(system_write_checkpoint_data, cp, mmu);
    }
}
static void pmmu_life_load(void *self, checkpoint_t *cp) {
    mmu_state_t *mmu = self;
    MMU030_CP_FIELDS(system_read_checkpoint_data, cp, mmu);
    if (mmu_is_68851(mmu)) {
        MMU851_CP_FIELDS(system_read_checkpoint_data, cp, mmu);
    }
    // A checkpoint is a user-supplied file: the cursor indexes the ATC.
    if (mmu->atc_next < 0 || mmu->atc_next >= ATC_BLOCKS)
        mmu->atc_next = 0;
    if (mmu->icache_hold > 2)
        mmu->icache_hold = 0;
}
static const object_life_t pmmu_life = {.save = pmmu_life_save, .load = pmmu_life_load};

// Built by the engine as the CPU's child (cpu_build_children): the PMMU at
// power-on, the memory map's translation unit (g_mmu) from here on.  The
// board straps it (mmu_set_board_strap) in its own construct.
static void *pmmu_construct(config_t *cfg, mmu_pmmu_model_t model) {
    mmu_state_t *mmu = mmu_init();
    if (!mmu)
        return NULL;
    mmu_set_pmmu_model(mmu, model);
    memory_map_set_pmmu(cfg->memory_map, mmu);
    return mmu;
}
static void *pmmu030_build_construct(struct object *self, const void *params, config_t *cfg) {
    (void)self;
    (void)params;
    return pmmu_construct(cfg, MMU_PMMU_68030);
}
static void *pmmu851_build_construct(struct object *self, const void *params, config_t *cfg) {
    (void)self;
    (void)params;
    return pmmu_construct(cfg, MMU_PMMU_68851);
}
static void pmmu_build_destroy(void *state, config_t *cfg) {
    if (cfg->memory_map)
        memory_map_set_pmmu(cfg->memory_map, NULL);
    mmu_delete(state); // also clears g_mmu if it matches
}
static const object_build_ops_t pmmu030_build = {.construct = pmmu030_build_construct, .destroy = pmmu_build_destroy};
static const object_build_ops_t pmmu851_build = {.construct = pmmu851_build_construct, .destroy = pmmu_build_destroy};

static const class_desc_t mmu_class = {
    .build = &pmmu030_build,
    .life = &pmmu_life,
    .name = "pmmu030",
    .doc = "The 68030 PMMU: translation registers; translate, walk, map, descriptor and peek",
    .members = mmu_members,
    .n_members = sizeof(mmu_members) / sizeof(mmu_members[0]),
};

// === CPU.mmu child class (MC68851) ==========================================
//
// The 68020's coprocessor PMMU: the same mmu_state_t and walker as the 68030
// PMMU (so translate/walk/map/descriptor/peek are the shared methods), with
// the 851's register set -- no transparent-translation registers, the DMA
// root pointer, PCSR and the access-control registers.

static const member_t mmu851_members[] = {
    {.kind = MK_ATTR,
     .name = "tc",
     .flags = M_CAT_ADVANCED,
     .doc = "Translation control: the enable bit, page size, and the initial-shift/table-index split",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, OBJ_U32_GET(mmu_state_t, tc), .set = NULL}},
    {.kind = MK_ATTR,
     .name = "crp_hi",
     .flags = M_CAT_ADVANCED,
     .doc = "CPU root pointer, high longword — descriptor type and limit for the user-space table",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, .get = attr_mmu_crp_hi, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "crp_lo",
     .flags = M_CAT_ADVANCED,
     .doc = "CPU root pointer, low longword — physical address of the user-space root table",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, .get = attr_mmu_crp_lo, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "srp_hi",
     .flags = M_CAT_ADVANCED,
     .doc = "Supervisor root pointer, high longword; used only when TC selects a separate supervisor tree",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, .get = attr_mmu_srp_hi, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "srp_lo",
     .flags = M_CAT_ADVANCED,
     .doc = "Supervisor root pointer, low longword — physical address of the supervisor root table",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, .get = attr_mmu_srp_lo, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "drp_hi",
     .flags = M_CAT_ADVANCED,
     .doc = "DMA root pointer, high longword; translates only DMA masters (function code bit 3), never the CPU",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, .get = attr_mmu_drp_hi, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "drp_lo",
     .flags = M_CAT_ADVANCED,
     .doc = "DMA root pointer, low longword — physical address of the DMA root table",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, .get = attr_mmu_drp_lo, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "psr",
     .flags = M_CAT_ADVANCED,
     .doc = "PMMU status of the last PTEST: bus error, limit, supervisor, write-protected, invalid, levels",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, .get = attr_mmu_mmusr, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "pcsr",
     .flags = M_CAT_ADVANCED,
     .doc = "PMMU cache status: the task alias of the CPU root pointer, and whether loading it flushed entries",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, .get = attr_mmu_pcsr, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "ac",
     .flags = M_CAT_ADVANCED,
     .doc = "Access control: module control, access-level bits in use, module descriptor size",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, .get = attr_mmu_ac, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "cal",
     .flags = M_CAT_ADVANCED,
     .doc = "Current access level (bits 7:5)",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, .get = attr_mmu_cal, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "val",
     .flags = M_CAT_ADVANCED,
     .doc = "Validate access level: the caller's level, for PVALID (bits 7:5)",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, .get = attr_mmu_val, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "scc",
     .flags = M_CAT_ADVANCED,
     .doc = "Stack change control: which access-level changes switch stacks in a module call",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, .get = attr_mmu_scc, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "enabled",
     .doc = "Nonzero when TC's enable bit is set and translation is actually in effect",
     .attr = {.type = VK_UINT, .get = attr_mmu_enabled, .set = NULL}},
    MMU68K_METHODS,
    {.kind = MK_METHOD,
     .name = "descriptor",
     .examples = EXAMPLES("machine.cpu.mmu.descriptor 0x3000 4", "machine.cpu.mmu.descriptor 0x3000 2 long"),
     .doc = "Decode raw PMMU descriptors at a physical address",
     .method = {.result_doc = "[{addr, desc, desc_lo?, dt, type, ...}]",
                .args = mmu030_desc_args,
                .nargs = 3,
                .result = VK_LIST,
                .fn = mmu030_method_descriptor}},
};

static const class_desc_t mmu851_class = {
    .build = &pmmu851_build,
    .life = &pmmu_life,
    .name = "pmmu851",
    .doc = "The MC68851 PMMU: translation and access-control registers; translate, walk, map, descriptor and peek",
    .members = mmu851_members,
    .n_members = sizeof(mmu851_members) / sizeof(mmu851_members[0]),
};

// === CPU.mmu child class (68040) ============================================
//
// The 040 MMU is on-chip (register file in mmu040_state_t, owned by the CPU;
// registers reached via MOVEC, no PMOVE).  Expose TC, the four transparent-
// translation registers, both root pointers, and MMUSR as cpu.mmu.*
// attributes — the PMMU-shaped mmu_class above would misread this state.
// instance_data on the node is the mmu040_state_t* directly.

static mmu040_state_t *mmu040_from(struct object *self) {
    return (mmu040_state_t *)object_data(self);
}

static DEF_GETTER(attr_mmu040_enabled) {
    mmu040_state_t *mmu = mmu040_from(self);
    if (!mmu)
        return val_err("mmu not present");
    return val_uint(1, mmu->enabled ? 1 : 0);
}

static const member_t mmu040_members[] = {
    {.kind = MK_ATTR,
     .name = "tc",
     .flags = M_CAT_ADVANCED,
     .doc = "Translation control: enable bit and page size (4K or 8K); the 68040 has no configurable table split",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, OBJ_U32_GET(mmu040_state_t, tc), .set = NULL}},
    {.kind = MK_ATTR,
     .name = "itt0",
     .flags = M_CAT_ADVANCED,
     .doc = "Instruction transparent translation register 0 — an instruction-fetch range that bypasses the tables",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, OBJ_U32_GET(mmu040_state_t, itt0), .set = NULL}},
    {.kind = MK_ATTR,
     .name = "itt1",
     .flags = M_CAT_ADVANCED,
     .doc = "Instruction transparent translation register 1",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, OBJ_U32_GET(mmu040_state_t, itt1), .set = NULL}},
    {.kind = MK_ATTR,
     .name = "dtt0",
     .flags = M_CAT_ADVANCED,
     .doc = "Data transparent translation register 0 — a data-access range that bypasses the tables",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, OBJ_U32_GET(mmu040_state_t, dtt0), .set = NULL}},
    {.kind = MK_ATTR,
     .name = "dtt1",
     .flags = M_CAT_ADVANCED,
     .doc = "Data transparent translation register 1",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, OBJ_U32_GET(mmu040_state_t, dtt1), .set = NULL}},
    {.kind = MK_ATTR,
     .name = "urp",
     .flags = M_CAT_ADVANCED,
     .doc = "User root pointer — physical address of the root table used in user mode",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, OBJ_U32_GET(mmu040_state_t, urp), .set = NULL}},
    {.kind = MK_ATTR,
     .name = "srp",
     .flags = M_CAT_ADVANCED,
     .doc = "Supervisor root pointer — physical address of the root table used in supervisor mode",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, OBJ_U32_GET(mmu040_state_t, srp), .set = NULL}},
    {.kind = MK_ATTR,
     .name = "mmusr",
     .flags = M_CAT_ADVANCED,
     .doc = "Status of the last PTEST: physical address plus the resident, write-protected and transparent bits",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, OBJ_U32_GET(mmu040_state_t, mmusr), .set = NULL}},
    {.kind = MK_ATTR,
     .name = "enabled",
     .doc = "Nonzero when TC's enable bit is set and translation is actually in effect",
     .attr = {.type = VK_UINT, .get = attr_mmu040_enabled, .set = NULL}},
    MMU68K_METHODS,
    {.kind = MK_METHOD,
     .name = "descriptor",
     .examples = EXAMPLES("machine.cpu.mmu.descriptor 0x3000 4 root", "machine.cpu.mmu.descriptor 0x3400 8"),
     .doc = "Decode raw 68040 table descriptors at a physical address",
     .method = {.result_doc = "[{addr, desc, dt, type, ...}]",
                .args = mmu040_desc_args,
                .nargs = 3,
                .result = VK_LIST,
                .fn = mmu040_method_descriptor}},
};

static const class_desc_t mmu040_class = {
    .name = "mmu040",
    .doc = "The 68040 MMU: translation registers; translate, walk, map, descriptor and peek",
    .members = mmu040_members,
    .n_members = sizeof(mmu040_members) / sizeof(mmu040_members[0]),
};

// The node in the machine's tree (see the header).
struct object *cpu_object(cpu_t *self) {
    return self ? self->cpu_object : NULL;
}
