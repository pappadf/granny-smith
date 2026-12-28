// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// dsp.c
// The AV family's DSP3210 — see dsp.h.  Execution model: the DSP runs in
// burst events on the one scheduler queue; the rational step
// `step_num / step_den` (= aux_freq / (4 CKI × main_freq)) converts elapsed
// main-CPU cycles into a DSP instruction budget, its remainder carried, so
// the long-run instruction rate is the DSP clock's exactly; a 4096-cycle
// quantum re-arms while the core is runnable, and an idle core (held in
// reset, or parked in waiti with nothing pending) costs zero events until a
// kick, and banks no budget while parked.
//
// Board wiring (docs/internals/machines/av/dsp.md):
//   * bus hooks — guest-physical through the page table (the PSC-DMA
//     pattern; the CPU MMU is deliberately not in the path); the host
//     decoder never maps the on-chip $5003xxxx window (the core decodes
//     it internally); accesses into ROM/NuBus space ($40000000+) fault →
//     DSP bus-error vector 1, which Apple's 'evt' handlers turn into an
//     'xbus' crash dump.
//   * dspOverRun → reset lifecycle: $83 holds (state clear), $01 releases
//     (fetch from external physical 0 — the 7-word bootstrap), $81
//     re-holds.  pdspResetEn (bit 1) is written with the hold; it enables
//     the frame-overrun logic's own reset of the DSP (category three of the
//     developer note's frame overruns), which this model does not drive.
//   * DSP→host doorbell: the kernel's per-message BIO0 toggle latches PSC
//     L5 bit 0; the RTM's DSPhndlr acks L5IR
//     itself.

#include "dsp.h"
#include "out.h"

#include "av.h"
#include "psc.h"

#include "dsp3210.h"
#include "dsp3210_disasm.h"

#include "checkpoint.h"
#include "debug.h"
#include "log.h"
#include "machine_profile.h"
#include "mmu.h"
#include "object.h"
#include "object_order.h"
#include "scheduler.h"
#include "system.h"
#include "value.h"

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

LOG_CLASS(dsp3210);

// Burst quantum in main-CPU cycles (~102 us at 40 MHz): three orders of
// magnitude of margin against the tightest boot-protocol deadline.
#define AV_DSP_QUANTUM 4096

struct av_dsp {
    // --- plain data (checkpointed up to `cfg`; the core blob follows) ---
    uint8_t reset_held; // dspOverRun bit 0: 1 = held in reset
    uint8_t started; // the RTM released the DSP at least once
    uint8_t burst_armed; // burst event scheduled
    uint8_t overrun_bits; // last dspOverRun latch value seen
    uint32_t step_num; // DSP instructions per main cycle = step_num / step_den
    uint32_t step_den;
    uint64_t carry; // budget remainder, in units of 1/step_den instruction
    uint64_t last_burst_cycles; // cycle stamp of the previous burst

    // --- pointers (not checkpointed) ---
    config_t *cfg;
    sched_event_t ev_burst; // its event types (scheduler handles)
    dsp3210_t *core; // heap-allocated (embeds the 64 KB on-chip window)
    struct object *object; // the machine.dsp node
    av_psc_t *psc; // the PSC its doorbell rings (av_dsp_connect)
};

const class_desc_t av_dsp_class;

static void av_dsp_burst_event(void *source, uint64_t data);

// ============================================================
// Bus hooks: guest-physical, never the CPU MMU
// ============================================================

// The DSP's IO alias: $F0000000-$F07FFFFF maps the host IO window
// $50800000-$50FFFFFF (the driver's 'phas' selector hands the kernel the
// sndPhase register as $F073120C = PSC $50F3120C; the sound team's output
// task phase-syncs against it every frame).
static inline int dsp_io_alias(uint32_t addr, uint32_t *host) {
    if ((addr & 0xFF800000u) == 0xF0000000u) {
        *host = 0x50800000u | (addr & 0x7FFFFFu);
        return 1;
    }
    return 0;
}

// $50040000 is the top of the kernel's on-chip hmem heap (kernel data
// +$1A8/+$1F8) and nothing legitimate ever addresses at or above it:
// all sound/message FIFO rings live in host RAM (DSPFIFO records carry
// absolute host bases), so accesses landing here are runaway pointers
// and take the normal >= $40000000 bus fault ('xbus' in the guest).

