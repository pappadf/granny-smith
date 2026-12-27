// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// lisa.c
// Apple Lisa 2 machine implementation (and, later, the Macintosh XL variant).
//
// The Lisa is the first non-Mac machine: a 68000 with a custom segment MMU
// (lisa_mmu.c), the COPS keyboard/mouse/clock microcontroller, an intelligent
// 6504A floppy controller, and a parallel-port hard disk — none of which are
// Mac architecture.  See docs/reference/machines/lisa/lisa.md for the hardware reference.

#include "board_io.h"
#include "config_seed.h"
#include "description.h"
#include "image_class.h"
#include "machine.h"
#include "machine_build.h"
#include "machine_checkpoint.h"
#include "machine_irq.h"
#include "media_ejected.h"
#include "system_internal.h"

#include "appletalk.h"
#include "audio_out.h"
#include "checkpoint.h"
#include "cops.h"
#include "cpu.h"
#include "debug.h"
#include "display.h"
#include "display_class.h"
#include "floppy.h" // floppy_role_ops_t
#include "host_input.h" // host_input_ops_t
#include "image.h"
#include "image_kind.h"
#include "io_leaf.h"
#include "iw_printer.h"
#include "lisa_fdc.h"
#include "lisa_keymap.h"
#include "lisa_mmu.h"
#include "lisa_profile.h"
#include "log.h"
#include "memory.h"
#include "memory_class.h"
#include "object.h"
#include "object_order.h"
#include "out.h"
#include "scc.h"
#include "scheduler.h"
#include "sound_surface.h"
#include "system.h"
#include "value.h"
#include "via.h"
#include "event/event.h"

#include <assert.h>
#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

LOG_CLASS(lisa_board);

// The board (machine.board, class lisa_board): the board logic's own state --
// the input latches it acts on, its I/O decode of each chip -- and the chips
// it decodes and drives, its peers: its own children (the MMU and the video)
// and the chips beside it under the machine, which the family root's connect
// names.
typedef struct lisa_state {
    config_t *cfg; // the machine the board is (its lifecycle's way back)
    sched_event_t ev_vbl_off, ev_nmi_off; // its event types (scheduler handles)
    via_t *via1; // keyboard / COPS / floppy FDIR
    via_t *via2; // parallel port (ProFile) / contrast
    scc_t *scc; // serial ports
    lisa_mmu_t *mmu; // custom segment MMU (machine.board.mmu)
    cops_t *cops; // keyboard/mouse/clock/power microcontroller on VIA1 port A (machine.cops)
    lisa_fdc_t *fdc; // intelligent 6504A floppy controller (shared RAM @ $C001) (machine.floppy)
    lisa_profile_t *profile; // ProFile parallel hard disk on VIA2 (machine.disk)
    struct lisa_speaker *speaker; // the CVSD and speaker on VIA1 (machine.sound)
    bool via1_pb7; // last VIA1 PB7 (CRES/) level, for edge-detecting ProFile reset
    // Level 1 is shared by VIA2 (parallel/floppy demux) and the video VBL
    // (docs/reference/machines/lisa/lisa.md §7.1/§12).  Track each sub-source so deasserting one does
    // not clear the other when recomputing the CPU IPL.
    bool l1_via2; // VIA2 IRQ line currently asserted
    bool l1_vbl; // video vertical-retrace interrupt currently asserted
    bool l1_floppy; // floppy FDIR (RWTS-complete / disk-insert / eject) asserted
    // The two 6522 VIAs' decode: the Lisa wires RS3..RS0 to A4..A1 for VIA1
    // (stride 2) and A6..A3 for VIA2 (stride 8).  Each is one register row;
    // whether an access waits for the next E boundary is the board's
    // (lisa_board_desc_t.via_esync), so the rows are built with the board.
    board_io_range_t via1_rows[2], via2_rows[2];
    board_io_row_dev_t via1_map; // VIA1 (keyboard / COPS), base $00DD81, through lisa_via1_port
    board_io_row_dev_t via2_map; // VIA2 (parallel disk / contrast), $D800-$D9FF window
    board_io_row_dev_t scc_decode; // the SCC's chip select: A/B on A1, D/C on A2, wide cycles open bus
    struct lisa_video *video; // the built-in video (machine.board.display)
    // Which keys the host holds down, by ADB raw code.  A repeated down (a
    // host's auto-repeat) or an up with no down is not a key transition, and
    // the COPS must not report one -- the ADB and Plus keyboards suppress the
    // same.  Host-side state, so not checkpointed.
} lisa_state_t;

// Video geometry, 1 bpp MSB-first (docs/reference/machines/lisa/lisa.md §8).  The unmodified Lisa 2 has
// a 720x364 rectangular-pixel raster; the Macintosh XL screen modification that
// MacWorks XL targets is a 608x431 square-pixel raster.  Same framebuffer (~32
// KB at the $E800 video latch base) — only the scan geometry differs.
#define LISA_SCREEN_W  720
#define LISA_SCREEN_H  364
#define MACXL_SCREEN_W 608
#define MACXL_SCREEN_H 431

// Where the boot ROM answers in the CPU's view, setup mode and segment 127 alike.
#define LISA_ROM_BASE 0x00FE0000u
// Cycles per instruction at the real machine's pace (see lisa_children).
#define LISA_CPI 10
// CPU cycles per 68000 E-clock period (E = CPU/10 on every 68000).
#define LISA_E_DIVIDER 10

// The Lisa-family board descriptor: the facts that differ between the
// Lisa 2 and the Macintosh XL, which is the same board sold with the "3A"
// boot ROM and MacWorks.  Data only, no hooks, so hw_profile_t.board names
// this directly -- the tnt/pdm shape rather than the mcu/av one, which
// wraps its desc in a struct of function pointers.
typedef struct lisa_board_desc {
    uint32_t screen_w, screen_h; // raster: 720x364 Lisa 2, 608x431 XL
    // Pixel aspect ratio (display.h).  The XL's 608x431 raster is square
    // (1:1); the Lisa 2's native 720x364 raster has taller-than-wide pixels,
    // so it takes a 2:3 pixel (2 host px wide, 3 high) -- at the 200% default
    // zoom every Lisa-2 pixel maps to an exact 2x3 host block, which is sharp
    // integer scaling and a close match to the true ~0.71 ratio.
    uint8_t par_w, par_h;
    // Lisa 2 DRAM is based high ($80000); the Macintosh XL keeps it low (0).
    bool ram_high;
    // LisaOS addresses VIA2 over the full $D800-$D9FF window (its ProFile
    // driver uses base $D801); MacWorks XL uses only the $D901 alias and
    // depends on the rest of that window staying unmapped, so the XL gets
    // the narrow region.
    uint32_t via2_base, via2_len;
    // FDC diskrom byte the boot ROM senses.  $A0 => iob_sony => the SONY
    // driver (boot-ROM SYSTYPE 1); left at 0 LisaOS mis-drives the floppy as
    // a Twiggy and never completes boot.  The Macintosh XL path (MacWorks
    // XL, iob_pepsi) keeps its empirically-correct 0: its loader-disk eject
    // sequence only matches with SYSTYPE 0 (revisit when MacWorks's own
    // machine-id handling is investigated).
    uint8_t fdc_diskrom;
    // CPU cycles per 6522 cycle: the I/O board's VIA clock.  It must agree
    // with the timer bits of fdc_diskrom, because LisaOS sizes its 20 ms
    // system tick from those bits (LIBHW-DRIVERS: VIA T1 = $27CA on a
    // slow-timer board, $637B on a fast one).  The Lisa 2/5's old board
    // ($A0, bit 5 SLOTMR) runs its VIAs at CPU/10, ~509 kHz; the Pepsi board
    // of the 2/10 and the Macintosh XL at CPU/4, ~1.27 MHz.  Clocking the
    // 2/5's VIAs at CPU/4 made every LisaOS tick 8 ms, so DELAY_TIME and the
    // millisecond timer ran 2.5x fast against the COPS clock.
    uint8_t via_freq_factor;
    // The VIAs are 6800-type peripherals on the 68000's synchronous bus: each
    // is selected with VMA and clocked by E, the 68000's own CPU/10 (Lisa
    // Hardware Manual, 1983, §6.5.1 and §6.6.1), so an access completes only
    // at an E boundary -- the same E-synchronized cycle the Macintosh boards
    // charge (memory_io_esync_penalty).  Without it two VIA writes in
    // successive instructions land one E apart, closer than the bus allows,
    // and LOS's ProFile driver loses a race the real machine always wins: it
    // kills Timer 2 by loading 0 and then clearing T2's IFR bit, meaning the
    // clear to follow the expiry (an N=0 one-shot sets its flag 1-1.5 E
    // later).  The flag was set after the clear instead, the poll chain never
    // stopped, and 12.8 s after every disk request the level-1 handler spun
    // ~33,000 times through the driver (a 3-4 s freeze).  Not set for the
    // Macintosh XL: its I/O board clocks its VIAs at CPU/4, not from E, and
    // nothing here documents its timing.
    bool via_esync;
} lisa_board_desc_t;

static const lisa_board_desc_t lisa_board = {
    .screen_w = LISA_SCREEN_W,
    .screen_h = LISA_SCREEN_H,
    .par_w = 2,
    .par_h = 3,
    .ram_high = true,
    .via2_base = 0xD800,
    .via2_len = 0x200,
    .fdc_diskrom = 0xA0,
    .via_freq_factor = 10,
    .via_esync = true,
};

static const lisa_board_desc_t macxl_board = {
    .screen_w = MACXL_SCREEN_W,
    .screen_h = MACXL_SCREEN_H,
    .par_w = 1,
    .par_h = 1,
    .ram_high = false,
    .via2_base = 0xD901,
    .via2_len = 16 * 8,
    .fdc_diskrom = 0, // iob_pepsi
    .via_freq_factor = 4,
    .via_esync = false,
};

static const lisa_board_desc_t *lisa_board_of(const config_t *cfg) {
    return (const lisa_board_desc_t *)cfg->machine->board;
}

// The machine's board (machine.board), for what is handed the machine -- the
// bays' methods; NULL before it is built.
static lisa_state_t *lisa_st(config_t *cfg) {
    return machine_built_child(cfg, machine_object(), "board");
}

// ============================================================
// Video (direct 1bpp framebuffer in main RAM, base from the $E800 latch)
// ============================================================

// The built-in video (machine.board.display, class lisa_video): the raster
// the board fetches out of main RAM from wherever the MMU's Video Address
// Latch points.  It holds no state of its own -- the latch is the MMU's
// register -- only the descriptor the host shows.
typedef struct lisa_video {
    display_t display; // 720x364 (608x431 on the XL) 1bpp framebuffer, direct in main RAM
    uint8_t *ram; // the RAM it fetches from, and how much there is
    uint32_t ram_size;
    lisa_mmu_t *mmu; // whose latch says where (the board connects it)
    display_fb_node_t fb_node; // how machine.board.display.framebuffer reads it
    struct object *fb; // the display's view, which machine.screen.source refers to
} lisa_video_t;

// The raster's geometry: the board's.
typedef struct lisa_video_params {
    uint32_t width, height;
    uint8_t par_w, par_h;
} lisa_video_params_t;

// Point the display at the current framebuffer, which the Video Address Latch
// relocates anywhere in RAM (docs/reference/machines/lisa/lisa.md §8).  Re-read each frame so a latch
// write (the ROM moves the screen during sizing) takes effect.  Marks the
// framebuffer dirty only when the base actually moves.
static void lisa_video_refresh(lisa_video_t *v) {
    const uint8_t *prev = v->display.bits;
    uint32_t base = lisa_mmu_video_base(v->mmu);
    // The latch can point the raster anywhere in RAM, so the base is checked
    // against installed RAM here rather than resting on lisa_mmu_video_base's
    // `base & (ram_size - 1)` fallback, which is only a bound because every
    // Lisa RAM size happens to be a power of two and the raster happens to be
    // smaller than the alignment.  A base the RAM cannot back
    // scans nothing -- lisa_display() then reports no display for that frame,
    // and the next latch write that lands in range brings it back.
    display_set_scanout(&v->display, v->ram, v->ram_size, base, v->display.width / 8u, v->display.width,
                        v->display.height, NULL, 0);
    v->display.fb_dirty = true; // contents change every frame
    if (v->display.bits != prev)
        v->display.shape_dirty = true;
}

// Built by the engine (machine_build.h): the descriptor of the board's
// raster, scanning nothing until the board connects the MMU's latch.
// The framebuffer view's descriptor: the raster, once the board has pointed
// it at the RAM (NULL before).
static display_t *lisa_video_fb_resolve(void *owner) {
    lisa_video_t *v = owner;
    return v->display.bits ? &v->display : NULL;
}

