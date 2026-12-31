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
#include "fpu.h"
#include "fpu_internal.h"
#include "memory.h"
#include "mmu040.h"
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
// Each family declares them by its kind in PD_FAMILIES, so the table is an
// expansion of the family list.

uint8_t g_cpu_pd_prop[PD_ID_COUNT];
uint16_t g_cpu_pd_fused[PD_ID_COUNT];
uint16_t g_cpu_pd_unfused[PD_ID_COUNT - PD_FUSED_FIRST];

// Map one fusable family's full-flags ids (even slots) to its fused family,
// whose slot 2k is the BNE and 2k + 1 the BEQ form of shape k.
static void pd_fill_fused(uint16_t setter, uint16_t setter_end, uint16_t fused) {
    for (uint16_t k = 0; setter + k <= setter_end; k++) {
        if ((k & 1) == 0)
            g_cpu_pd_fused[setter + k] = (uint16_t)(fused + k);
        g_cpu_pd_unfused[fused + k - PD_FUSED_FIRST] = (uint16_t)(setter + (k & ~1));
    }
}

// One row per family: its id range, its name and its property kind.
typedef struct pd_family_desc {
    uint16_t first, last;
    const char *name;
    uint8_t kind;
} pd_family_desc_t;

static const pd_family_desc_t pd_families[] = {
#define X(name, slots, kind) {PDF_##name, PDF_##name##_END, #name, PD_K_##kind},
    PD_FAMILIES(X)
#undef X
};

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