static uint32_t av_dsp_bus_read(void *ctx, uint32_t addr, int size, int *fault) {
    av_dsp_t *d = (av_dsp_t *)ctx;
    uint32_t host;
    if (dsp_io_alias(addr, &host)) {
        addr = host;
    } else if (addr >= 0x40000000u) {
        // ROM/NuBus space is not a DSP target — fault, and let the guest's
        // own 'xbus' handler report it (free negative-path fidelity).
        LOG_OBJ(d ? d->object : NULL, 1, "bus read FAULT addr=%08X size=%d pc=%08X", addr, size,
                d && d->core ? d->core->cur_insn : 0);
        *fault = 1;
        return 0;
    }
    if (size == 1)
        return memory_phys_read8(addr);
    if (size == 2)
        return memory_phys_read16(addr);
    return memory_phys_read32(addr);
}

static void av_dsp_bus_write(void *ctx, uint32_t addr, uint32_t val, int size, int *fault) {
    av_dsp_t *d = (av_dsp_t *)ctx;
    uint32_t host;
    if (dsp_io_alias(addr, &host)) {
        addr = host;
    } else if (addr >= 0x40000000u) {
        LOG_OBJ(d ? d->object : NULL, 1, "bus write FAULT addr=%08X val=%08X size=%d pc=%08X", addr, val, size,
                d && d->core ? d->core->cur_insn : 0);
        *fault = 1;
        return;
    }
    if (size == 1)
        memory_phys_write8(addr, (uint8_t)val);
    else if (size == 2)
        memory_phys_write16(addr, (uint16_t)val);
    else
        memory_phys_write32(addr, val);
}

// ============================================================
// DSP→host doorbell: BIO0 output transition → PSC L5 bit 0
// ============================================================

static void av_dsp_bio_transition(void *ctx, uint8_t old_pins, uint8_t new_pins) {
    av_dsp_t *d = (av_dsp_t *)ctx;
    if ((old_pins ^ new_pins) & 1) {
        LOG_OBJ(d->object, 3, "BIO0 %d->%d: L5 bit 0 latched (doorbell)", old_pins & 1, new_pins & 1);
        av_psc_level_latch(d->psc, AV_PSC_L5, 0);
    }
}

// ============================================================
// Burst execution
// ============================================================

// Arm (or leave armed) the burst event `cycles` main-CPU cycles from now.
// Arming a PARKED core (no burst since some earlier time) restarts its
// budget clock: the time it spent parked retired nothing and must not be
// granted as budget at the wake.  A re-arm from the burst itself stamped
// the clock at that burst, so it is left alone (and keeps its carry).
static void av_dsp_arm(av_dsp_t *d, uint64_t cycles) {
    if (d->burst_armed)
        return;
    uint64_t now = scheduler_cpu_cycles(d->cfg->scheduler);
    if (now != d->last_burst_cycles) {
        d->last_burst_cycles = now;
        d->carry = 0;
    }
    d->burst_armed = 1;
    scheduler_new_cpu_event(d->cfg->scheduler, d->ev_burst, 0, cycles, 0);
}

static void av_dsp_burst_event(void *source, uint64_t data) {
    (void)data;
    av_dsp_t *d = (av_dsp_t *)source;
    uint64_t now = scheduler_cpu_cycles(d->cfg->scheduler);
    d->burst_armed = 0;

    if (d->reset_held || !d->started) {
        d->last_burst_cycles = now;
        return; // parked until the reset latch releases
    }

    // Budget = elapsed main cycles × step_num / step_den, the remainder
    // carried.  The elapsed time is clamped to two quanta as a backstop (a
    // burst fires one quantum after the last, or one cycle after a wake).
    uint64_t elapsed = now - d->last_burst_cycles;
    if (elapsed > 2u * AV_DSP_QUANTUM)
        elapsed = 2u * AV_DSP_QUANTUM;
    uint64_t total = elapsed * d->step_num + d->carry;
    uint32_t budget = (uint32_t)(total / d->step_den);
    d->carry = total % d->step_den;
    d->last_burst_cycles = now;

    if (budget)
        dsp3210_run(d->core, &budget);

    // Unspent budget means the core went idle mid-burst: drop it (idle
    // time retires nothing) and park unless something is pending.
    if (!dsp3210_is_idle(d->core))
        av_dsp_arm(d, AV_DSP_QUANTUM);
}