static void *lisa_video_construct(struct object *self, const void *params, config_t *cfg) {
    const lisa_video_params_t *p = params;
    lisa_video_t *v = calloc(1, sizeof *v);
    if (!v)
        return NULL;
    v->display = (display_t){.width = p->width,
                             .height = p->height,
                             .stride = p->width / 8,
                             .format = PIXEL_1BPP_MSB,
                             .par_w = p->par_w,
                             .par_h = p->par_h,
                             .shape_dirty = true};
    v->ram = ram_native_pointer(cfg->memory_map, 0);
    v->ram_size = memory_ram_size(cfg->memory_map);
    // The view machine.screen.source refers to
    v->fb_node = (display_fb_node_t){.owner = v, .resolve = lisa_video_fb_resolve};
    v->fb = display_attach_framebuffer(self, &v->fb_node);
    return v;
}
static void lisa_video_destroy(void *state, config_t *cfg) {
    (void)cfg;
    lisa_video_t *v = state;
    object_destroy(&v->fb); // before the engine deletes the display node
    free(state);
}
// The Lisa's video entry
static const param_field_t lisa_video_fields[] = {
    PARAM_FIELD(lisa_video_params_t, width, PARAM_UINT, "width"),
    PARAM_FIELD(lisa_video_params_t, height, PARAM_UINT, "height"),
    PARAM_FIELD(lisa_video_params_t, par_w, PARAM_UINT, "par_w"),
    PARAM_FIELD(lisa_video_params_t, par_h, PARAM_UINT, "par_h"),
};
static const object_build_ops_t lisa_video_build = {.fields = lisa_video_fields,
                                                    .n_fields = sizeof lisa_video_fields / sizeof lisa_video_fields[0],
                                                    .construct = lisa_video_construct,
                                                    .destroy = lisa_video_destroy};

// The raster as the machine's display (display_role_ops_t): NULL while the
// video latch points nowhere a raster can be fetched from.
static display_t *lisa_video_display(void *self) {
    return lisa_video_fb_resolve(self);
}
static const display_role_ops_t lisa_video_display_role = {.display = lisa_video_display};

static const class_desc_t lisa_video_class = {
    .build = &lisa_video_build,
    .params_size = sizeof(lisa_video_params_t),
    .name = "lisa_video",
    .role = "display",
    .role_ops = &lisa_video_display_role,
    .doc = "The Lisa's built-in video: the raster fetched out of main RAM where the MMU's video latch points",
};

// ============================================================
// Interrupt routing (fixed 68000 IPL levels — docs/reference/machines/lisa/lisa.md §7.1)
// ============================================================

// Set the CPU IPL from the per-level interrupt bitmask.  Lisa sources sit on
// fixed levels: SCC=6, COPS(VIA1)=2, floppy/parallel(VIA2)/VBL=1.
static void lisa_update_ipl(config_t *cfg, int level, bool active) {
    // The source bit is the level itself, so the table is the identity
    static const machine_irq_route_t lisa_irq_routes[] = {
        {1 << 7, 7},
        {1 << 6, 6},
        {1 << 5, 5},
        {1 << 4, 4},
        {1 << 3, 3},
        {1 << 2, 2},
        {1 << 1, 1},
        {0,      0}, // sentinel
    };
    machine_irq_update(cfg, lisa_irq_routes, 1 << level, active);
}

// ============================================================
// Parity NMI (level 7)
// ============================================================

// Deassert the parity NMI a short time after asserting it.  Level 7 is
// edge-sensitive (cpu_check_interrupt), so it fires once per assertion; the
// release re-arms it for the next parity error.
static void lisa_nmi_off(void *source, uint64_t data) {
    (void)data;
    lisa_update_ipl(((lisa_state_t *)source)->cfg, 7, false);
}

// The COPS's keyboard-reset NMI (the programmed NMI key): the same
// one-shot level-7 pulse.
static void lisa_cops_nmi(void *rx, uint32_t word) {
    (void)word;
    lisa_state_t *ls = rx;
    lisa_update_ipl(ls->cfg, 7, true);
    scheduler_new_cpu_event(ls->cfg->scheduler, ls->ev_nmi_off, 0, 40, 0);
}

// MMU parity-error callback → CPU level-7 NMI (one-shot via scheduled clear).
// This and the receivers below are the board's: their context is the board.
static void lisa_parity_nmi(void *ctx, bool active) {
    lisa_state_t *ls = ctx;
    config_t *cfg = ls->cfg;
    if (active) {
        lisa_update_ipl(cfg, 7, true);
        scheduler_new_cpu_event(cfg->scheduler, ls->ev_nmi_off, 0, 40, 0);
    } else {
        lisa_update_ipl(cfg, 7, false);
    }
}

// ============================================================
// VIA address-stride adapters + callbacks
// ============================================================

// VIA1 as the board sees it: the VIA's register port, plus the two COPS
// signals the board carries.  CRDY (PB6) is sampled when the host reads port
// B (it is a square wave of CPU time, cops_crdy_level), and an access that
// clears IFR CA1 -- the host reading or writing ORA, or writing IFR -- tells
// the COPS its byte was taken.
static uint8_t lisa_via1_reg_read(void *chip, unsigned reg, bool peek) {
    lisa_state_t *ls = chip;
    if (reg == 0)
        via_input(ls->via1, 1, 6, cops_crdy_level(ls->cops));
    bool unread = (via_get_ifr(ls->via1) & 0x02) != 0;
    uint8_t v = via_reg_port.read(ls->via1, reg, peek);
    if (unread && !(via_get_ifr(ls->via1) & 0x02))
        cops_host_taken(ls->cops);
    return v;
}
static void lisa_via1_reg_write(void *chip, unsigned reg, uint8_t value) {
    lisa_state_t *ls = chip;
    bool unread = (via_get_ifr(ls->via1) & 0x02) != 0;
    via_reg_port.write(ls->via1, reg, value);
    if (unread && !(via_get_ifr(ls->via1) & 0x02))
        cops_host_taken(ls->cops);
}
static const reg_port8_t lisa_via1_port = {.read = lisa_via1_reg_read, .write = lisa_via1_reg_write};

// The SCC's chip select, $D000-$D3FF: only A1 (A/B) and A2 (D/C) reach the
// chip, on every byte lane; a wide cycle reads open bus.
static const board_io_range_t lisa_scc_rows[] = {
    {.base = 0,
     .end = 0x400,
     .device = BOARD_DEV_SCC,
     .xform = BOARD_IO_REG,
     .debug_name = "scc",
     .reg_shift = 1,
     .reg_mask = 3},
    {0},
};

// SCC aggregates to IPL 6 (autovectored).
static void lisa_scc_irq(void *ctx, bool active) {
    lisa_update_ipl(((lisa_state_t *)ctx)->cfg, 6, active);
}

// VIA1 (COPS) aggregates to IPL 2; VIA2 (parallel) to IPL 1.
static void lisa_via1_irq(void *ctx, bool active) {
    lisa_update_ipl(((lisa_state_t *)ctx)->cfg, 2, active);
}
// Level 1 is the OR of the VIA2 IRQ and the video VBL retrace interrupt.
// Recompute it from the tracked sub-sources so neither clobbers the other.
static void lisa_update_l1(lisa_state_t *ls) {
    lisa_update_ipl(ls->cfg, 1, ls->l1_via2 || ls->l1_vbl || ls->l1_floppy);
}
static void lisa_via2_irq(void *ctx, bool active) {
    lisa_state_t *ls = ctx;
    ls->l1_via2 = active;
    lisa_update_l1(ls);
}
// ============================================================
// The speaker: VIA1's shift register into an MC3417 CVSD
// ============================================================
//
// The keyboard VIA drives the speaker circuit: in SR mode 4 the shift
// register recirculates its byte onto CB2 at the T2 rate, CB1 clocking each
// bit into a continuously variable slope delta (CVSD) decoder, whose output
// goes through the volume DAC (PB1-PB3, VC0-VC2: louder as the 3-bit number
// grows) to the speaker.  A 1 raises the signal by the current step and a 0
// lowers it; three equal bits in a row widen the step (the syllabic filter
// charges toward its maximum), anything else lets it relax toward the
// minimum, and the integrator leaks toward zero.  Alternating bits make no
// sound; a run of ones then zeros makes a tone at the pattern's rate.
//
// The decoder runs on each bit, on the bit's time; its output is sampled
// (held between bits) at LISA_SPK_RATE for the shared audio stream.  The
// time constants are the decoder's typical application values, not measured
// on a Lisa board.

#define LISA_SPK_RATE     22050u // the output stream's rate (Hz)
#define LISA_SPK_TAU_SYL  6000000u // syllabic filter time constant (ns)
#define LISA_SPK_TAU_INT  1000000u // integrator leak time constant (ns)
#define LISA_SPK_STEP_MIN 128 // the step at rest, on the int16 scale
#define LISA_SPK_STEP_MAX 4096 // the step with the syllabic filter charged
#define LISA_SPK_QUIET_NS 20000000u // a gap of 20 ms between bits: the clock had stopped

// The speaker's state; plain data first (the checkpointed prefix)
typedef struct lisa_speaker {
    int32_t level; // the integrator's output, on the int16 scale
    int32_t syllabic; // the syllabic filter, 0..STEP_MAX - STEP_MIN
    uint8_t history; // the last three bits
    uint8_t volume; // VC2..VC0 (VIA1 PB3..PB1)
    bool active; // bits are arriving
    uint64_t last_bit_ns; // the time of the last bit
    uint64_t next_out_ns; // the time of the next output sample
    uint32_t out_frac; // the output period's remainder, in 1/LISA_SPK_RATE ns
    // Transient
    scheduler_t *scheduler;
    audio_batch_t out; // the push batch and its meter
    struct object *object;
} lisa_speaker_t;

// Emulated time in whole ns
static uint64_t lisa_spk_now(const lisa_speaker_t *spk) {
    return (uint64_t)scheduler_time_ns(spk->scheduler);
}

// Output samples, the decoder's level held, up to and including time `t`
static void lisa_spk_emit_until(lisa_speaker_t *spk, uint64_t t) {
    while (spk->next_out_ns <= t) {
        int16_t v = audio_volume_apply((int16_t)spk->level, spk->volume);
        if (audio_batch_put(&spk->out, v)) {
            audio_out_ensure_rate(LISA_SPK_RATE);
            audio_batch_flush(&spk->out);
        }
        // 1e9 / 22,050 ns: the integer part, and the remainder carried
        spk->next_out_ns += 1000000000u / LISA_SPK_RATE;
        spk->out_frac += 1000000000u % LISA_SPK_RATE;
        if (spk->out_frac >= LISA_SPK_RATE) {
            spk->out_frac -= LISA_SPK_RATE;
            spk->next_out_ns++;
        }
    }
}

// A filter's coefficient for `dt` ns at time constant `tau` ns (Q16, at most 1)
static int64_t lisa_spk_coef(uint64_t dt, uint32_t tau) {
    uint64_t a = (dt << 16) / tau;
    return a > 65536u ? 65536 : (int64_t)a;
}

// The bit clock stopped (the ACR left mode 4, or a gap between bits longer
// than LISA_SPK_QUIET_NS): the samples up to the last bit go out with the
// batch's tail, and the decoder rests
static void lisa_spk_rest(lisa_speaker_t *spk) {
    lisa_spk_emit_until(spk, spk->last_bit_ns);
    if (spk->out.count > 0) {
        audio_out_ensure_rate(LISA_SPK_RATE);
        audio_batch_flush(&spk->out);
    }
    spk->active = false;
    spk->level = 0;
    spk->syllabic = 0;
    spk->history = 0;
}

// One bit off CB2 (VIA1 SR mode 4) into the decoder, or the end of the
// bit clock (the ACR left mode 4)
static void lisa_spk_bit(void *ctx, uint32_t bit) {
    lisa_speaker_t *spk = ctx;
    if (bit == VIA_SR_CB2_STOP) {
        if (spk->active)
            lisa_spk_rest(spk);
        return;
    }
    uint64_t now = lisa_spk_now(spk);
    if (spk->active && now - spk->last_bit_ns > LISA_SPK_QUIET_NS)
        lisa_spk_rest(spk); // the last tone ended at its last bit
    if (!spk->active) {
        spk->active = true;
        spk->next_out_ns = now;
        spk->last_bit_ns = now;
    }
    lisa_spk_emit_until(spk, now);
    uint64_t dt = now - spk->last_bit_ns;
    spk->last_bit_ns = now;
    // The syllabic filter: three equal bits charge it, anything else discharges it
    spk->history = (uint8_t)(((spk->history << 1) | (bit & 1)) & 7);
    bool coincide = spk->history == 0 || spk->history == 7;
    int64_t a_syl = lisa_spk_coef(dt, LISA_SPK_TAU_SYL);
    int32_t room = LISA_SPK_STEP_MAX - LISA_SPK_STEP_MIN;
    if (coincide)
        spk->syllabic += (int32_t)(((int64_t)(room - spk->syllabic) * a_syl) >> 16);
    else
        spk->syllabic -= (int32_t)(((int64_t)spk->syllabic * a_syl) >> 16);
    // The integrator: up or down by the step, leaking toward zero
    int32_t step = LISA_SPK_STEP_MIN + spk->syllabic;
    int32_t level = spk->level + ((bit & 1) ? step : -step);
    level -= (int32_t)(((int64_t)level * lisa_spk_coef(dt, LISA_SPK_TAU_INT)) >> 16);
    spk->level = level > INT16_MAX ? INT16_MAX : level < INT16_MIN ? INT16_MIN : level;
}