// Fill a family of singles with one property byte, or per shape when
// mem_shape is given (the memory shapes can fault, the others carry none).
static void pd_fill_singles(const pd_family_desc_t *f, uint8_t p, bool (*mem_shape)(int)) {
    int slots = f->last - f->first + 1;
    for (int k = 0; k < slots; k++)
        g_cpu_pd_prop[f->first + k] = mem_shape ? (mem_shape(k) ? PD_P_CANFAULT : 0) : p;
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

// Build g_cpu_pd_prop from the family list, each family by its kind.
void cpu_pd_prop_init(void) {
    static bool done = false;
    if (done)
        return;
    done = true;
    g_pd_id_name[PD_ARCH_68K] = cpu_pd_id_name;
#define Y(fam, ...) pd_fill_fused(PDF_##fam, PDF_##fam##_END, PDF_FUSED_##fam);
    PD_FUSED_S7P(Y)
    PD_FUSED_MOVE(Y)
    PD_FUSED_IMM(Y)
    PD_FUSED_Q(Y)
#undef Y
    // Control and T1 ids: never overwriters, always able to fault.
    for (uint32_t i = 0; i < PD_ID_COUNT; i++)
        g_cpu_pd_prop[i] = PD_P_CANFAULT;
    for (size_t i = 0; i < sizeof(pd_families) / sizeof(pd_families[0]); i++) {
        const pd_family_desc_t *f = &pd_families[i];
        switch (f->kind) {
        case PD_K_MOVE_R:
            pd_fill_pairs(f, PD_P_WNZVC, pd_s7_mem, false);
            break;
        case PD_K_MOVE_M:
            pd_fill_pairs(f, PD_P_WNZVC, pd_s7_mem, true);
            break;
        case PD_K_S7P:
            pd_fill_pairs(f, PD_P_WNZVC, pd_s7_mem, false);
            break;
        case PD_K_D6P:
            pd_fill_pairs(f, PD_P_WNZVC, pd_d6_mem, false);
            break;
        case PD_K_CMPM:
            pd_fill_pairs(f, PD_P_WNZVC, NULL, true);
            break;
        case PD_K_BIT:
            pd_fill_pairs(f, 0, NULL, false); // Z only: elidable, never an overwriter
            break;
        case PD_K_P1:
            pd_fill_pairs(f, PD_P_WNZVC, NULL, false);
            break;
        case PD_K_S7:
            pd_fill_singles(f, 0, pd_s7_mem);
            break;
        case PD_K_FAULT:
            pd_fill_singles(f, PD_P_CANFAULT, NULL);
            break;
        case PD_K_NONE:
            pd_fill_singles(f, 0, NULL); // no flag result to elide, never an overwriter, cannot fault
            break;
        default:
            GS_ASSERT(!"predecode family without a property kind");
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
    return cpu_init_fpu(NULL, cpu_model, cpu_has_fpu(cpu_model));
}

cpu_t *cpu_init_fpu(struct object *node, int cpu_model, bool fpu) {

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
    cpu->cpu_object = object_claim(node, cpu_class_for(cpu->cpu_model), cpu, "cpu", machine_object());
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
    cpu->mmu_object = object_new(state->pmmu_model == MMU_PMMU_68851 ? &pmmu851_class : &pmmu030_class, mmu, "mmu");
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

// The address the next instruction is fetched at (see cpu_dbgif_get_pc)
static uint32_t cpu_fetch_pc(const cpu_t *cpu) {
    return cpu->cpu_model == CPU_MODEL_68000 ? cpu->pc & 0x00FFFFFFu : cpu->pc;
}

// The same sprint with the debugger's probes in it (predecode.h).
static sched_probe_t cpu_if_run_sprint_probed(void *ctx, uint32_t *instructions) {
    cpu_t *cpu = ctx;
    predecode_probe_start(cpu_fetch_pc(cpu)); // the scheduler probed the instruction here
    cpu_run_sprint(cpu, instructions);
    return (sched_probe_t)predecode_probe_finish(cpu_fetch_pc(cpu));
}

static bool cpu_if_is_stopped(void *ctx) {
    return cpu_is_stopped((cpu_t *)ctx);
}

static void cpu_if_poll_interrupt(void *ctx) {
    cpu_poll_interrupt((cpu_t *)ctx);
}

sched_cpu_if_t cpu_sched_if(cpu_t *cpu) {
    sched_cpu_if_t cif = {cpu, cpu_if_run_sprint, cpu_if_is_stopped, cpu_if_poll_interrupt, cpu_if_run_sprint_probed};
    return cif;
}

// === Main-CPU debug interface adapter ===
// Debugger paths (breakpoints, disasm, shell prompt) reach the main CPU
// through this vtable so debug.c stays architecture-neutral.

// The PC as the next fetch uses it.  The 68000's register keeps all 32 bits
// of a control transfer's target until the next instruction masks it to the
// 24 the chip drives; a breakpoint is on the address fetched.
static uint32_t cpu_dbgif_get_pc(void *ctx) {
    return cpu_fetch_pc((cpu_t *)ctx);
}

static void cpu_dbgif_set_pc(void *ctx, uint32_t pc) {
    cpu_set_pc((cpu_t *)ctx, pc);
    debug_pc_written(cpu_fetch_pc((cpu_t *)ctx)); // a redirect, not guest code: drop a stale resume skip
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
    uint32_t phys = debug_translate_address(logical, NULL, &valid);
    if (ok)
        *ok = valid;
    return phys;
}

// The instruction side (the 68040's ITT registers), for disassembly rows.
static uint32_t cpu_dbgif_translate_code(void *ctx, uint32_t logical, bool *ok) {
    (void)ctx;
    bool valid = true;
    uint32_t phys = debug_translate_pc(logical, NULL, &valid);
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

// The 68881/68882/68040 register file for debug.frame (fpu_debug_registers).
static bool cpu_dbgif_fpu(void *ctx, struct value_map_builder *fb) {
    const fpu_state_t *fpu = (const fpu_state_t *)((cpu_t *)ctx)->fpu;
    return fpu ? fpu_debug_registers(fpu, fb) : false;
}

// Supervisor state, from SR.S.
static bool cpu_dbgif_is_supervisor(void *ctx) {
    return cpu_is_supervisor((cpu_t *)ctx);
}

cpu_debug_if_t cpu_debug_if(cpu_t *cpu) {
    cpu_debug_if_t dif = {.ctx = cpu,
                          .get_pc = cpu_dbgif_get_pc,
                          .set_pc = cpu_dbgif_set_pc,
                          .disasm = cpu_dbgif_disasm,
                          .translate = cpu_dbgif_translate,
                          .arch = "m68k",
                          .regs = cpu_dbgif_regs,
                          .fpu = cpu_dbgif_fpu,
                          .translate_code = cpu_dbgif_translate_code,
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
    debug_pc_written(cpu_fetch_pc(cpu)); // an operator write: drop a stale resume skip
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

// Power-on: the reset is taken when the CPU next runs, against the machine as
// power-on and the board's /RESET net leave it (the vectors at $0/$4 are ROM
// only once the overlay is armed); power_on itself reads nothing.
static void cpu_class_life_power_on(void *self) {
    ((cpu_t *)self)->reset_pending = 1;
}
// The CPU's lifecycle: its block, saved and loaded over it as built.
OBJECT_LIFE_SAVE_LOAD(cpu_class_life, cpu_t, cpu_checkpoint, cpu_load, .power_on = cpu_class_life_power_on);

// The CPU's own child: its paged MMU, machine.cpu.mmu -- the 68030's PMMU,
// or the MC68851 in a 68020's socket.  (The 68040's is part of the chip's
// register file: cpu_init makes it.)  A 68020 with an empty socket has none.
static void cpu_build_children(const void *params, struct object_emit *e) {
    const cpu_params_t *p = params;
    if (p->model == CPU_MODEL_68030)
        object_emit_child(e, "mmu", &pmmu030_class, NULL);
    else if (p->model == CPU_MODEL_68020 && p->mmu851)
        object_emit_child(e, "mmu", &pmmu851_class, NULL);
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
    cpu_t *cpu = cpu_init_fpu(self, p->model, p->fpu);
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
        mmu_install(cfg->memory_map, mmu);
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
        mmu_install(cfg->memory_map, NULL); // the 040's MMU state goes with the CPU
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
static const object_build_ops_t cpu_build = {PARAM_FIELDS(cpu_fields), .children = cpu_build_children,
                                             .construct = cpu_build_construct, .destroy = cpu_build_destroy};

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

// The node in the machine's tree (see the header).
struct object *cpu_object(cpu_t *self) {
    return self ? self->cpu_object : NULL;
}