// ============================================================
// Board inputs
// ============================================================

void av_dsp_overrun_write(av_dsp_t *d, uint8_t bits, uint8_t written) {
    bool touches_reset = (written & 0x01) != 0; // the write addressed bit 0
    bool held = (bits & 1) != 0;
    d->overrun_bits = bits;
    if (!touches_reset)
        return; // pdspResetEn/pdspFrameOvr housekeeping only
    if (held) {
        if (!d->reset_held) {
            // $83/$81: hold in reset — state clears per the chip reset
            // spec; the burst event parks itself at its next firing.
            LOG_OBJ(d->object, 2, "reset asserted (dspOverRun=$%02X)", bits);
            d->reset_held = 1;
            dsp3210_reset(d->core, 0);
        }
    } else if (d->reset_held || !d->started) {
        // Bit-0 clear write: StartProcessorRoutine's release.  The first
        // one releases the power-on hardware reset (the latch already
        // read 0); execution starts at external physical 0 — the 7-word
        // bootstrap.
        LOG_OBJ(d->object, 2, "reset released — DSP running (bootstrap at physical 0)");
        d->reset_held = 0;
        dsp3210_reset(d->core, 0); // processor mode (straps 0)
        d->started = 1;
        d->carry = 0;
        d->last_burst_cycles = scheduler_cpu_cycles(d->cfg->scheduler);
        av_dsp_arm(d, 1);
        cpu_reschedule(d->cfg->scheduler);
    }
}

void av_dsp_overrun_hook(void *ctx, uint32_t word) {
    av_dsp_overrun_write((av_dsp_t *)ctx, (uint8_t)word, (uint8_t)(word >> 8));
}

// Frame tick: a short active-low pulse on EXT1 (IR1N), width in core time
// (instruction-slots).  It must outlast the kernel's 2-slot `if (ir1s)
// goto self` spin period (so a spin never misses a pulse) but expire
// before the calibration gadget's FIRST spin check runs (~9 slots after
// the tick: waiti latent + dispatch + handler prologue) — otherwise both
// of the gadget's spins fall through inside one pulse and the measured
// frame period (kernel data+$1D0, the device's total GPB) collapses to a
// few ticks, and the RTM rejects every sound task with $F5C8.
#define AV_DSP_EXT1_PULSE_SLOTS 4

void av_dsp_ext1_tick(av_dsp_t *d) {
    if (!d || !d->started || d->reset_held)
        return;
    dsp3210_ext_pulse(d->core, DSP3210_VEC_EXT1, AV_DSP_EXT1_PULSE_SLOTS);
    av_dsp_arm(d, 1);
    cpu_reschedule(d->cfg->scheduler);
}

bool av_dsp_ext1_pending(av_dsp_t *d) {
    // "Previous tick never consumed": the request is still latched AND the
    // kernel is asking for frame interrupts.  In timer-driven steady state
    // EXT1 is masked (emr=$0200) and latched-but-ignored edges are normal.
    return d && (d->core->pending & (1u << DSP3210_VEC_EXT1)) != 0 && (d->core->emr & (1u << DSP3210_VEC_EXT1)) != 0;
}

bool av_dsp_running(av_dsp_t *d) {
    return d && d->started && !d->reset_held;
}

// ============================================================
// machine.dsp — the object node
// ============================================================

static inline av_dsp_t *dsp_self(struct object *self) {
    return (av_dsp_t *)object_data(self);
}

static const char *av_dsp_state_name(av_dsp_t *d) {
    if (!d->started || d->reset_held)
        return "reset";
    if (d->core->halted || d->core->level == DSP3210_LVL_DERROR)
        return "crashed";
    if (dsp3210_is_idle(d->core))
        return "idle";
    return "running";
}

static DEF_GETTER(dsp_attr_state) {
    av_dsp_t *d = dsp_self(self);
    return val_str(d ? av_dsp_state_name(d) : "reset");
}