// VIA1 port B: PB1-PB3 are the volume (VC0-VC2)
static void lisa_spk_volume(lisa_speaker_t *spk, uint8_t portb) {
    if (spk)
        spk->volume = (uint8_t)((portb >> 1) & 7);
}

// === machine.sound ===
static uint32_t lisa_spk_rate_get(void *ctx) {
    (void)ctx;
    return LISA_SPK_RATE;
}
static uint32_t lisa_spk_volume_get(void *ctx) {
    return ((lisa_speaker_t *)ctx)->volume;
}
static bool lisa_spk_muted(void *ctx) {
    return ((lisa_speaker_t *)ctx)->volume == 0;
}
static bool lisa_spk_out_enabled(void *ctx) {
    return ((lisa_speaker_t *)ctx)->active;
}
static bool lisa_spk_in_enabled(void *ctx) {
    (void)ctx;
    return false; // the CVSD's record side (ENC, PB0) is not modelled
}
static uint64_t lisa_spk_frames(void *ctx) {
    return ((lisa_speaker_t *)ctx)->out.meter.frames;
}
static int32_t lisa_spk_peak(void *ctx) {
    return ((lisa_speaker_t *)ctx)->out.meter.peak;
}
static uint64_t lisa_spk_overruns(void *ctx) {
    (void)ctx;
    return 0;
}

CHECKPOINT_PREFIX(lisa_speaker_t, scheduler);

// Built by the engine (machine_build.h) as machine.sound; the family's
// connect joins it to VIA1's CB2 and port B
static void *lisa_speaker_build_construct(struct object *self, const void *params, config_t *cfg) {
    (void)self;
    (void)params;
    lisa_speaker_t *spk = calloc(1, sizeof *spk);
    if (!spk)
        return NULL;
    spk->scheduler = cfg->scheduler;
    audio_out_open(LISA_SPK_RATE, 1);
    const sound_surface_t surface = {
        .sample_rate = lisa_spk_rate_get,
        .volume = lisa_spk_volume_get,
        .muted = lisa_spk_muted,
        .out_enabled = lisa_spk_out_enabled,
        .in_enabled = lisa_spk_in_enabled,
        .frames = lisa_spk_frames,
        .peak = lisa_spk_peak,
        .overruns = lisa_spk_overruns,
        .ctx = spk,
    };
    spk->object = sound_object_new_as(&surface, NULL);
    return spk;
}
static void lisa_speaker_build_destroy(void *state, config_t *cfg) {
    (void)cfg;
    lisa_speaker_t *spk = state;
    if (!spk)
        return;
    sound_object_delete(spk->object);
    free(spk);
}
static void lisa_speaker_save(void *self, checkpoint_t *cp) {
    checkpoint_save_prefix(cp, (lisa_speaker_t *)self, lisa_speaker_t);
}
static void lisa_speaker_load(void *self, checkpoint_t *cp) {
    lisa_speaker_t *spk = self;
    checkpoint_load_prefix(cp, spk, lisa_speaker_t);
}
static const object_life_t lisa_speaker_life = {.save = lisa_speaker_save, .load = lisa_speaker_load};
static const object_build_ops_t lisa_speaker_build = {
    .construct = lisa_speaker_build_construct, .destroy = lisa_speaker_build_destroy, .life = &lisa_speaker_life};

// VIA1 port B → COPS (PB0 reset line).  PB7 (CRES/, active low) also resets
// the ProFile controller (boot ROM DOCRES pulses it low on handshake-retry);
// act on the falling edge.  (Port A's command jam is its written pulse,
// cops_via_written.)
static void lisa_via1_pb(void *ctx, uint8_t value, uint8_t changed) {
    (void)changed;
    lisa_state_t *ls = ctx;
    cops_via_output(ls->cops, 1, value);
    lisa_spk_volume(ls->speaker, value); // PB1-PB3: the speaker volume
    bool pb7 = (value & 0x80) != 0;
    if (ls->via1_pb7 && !pb7) // 1→0: CRES/ asserted
        lisa_profile_reset(ls->profile);
    ls->via1_pb7 = pb7;
}

// The host side of VIA1 port A as the COPS sees it: a response byte on the
// input pins with a rising CA1 edge, and whether the host has taken it yet
// (IFR CA1)
static void lisa_cops_present(void *peer, uint8_t byte) {
    via_t *via1 = peer;
    for (int pin = 0; pin < 8; pin++)
        via_input(via1, 0, pin, (byte >> pin) & 1);
    via_input_c(via1, 0, 0, false); // ensure CA1 low …
    via_input_c(via1, 0, 0, true); // … then rising edge → IFR CA1
}
static bool lisa_cops_unread(void *peer) {
    return (via_get_ifr((via_t *)peer) & 0x02) != 0; // IFR CA1
}
static const cops_host_ops_t lisa_cops_host = {.present = lisa_cops_present, .unread = lisa_cops_unread};
// VIA2 port output → ProFile control lines (port B: CMD//DRW) / contrast DAC.
// Port-A data bytes go through the dedicated port-A hooks (lisa_profile_porta_*).
//
// `value` (output & direction) cannot tell a pin driven low from one floating
// (an undriven CMD/ reads 0 there but the open-collector line is pulled high).
// Recompute the true levels — driven pins reflect the output latch, undriven
// pins read high — so CMD/ is only "asserted" when actively driven low (i.e.
// after PROINIT makes PB4 an output), not during early VIA2 setup.
// `value` is the pins' level: the port is connected with every pin pulled
// up, so an undriven pin reads high.
static void lisa_via2_pb(void *ctx, uint8_t value, uint8_t changed) {
    (void)changed;
    lisa_profile_portb(((lisa_state_t *)ctx)->profile, value);
}
static void lisa_via_shift_out(void *ctx, uint32_t byte) {
    (void)ctx;
    (void)byte;
}

// ProFile BSY line → VIA2 PB1 (level, polled by the boot ROM) and CA1 (edge,
// used by the OS interrupt path).  BSY is active-low: busy → line low.
static void lisa_profile_bsy_in(void *ctx, bool busy) {
    lisa_state_t *ls = ctx;
    bool level = !busy; // 0 = busy, 1 = not busy
    via_input(ls->via2, 1, 1, level); // PB1
    via_input_c(ls->via2, 0, 0, level); // CA1 (port A control line 0)
}

// VIA2 port A as the ProFile's strobed port (handshake = the CA2/PSTRB-strobed
// register)
static uint8_t lisa_profile_porta_read_cb(void *ctx, bool handshake, uint8_t pins) {
    (void)pins;
    return lisa_profile_porta_read(((lisa_state_t *)ctx)->profile, handshake);
}
static void lisa_profile_porta_write_cb(void *ctx, uint8_t value, bool handshake) {
    lisa_profile_porta_write(((lisa_state_t *)ctx)->profile, value, handshake);
}
static const via_strobed_port_ops_t lisa_profile_port = {.read = lisa_profile_porta_read_cb,
                                                         .write = lisa_profile_porta_write_cb};

// Drive the controller's static input lines: OCD/ (PB0, 0 = a disk is connected)
// and the idle BSY level.  Called after any attach/detach (with no disk, the
// lines are VIA2's idle-high power-on levels).
static void lisa_profile_update_lines(lisa_state_t *ls) {
    bool connected = lisa_profile_attached(ls->profile);
    via_input(ls->via2, 1, 0, !connected); // PB0 = OCD/ (0 = connected)
    lisa_profile_bsy_in(ls, false); // idle: not busy
}
// keyboard.press / down / up -> the Lisa COPS, by ADB keycode.
//
// lisa.md §11.3 documents the COPS byte as `d rrr nnnn` with d=1 down / d=0
// up, and the boot ROM's ReadKey does `TST.B D0 / BPL.S ReadKey` to SKIP up
// transitions -- which only makes sense because they arrive.  Until
// 2026-09-21 the up leg was a no-op and only a raw wire byte was accepted, so
// `keyboard.press("return")` failed with "unknown key" and no chord could
// hold a modifier.
static int cops_input_key(void *self, int adb_code, bool down) {
    uint8_t code = lisa_keycode_for_adb(adb_code);
    if (code == LISA_NO_KEY)
        return -1; // a key this keyboard does not have
    return cops_host_key(self, adb_code, code, down);
}

// A raw COPS byte, direction bit included -- `raw 0xC8` sends $C8 and nothing
// else.  The boot-menu and Xenix-install rows drive the wire this way because
// that is what they are testing; it is not a portable key press, and no other
// machine has such an operation.
static int cops_input_key_raw(void *self, uint8_t byte) {
    cops_inject_key(self, byte);
    return 0;
}

// mouse.move → COPS mouse deltas (default/relative), or absolute screen-pixel
// positioning in "global" mode.  The Lisa mouse hardware is relative and the OS
// scales the deltas into screen pixels, so absolute placement uses a closed-loop
// "warp": the COPS reads the OS's live cursor globals ($CC00F0 = X, $CC00F2 = Y)
// each mouse report and emits a corrective delta toward the target, converging
// regardless of the scaling.  This lets a test place the cursor on a button by
// pixel coordinate.  mouse.click → the COPS button keycode, which the OS hit-tests
// against the cursor it has tracked there.
static int cops_input_mouse_move(void *self, int x, int y, const char *mode) {
    if (mode && strcmp(mode, "global") == 0) {
        // Absolute: steer the OS cursor to screen pixel (x,y) via the COPS
        // closed-loop warp.  Converges over the next several mouse reports, so the
        // caller follows with scheduler.run.
        cops_set_warp(self, x, y);
        return 0;
    }
    cops_inject_mouse(self, x, y, -1);
    return 0;
}
static int cops_input_mouse_button(void *self, bool down, const char *mode) {
    (void)mode;
    cops_inject_mouse(self, 0, 0, down ? 1 : 0);
    return 0;
}

// The COPS takes the host's keys and mouse itself (host_input_ops_t).  No
// key_queue_bytes of its own: keyboard.type takes the default budget.  It
// used to be 24 bytes (11 unshifted characters), sized as if a whole line
// landed in the 32-byte COPS response FIFO at once.  It does not:
// keyboard.type paces transitions 4 ms apart (host_input.c), and the OS
// drains each byte within ~100 us of its arrival, so the FIFO only ever holds
// what the guest has not yet read -- a 20-character mixed-case file name (60
// bytes) arrives intact in LOS's desktop.  A Lisa has no ADB: the device list
// names what its keys and mouse go through.
static const host_input_ops_t cops_input_ops = {
    .key = cops_input_key,
    .key_raw = cops_input_key_raw,
    .mouse_move = cops_input_mouse_move,
    .mouse_button = cops_input_mouse_button,
    .label = "COPS",
    .doc = "COPS microcontroller: keyboard and mouse",
};

// ============================================================
// Floppy controller (6504A) wiring
// ============================================================

// FDC I/O adapter: lisa_mmu dispatches with dev = the lisa_fdc_t and offset =
// physical address − $C001.
static uint8_t lisa_fdc_io_read8(void *dev, uint32_t off) {
    return lisa_fdc_read8((lisa_fdc_t *)dev, off);
}
static uint16_t lisa_fdc_io_read16(void *dev, uint32_t off) {
    return lisa_fdc_read16((lisa_fdc_t *)dev, off);
}
static uint32_t lisa_fdc_io_read32(void *dev, uint32_t off) {
    return lisa_fdc_read32((lisa_fdc_t *)dev, off);
}
static void lisa_fdc_io_write8(void *dev, uint32_t off, uint8_t v) {
    lisa_fdc_write8((lisa_fdc_t *)dev, off, v);
}
static void lisa_fdc_io_write16(void *dev, uint32_t off, uint16_t v) {
    lisa_fdc_write16((lisa_fdc_t *)dev, off, v);
}
static void lisa_fdc_io_write32(void *dev, uint32_t off, uint32_t v) {
    lisa_fdc_write32((lisa_fdc_t *)dev, off, v);
}
static const memory_interface_t lisa_fdc_iface = {
    .read_uint8 = lisa_fdc_io_read8,
    .read_uint16 = lisa_fdc_io_read16,
    .read_uint32 = lisa_fdc_io_read32,
    .write_uint8 = lisa_fdc_io_write8,
    .write_uint16 = lisa_fdc_io_write16,
    .write_uint32 = lisa_fdc_io_write32,
};

// FDIR (drive interrupt request) → VIA1 PB4, which the boot ROM polls (CHKFIN),
// AND a level-1 interrupt (docs/reference/machines/lisa/lisa.md §7.1/§13: the floppy shares IPL 1 with
// VIA2/video; it fires on RWTS completion, disk insertion, and eject).  The boot
// ROM masks IPL 1 and polls PB4; the OS Sony driver (SOURCE-SONYASM, WAIT_INT)
// blocks and is woken by this interrupt — without it the OS reader hangs forever
// after its first interrupt-driven read.  The level-1 handler reads $00C05F.
static void lisa_fdir_in(void *ctx, bool asserted) {
    lisa_state_t *ls = ctx;
    via_input(ls->via1, 1, 4, asserted); // PB4 = FDIR (polled by the ROM)
    ls->l1_floppy = asserted;
    lisa_update_l1(ls); // floppy aggregates to IPL 1 (used by the OS driver)
}

// The ProFile's medium: in (the image belongs to the bay, machine.disk, as
// every drive's does), and out.
static bool lisa_profile_insert(config_t *cfg, image_t *img) {
    lisa_state_t *ls = lisa_st(cfg);
    if (!ls || !lisa_profile_attach_image(ls->profile, img))
        return false;
    image_mounted(machine_find_role_node("disk", 0), img); // machine.disk.image
    lisa_profile_update_lines(ls); // drive OCD//BSY so the ROM sees the drive
    return true;
}

static void lisa_profile_eject(config_t *cfg) {
    lisa_state_t *ls = lisa_st(cfg);
    if (!ls || !lisa_profile_attached(ls->profile))
        return;
    // The image is closed: the file is free (media_ejected.h).
    ejected_release(cfg, lisa_profile_detach(ls->profile));
    lisa_profile_update_lines(ls);
}

// ============================================================
// `floppy` object surface (insert/eject the one Sony drive at runtime)
// ============================================================
//
// The Lisa's drive is the 6504A FDC, not the IWM, so it gets its own small
// object tree (the IWM `floppy` object in floppy.c is bound to a floppy_t).
// `insert` calls system_fd_insert (drive 0) — the same path every other
// machine uses; `eject` and `present` go straight to the FDC.  The tree is
// the controller's (lisa_floppy_t, each node's instance data): the engine
// builds machine.floppy, whose construct makes the drive collection, the
// drive and its image node, and whose destroy frees them.

// machine.floppy's state: the controller and the nodes below it.
typedef struct lisa_floppy {
    lisa_fdc_t *fdc;
    struct object *drives_obj; // machine.floppy.drive (the collection)
    struct object *drive_obj; // machine.floppy.drive[0] (returned by the indexed get)
    image_node_t image_node; // the drive as a bay (image_class.h)
} lisa_floppy_t;

static DEF_METHOD(lisa_fd_drive_insert) {
    int writable = (argc >= 2 && argv[1].kind == VK_BOOL) ? (argv[1].b ? 1 : 0) : FD_WRITABLE_DEFAULT;
    return val_bool(system_fd_insert(argv[0].s, 0, writable) == 0);
}

static DEF_METHOD(lisa_fd_drive_eject) {
    lisa_floppy_t *fd = object_data(self);
    if (!fd || !fd->fdc)
        return val_err("floppy.drives.0: no controller");
    // Ejecting an empty drive is a harmless no-op (idempotent): a multi-disk
    // install script can eject-then-insert each floppy without first knowing
    // whether the OS already ejected the previous one (e.g. Xenix's hard-disk
    // boot ejects the boot floppy before firsttime asks for the first disk).
    if (lisa_fdc_disk_present(fd->fdc))
        lisa_fdc_eject(fd->fdc);
    return val_none();
}

static DEF_GETTER(lisa_fd_drive_present) {
    lisa_floppy_t *fd = object_data(self);
    return val_bool(fd && fd->fdc && lisa_fdc_disk_present(fd->fdc));
}

// The diskette's image node (image_class.h): only a clamped disk has one.
static image_t *lisa_fd_node_image(void *dev, unsigned slot) {
    (void)slot;
    lisa_floppy_t *fd = dev;
    return (fd && fd->fdc && lisa_fdc_disk_present(fd->fdc)) ? lisa_fdc_image(fd->fdc) : NULL;
}

// A restore's diskette (image_node_ops_t.hold): the FDC's block holds the rest.
static void lisa_fd_node_hold(void *dev, unsigned slot, image_t *img) {
    (void)slot;
    lisa_floppy_t *fd = dev;
    if (fd)
        lisa_fdc_hold(fd->fdc, img);
}

static const image_node_ops_t lisa_fd_image_ops = {.hold = lisa_fd_node_hold};

// `image` child of the drive: present only when loaded.
static struct object *lisa_fd_image_lookup(struct object *self, const char *name) {
    (void)name;
    lisa_floppy_t *fd = object_data(self);
    return (fd && lisa_fd_node_image(fd, 0)) ? image_object_in(self) : NULL;
}

static DEF_GETTER(lisa_fd_drive_unit) {
    return val_int(0);
}

// The drive's name as the configuration has it: a drive is its own bay, so
// its label and its position are the same.
static void lisa_bay_names(struct object *self, char *label, size_t llen, char *position, size_t plen) {
    char path[OBJ_PATH_MAX];
    object_compute_path(self, path, sizeof path);
    machine_bay_label(path, label, llen, position, plen);
}
static DEF_GETTER(lisa_fd_drive_label) {
    char label[64], position[112];
    lisa_bay_names(self, label, sizeof label, position, sizeof position);
    return val_str(label);
}
static DEF_GETTER(lisa_fd_drive_position) {
    char label[64], position[112];
    lisa_bay_names(self, label, sizeof label, position, sizeof position);
    return val_str(position);
}
static DEF_GETTER(lisa_fd_drive_type) {
    return val_str("floppy");
}

static const value_t lisa_true = {.kind = VK_BOOL, .b = true};
static const arg_decl_t lisa_fd_insert_args[] = {
    {.name = "path",
     .kind = VK_STRING,
     .presentation_flags = VFLAG_PATH,
     .doc = "Host path or storage URI of the image to mount"},
    {.name = "writable",
     .kind = VK_BOOL,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .doc = "Mount writable; false = write-protected",
     .default_doc = "writable, unless the disk records its own write protection (a MOOF capture's)"},
};

static const member_t lisa_fd_drive_members[] = {
    {.kind = MK_ATTR,
     .name = "unit",
     .doc = "Drive number on the Sony floppy controller (0 = upper, 1 = lower on a Lisa 2/10)",
     .attr = {.type = VK_INT, .get = lisa_fd_drive_unit}},
    {.kind = MK_ATTR,
     .name = "label",
     .doc = "The drive's name, as the configuration has it",
     .attr = {.type = VK_STRING, .get = lisa_fd_drive_label}},
    {.kind = MK_ATTR,
     .name = "position",
     .doc = "Where the drive is: its name (a floppy drive is a bay of its own)",
     .attr = {.type = VK_STRING, .get = lisa_fd_drive_position}},
    {.kind = MK_ATTR,
     .name = "type",
     .doc = "What the bay takes: \"floppy\"",
     .attr = {.type = VK_STRING, .get = lisa_fd_drive_type}},
    {.kind = MK_ATTR,
     .name = "present",
     .doc = "True when a disk is clamped in this drive",
     .attr = {.type = VK_BOOL, .get = lisa_fd_drive_present}},
    {.kind = MK_METHOD,
     .name = "eject",
     .doc = "Eject the disk (unclamp)",
     .method = {.result = VK_NONE, .fn = lisa_fd_drive_eject}},
    {.kind = MK_METHOD,
     .name = "insert",
     .doc = "Mount a disk image into the Sony drive",
     .method = {.args = lisa_fd_insert_args, .nargs = 2, .result = VK_BOOL, .fn = lisa_fd_drive_insert}},
    {.kind = MK_CHILD,
     .name = "image",
     .doc = "The diskette's image (present only when a disk is clamped)",
     .label = "Image",
     .child = {.cls = &image_class, .lookup = lisa_fd_image_lookup}},
};
static const class_desc_t lisa_fd_drive_class = {.name = "lisa_sony_drive",
                                                 .role = "floppy_drive",
                                                 .members = lisa_fd_drive_members,
                                                 .n_members =
                                                     sizeof(lisa_fd_drive_members) / sizeof(lisa_fd_drive_members[0])};

static struct object *lisa_fd_drives_get(struct object *self, int index) {
    lisa_floppy_t *fd = object_data(self);
    return (fd && index == 0) ? fd->drive_obj : NULL;
}
static const collection_desc_t lisa_fd_drives_entries = {
    .entry = &lisa_fd_drive_class, .by_index = {.get = lisa_fd_drives_get, .slots = 1}
};

static const member_t lisa_fd_drives_members[] = {
    OBJ_ENTRIES(&lisa_fd_drives_entries, NULL),
};
static const class_desc_t lisa_fd_drives_class = {
    .name = "lisa_floppy_drives", .doc = "Floppy drives, by index", .members = lisa_fd_drives_members, .n_members = 1};

// The controller's block: its shared RAM and the diskette it holds.
static void lisa_fd_life_save(void *self, checkpoint_t *cp) {
    lisa_fdc_checkpoint(((lisa_floppy_t *)self)->fdc, cp);
}
static void lisa_fd_life_load(void *self, checkpoint_t *cp) {
    lisa_fdc_load(((lisa_floppy_t *)self)->fdc, cp);
}
static const object_life_t lisa_fd_life = {.save = lisa_fd_life_save, .load = lisa_fd_life_load};

// machine.floppy's parameters: the disk-controller ROM id the board reports.
typedef struct lisa_fd_params {
    uint8_t diskrom; // lisa_board_desc_t.fdc_diskrom (0: the controller's default)
    // The configuration's startup device is the ProFile: parameter memory
    // says BootVol = 2 (the parallel-port ProFile) with the checksum left NOT
    // verifying -- a Lisa whose battery was just replaced.  The boot ROM then
    // goes to the ProFile instead of stopping at its startup-device screen,
    // and the OS restores its device table from the boot volume's own
    // snapshot.  Otherwise the factory content: BootVol = the floppy.
    bool boot_profile;
} lisa_fd_params_t;

// Built by the engine (machine_build.h): the 6504A controller over the
// machine's image list, and the `floppy` -> `drive` -> `drive[0]` tree below
// its node.  The board connects its FDIR line and maps its shared RAM.
static void *lisa_fd_build_construct(struct object *self, const void *params, config_t *cfg) {
    const lisa_fd_params_t *p = params;
    lisa_floppy_t *fd = calloc(1, sizeof *fd);
    if (!fd)
        return NULL;
    fd->fdc = lisa_fdc_init(cfg->scheduler);
    if (!fd->fdc) {
        free(fd);
        return NULL;
    }
    // Disk-controller ROM id ($FCC031 = adr_ioboard) selects the I/O-board
    // model the boot ROM (SETTYPE/SYSTYPE) and LisaOS (SOURCE-STARTUP)
    // detect (lisa_board_desc_t.fdc_diskrom).
    if (p->diskrom)
        lisa_fdc_set_diskrom(fd->fdc, p->diskrom);
    if (p->boot_profile)
        lisa_fdc_pram_init(fd->fdc, 2, false, false); // the configuration's record (a load replaces it)
    scheduler_set_source_object(cfg->scheduler, fd->fdc, self); // the FDC's events are the floppy's
    object_set_label(self, "Floppy");
    object_set_order(self, OBJ_ORDER_FLOPPY);
    // Named "drive" (singular) to match the standard floppy collection
    // (machine.floppy.drive[N]).
    fd->drives_obj = object_new(&lisa_fd_drives_class, fd, "drive");
    if (fd->drives_obj)
        object_attach(self, fd->drives_obj);
    fd->drive_obj = object_new(&lisa_fd_drive_class, fd, NULL); // returned by the indexed get
    fd->image_node = (image_node_t){.ops = &lisa_fd_image_ops, .dev = fd, .slot = 0};
    if (fd->drive_obj && fd->drives_obj)
        object_set_logical_parent(fd->drive_obj, fd->drives_obj, NULL, 0, NULL);
    image_bay_register(fd->drive_obj, &fd->image_node); // the drive is a bay
    return fd;
}
static void lisa_fd_build_destroy(void *state, config_t *cfg) {
    (void)cfg;
    lisa_floppy_t *fd = state;
    // The drive entry is unattached, like the IWM floppy's: deleted directly
    image_bay_unregister(fd->drive_obj);
    object_destroy(&fd->drive_obj);
    object_destroy(&fd->drives_obj);
    lisa_fdc_delete(fd->fdc);
    free(fd);
}
// The one drive the FDC's construct makes
static void lisa_fd_build_made(const void *params, struct object_emit *e) {
    (void)params;
    object_emit_entry(e, "drive", 0, &lisa_fd_drive_class, NULL);
}
// The Lisa's floppy controller's entry
static const param_field_t lisa_fd_fields[] = {
    PARAM_FIELD(lisa_fd_params_t, diskrom, PARAM_UINT, "diskrom"),
    PARAM_FIELD(lisa_fd_params_t, boot_profile, PARAM_BOOL, "boot_profile"),
};
static const object_build_ops_t lisa_fd_build = {.fields = lisa_fd_fields,
                                                 .n_fields = sizeof lisa_fd_fields / sizeof lisa_fd_fields[0],
                                                 .made = lisa_fd_build_made,
                                                 .construct = lisa_fd_build_construct,
                                                 .destroy = lisa_fd_build_destroy};