static DEF_GETTER(dsp_attr_pc) {
    av_dsp_t *d = dsp_self(self);
    value_t v = val_uint(4, d ? d->core->pc : 0);
    v.flags |= VFLAG_HEX;
    return v;
}

static DEF_GETTER(dsp_attr_ps) {
    av_dsp_t *d = dsp_self(self);
    value_t v = val_uint(2, d ? d->core->ps : 0);
    v.flags |= VFLAG_HEX;
    return v;
}

static DEF_GETTER(dsp_attr_emr) {
    av_dsp_t *d = dsp_self(self);
    value_t v = val_uint(2, d ? d->core->emr : 0);
    v.flags |= VFLAG_HEX;
    return v;
}

static DEF_GETTER(dsp_attr_pcw) {
    av_dsp_t *d = dsp_self(self);
    value_t v = val_uint(2, d ? d->core->pcw : 0);
    v.flags |= VFLAG_HEX;
    return v;
}

static DEF_GETTER(dsp_attr_sp) {
    av_dsp_t *d = dsp_self(self);
    value_t v = val_uint(4, d ? d->core->r[21] : 0);
    v.flags |= VFLAG_HEX;
    return v;
}

static DEF_GETTER(dsp_attr_evtp) {
    av_dsp_t *d = dsp_self(self);
    value_t v = val_uint(4, d ? d->core->r[22] : 0);
    v.flags |= VFLAG_HEX;
    return v;
}

static DEF_GETTER(dsp_attr_instr_count) {
    av_dsp_t *d = dsp_self(self);
    return val_uint(8, d ? d->core->icount : 0);
}

static DEF_METHOD(dsp_method_step) {
    av_dsp_t *d = dsp_self(self);
    if (!d)
        return val_err("dsp not available");
    if (!d->started || d->reset_held)
        return val_err("dsp is held in reset");
    uint64_t n = argc >= 1 ? argv[0].u : 1;
    uint64_t done = 0;
    while (done < n) {
        int st = dsp3210_step(d->core);
        if (st != DSP3210_STEP_OK)
            break;
        done++;
    }
    return val_uint(8, done);
}

// Read one instruction word through the core's own bus view: on-chip
// window through the core map, external space guest-physical.
static int dsp_peek_word(av_dsp_t *d, uint32_t addr, uint32_t *out) {
    uint32_t base = (d->core->pcw & (1u << 10)) ? 0u : 0x50030000u;
    if (addr - base < 0x10000u)
        return dsp3210_peek(d->core, addr, 4, out);
    if (addr >= 0x40000000u)
        return -EINVAL;
    *out = memory_phys_read32(addr & ~3u);
    return 0;
}

// --- the DSP's cpu_debug_if_t: the frame contract every CPU-like object
// shares (debug.h), so machine.dsp.frame has the main CPU's shape and the
// Debug view renders it with the same component.  No translate: the DSP
// addresses guest-physical memory (and its on-chip window) directly. ---

static uint32_t dsp_dbgif_get_pc(void *ctx) {
    return ((av_dsp_t *)ctx)->core->pc;
}

// Whole-text disassembly: the DSP3210's syntax is algebraic ("a0 = a1 *
// *r2++"), with no mnemonic column to split at a tab.
static int dsp_dbgif_disasm(void *ctx, uint32_t pc, char *buf, size_t buflen) {
    av_dsp_t *d = (av_dsp_t *)ctx;
    uint32_t w;
    if (dsp_peek_word(d, pc & ~3u, &w)) {
        snprintf(buf, buflen, "<bus error>");
        return 4;
    }
    dsp3210_insn ins;
    dsp3210_disassemble(w, pc & ~3u, &ins);
    snprintf(buf, buflen, "%s", ins.text);
    return 4;
}

static void dsp_dbgif_regs(void *ctx, struct value_map_builder *regs) {
    dsp3210_t *c = ((av_dsp_t *)ctx)->core;
    char rname[4];
    for (int i = 1; i < 23; i++) { // r0 is hardwired zero
        snprintf(rname, sizeof(rname), "r%d", i);
        val_map_put(regs, rname, val_int((int64_t)c->r[i]));
    }
    val_map_put(regs, "pc", val_int((int64_t)c->pc));
    val_map_put(regs, "ps", val_int((int64_t)c->ps));
    val_map_put(regs, "emr", val_int((int64_t)c->emr));
    val_map_put(regs, "pcw", val_int((int64_t)c->pcw));
    val_map_put(regs, "dauc", val_int((int64_t)c->dauc));
    val_map_put(regs, "ctr", val_int((int64_t)c->ctr));
}