// The controller's one Sony drive as core asks it (floppy_role_ops_t).
static int lisa_fd_role_insert(void *self, int drive, image_t *disk) {
    if (drive != 0)
        return -1; // one Sony drive
    lisa_floppy_t *fd = self;
    lisa_fdc_insert(fd->fdc, disk);
    // The diskette is the drive's `image` child, as its description entry says
    if (disk)
        image_mounted(fd->drive_obj, disk);
    return 0;
}
static bool lisa_fd_role_present(void *self, int drive) {
    return drive == 0 && lisa_fdc_disk_present(((lisa_floppy_t *)self)->fdc);
}
static const floppy_role_ops_t lisa_fd_role_ops = {.insert = lisa_fd_role_insert, .present = lisa_fd_role_present};

// A command's completion (saved)
static const event_decl_t lisa_fd_events[] = {
    {"complete", true },
    {NULL,       false}
};

static const class_desc_t lisa_fd_class = {.events = lisa_fd_events,
                                           .build = &lisa_fd_build,
                                           .params_size = sizeof(lisa_fd_params_t),
                                           .life = &lisa_fd_life,
                                           .name = "lisa_fdc",
                                           .role = "floppy_controller",
                                           .role_ops = &lisa_fd_role_ops,
                                           .members = NULL,
                                           .n_members = 0,
                                           .doc = "The Lisa's floppy controller (a 6504) and its drive"};

// ============================================================
// `profile` object surface (attach/detach the parallel hard disk)
// ============================================================
//
// The ProFile is not on a SCSI bus and not the IWM floppy, so it gets its own
// small object.  `attach` opens (or creates blank) a 532-bytes/block image and
// drives the OCD/ line; `detach` flushes and disconnects.  The engine builds
// machine.disk; its state (lisa_disk_t, the node's instance data) is the
// ProFile and its image node.  Inserting and ejecting go through the
// machine's media table, so the node keeps the machine it belongs to.

// machine.disk's state: the ProFile and the image node below it.
typedef struct lisa_disk {
    config_t *cfg; // the machine the disk belongs to
    lisa_profile_t *profile;
    struct object *node; // machine.disk, a bay
    image_node_t image_node; // how it holds its medium (image_class.h)
} lisa_disk_t;

static config_t *lisa_hd_cfg(struct object *self) {
    lisa_disk_t *hd = object_data(self);
    return hd ? hd->cfg : NULL;
}

static DEF_METHOD(lisa_hd_insert) {
    config_t *cfg = lisa_hd_cfg(self);
    lisa_state_t *ls = cfg ? lisa_st(cfg) : NULL;
    // Read by kind: `path` now has a VK_NONE default so that
    // `hd.insert(writable=false)` -- a blank in-memory disk, mounted
    // read-only -- is expressible at all.
    const char *path = (argc >= 1 && argv[0].kind == VK_STRING) ? argv[0].s : NULL; // NULL = blank in-memory disk
    bool writable = (argc >= 2 && argv[1].kind == VK_BOOL) ? argv[1].b : true;
    if (!ls)
        return val_err("profile: no controller");
    // A blank disk of the canonical 5 MB geometry, or the file as a ProFile
    // image (its base never modified; writes go to its delta).
    char err[256] = "";
    image_t *img =
        path ? media_insert_open(cfg, path, &(image_open_opts_t){.kind = IMAGE_KIND_PROFILE, .writable = writable}, err,
                                 sizeof err)
             : image_create_blank_kind(IMAGE_KIND_PROFILE, LISA_PROFILE_DEFAULT_BLOCKS, NULL);
    if (!img)
        return val_err("hd.insert: %s", err[0] ? err : "cannot create a blank disk");
    // The disk there goes out first (closed).
    lisa_profile_eject(cfg);
    if (!lisa_profile_insert(cfg, img)) {
        image_close(img);
        return val_err("hd.insert: the ProFile cannot take '%s'", path ? path : "(blank)");
    }
    return val_bool(true);
}

// eject(force): `force` pulls a hard disk the guest may be using, as pulling
// its cable would (scripts that test exactly that); the UI never passes it.
static const arg_decl_t lisa_hd_eject_args[] = {
    {.name = "force",
     .kind = VK_BOOL,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .doc = "Eject a hard disk even though the machine has started (the guest may crash)",
     .default_doc = "false: a hard disk is not ejected once the machine has started"},
};

static DEF_METHOD(lisa_hd_eject) {
    config_t *cfg = lisa_hd_cfg(self);
    lisa_state_t *ls = cfg ? lisa_st(cfg) : NULL;
    if (!ls || !lisa_profile_attached(ls->profile))
        return val_err("profile: no disk attached");
    const char *busy = (argc >= 1 && argv[0].kind == VK_BOOL && argv[0].b) ? NULL : system_hd_eject_refusal();
    if (busy)
        return val_err("profile: %s", busy);
    lisa_profile_eject(cfg);
    return val_none();
}

static DEF_GETTER(lisa_hd_present) {
    lisa_disk_t *hd = object_data(self);
    return val_bool(hd && lisa_profile_attached(hd->profile));
}

// The ProFile's image node (image_class.h): the Lisa's only hard-disk bay.
static image_t *lisa_hd_node_image(void *dev, unsigned slot) {
    (void)slot;
    lisa_disk_t *hd = dev;
    return hd ? lisa_profile_image(hd->profile) : NULL;
}

// A restore's ProFile disk (image_node_ops_t.hold).
static void lisa_hd_node_hold(void *dev, unsigned slot, image_t *img) {
    (void)slot;
    lisa_disk_t *hd = dev;
    if (hd)
        lisa_profile_hold(hd->profile, img);
}

static const image_node_ops_t lisa_hd_image_ops = {.hold = lisa_hd_node_hold};

// `image` child of machine.disk: present only when loaded.
static struct object *lisa_hd_image_lookup(struct object *self, const char *name) {
    (void)name;
    lisa_disk_t *hd = object_data(self);
    return (hd && lisa_hd_node_image(hd, 0)) ? image_object_in(self) : NULL;
}

// The Lisa's battery-backed parameter memory ($FCC181 in the FDC shared RAM)
// holds the OS's boot volume + device-configuration table.  The installer adds
// the ProFile to that table at clean shutdown ("Finished" -> turn off / start
// up); persisting it lets an installed system boot from the ProFile on a later
// (cold) launch.  Load before booting (the ROM reads PRAM during startup).
// Re-seed the parameter memory in the model, the way the owning device does
// at construction: factory defaults, an EMPTY device table, and a checksum
// computed by lisa_pram_checksum().  `boot_vol` is the BootVol nibble
// (pram.md §4): 1 = built-in Sony floppy, 2 = the parallel-port
// ProFile.
//
// This replaces loading a 64-byte image synthesised outside the emulator.
// The device table stays empty deliberately: the OS's INIT_CONFIG restores it
// from the boot volume's own MDDF snapshot, which is what real hardware does
// and which makes the boot depend on the disk image actually carrying a good
// clean-shutdown snapshot rather than on a pre-seeded hardware entry masking
// a broken one.
static DEF_METHOD(lisa_hd_pram_init) {
    lisa_state_t *ls = lisa_st(lisa_hd_cfg(self));
    if (!ls)
        return val_err("pram: no controller");
    uint64_t boot_vol = (argc >= 1) ? argv[0].u : 1;
    if (boot_vol > 15)
        return val_err("pram_init: boot_vol must be 0..15 (see pram.md §4)");
    bool valid = (argc >= 2) ? (argv[1].b != 0) : true;
    bool installed = (argc >= 3) ? (argv[2].b != 0) : false;
    lisa_fdc_pram_init(ls->fdc, (uint8_t)boot_vol, valid, installed);
    return val_bool(true);
}

static DEF_METHOD(lisa_hd_pram_save) {
    lisa_state_t *ls = lisa_st(lisa_hd_cfg(self));
    const char *path = (argc >= 1) ? argv[0].s : NULL;
    if (!ls)
        return val_err("pram: no controller");
    if (!path || !*path)
        return val_err("profile.pram_save: a destination path is required");
    if (!lisa_fdc_pram_save(ls->fdc, path))
        return val_err("profile.pram_save: cannot write '%s'", path);
    return val_bool(true);
}

static DEF_METHOD(lisa_hd_pram_load) {
    lisa_state_t *ls = lisa_st(lisa_hd_cfg(self));
    const char *path = (argc >= 1) ? argv[0].s : NULL;
    if (!ls)
        return val_err("pram: no controller");
    if (!path || !*path)
        return val_err("profile.pram_load: a source path is required");
    if (!lisa_fdc_pram_load(ls->fdc, path))
        return val_err("profile.pram_load: cannot read '%s'", path);
    return val_bool(true);
}

// The documented defaults, declared rather than only written in the doc string
// and re-applied in the body -- without them, naming `valid` or `installed`
// failed with "missing argument 'boot_vol'".
static const value_t pram_def_boot_vol = {.kind = VK_UINT, .u = 1};
static const value_t pram_def_valid = {.kind = VK_BOOL, .width = 1, .b = true};

static const arg_decl_t lisa_hd_pram_init_args[] = {
    {.name = "boot_vol",
     .kind = VK_UINT,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .default_value = &pram_def_boot_vol,
     .doc = "BootVol nibble: 1 = built-in Sony floppy, 2 = parallel-port ProFile (pram.md §4)"},
    {.name = "valid",
     .kind = VK_BOOL,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .default_value = &pram_def_valid,
     .doc = "true = a verifying checksum; false = a fresh battery, so the OS rebuilds the device table "
            "from the boot volume's MDDF snapshot"},
    {.name = "installed",
     .kind = VK_BOOL,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .doc = "true = also pack the LOS 3.1 installer's device table (ProFile as cd_paraport); needed only for a "
            "volume installed onto but not yet cleanly shut down"},
};

static const arg_decl_t lisa_hd_pram_args[] = {
    {.name = "path", .kind = VK_STRING, .presentation_flags = VFLAG_PATH, .doc = "Parameter-memory (PRAM) file path"},
};

static const arg_decl_t lisa_hd_insert_args[] = {
    {.name = "path",
     .kind = VK_STRING,
     .presentation_flags = VFLAG_PATH,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .doc = "Host path of the ProFile image (omit for a blank in-memory disk)"},
    {.name = "writable",
     .kind = VK_BOOL,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .default_value = &lisa_true,
     .doc = "Mount writable"                                                  },
};

// The ProFile bay: unit 0 of the ProFile port, which takes a hard disk.
static DEF_GETTER(lisa_hd_unit) {
    return val_int(0);
}
static DEF_GETTER(lisa_hd_label) {
    char label[64], position[112];
    lisa_bay_names(self, label, sizeof label, position, sizeof position);
    return val_str(label);
}
static DEF_GETTER(lisa_hd_position) {
    char label[64], position[112];
    lisa_bay_names(self, label, sizeof label, position, sizeof position);
    return val_str(position);
}
static DEF_GETTER(lisa_hd_type) {
    return val_str("hd");
}

static const member_t lisa_hd_members[] = {
    {.kind = MK_ATTR,
     .name = "unit",
     .doc = "The unit on the ProFile port: 0",
     .attr = {.type = VK_INT, .get = lisa_hd_unit}},
    {.kind = MK_ATTR,
     .name = "label",
     .doc = "The bay's name on its port, as the configuration has it",
     .attr = {.type = VK_STRING, .get = lisa_hd_label}},
    {.kind = MK_ATTR,
     .name = "position",
     .doc = "The bay's name with its port's (\"ProFile port · External\")",
     .attr = {.type = VK_STRING, .get = lisa_hd_position}},
    {.kind = MK_ATTR,
     .name = "type",
     .doc = "What the bay takes: \"hd\"",
     .attr = {.type = VK_STRING, .get = lisa_hd_type}},
    {.kind = MK_ATTR,
     .name = "present",
     .doc = "True when a ProFile image is attached to the parallel port",
     .attr = {.type = VK_BOOL, .get = lisa_hd_present}},
    {.kind = MK_METHOD,
     .name = "eject",
     .doc = "Flush and disconnect the ProFile (its image goes back to the table, which closes it)",
     .method = {.args = lisa_hd_eject_args, .nargs = 1, .result = VK_NONE, .fn = lisa_hd_eject}},
    {.kind = MK_METHOD,
     .name = "insert",
     .doc = "Insert a ProFile image (omit path for a blank in-memory disk)",
     .method = {.args = lisa_hd_insert_args, .nargs = 2, .result = VK_BOOL, .fn = lisa_hd_insert}},
    {.kind = MK_CHILD,
     .name = "image",
     .doc = "The ProFile's image (present only when one is inserted)",
     .label = "Image",
     .child = {.cls = &image_class, .lookup = lisa_hd_image_lookup}},
    {.kind = MK_METHOD,
     .name = "pram_init",
     .doc = "Seed the parameter memory in the model: BootVol nibble, checksum validity, and optionally the LOS "
            "installer's device table", .method = {.args = lisa_hd_pram_init_args, .nargs = 3, .result = VK_BOOL, .fn = lisa_hd_pram_init}},
    {.kind = MK_METHOD,
     .name = "pram_save",
     .doc = "Save the machine parameter memory (battery-backed NVRAM at $FCC181) to a file",
     .method = {.args = lisa_hd_pram_args, .nargs = 1, .result = VK_BOOL, .fn = lisa_hd_pram_save}},
    {.kind = MK_METHOD,
     .name = "pram_load",
     .doc = "Load the machine parameter memory from a file (call before booting)",
     .method = {.args = lisa_hd_pram_args, .nargs = 1, .result = VK_BOOL, .fn = lisa_hd_pram_load}},
};
// The ProFile's block: which of the machine's images it holds.
static void lisa_hd_life_save(void *self, checkpoint_t *cp) {
    lisa_profile_checkpoint(((lisa_disk_t *)self)->profile, cp);
}
static void lisa_hd_life_load(void *self, checkpoint_t *cp) {
    lisa_profile_load(((lisa_disk_t *)self)->profile, cp);
}
static const object_life_t lisa_hd_life = {.save = lisa_hd_life_save, .load = lisa_hd_life_load};

// Built by the engine (machine_build.h): the ProFile over the machine's image
// list, and its image node.  The board connects its BSY line and its port.
// Named "disk" (not "profile") under the machine node: a child named
// "profile" would be shadowed by the machine class's `profile` *method* (the
// resolver finds members before attached children).
static void *lisa_hd_build_construct(struct object *self, const void *params, config_t *cfg) {
    (void)params;
    lisa_disk_t *hd = calloc(1, sizeof *hd);
    if (!hd)
        return NULL;
    hd->cfg = cfg;
    hd->profile = lisa_profile_init(cfg->scheduler);
    if (!hd->profile) {
        free(hd);
        return NULL;
    }
    scheduler_set_source_object(cfg->scheduler, hd->profile, self); // the ProFile's events are the disk's
    object_set_label(self, "ProFile");
    object_set_order(self, OBJ_ORDER_PROFILE);
    hd->image_node = (image_node_t){.ops = &lisa_hd_image_ops, .dev = hd, .slot = 0};
    hd->node = self;
    image_bay_register(self, &hd->image_node); // machine.disk is a bay
    return hd;
}
static void lisa_hd_build_destroy(void *state, config_t *cfg) {
    (void)cfg;
    lisa_disk_t *hd = state;
    image_bay_unregister(hd->node);
    lisa_profile_delete(hd->profile);
    free(hd);
}
static const object_build_ops_t lisa_hd_build = {.construct = lisa_hd_build_construct,
                                                 .destroy = lisa_hd_build_destroy};

// A command's completion (saved)
static const event_decl_t lisa_hd_events[] = {
    {"complete", true },
    {NULL,       false}
};

static const class_desc_t lisa_hd_class = {.events = lisa_hd_events,
                                           .build = &lisa_hd_build,
                                           .life = &lisa_hd_life,
                                           .name = "lisa_profile",
                                           .role = "disk",
                                           .doc = "The ProFile hard disk on the parallel port, and its PRAM",
                                           .members = lisa_hd_members,
                                           .n_members = sizeof(lisa_hd_members) / sizeof(lisa_hd_members[0])};

// ============================================================
// `power` object — the Lisa's soft power-off switch (on the COPS)
// ============================================================

// Press the soft power-off switch.  The COPS reports it ($80 $FB) and LOS runs
// its orderly shutdown, cleanly unmounting the boot volume (mountinfo :=
// unmounted) — so a `machine.hd.image.export` afterwards yields an image that cold-boots
// without the "startup disk was in use" scavenge prompt.  No-op pre-boot / on a
// machine whose OS isn't listening; harmless either way (the code just queues).
// The switch's state: the COPS it is on, which the COPS's construct names.
typedef struct lisa_power {
    cops_t *cops;
} lisa_power_t;

static DEF_METHOD(lisa_power_off) {
    lisa_power_t *pw = object_data(self);
    cops_soft_power_off(pw->cops);
    return val_none();
}

// The COPS dropped the ON line (cops_power_off, a pulse): the machine is
// off.  The CPU executes nothing more, the run in progress ends, and the page
// hears of it (a `power` state event), as a real Lisa goes dark and silent.
// RAM, parameter memory and media stay as they are, for the next power-on.
static void lisa_power_down(void *ctx, uint32_t word) {
    (void)ctx;
    (void)word;
    // The supply is off (the COPS keeps that, checkpointed): the CPU is held
    // until machine.cops.power.on or machine.restart power-cycles the machine.
    system_power_off();
}

// `state`: "on", or "off" once the OS has switched the supply off.
static DEF_GETTER(lisa_power_state) {
    lisa_power_t *pw = object_data(self);
    return val_str(cops_powered_off(pw->cops) ? "off" : "on");
}

// Press the power switch of a machine that is off: a power cycle, keeping
// RAM's contents out (cold), parameter memory and media in, as on a real Lisa.
static DEF_METHOD(lisa_power_on_method) {
    lisa_power_t *pw = object_data(self);
    if (!cops_powered_off(pw->cops))
        return val_err("power.on: the machine is already on (machine.cops.power.off asks the OS to shut down)");
    system_machine_power_cycle(); // lisa_power_on tells the COPS the supply is back
    return val_none();
}

static const member_t lisa_power_members[] = {
    {.kind = MK_ATTR,
     .name = "state",
     .doc = "\"on\", or \"off\" once the OS has switched the supply off through the COPS",
     .attr = {.type = VK_STRING, .get = lisa_power_state}     },
    {.kind = MK_METHOD,
     .name = "off",
     .doc = "Press the soft power-off switch (COPS $FB); LOS does an orderly shutdown and switches the machine off",
     .method = {.result = VK_NONE, .fn = lisa_power_off}      },
    {.kind = MK_METHOD,
     .name = "on",
     .doc = "Switch a machine that is off on again: a power cycle that keeps parameter memory and media",
     .method = {.result = VK_NONE, .fn = lisa_power_on_method}},
};
// Built by the engine (machine_build.h) under the COPS (machine.cops.power):
// a switch whose state is the COPS it presses, which the COPS's construct
// names (lisa_cops_build_construct).
static void *lisa_power_build_construct(struct object *self, const void *params, config_t *cfg) {
    (void)params;
    (void)cfg;
    object_set_label(self, "Power");
    object_set_order(self, OBJ_ORDER_POWER);
    return calloc(1, sizeof(lisa_power_t));
}
static void lisa_power_build_destroy(void *state, config_t *cfg) {
    (void)cfg;
    free(state);
}
static const object_build_ops_t lisa_power_build = {.construct = lisa_power_build_construct,
                                                    .destroy = lisa_power_build_destroy};

static const class_desc_t lisa_power_class = {.build = &lisa_power_build,
                                              .name = "lisa_power",
                                              .doc = "The Lisa's power switch",
                                              .members = lisa_power_members,
                                              .n_members = 3};

// ============================================================
// Init / Teardown
// ============================================================

static void lisa_vbl_off(void *source, uint64_t data); // defined in the VBL section
static void lisa_vbl_ack(void *source, uint32_t word); // defined in the VBL section

// The board's block: the input latches it acts on -- VIA1 PB7 (CRES/) for
// the ProFile reset's edge, and level 1's three sub-sources (#325), so a
// load needs nothing re-derived.
typedef struct {
    uint8_t via1_pb7, l1_via2, l1_vbl, l1_floppy;
} lisa_board_saved_t;
static void lisa_board_save(void *self, checkpoint_t *cp) {
    lisa_state_t *ls = self;
    lisa_board_saved_t b = {ls->via1_pb7, ls->l1_via2, ls->l1_vbl, ls->l1_floppy};
    system_write_checkpoint_data(cp, &b, sizeof b);
}
static void lisa_board_load(void *self, checkpoint_t *cp) {
    lisa_state_t *ls = self;
    lisa_board_saved_t b = {0};
    system_read_checkpoint_data(cp, &b, sizeof b);
    ls->via1_pb7 = b.via1_pb7 != 0;
    ls->l1_via2 = b.l1_via2 != 0;
    ls->l1_vbl = b.l1_vbl != 0;
    ls->l1_floppy = b.l1_floppy != 0;
}
static const object_life_t lisa_board_life = {.save = lisa_board_save, .load = lisa_board_load};

// The board's own state, and its own events: the end of the retrace window
// and of the parity NMI (machine.board's vbl_off and nmi_off).
static void *lisa_board_build_construct(struct object *self, const void *params, config_t *cfg) {
    (void)self;
    (void)params;
    lisa_state_t *ls = calloc(1, sizeof *ls);
    if (!ls) {
        LOG(0, "Error: out of memory allocating the board state for %s", cfg->machine->name);
        return NULL;
    }
    ls->cfg = cfg;
    ls->ev_vbl_off = scheduler_new_event_type(cfg->scheduler, ls, "vbl_off", &lisa_vbl_off);
    ls->ev_nmi_off = scheduler_new_event_type(cfg->scheduler, ls, "nmi_off", &lisa_nmi_off);
    return ls;
}
static void lisa_board_build_destroy(void *state, config_t *cfg) {
    (void)cfg;
    free(state);
}
static const object_build_ops_t lisa_board_build = {.construct = lisa_board_build_construct,
                                                    .destroy = lisa_board_build_destroy};

// The ends of the NMI and VBL pulses (each saved)
static const event_decl_t lisa_board_events[] = {
    {"nmi_off", true },
    {"vbl_off", true },
    {NULL,      false}
};

static const class_desc_t lisa_board_class = {
    .events = lisa_board_events,
    .build = &lisa_board_build,
    .name = "lisa_board",
    .doc = "The Lisa's board logic: the MMU that decodes every access, and the video",
    .life = &lisa_board_life,
};

// The COPS's block: its response FIFO, clock and command state.  The COPS
// is on standby power, so a power cycle of the machine leaves it running.
static void lisa_cops_life_save(void *self, checkpoint_t *cp) {
    cops_checkpoint((cops_t *)self, cp);
}
static void lisa_cops_life_load(void *self, checkpoint_t *cp) {
    cops_load((cops_t *)self, cp);
}
// Power-on: the supply is on again after a soft power-off.
static void lisa_cops_life_power_on(void *self) {
    cops_t *c = self;
    // The supply is on again (the power cycle tells the page: system.c)
    if (cops_powered_off(c))
        cops_power_restored(c);
}
static const object_life_t lisa_cops_life = {
    .save = lisa_cops_life_save, .load = lisa_cops_life_load, .power_on = lisa_cops_life_power_on};

// Built by the engine (machine_build.h): the COPS with its power switch,
// machine.cops.power.  The board puts it on VIA1 (lisa_setup).
static void lisa_cops_build_children(const void *params, struct object_emit *e) {
    (void)params;
    object_emit_child(e, "power", &lisa_power_class, NULL);
}
static void *lisa_cops_build_construct(struct object *self, const void *params, config_t *cfg) {
    (void)params;
    cops_t *c = cops_init(cfg->scheduler);
    lisa_power_t *pw = machine_built_child(cfg, self, "power");
    if (c && pw)
        pw->cops = c; // the switch is on this COPS
    return c;
}
static void lisa_cops_build_destroy(void *state, config_t *cfg) {
    (void)cfg;
    cops_delete(state);
}
static const object_build_ops_t lisa_cops_build = {
    .children = lisa_cops_build_children, .construct = lisa_cops_build_construct, .destroy = lisa_cops_build_destroy};