// The DAU accumulators a0..a3 as the frame's floating-point block: `hex` is
// the stored 40 bits, mantissa+guard (bits 39-8) then exponent (7-0).
static bool dsp_dbgif_fpu(void *ctx, struct value_map_builder *fpu) {
    dsp3210_t *c = ((av_dsp_t *)ctx)->core;
    value_t *list = NULL;
    size_t n = 0, cap = 0;
    for (int i = 0; i < 4; i++) {
        int64_t mant;
        int exp;
        dsp3210_acc_raw(c, i, &mant, &exp);
        char hex[16], val[32];
        snprintf(hex, sizeof(hex), "%08x_%02x", (unsigned)(uint32_t)mant, (unsigned)(exp & 0xff));
        snprintf(val, sizeof(val), "%.9g", dsp3210_acc_get(c, i));
        value_map_builder_t *e = val_map_new();
        val_map_put(e, "hex", val_str(hex));
        val_map_put(e, "val", val_str(val));
        val_list_push(&list, &n, &cap, val_map_finish(e));
    }
    val_map_put(fpu, "a", val_list(list, n));
    return true;
}

static cpu_debug_if_t dsp_debug_if(av_dsp_t *d) {
    cpu_debug_if_t dif = {.ctx = d,
                          .get_pc = dsp_dbgif_get_pc,
                          .set_pc = NULL,
                          .disasm = dsp_dbgif_disasm,
                          .translate = NULL,
                          .arch = "dsp3210",
                          .regs = dsp_dbgif_regs,
                          .fpu = dsp_dbgif_fpu,
                          .translate_code = NULL,
                          .is_supervisor = NULL};
    return dif;
}

// `machine.dsp.frame([addr], [count], [before])` -- the same frame as
// machine.cpu.frame, for the DSP.
static DEF_METHOD(dsp_method_frame) {
    av_dsp_t *d = dsp_self(self);
    if (!d)
        return val_err("dsp not available");
    cpu_debug_if_t dif = dsp_debug_if(d);
    return debug_frame_build(&dif, "machine.dsp.frame", argc, argv);
}

// `machine.dsp.disasm([addr], [count])` prints a listing and answers true,
// as debug.disasm does for the main CPU; the typed rows are frame's.
static DEF_METHOD(dsp_method_disasm) {
    av_dsp_t *d = dsp_self(self);
    if (!d)
        return val_err("dsp not available");
    // `addr` carries a VK_NONE default, so `dsp.disasm(count=8)` disassembles
    // from the current pc instead of failing with "missing argument 'addr'".
    uint32_t addr = (argc >= 1 && argv[0].kind == VK_UINT) ? (uint32_t)argv[0].u : d->core->pc;
    uint32_t count = (argc >= 2 && argv[1].kind == VK_UINT) ? (uint32_t)argv[1].u : 16;
    if (count > 256)
        count = 256;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t a = (addr & ~3u) + 4 * i;
        uint32_t w;
        if (dsp_peek_word(d, a, &w)) {
            out_printf("%08x: <bus error>\n", a);
            break;
        }
        dsp3210_insn ins;
        dsp3210_disassemble(w, a, &ins);
        out_printf("%08x: %08x  %s\n", a, w, ins.text);
    }
    return val_bool(true);
}

static const value_t dsp_def_step = {.kind = VK_UINT, .u = 1};
static const value_t dsp_def_disasm = {.kind = VK_UINT, .u = 16};

static const arg_decl_t dsp_step_args[] = {
    {.name = "count",
     .kind = VK_UINT,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .default_value = &dsp_def_step,
     .doc = "instructions to execute"},
};

static const arg_decl_t dsp_disasm_args[] = {
    {.name = "addr",
     .kind = VK_UINT,
     .presentation_flags = VFLAG_HEX,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .doc = "start address",
     .default_doc = "the current PC"},
    {.name = "count",
     .kind = VK_UINT,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .default_value = &dsp_def_disasm,
     .doc = "instructions (max 256)"},
};

static const member_t av_dsp_members[] = {
    {.kind = MK_ATTR,
     .name = "state",
     .doc = "reset | running | idle | crashed",
     .attr = {.type = VK_STRING, .get = dsp_attr_state, .set = NULL}                                           },
    {.kind = MK_ATTR,
     .name = "pc",
     .doc = "Program counter (next instruction)",
     .attr = {.type = VK_UINT, .get = dsp_attr_pc, .set = NULL}                                                },
    {.kind = MK_ATTR,
     .name = "ps",
     .doc = "Processor status flags",
     .attr = {.type = VK_UINT, .get = dsp_attr_ps, .set = NULL}                                                },
    {.kind = MK_ATTR,
     .name = "emr",
     .doc = "Exception mask register",
     .attr = {.type = VK_UINT, .get = dsp_attr_emr, .set = NULL}                                               },
    {.kind = MK_ATTR,
     .name = "pcw",
     .doc = "Processor control word",
     .attr = {.type = VK_UINT, .get = dsp_attr_pcw, .set = NULL}                                               },
    {.kind = MK_ATTR,
     .name = "sp",
     .doc = "Stack pointer (r21)",
     .attr = {.type = VK_UINT, .get = dsp_attr_sp, .set = NULL}                                                },
    {.kind = MK_ATTR,
     .name = "evtp",
     .doc = "Exception vector table pointer (r22)",
     .attr = {.type = VK_UINT, .get = dsp_attr_evtp, .set = NULL}                                              },
    {.kind = MK_ATTR,
     .name = "instr_count",
     .doc = "DSP instructions executed since power-on",
     .attr = {.type = VK_UINT, .get = dsp_attr_instr_count, .set = NULL}                                       },
    {.kind = MK_METHOD,
     .name = "step",
     .doc = "Execute up to N instructions; returns the number executed",
     .method = {.args = dsp_step_args, .nargs = 1, .result = VK_UINT, .fn = dsp_method_step}                   },
    {.kind = MK_METHOD,
     .name = "disasm",
     .doc = "Print a disassembly of N instructions through the DSP's own bus view",
     .method = {.args = dsp_disasm_args, .nargs = 2, .result = VK_BOOL, .fn = dsp_method_disasm}               },
    {.kind = MK_METHOD,
     .name = "frame",
     .doc = "Debug frame, the same shape as machine.cpu.frame: {arch, pc, regs, rows, fpu}",
     .method = {.args = debug_frame_args, .nargs = DEBUG_FRAME_NARGS, .result = VK_MAP, .fn = dsp_method_frame}},
};

// The DSP3210's block, and the build engine's construction of it (machine_build.h).
static void dsp_life_save(void *self, checkpoint_t *cp) {
    av_dsp_checkpoint(self, cp);
}
static void dsp_life_load(void *self, checkpoint_t *cp) {
    av_dsp_load(self, cp);
}
// /RESET (and a power cycle): the PSC holds the DSP's reset pin, so the chip
// goes back to its power-on state -- held until the real-time manager's first
// release (av_dsp_overrun_write), its burst parked.
static void dsp_life_reset(void *self) {
    av_dsp_t *d = self;
    remove_event(d->cfg->scheduler, d->ev_burst);
    d->burst_armed = 0;
    d->reset_held = 0;
    d->started = 0;
    d->overrun_bits = 0;
    d->carry = 0;
    d->last_burst_cycles = scheduler_cpu_cycles(d->cfg->scheduler);
    dsp3210_reset(d->core, 0); // processor-mode straps
}
static bool dsp_life_check(const void *params, checkpoint_t *cp, const char *path, check_facts_t *facts);
static const object_life_t dsp_life = {
    .save = dsp_life_save, .load = dsp_life_load, .check = dsp_life_check, .reset = dsp_life_reset};
static void *dsp_build_construct(struct object *self, const void *params, config_t *cfg) {
    (void)params;
    return av_dsp_init(self, cfg);
}
static void dsp_build_destroy(void *state, config_t *cfg) {
    (void)cfg;
    av_dsp_delete(state);
}
static const object_build_ops_t dsp_build = {.construct = dsp_build_construct, .destroy = dsp_build_destroy};