// The COPS's CRDY toggle, mouse report and FIFO pump (each saved)
static const event_decl_t lisa_cops_events[] = {
    {"crdy",  true },
    {"mouse", true },
    {"pump",  true },
    {NULL,    false}
};

static const class_desc_t lisa_cops_class = {
    .events = lisa_cops_events,
    .build = &lisa_cops_build,
    .life = &lisa_cops_life,
    .name = "cops",
    .role = "input_controller",
    .role_ops = &cops_input_ops,
    .doc = "The COPS microcontroller: keyboard, mouse, clock and the power switch",
};

// The machine's objects, in the order they are built (machine_build.h): the
// memory map (24-bit, no bus-error watchdog), the 68000, the scheduler at the
// Lisa's 5.09375 MHz, the interrupt router, the two VIAs, the SCC and its
// serial peripherals; then the board with its segment MMU
// (machine.board.mmu), the COPS with its power switch (machine.cops.power),
// the floppy controller (machine.floppy) and the ProFile (machine.disk).
static void lisa_children(const void *params, struct object_emit *e) {
    const machine_build_params_t *p = params;
    const hw_profile_t *m = p->profile;
    const lisa_board_desc_t *board = (const lisa_board_desc_t *)m->board;
    object_emit_child(e, "memory", &memory_class,
                      &(memory_params_t){.address_bits = m->address_bits,
                                         .ram_size = p->ram_kb * 1024u,
                                         .rom_size = m->rom_size,
                                         .bus_err = MEMORY_BUS_ERR_NONE,
                                         .rom = &p->rom});
    // Run at the Lisa's real 5.09375 MHz, not the scheduler's Mac-Plus default
    // (7.8336 MHz): the VIAs' timer clock is CPU/N, so the wrong CPU frequency
    // would skew every VIA-timer-derived rate -- including the ~250 Hz tick
    // MacWorks XL programs into VIA2 T1.  10 cycles per instruction, the real
    // machine's pace: the video fetch owns every other 400 ns memory slot, so
    // every 68000 instruction takes a whole number of 800 ns bus cycles
    // (docs/reference/machines/lisa/video.md §1.5), and the boot ROM's video
    // self-test (VIDCHK) needs the "about 5.6 us per loop" its source states.
    object_emit_child(e, "scheduler", &scheduler_class, &(scheduler_params_t){.frequency = m->freq, .cpi = LISA_CPI});
    // The CPU after the scheduler, which it attaches itself to.  The profile is the source of truth for the CPU model,
    // as it is for the clock: both Lisa profiles declare a 68000.
    object_emit_child(e, "cpu", cpu_class_for(m->cpu_model), &(cpu_params_t){.model = m->cpu_model, .fpu = false});
    object_emit_child(e, "interrupt_router", &irq_router_class, NULL);
    // freq_factor is the board's: 10 = 68000/10 ~ 509 kHz on the Lisa 2/5, 4 =
    // 68000/4 ~ 1.27 MHz on the Macintosh XL's Pepsi board
    // (docs/reference/machines/lisa/lisa.md §10).  Deliberately NOT
    // via_freq_factor_for_clock(): that helper divides by the 783.36 kHz phi2
    // every Macintosh 6522 runs at; the Lisa's VIAs are clocked from the CPU
    // by a board-specific divider, a different quantity.
    // VIA1's PB4 (the floppy controller's FDIR) and PB6 (the COPS's CRDY)
    // come up low: the 6504A drives FDIR, deasserted at reset (it is no
    // pulled-up input -- reading a phantom "floppy interrupt asserted" on a
    // diskless boot would trap the OS's level-1 handler for good, since
    // nothing would ever drive PB4), and the COPS powers up ready (low).
    object_emit_child(e, "via1", &via_class,
                      &(via_params_t){
                          .freq_factor = board->via_freq_factor, .strap_low = {0, 0x50}
    });
    object_emit_child(e, "via2", &via_class, &(via_params_t){.freq_factor = board->via_freq_factor});
    // PCLK is 4 MHz; a 3.6864 MHz oscillator drives channel B's RTxC (the
    // model has one RTxC for both channels; nothing drives RTxCA)
    object_emit_child(e, "serial", &scc_class, &(scc_params_t){.pclk_hz = 4000000, .rtxc_hz = 3686400});
    machine_serial_children(e);
    // The board's logic, and on it the segment MMU that decodes every access
    object_emit_child(e, "board", &lisa_board_class, NULL);
    object_emit_child_at(e, "board", "mmu", &lisa_mmu_class, &(lisa_mmu_params_t){.ram_high = board->ram_high});
    // ...and the video it fetches out of main RAM
    object_emit_child_at(
        e, "board", "display", &lisa_video_class,
        &(lisa_video_params_t){
            .width = board->screen_w, .height = board->screen_h, .par_w = board->par_w, .par_h = board->par_h});
    // The COPS keyboard/mouse/clock/power microcontroller, with its power switch
    object_emit_child(e, "cops", &lisa_cops_class, NULL);
    // The speaker behind VIA1's shift register (machine.sound)
    object_emit_with(e, "sound", sound_class_named(NULL), &lisa_speaker_build, 0, NULL);
    // Expose the Sony drive so disks can be inserted/ejected at runtime
    // (floppy.drive[0].insert / .eject), e.g. swapping the MacWorks loader
    // disk for its system disk.
    const storage_bus_decl_t *boot = mac_seed_startup_bus(p->profile, p->desc, NULL);
    object_emit_child(
        e, "floppy", &lisa_fd_class,
        &(lisa_fd_params_t){.diskrom = board->fdc_diskrom, .boot_profile = boot && boot->kind == STORAGE_KIND_PROFILE});
    // The ProFile parallel hard disk
    object_emit_child(e, "disk", &lisa_hd_class, NULL);
}

// The board, once every chip is built: its typed pointers to them and the
// MMU's I/O decode of each; the first step of the root's connect.  The family
// keeps no state of its own.
static void lisa_setup(struct object *self, config_t *cfg) {
    const lisa_board_desc_t *board = lisa_board_of(cfg);
    lisa_state_t *ls = machine_built_child(cfg, self, "board");
    ls->via1 = machine_built_child(cfg, self, "via1");
    ls->via2 = machine_built_child(cfg, self, "via2");
    ls->scc = machine_built_child(cfg, self, "serial");
    ls->mmu = machine_built_child(cfg, self, "mmu"); // machine.board.mmu
    ls->video = machine_built_child(cfg, self, "display"); // machine.board.display
    ls->cops = machine_built_child(cfg, self, "cops");
    lisa_floppy_t *fd = machine_built_child(cfg, self, "floppy");
    lisa_disk_t *hd = machine_built_child(cfg, self, "disk");
    ls->fdc = fd->fdc;
    ls->profile = hd->profile;
    // The 68000's E is CPU/10 whatever the board; only boards with E-clocked
    // VIAs charge the synchronous-cycle stall against it (via_esync).
    scheduler_set_esync_divider(cfg->scheduler, LISA_E_DIVIDER);

    // Register each VIA at its Lisa physical I/O base through the stride
    // adapter.  16 registers: VIA1 spans 16*2=32 bytes from $DD81, VIA2 uses an
    // 8-byte register stride.  The canonical VIA2 base is $D901 (docs/reference/machines/lisa/lisa.md
    // §10.2, the boot ROM VIA2BASE), but the chip-select ignores address bit 8,
    // so the whole range $D800–$D9FF decodes to VIA2 (register = (addr>>3)&15).
    // The boot ROM and the OS clock use the $D9xx alias, but the LisaOS parallel
    // hard-disk driver (SYSTEM.CD_PROFILE, PROF_INIT) addresses its VIA2 registers
    // off base $D801 (IER at $D871) — so the device must be decoded over the full
    // $D800–$D9FF window or the driver's accesses are silently dropped and the
    // ProFile is never detected.  The &15 register decode makes the two aliases
    // identical, so widening the window leaves the existing $D9xx accesses
    // unchanged.
    ls->via1_rows[0] = (board_io_range_t){.base = 0,
                                          .end = 16 * 2,
                                          .device = BOARD_DEV_VIA1,
                                          .xform = BOARD_IO_REG,
                                          .debug_name = "via1",
                                          .esync = board->via_esync,
                                          .reg_shift = 1,
                                          .reg_mask = 15};
    ls->via2_rows[0] = (board_io_range_t){.base = 0,
                                          .end = board->via2_len,
                                          .device = BOARD_DEV_VIA2,
                                          .xform = BOARD_IO_REG,
                                          .debug_name = "via2",
                                          .esync = board->via_esync,
                                          .reg_shift = 3,
                                          .reg_mask = 15};
    ls->via1_map = (board_io_row_dev_t){
        .rows = ls->via1_rows, .mirror = ~0u, .port = &lisa_via1_port, .chip = ls, .unmapped_read = 0xFF};
    ls->via2_map = (board_io_row_dev_t){
        .rows = ls->via2_rows, .mirror = ~0u, .port = &via_reg_port, .chip = ls->via2, .unmapped_read = 0xFF};
    lisa_mmu_map_io(ls->mmu, 0xDD81, 16 * 2, &board_io_row_iface, &ls->via1_map);
    lisa_mmu_map_io(ls->mmu, board->via2_base, board->via2_len, &board_io_row_iface, &ls->via2_map);

    // COPS keyboard/mouse/clock/power microcontroller on VIA1 port A: its
    // connections are the board's connect's (lisa_connect); its power-on
    // starts CRDY ready and toggling.

    // Intelligent floppy controller: 6504 + 1 KB shared RAM on the ODD bus
    // bytes of physical $00C000-$00C7FF (docs/reference/machines/lisa/lisa.md §13).  Mapped from the
    // even base $00C000 so word/long accesses at the even base (used by Xenix's
    // boot loader) reach the controller; the iface models the odd-byte RAM.
    // FDIR completion is signalled on VIA1 PB4 (connected in lisa_connect),
    // whose power-on level is VIA1's parameter (lisa_children).
    lisa_mmu_map_io(ls->mmu, 0xC000, 0x800, &lisa_fdc_iface, ls->fdc);
    // The disk-controller ROM id ($FCC031 = adr_ioboard), the I/O-board model
    // the boot ROM (SETTYPE/SYSTYPE) and LisaOS (SOURCE-STARTUP) detect, is
    // the controller's parameter (lisa_fd_params_t).  LisaOS reads it as a
    // SIGNED byte: >=0 (bit7 clear) ⇒ iob_lisa (Lisa 1, Twiggy) ⇒ it installs
    // the TWIGGY floppy driver — fatal on our Sony hardware.  A Lisa 2/5 (old
    // "Lisa Lite" board + Sony + external ProFile) reports $A0..$BF ⇒
    // iob_sony ⇒ the SONY driver (and boot-ROM SYSTYPE 1).  Left at 0 LisaOS
    // mis-drives the floppy as a Twiggy and never completes boot.  The
    // Macintosh XL path (MacWorks XL, iob_pepsi) keeps its empirically-correct
    // 0: its loader-disk eject sequence only matches with SYSTYPE 0 (revisit
    // when MacWorks's own machine-id handling is investigated).

    // ProFile parallel hard disk on VIA2: control lines from port B, data
    // over port A as a strobed port, BSY back to PB1/CA1 (connected in
    // lisa_connect).  With no disk yet OCD/ and BSY are high, VIA2's idle
    // levels (a restore's are in VIA2's block, loaded after the build).

    // Z8530 SCC (reused as-is).  Its chip select is the whole Serial Ports
    // Control block, physical $00D000-$00D3FF (Lisa Hardware Manual 1983,
    // Fig. 2-5), and only A1 (A/B) and A2 (D/C) reach the chip, so every
    // 8-byte mirror is the same four registers: the boot ROM uses
    // $00D241/43/45/47, the OS's RS-232 driver $00D201/03/05/07
    // (docs/reference/machines/lisa/lisa.md §15).  Its clocks are its
    // parameters (lisa_children).  Autovectored at IPL 6.
    ls->scc_decode = (board_io_row_dev_t){.rows = lisa_scc_rows,
                                          .mirror = ~0u,
                                          .port = &scc_reg_port,
                                          .chip = ls->scc,
                                          .unmapped_read = 0xFF,
                                          .wide_open_bus = true};
    lisa_mmu_map_io(ls->mmu, 0xD000, 0x400, &board_io_row_iface, &ls->scc_decode);

    // Serial A's handshake: the OS's RS-232 driver holds port A output
    // until DSR, which the Lisa wires to the SCC's /SYNC input and reads as
    // RR0 bit 4 set (source-rs232: xmtrr0 := $10 for channel 0).  A device
    // on the cable -- `machine.scc.a.output` set to a host file -- raises
    // it; with nothing attached the driver reports the printer not ready.
    // Port B (AppleBus, and the boot ROM's loopback self-test) is left as
    // it was.  The wiring is the serial connect's (machine_serial_connect).
    // The AppleTalk cable on Serial B, the port built for AppleBus: RS-422
    // drivers, and the 3.6864 MHz RTxC whose x1 clock with TC = 6 is
    // 230.4 kbit/s.  The SCC hands channel B's SDLC frames to the network.
    // The Lisa has no parameter memory to seed AppleTalk's on/off state
    // into, so the profile has no AppleTalk option: the cable is always in.

    // The video scans from where the MMU's latch points
    ls->video->mmu = ls->mmu;
    lisa_video_refresh(ls->video);

    cfg->debugger = debug_init();
}

// The wiring among the core's devices: the VIAs' and the SCC's interrupts and
// the VIAs' ports, the AppleTalk cable and the ImageWriter on the SCC, the
// cold-boot IRQ state.
static void lisa_vbl(void *rx, uint32_t word);

static void lisa_connect(struct object *self, config_t *cfg) {
    lisa_setup(self, cfg); // the family root keeps no state of its own
    lisa_state_t *ls = machine_built_child(cfg, self, "board");
    // Every VIA pin is pulled up: an undriven pin reads high.
    ls->speaker = machine_built_child(cfg, self, "sound");
    port8_connect(via_port(ls->via1, 1), lisa_via1_pb, ls, 0xFF);
    pulse_connect(via_sr_out(ls->via1), lisa_via_shift_out, ls);
    // The speaker's CVSD, clocked off CB1 with the bits on CB2 (SR mode 4)
    pulse_connect(via_sr_cb2(ls->via1), lisa_spk_bit, ls->speaker);
    line_connect(via_irq(ls->via1), lisa_via1_irq, ls, NULL);
    // Port B's lines to the ProFile are open-collector and pulled up: an
    // undriven pin reads high (CMD/ is asserted only when driven low).
    port8_connect(via_port(ls->via2, 1), lisa_via2_pb, ls, 0xFF);
    pulse_connect(via_sr_out(ls->via2), lisa_via_shift_out, ls);
    line_connect(via_irq(ls->via2), lisa_via2_irq, ls, NULL);
    line_connect(scc_irq(ls->scc), lisa_scc_irq, ls, NULL);
    // The MMU's parity NMI (PARTST) on level 7; its Status-Register read
    // acks the latched VBL
    line_connect(lisa_mmu_nmi(ls->mmu), lisa_parity_nmi, ls, NULL);
    pulse_connect(lisa_mmu_vbl_ack(ls->mmu), lisa_vbl_ack, ls);

    // The COPS on VIA1: CRDY on PB6 (sampled by the board's VIA1 decode,
    // lisa_via1_port), the response bytes on port A with CA1, and the command
    // jam -- a written pulse, not a level: the COPS latches a command on
    // every write that drives port A whole, the same byte twice included.
    // The OS switching the supply off powers the machine down; the
    // programmed NMI key raises the level-7 NMI.
    *cops_host(ls->cops) = (cops_host_t){.ops = &lisa_cops_host, .peer = ls->via1};
    port8_connect_written(via_port(ls->via1, 0), cops_via_written, ls->cops);
    pulse_connect(cops_power_off(ls->cops), lisa_power_down, ls);
    pulse_connect(cops_nmi(ls->cops), lisa_cops_nmi, ls);
    // The floppy controller's FDIR: VIA1 PB4 and the level-1 interrupt
    line_connect(lisa_fdc_fdir(ls->fdc), lisa_fdir_in, ls, NULL);
    // The ProFile on VIA2: port A its strobed data port, BSY back to PB1/CA1
    *via_strobed_port(ls->via2) = (via_strobed_port_t){.ops = &lisa_profile_port, .peer = ls};
    line_connect(lisa_profile_bsy(ls->profile), lisa_profile_bsy_in, ls, NULL);
    // The SCC hands channel B's SDLC frames to the network.  The Lisa has no
    // parameter memory to seed AppleTalk's on/off state into, so the profile
    // has no AppleTalk option: the cable is always in.
    machine_serial_connect(cfg, self, ls->scc, true);
    pulse_connect(scheduler_frame(cfg->scheduler), lisa_vbl, ls); // the frame tick
    machine_irq_cold_reset(cfg);
}

static const object_build_ops_t lisa_family = {.children = lisa_children, .connect = lisa_connect};

// ============================================================
// Checkpoint
// ============================================================

// ============================================================
// VBL
// ============================================================

// Pulse the Status Register vertical-retrace bit each frame so the ROM video
// test and the OS VBL handler observe a retrace.
// End of the vertical-retrace window: clear the Status Register VBL bit.
static void lisa_vbl_off(void *source, uint64_t data) {
    (void)data;
    lisa_state_t *ls = source;
    lisa_mmu_set_vbl_active(ls->mmu, false);
    // Retrace window ended: drop the VBL contribution to level 1.
    ls->l1_vbl = false;
    lisa_update_l1(ls);
}

// ~90 µs retrace window (docs/reference/machines/lisa/lisa.md §8) at 5.09375 MHz ≈ 458 cycles.  Holding
// the Status Register VBL bit this long lets the ROM's video self-test (VIDTST)
// observe the low→high retrace edge instead of timing out (boot error 42).
#define LISA_VBL_HOLD_CYCLES 458

// The OS's IPL-1 handler reads the Status Register to identify the VBL; that read
// is the VBL acknowledge.  Clear the latched VBL IRQ (the real hardware's edge-fired
// autovector is taken once per retrace).
static void lisa_vbl_ack(void *source, uint32_t word) {
    (void)word;
    lisa_state_t *ls = source;
    if (ls->l1_vbl) {
        ls->l1_vbl = false;
        lisa_update_l1(ls);
    }
}

// The frame tick (scheduler_frame), connected to the board.
static void lisa_vbl(void *rx, uint32_t word) {
    (void)word;
    lisa_state_t *ls = rx;
    // VBL is an IPL-1 interrupt source (docs/reference/machines/lisa/lisa.md §8) gated by the VTMSK
    // latch ($E01A on / $E018 off).  Real hardware FIREs the video
    // IRQ at the retrace edge and LATCHes it until the CPU services it, so a
    // kernel that is interrupt-masked through the retrace window still sees the
    // VBL on unmask.  We model that by holding the IRQ asserted (and forcing the
    // Status Register retrace bit via vbl_active) until the OS reads the Status
    // Register (lisa_vbl_ack).  The old fixed 458-cycle pulse dropped the VBL
    // whenever the kernel was masked through it — which left a freshly
    // dispatched user process to run its installer-segment trampoline before the
    // VBL-driven segment load, faulting on the not-yet-resident segment.
    if (lisa_mmu_vbl_enabled(ls->mmu)) {
        lisa_mmu_set_vbl_active(ls->mmu, true);
        ls->l1_vbl = true;
        lisa_update_l1(ls);
    }
    lisa_video_refresh(ls->video);
}

// ============================================================
// Machine descriptor
// ============================================================

// The memory boards' combinations: one 512 KB board, two, a 1 MB board over
// a 512 KB one, two 1 MB boards; the ROM's MAXADR ceiling is 2 MB.
static const uint32_t lisa_ram_options_kb[] = {512, 1024, 1536, 2048, 0};

// One Sony 3.5" mechanism on the 6504A intelligent controller.  Lisa 1's
// Twiggy drives are out of scope.
//
// FLOPPY_800K, not FLOPPY_400K: `kind` names the HIGHEST format the drive
// serves and readers derive the rest (machine_profile.h), and this one serves
// both.  lisa_fdc_insert sizes the media itself -- num_sides = 2 above
// 500000 bytes -- and reports the geometry the boot loader reads from the
// controller's disk-type byte, which has an encoding for each: docs/internals/machines/
// lisa/lisa.md 13.2 records $FCC015 as "bit 0 set = Sony 400 KB single-sided
// (800 blocks); bit 0 clear = Sony 800 KB double-sided (1600 blocks)".  So
// 800 KB media is something the machine's own firmware protocol contemplates,
// not something the model invented.
//
// Untested, though: every Lisa image in the tree is 400 KB, so the two-sided
// branch has never run under a test.  Declaring 400K was the stronger claim
// to have wrong -- it understated a drive the model demonstrably serves.
static const floppy_slot_t lisa_floppy_slots[] = {
    {.label = "Internal floppy drive", .kind = FLOPPY_800K},
    {0},
};

// The Lisa hard disk is parallel-port ProFile/Widget, NOT SCSI: one unit on
// the parallel port, the device lisa_profile.c models.  On the Lisa 2 it is
// the external ProFile; the Macintosh XL carries its disk inside.
static const storage_bay_decl_t macxl_profile_bay[] = {
    {.unit = 0, .label = "Internal hard disk bay"},
    {0},
};

#define LISA_PROFILE_PORT(bays_, external_)                                                                            \
    {.path = "machine.disk",                                                                                           \
     .label = "ProFile port",                                                                                          \
     .kind = STORAGE_KIND_PROFILE,                                                                                     \
     .units = 0x1u,                                                                                                    \
     .external_connector = (external_),                                                                                \
     .bays = (bays_),                                                                                                  \
     .accepts = STORAGE_DEV_HD,                                                                                        \
     .startup_ok = true}

static const storage_bus_decl_t lisa_storage[] = {
    LISA_PROFILE_PORT(NULL, true),
    {0},
};

static const storage_bus_decl_t macxl_storage[] = {
    LISA_PROFILE_PORT(macxl_profile_bay, false),
    {0},
};

static const storage_device_decl_t lisa_default_storage[] = {
    {.bus = 0, .unit = 0, .type = STORAGE_DEV_HD},
    {0},
};

// The built-in 12" screen: one monitor, nothing to choose.
static bool lisa_monitor_at(size_t i, const char **id, const char **monitor) {
    if (i != 0)
        return false;
    *id = *monitor = "lisa_12in";
    return true;
}

static const builtin_video_desc_t lisa_builtin_video = {
    .detail = "frame buffer in main RAM",
    .monitor_at = lisa_monitor_at,
    .default_monitor = "lisa_12in",
};

const hw_profile_t machine_lisa = {
    .name = "Lisa 2",
    .id = "lisa",
    .menu_family = "Lisa",
    .menu_order = 1,

    // 68000 at 5.09375 MHz (20.375 MHz crystal / 4).
    .cpu_model = 68000,
    .freq = 5093750,
    .mmu_kind = MMU_LISA_SEGMENT,

    .address_bits = 24,
    .ram_default = 0x100000, // 1 MB
    .ram_max = 0x200000, // 2 MB
    .rom_size = 0x004000, // 16 KB interleaved boot ROM

    .ram_options = lisa_ram_options_kb,
    .floppy_slots = lisa_floppy_slots,
    .storage = lisa_storage,
    .default_storage = lisa_default_storage,
    .builtin_video = &lisa_builtin_video,

    .realtime_default = true, // the page starts it at Real, not Faster

    .board = &lisa_board,
    .family = &lisa_family,
};

// Macintosh XL: the same Lisa 2 hardware sold with the "3A" boot ROM and the
// screen-mod (square-pixel) kit, running MacWorks XL.  The chip models are
// the Lisa 2's; the board differs (macxl_board): the kit's 608×431
// square-pixel raster, the VIA2 decode, the floppy controller's ROM id and
// the VIA timing.  See docs/reference/machines/lisa/lisa.md §1.1.
const hw_profile_t machine_macxl = {
    .name = "Macintosh XL",
    .id = "macxl",
    .menu_family = "Lisa",
    .menu_order = 2,

    .cpu_model = 68000,
    .freq = 5093750,
    .mmu_kind = MMU_LISA_SEGMENT,

    .address_bits = 24,
    .ram_default = 0x100000, // 1 MB
    .ram_max = 0x200000, // 2 MB
    .rom_size = 0x004000, // 16 KB interleaved "3A" boot ROM

    .ram_options = lisa_ram_options_kb,
    .floppy_slots = lisa_floppy_slots,
    .storage = macxl_storage,
    .default_storage = lisa_default_storage,
    .builtin_video = &lisa_builtin_video,

    .realtime_default = true, // the page starts it at Real, as the Lisa 2

    .board = &macxl_board,
    .family = &lisa_family,
};