// The DSP's run burst (saved)
static const event_decl_t av_dsp_events[] = {
    {"burst", true },
    {NULL,    false}
};

const class_desc_t av_dsp_class = {
    .events = av_dsp_events,
    .build = &dsp_build,
    .life = &dsp_life,
    .name = "dsp3210",
    .doc = "The AT&T DSP3210 on the AV Macs: registers, step, disassembly",
    .members = av_dsp_members,
    .n_members = sizeof(av_dsp_members) / sizeof(av_dsp_members[0]),
};

// The checkpointed plain-data prefix, up to the first host pointer
CHECKPOINT_PREFIX(av_dsp_t, cfg);

// The core's bus and doorbell wiring: host pointers, planted at build and
// again over a loaded core.
static void av_dsp_wire(av_dsp_t *d) {
    d->core->read_fn = av_dsp_bus_read;
    d->core->write_fn = av_dsp_bus_write;
    d->core->hook_ctx = d;
    d->core->bio_fn = av_dsp_bio_transition;
    d->core->bio_ctx = d;
}

// The instruction step from the machine's clocks: the DSP clock from the
// profile's aux_cpus entry (66.6667 MHz Cyclone / 55.5 MHz Tempest), 4 CKI
// per instruction.  Board data, so a load recomputes it rather than trust
// the file.
static void av_dsp_set_step(av_dsp_t *d) {
    const config_t *cfg = d->cfg;
    uint32_t dsp_freq = 66666667;
    if (cfg->machine->aux_cpus && cfg->machine->aux_cpus[0].name)
        dsp_freq = cfg->machine->aux_cpus[0].freq;
    d->step_num = dsp_freq;
    d->step_den = 4u * cfg->machine->freq;
}

av_dsp_t *av_dsp_init(struct object *node, config_t *cfg) {
    av_dsp_t *d = calloc(1, sizeof(*d));
    if (!d)
        return NULL;
    d->core = calloc(1, sizeof(*d->core));
    if (!d->core) {
        free(d);
        return NULL;
    }
    d->cfg = cfg;

    av_dsp_set_step(d);

    dsp3210_init(d->core, NULL, 0);
    dsp3210_reset(d->core, 0); // processor-mode straps

    av_dsp_wire(d);

    d->ev_burst = scheduler_new_event_type(cfg->scheduler, d, "burst", &av_dsp_burst_event);

    d->object = object_claim(node, &av_dsp_class, d, "dsp", machine_object());
    object_set_label(d->object, "DSP3210");
    object_set_order(d->object, OBJ_ORDER_DSP);

    LOG_OBJ(d->object, 2, "DSP3210 init (%u/%u instructions per cycle)", d->step_num, d->step_den);
    return d;
}

// Load a saved DSP over one as built: the glue's prefix, then the core,
// whose host pointers are planted again.
void av_dsp_load(av_dsp_t *d, checkpoint_t *cp) {
    checkpoint_load_prefix(cp, d, av_dsp_t);
    system_read_checkpoint_data(cp, d->core, DSP3210_CHECKPOINT_SIZE);
    av_dsp_wire(d);
    av_dsp_set_step(d);
    if (d->carry >= d->step_den)
        d->carry = 0;
}

void av_dsp_delete(av_dsp_t *d) {
    if (!d)
        return;
    object_destroy(&d->object);
    if (d->cfg)
        scheduler_forget_source(d->cfg->scheduler, d);
    free(d->core);
    free(d);
}

void av_dsp_checkpoint(av_dsp_t *d, checkpoint_t *cp) {
    if (!d || !cp)
        return;
    checkpoint_save_prefix(cp, d, av_dsp_t);
    system_write_checkpoint_data(cp, d->core, DSP3210_CHECKPOINT_SIZE);
}

void av_dsp_connect(av_dsp_t *d, av_psc_t *psc) {
    d->psc = psc;
}

static bool dsp_life_check(const void *params, checkpoint_t *cp, const char *path, check_facts_t *facts) {
    (void)params, (void)facts;
    const uint64_t sizes[] = {av_dsp_t_cp_prefix, DSP3210_CHECKPOINT_SIZE};
    return checkpoint_check_record_sizes(cp, path, sizes, 2);
}
