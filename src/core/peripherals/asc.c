// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// asc.c
// Implements the Apple Sound Chip (ASC), the FIFO-only sound block of the
// integrated chipsets, and the Enhanced ASC (EASC) of the Quadra 700/900/950.
//
// The ASC provides two audio modes:
//   - FIFO mode (mode 1): dual-channel 8-bit PCM playback with interrupt-driven
//     buffer refill via VIA2 CB1.
//   - Wavetable mode (mode 2): four-voice synthesis using 9.15 fixed-point phase
//     accumulators into 512-byte waveform tables stored in internal SRAM.
//
// The SE/30 and the Mac II family use the original discrete ASC (344S0053,
// VERSION = $00).  The EASC (343S1036, VERSION = $B0) keeps the ASC's FIFO
// programming model, drops wavetable mode, and adds a fixed 44.1 kHz output
// with per-channel sample-rate conversion, CD-XA decompression, scale
// factors, level-sensitive interrupts and a record mode (the EASC section).
// Registers are byte-accessible at offsets 0x800+ from the ASC base address.
// The internal SRAM occupies offsets 0x000-0x7FF (2048 bytes).
//
// SRAM layout by mode:
//   FIFO mode:      0x000-0x3FF = FIFO A (left), 0x400-0x7FF = FIFO B (right)
//   Wavetable mode: 0x000-0x1FF = voice 0, 0x200-0x3FF = voice 1,
//                   0x400-0x5FF = voice 2, 0x600-0x7FF = voice 3

// ============================================================================
// Includes
// ============================================================================

#include "asc.h"
#include "audio_out.h"
#include "checkpoint.h"
#include "log.h"
#include "machine_profile.h" // machine_object()
#include "object.h"
#include "sound_surface.h"
#include "system.h"
#include "value.h"

// Forward declaration — the `machine.sound` class descriptor lives with the
// object-model section near the bottom of the file; asc_init references it.
static const class_desc_t asc_detail_class;

#include <assert.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

// ============================================================================
// Constants and Macros
// ============================================================================

LOG_CLASS(asc, .role = "sound");

// Total internal SRAM size (2 KB = four 512-byte banks)
#define ASC_RAM_SIZE 2048

// FIFO depth per channel (two 1024-byte circular buffers)
#define FIFO_SIZE 1024

// FIFO pointer wrap mask
#define FIFO_MASK (FIFO_SIZE - 1)

// FIFO half-empty threshold: IRQ latches when count crosses below this going down
#define FIFO_HALF_THRESHOLD 512

// Channel base offsets within SRAM (FIFO A = first 1 KB, FIFO B = second 1 KB)
#define CH_A_BASE 0x000
#define CH_B_BASE 0x400

// Wavetable voice count and table size per voice
#define WAVE_VOICE_COUNT 4
#define WAVE_TABLE_SIZE  512

// Wavetable index mask (9-bit integer portion of 9.15 fixed-point phase)
#define WAVE_INDEX_MASK 0x1FF

// 24-bit phase accumulator mask (9.15 fixed-point)
#define PHASE_MASK 0x00FFFFFF

// Register offsets from ASC base address
#define REG_VERSION      0x800
#define REG_MODE         0x801
#define REG_CONTROL      0x802
#define REG_FIFO_CONTROL 0x803
#define REG_FIFO_IRQ     0x804
#define REG_WAVE_CONTROL 0x805
#define REG_VOLUME       0x806
#define REG_CLOCK_RATE   0x807
#define REG_PLAY_REC_A   0x80A
#define REG_PLAY_REC_B   0x80B
#define REG_TEST         0x80F

// Wavetable phase/increment registers: 4 bytes each, 4 voices
// Phase 0 at 0x810, Incr 0 at 0x814, Phase 1 at 0x818, etc.
#define REG_WAVE_BASE 0x810

// FIFO IRQ status bit positions
#define FIFO_IRQ_A_HALF 0x01 // channel A half-empty (drained below 512 bytes)
#define FIFO_IRQ_A_FULL 0x02 // channel A full / overflow
#define FIFO_IRQ_B_HALF 0x04 // channel B half-empty (drained below 512 bytes)
#define FIFO_IRQ_B_FULL 0x08 // channel B full / overflow

// ASC operating modes
#define MODE_OFF       0
#define MODE_FIFO      1
#define MODE_WAVETABLE 2

// A sample rate as the chip's clock divides it, num / den Hz exactly, and the
// whole-hertz figure the host stream and a WAV header carry.
typedef struct asc_rate {
    uint32_t num, den;
    uint32_t hz;
} asc_rate_t;

// ascClockRate (0x807) → sample rate.  0 = C16M (15.6672 MHz) / 704 =
// 22,254.545 Hz (the spec labels it "22,257"), 2 = 22,050 Hz, 3 = 44,100 Hz;
// 1 is not a documented setting and falls back to the default rate.
static const asc_rate_t asc_rates[4] = {
    {15667200u, 704u, 22255u},
    {15667200u, 704u, 22255u},
    {22050u,    1u,   22050u},
    {44100u,    1u,   44100u},
};

// The EASC's output rate: its 22.5792 MHz crystal / 512, whatever the clock
// rate register says (it reads 3, hardwired).
static const asc_rate_t easc_rate = {44100u, 1u, 44100u};

// The drain event's period is frequency * den / num CPU cycles, which is not
// an integer: each event waits the integer part, and the remainder
// accumulates in period_frac (in 1/num cycles) to add one cycle whenever it
// reaches a whole one, so the mean period is exact.  Each event is dated from
// the cycle the previous one was due at (scheduler_event_deadline), not from
// when the sprint that reached it ended, so neither the sprint's overshoot
// nor a per-hop ns-to-cycles floor adds to the period (CORE-005).

// While the chip runs with nothing to play -- both FIFOs empty and no
// half-empty latch armed -- every sample repeats the last one and no status
// changes.  The producer then runs one event per push batch instead of one
// per sample (asc_next_delay); a guest access inside such a batch first
// produces the samples whose times have passed (asc_catch_up), so what is
// pushed, and when, is what one event per sample would give.

// === EASC ===

// The EASC's FIFO control space ($F00-$F3F): two blocks of ten registers,
// channel A at $F00 and channel B at $F20, and each channel's CD-XA filter
// coefficients at $F10 / $F30.
#define EASC_REG_BASE  0xF00
#define EASC_CH_STRIDE 0x20
#define EASC_WP_HI     0x00 // write pointer, high byte
#define EASC_WP_LO     0x01
#define EASC_RP_HI     0x02 // read pointer, high byte
#define EASC_RP_LO     0x03
#define EASC_INCR_HI   0x04 // SRC time increment (ISR/OSR, 0.16), high byte first
#define EASC_INCR_LO   0x05
#define EASC_SCALE_L   0x06 // left scale factor (1.7 fixed point)
#define EASC_SCALE_R   0x07 // right scale factor
#define EASC_FIFO_CTL  0x08 // bit 7 SRC enable, bits 1-0 CD-XA mode
#define EASC_INT_CTL   0x09 // bit 0 masks the half-full interrupt
#define EASC_CDXA_BASE 0x10 // K1[0], K0[0], ... K1[3], K0[3]

#define EASC_VERSION  0xB0 // version high nibble $B: "Batman"
#define EASC_FIFO_SRC 0x80 // FIFO control: sample-rate conversion
#define EASC_FIFO_DC  0x03 // FIFO control: CD-XA 2:1 (1), 4:1 (2), 8:1 (3)
#define EASC_INT_MASK 0x01 // interrupt control: half-full interrupt masked
#define EASC_PR_REC   0x01 // channel A play/record: record
#define EASC_PR_22K   0x02 // channel A play/record: 22 kHz (else 11 kHz) sampling

// The SRC: a 12-point convolution about a Blackman-windowed sinc (6 lobes
// each side), output halfway between taps 5 and 6 of the history at phase
// 0.  Coefficients in Q14 at 64 phases, each row summing to 1.0, linearly
// interpolated between phases.
#define EASC_SRC_TAPS   12
#define EASC_SRC_PHASES 64

// Record mode samples the ADC every 1,015 crystal clocks at 22 kHz (2,030
// at 11 kHz); an output sample period is 512 of them.
#define EASC_CLKS_PER_OUT 512
#define EASC_REC_22K_CLKS 1015
#define EASC_REC_11K_CLKS 2030

// One EASC channel's FIFO block and its sample engine (checkpointed).
typedef struct easc_chan {
    uint16_t time_incr; // $Fx4/$Fx5: input/output rate as a 0.16 fraction
    uint8_t scale_l, scale_r; // $Fx6/$Fx7: 1.7 fixed point (0x80 = 1.0)
    uint8_t fifo_ctl; // $Fx8
    uint8_t int_ctl; // $Fx9
    uint8_t cdxa_k[8]; // $Fx0-$Fx7 of the coefficient block: K1[f], K0[f] pairs
    uint32_t src_phase; // position past history[5], in 1/65536 input samples
    int16_t history[EASC_SRC_TAPS]; // the SRC's input samples, oldest first
    int16_t last; // the last computed value: held while the FIFO is empty
    // CD-XA decoder: the block's parameter byte, the data byte being
    // unpacked, how many of its samples remain, the block's samples left
    // (0: a parameter byte comes next), and the predictor's two last outputs
    uint8_t xa_param, xa_byte, xa_in_byte, xa_left;
    int16_t xa_s1, xa_s2;
} easc_chan_t;

// ============================================================================
// Type Definitions (Private)
// ============================================================================

// Apple Sound Chip state; plain data first for checkpointing
struct asc {
    // === Plain data (checkpointed via memcpy up to the 'scheduler' field) ===

    // Internal SRAM (2 KB): holds FIFO data or wavetable waveforms
    uint8_t ram[ASC_RAM_SIZE];

    // Control registers
    uint8_t version; // 0x800: read-only chip type ($00 = original ASC)
    uint8_t mode; // 0x801: 0=off, 1=FIFO, 2=wavetable
    uint8_t control; // 0x802: bit 1=stereo, bit 0=PWM select
    uint8_t fifo_control; // 0x803: bit 7=FIFO clear strobe
    uint8_t fifo_irq_status; // 0x804: per-channel half/full flags (read-clears)
    uint8_t wave_control; // 0x805: voice enable bits (bits 0-3)
    uint8_t volume; // 0x806: bits 5-7 = 3-bit digital volume level
    uint8_t clock_rate; // 0x807: sample rate select
    uint32_t period_frac; // drain-period remainder accumulator, in 1/num cycles (asc_schedule_fifo_drain)
    uint8_t play_rec_a; // 0x80A: channel A play/record mode
    uint8_t play_rec_b; // 0x80B: channel B play/record mode
    uint8_t test_reg; // 0x80F: hardware test register

    // Wavetable phase accumulators and frequency increments (4 voices)
    uint32_t wave_phase[WAVE_VOICE_COUNT]; // 9.15 fixed-point current phase
    uint32_t wave_incr[WAVE_VOICE_COUNT]; // 9.15 fixed-point increment per sample

    // FIFO read/write pointers and fill counts (0=channel A, 1=channel B)
    uint16_t fifo_wptr[2]; // write position within channel's 1024-byte FIFO
    uint16_t fifo_rptr[2]; // read position within channel's 1024-byte FIFO
    uint16_t fifo_count[2]; // number of bytes currently in each FIFO

    // Tracks whether each channel was previously above the half-empty threshold,
    // so the IRQ only fires on the downward crossing (latch-on-transition)
    bool fifo_above_half[2];

    // Interrupt output state (true = asserted; the board maps the polarity)
    bool irq_active;

    // Last byte the DAC consumed per channel — the real chip repeats it on
    // FIFO underflow (hold-last-byte), which doubles as underrun concealment
    uint8_t fifo_last[2];

    // An idle batch in flight (see the top of the file): the samples its one
    // event covers (0: one event per sample), the remainder accumulator and
    // the cycle it was scheduled from
    uint8_t idle_frames;
    // Frames produced since the last tail flush, modulo AUDIO_PUSH_BATCH: the
    // push batch's fill as the guest's own timeline has it.  The host batch
    // (`out`) is not checkpointed, so a restored chip's batch starts empty;
    // the idle batch's length counts from this instead, so the producer's
    // events do not depend on when the host last pushed.
    uint8_t batch_pos;
    uint32_t idle_frac0;
    uint64_t idle_start; // the CPU cycle the batch's periods count from

    // The EASC's channels and its record clock (crystal clocks toward the
    // next ADC sample); unused on the other variants
    easc_chan_t easc_ch[2];
    uint16_t rec_clks;

    // === Pointers / transient state last (not checkpointed) ===
    scheduler_t *scheduler;
    sched_event_t ev_fifo_drain; // its event types (scheduler handles)

    // The interrupt output (asc_irq: a computed line, irq_active), active
    // high: the chip model stays chipset-agnostic.  GLUE machines connect it
    // to VIA2 CB1 (active low); RBV machines to RvIFR bit 4; OSS to its own
    // mask model.
    line_t irq;

    // Board speaker mix (re-set by the machine after every asc_init)
    asc_mix_t mix;

    // A FIFO-only sound block (asc_set_fifo_only): no wavetable, no "off"
    // state -- the FIFOs always drain at the sample rate.  A board fact.
    bool fifo_only;

    // The Enhanced ASC (asc_set_easc).  A board fact.
    bool easc;

    // Producer push batch and its meter (audio_out.h).  The drain event
    // stays per-sample in emulated time (FIFO pops and IRQ threshold checks
    // are sample-exact, as the ROM POST requires); only the pushes across
    // the platform boundary are batched.
    audio_batch_t out;

    struct object *object; // `machine.sound` node; NULL when not attached
};

// ============================================================================
// Forward Declarations
// ============================================================================

static void asc_write_byte(void *device, uint32_t addr, uint8_t data);
static void asc_fifo_drain_callback(void *source, uint64_t data);
static void asc_schedule_fifo_drain(asc_t *asc, bool from_deadline);
static void asc_cancel_fifo_drain(asc_t *asc);

// ============================================================================
// Static Helpers
// ============================================================================

static bool easc_irq_wanted(const asc_t *asc);

// The interrupt output.  The discrete ASC asserts it while a latched status
// bit is set (latch-on-transition).  A FIFO-only block (V8) drives it from
// the FIFO levels as well: while either FIFO holds fewer than 512 bytes in
// FIFO mode, matching the level status its FIFO_IRQ register reports --
// the Sound Manager on those machines starts a sound by waiting for that
// interrupt on a FIFO that was never filled past half.  The EASC's is
// level-sensitive and maskable per channel (easc_irq_wanted).
static void asc_update_irq(asc_t *asc) {
    bool should_assert = (asc->fifo_irq_status != 0);
    if (asc->fifo_only && asc->mode == MODE_FIFO &&
        (asc->fifo_count[0] < FIFO_HALF_THRESHOLD || asc->fifo_count[1] < FIFO_HALF_THRESHOLD))
        should_assert = true;
    if (asc->easc)
        should_assert = easc_irq_wanted(asc);
    if (should_assert == asc->irq_active)
        return; // no change
    asc->irq_active = should_assert;
    line_notify(&asc->irq);
}

static bool irq_level(void *drv) {
    return ((asc_t *)drv)->irq_active;
}

// Latch FIFO interrupt status bits: only bits not already set count as a
// change, and only a change re-evaluates the IRQ output.  The single place
// FIFO events latch status (the overflow path in fifo_push and the half-empty
// transition in fifo_check_irq); guest reads clear it and guest writes set it
// directly.
static void fifo_irq_latch(asc_t *asc, uint8_t bits) {
    uint8_t rising = bits & (uint8_t)~asc->fifo_irq_status;
    if (!rising)
        return;
    asc->fifo_irq_status |= rising;
    asc_update_irq(asc);
}

// Resets both FIFO channels to empty state (triggered by fifo_control bit 7 toggle)
static void fifo_clear(asc_t *asc) {
    LOG_OBJ(asc->object, 2, "fifo_clear: resetting both FIFOs");
    for (int ch = 0; ch < 2; ch++) {
        asc->fifo_wptr[ch] = 0;
        asc->fifo_rptr[ch] = 0;
        asc->fifo_count[ch] = 0;
        asc->fifo_above_half[ch] = false;
    }
}

// Appends one byte to a channel's FIFO at the internal write pointer.
// In FIFO mode the CPU address within a channel's range is irrelevant —
// all writes feed the circular buffer sequentially.
static void fifo_push(asc_t *asc, int ch, uint8_t byte) {
    if (asc->fifo_count[ch] >= FIFO_SIZE) {
        // FIFO overflow: the byte is discarded; the full bit stays set (§6.3 in docs)
        uint8_t full_bit = (ch == 0) ? FIFO_IRQ_A_FULL : FIFO_IRQ_B_FULL;
        if (!(asc->fifo_irq_status & full_bit))
            LOG_OBJ(asc->object, 1, "fifo_push: channel %d overflow, setting full IRQ", ch);
        fifo_irq_latch(asc, full_bit);
        return;
    }
    uint16_t base = (ch == 0) ? CH_A_BASE : CH_B_BASE;
    asc->ram[base + asc->fifo_wptr[ch]] = byte;
    asc->fifo_wptr[ch] = (asc->fifo_wptr[ch] + 1) & FIFO_MASK;
    asc->fifo_count[ch]++;
    // "Full" occurs when a write fills the FIFO (ASC spec: "Fx: Occurs only
    // when FIFO is written into"), not one byte later
    if (asc->fifo_count[ch] == FIFO_SIZE)
        fifo_irq_latch(asc, (ch == 0) ? FIFO_IRQ_A_FULL : FIFO_IRQ_B_FULL);

    // Track that this channel has been filled above the half-empty point
    if (asc->fifo_count[ch] >= FIFO_HALF_THRESHOLD)
        asc->fifo_above_half[ch] = true;
    if (asc->fifo_only || asc->easc)
        asc_update_irq(asc); // ... and every push
}

// Drains one byte from a channel's FIFO. On underflow the real chip keeps
// outputting the last byte it consumed (hold-last-byte) — faithful, and it
// doubles as natural underrun concealment host-side.
static uint8_t fifo_pop(asc_t *asc, int ch) {
    if (asc->fifo_count[ch] == 0)
        return asc->fifo_last[ch];
    uint16_t base = (ch == 0) ? CH_A_BASE : CH_B_BASE;
    uint8_t byte = asc->ram[base + asc->fifo_rptr[ch]];
    asc->fifo_rptr[ch] = (asc->fifo_rptr[ch] + 1) & FIFO_MASK;
    asc->fifo_count[ch]--;
    asc->fifo_last[ch] = byte;
    return byte;
}

// Checks FIFO fill levels and latches half-empty IRQ on downward threshold crossing.
// On the original ASC, the half-empty bit only fires when the FIFO has been filled
// past the halfway point and then drains back down below it (latch-on-transition).
// The full/overflow bit is set separately in fifo_push() on write overflow.
static void fifo_check_irq(asc_t *asc) {
    uint8_t new_flags = 0;

    for (int ch = 0; ch < 2; ch++) {
        uint8_t half_bit = (ch == 0) ? FIFO_IRQ_A_HALF : FIFO_IRQ_B_HALF;

        // Half-empty: latch-on-transition — only fire when crossing below threshold
        if (asc->fifo_above_half[ch] && asc->fifo_count[ch] < FIFO_HALF_THRESHOLD) {
            new_flags |= half_bit;
            asc->fifo_above_half[ch] = false; // reset until refilled past threshold
        }
    }

    fifo_irq_latch(asc, new_flags);
    if (asc->fifo_only || asc->easc)
        asc_update_irq(asc); // the level output follows every pop
}

// Extracts the 3-bit digital volume level (0-7) from the volume register
static int get_volume(const asc_t *asc) {
    return (asc->volume >> 5) & 0x07;
}

// The sample rate the chip runs at: the clock-rate register's, or the EASC's
// fixed output rate
static const asc_rate_t *asc_rate(const asc_t *asc) {
    return asc->easc ? &easc_rate : &asc_rates[asc->clock_rate & 3];
}

// Current sample rate in whole Hz (the host stream's, a WAV header's)
static uint32_t asc_rate_hz(const asc_t *asc) {
    return asc_rate(asc)->hz;
}

// One sample period in CPU cycles at `r`, advancing the remainder accumulator
// `frac` (in 1/num cycles): the mean period is exactly frequency * den / num
// cycles.
static uint64_t asc_period_cycles(const asc_t *asc, const asc_rate_t *r, uint32_t *frac) {
    uint64_t whole = (uint64_t)scheduler_frequency(asc->scheduler) * r->den;
    uint64_t period = whole / r->num;
    *frac += (uint32_t)(whole % r->num);
    while (*frac >= r->num) { // a rate switch may leave more than one
        *frac -= r->num;
        period++;
    }
    return period ? period : 1; // a clock below the sample rate: one event per cycle
}

// Whether the sample engine runs: FIFO or wavetable mode (the EASC: run mode)
static bool asc_running(const asc_t *asc) {
    if (asc->easc)
        return (asc->mode & 3) == MODE_FIFO;
    return asc->mode == MODE_FIFO || asc->mode == MODE_WAVETABLE;
}

// Flushes the pending push batch to the shared host audio stream
static void asc_flush(asc_t *asc) {
    if (asc->out.count <= 0)
        return;
    audio_out_ensure_rate(asc_rate_hz(asc)); // a power cycle or restore may have left another rate
    audio_batch_flush(&asc->out);
}

// The guest stops the producer or changes its rate: deliver the tail frames,
// and the next push batch starts here
static void asc_flush_tail(asc_t *asc) {
    asc->batch_pos = 0;
    asc_flush(asc);
}

// === EASC sample engine ======================================================

// easc_src_taps[p][k]: the weight of history[k] for an output at phase p /
// EASC_SRC_PHASES past history[5] (h(k - 5 - phase), sinc times a 12-point
// Blackman window, Q14, each row summing to 16384).
static const int16_t easc_src_taps[EASC_SRC_PHASES + 1][EASC_SRC_TAPS] = {
    {0,   0,  0,    0,    0,     16384, 0,     0,     0,    0,    0,  0  },
    {-1,  8,  -29,  79,   -224,  16378, 233,   -82,   30,   -9,   1,  0  },
    {-3,  16, -56,  156,  -439,  16355, 475,   -166,  60,   -17,  3,  0  },
    {-4,  23, -82,  230,  -646,  16322, 724,   -252,  91,   -27,  5,  0  },
    {-5,  30, -108, 302,  -843,  16273, 983,   -341,  123,  -36,  6,  0  },
    {-6,  37, -132, 370,  -1030, 16209, 1249,  -431,  156,  -46,  8,  0  },
    {-6,  43, -155, 435,  -1209, 16132, 1522,  -522,  190,  -56,  10, 0  },
    {-7,  49, -176, 497,  -1377, 16041, 1804,  -616,  224,  -67,  12, 0  },
    {-8,  54, -197, 556,  -1537, 15938, 2092,  -710,  259,  -77,  14, 0  },
    {-8,  59, -216, 612,  -1687, 15821, 2387,  -806,  294,  -88,  16, 0  },
    {-9,  63, -234, 665,  -1827, 15690, 2688,  -902,  330,  -99,  19, 0  },
    {-9,  68, -250, 714,  -1958, 15546, 2996,  -999,  366,  -111, 21, 0  },
    {-10, 71, -266, 760,  -2079, 15390, 3310,  -1096, 402,  -122, 24, 0  },
    {-10, 75, -280, 802,  -2191, 15222, 3629,  -1193, 439,  -134, 26, -1 },
    {-10, 78, -293, 841,  -2293, 15042, 3952,  -1290, 475,  -146, 29, -1 },
    {-10, 80, -304, 877,  -2386, 14849, 4281,  -1387, 511,  -157, 31, -1 },
    {-10, 82, -315, 909,  -2470, 14646, 4614,  -1483, 547,  -169, 34, -1 },
    {-10, 84, -324, 938,  -2545, 14430, 4951,  -1578, 583,  -181, 37, -1 },
    {-10, 86, -332, 964,  -2611, 14203, 5291,  -1671, 618,  -193, 40, -1 },
    {-10, 87, -338, 986,  -2667, 13966, 5633,  -1763, 653,  -204, 43, -2 },
    {-10, 88, -344, 1005, -2716, 13722, 5979,  -1854, 687,  -216, 45, -2 },
    {-10, 88, -348, 1021, -2755, 13465, 6326,  -1942, 720,  -227, 48, -2 },
    {-10, 88, -352, 1033, -2787, 13203, 6675,  -2028, 752,  -239, 51, -2 },
    {-9,  88, -354, 1043, -2810, 12927, 7025,  -2111, 784,  -250, 54, -3 },
    {-9,  88, -355, 1049, -2825, 12644, 7375,  -2191, 814,  -260, 57, -3 },
    {-9,  87, -355, 1053, -2832, 12353, 7726,  -2268, 843,  -271, 60, -3 },
    {-8,  86, -354, 1053, -2832, 12055, 8076,  -2341, 871,  -280, 62, -4 },
    {-8,  85, -352, 1051, -2825, 11751, 8425,  -2411, 897,  -290, 65, -4 },
    {-8,  84, -349, 1046, -2811, 11438, 8773,  -2476, 922,  -299, 68, -4 },
    {-7,  83, -345, 1039, -2790, 11122, 9118,  -2537, 944,  -308, 70, -5 },
    {-7,  81, -341, 1029, -2762, 10799, 9461,  -2593, 965,  -316, 73, -5 },
    {-6,  79, -336, 1016, -2728, 10470, 9802,  -2643, 984,  -323, 75, -6 },
    {-6,  77, -330, 1001, -2689, 10140, 10138, -2689, 1001, -330, 77, -6 },
    {-6,  75, -323, 984,  -2643, 9802,  10470, -2728, 1016, -336, 79, -6 },
    {-5,  73, -316, 965,  -2593, 9461,  10799, -2762, 1029, -341, 81, -7 },
    {-5,  70, -308, 944,  -2537, 9118,  11122, -2790, 1039, -345, 83, -7 },
    {-4,  68, -299, 922,  -2476, 8773,  11438, -2811, 1046, -349, 84, -8 },
    {-4,  65, -290, 897,  -2411, 8425,  11751, -2825, 1051, -352, 85, -8 },
    {-4,  62, -280, 871,  -2341, 8076,  12055, -2832, 1053, -354, 86, -8 },
    {-3,  60, -271, 843,  -2268, 7726,  12353, -2832, 1053, -355, 87, -9 },
    {-3,  57, -260, 814,  -2191, 7375,  12644, -2825, 1049, -355, 88, -9 },
    {-3,  54, -250, 784,  -2111, 7025,  12927, -2810, 1043, -354, 88, -9 },
    {-2,  51, -239, 752,  -2028, 6675,  13203, -2787, 1033, -352, 88, -10},
    {-2,  48, -227, 720,  -1942, 6326,  13465, -2755, 1021, -348, 88, -10},
    {-2,  45, -216, 687,  -1854, 5979,  13722, -2716, 1005, -344, 88, -10},
    {-2,  43, -204, 653,  -1763, 5633,  13966, -2667, 986,  -338, 87, -10},
    {-1,  40, -193, 618,  -1671, 5291,  14203, -2611, 964,  -332, 86, -10},
    {-1,  37, -181, 583,  -1578, 4951,  14430, -2545, 938,  -324, 84, -10},
    {-1,  34, -169, 547,  -1483, 4614,  14646, -2470, 909,  -315, 82, -10},
    {-1,  31, -157, 511,  -1387, 4281,  14849, -2386, 877,  -304, 80, -10},
    {-1,  29, -146, 475,  -1290, 3952,  15042, -2293, 841,  -293, 78, -10},
    {-1,  26, -134, 439,  -1193, 3629,  15222, -2191, 802,  -280, 75, -10},
    {0,   24, -122, 402,  -1096, 3310,  15390, -2079, 760,  -266, 71, -10},
    {0,   21, -111, 366,  -999,  2996,  15546, -1958, 714,  -250, 68, -9 },
    {0,   19, -99,  330,  -902,  2688,  15690, -1827, 665,  -234, 63, -9 },
    {0,   16, -88,  294,  -806,  2387,  15821, -1687, 612,  -216, 59, -8 },
    {0,   14, -77,  259,  -710,  2092,  15938, -1537, 556,  -197, 54, -8 },
    {0,   12, -67,  224,  -616,  1804,  16041, -1377, 497,  -176, 49, -7 },
    {0,   10, -56,  190,  -522,  1522,  16132, -1209, 435,  -155, 43, -6 },
    {0,   8,  -46,  156,  -431,  1249,  16209, -1030, 370,  -132, 37, -6 },
    {0,   6,  -36,  123,  -341,  983,   16273, -843,  302,  -108, 30, -5 },
    {0,   5,  -27,  91,   -252,  724,   16322, -646,  230,  -82,  23, -4 },
    {0,   3,  -17,  60,   -166,  475,   16355, -439,  156,  -56,  16, -3 },
    {0,   1,  -9,   30,   -82,   233,   16378, -224,  79,   -29,  8,  -1 },
    {0,   0,  0,    0,    0,     0,     16384, 0,     0,    0,    0,  0  },
};

// Whether the channel's engine has nothing to read: its FIFO is empty and no
// CD-XA byte holds samples not yet unpacked.  It then repeats its last value.
static bool easc_starved(const asc_t *asc, int ch) {
    return asc->fifo_count[ch] == 0 && asc->easc_ch[ch].xa_in_byte == 0;
}

// The next CD-XA-decoded sample of channel `ch`, or false when the FIFO runs
// dry first.  A block is a parameter byte (filter index in bits 7-4, range
// in 3-0) then 28 samples packed 1, 2 or 4 to a byte, the first in the low
// bits; each is shifted to the top of 16 bits, down by the range, and added
// to the filter's prediction from the last two outputs (K0, K1 / 64).
static bool easc_cdxa_next(asc_t *asc, int ch, int16_t *out) {
    easc_chan_t *e = &asc->easc_ch[ch];
    unsigned bits = 16u >> (e->fifo_ctl & EASC_FIFO_DC); // 8, 4 or 2 bits a sample
    if (e->xa_in_byte == 0) {
        if (e->xa_left == 0) { // a block starts with its parameter byte
            if (asc->fifo_count[ch] < 2)
                return false; // the parameter byte and a data byte, or wait for both
            e->xa_param = fifo_pop(asc, ch);
            e->xa_left = 28;
        }
        if (asc->fifo_count[ch] == 0)
            return false;
        e->xa_byte = fifo_pop(asc, ch);
        e->xa_in_byte = (uint8_t)(8 / bits);
    }
    // Unpack the lowest remaining sample of the data byte, sign-extended
    int32_t d = (int32_t)(int8_t)(uint8_t)(e->xa_byte << (8 - bits)) >> (8 - bits);
    e->xa_byte = (uint8_t)(e->xa_byte >> bits);
    e->xa_in_byte--;
    e->xa_left--;
    if (e->xa_left == 0)
        e->xa_in_byte = 0; // the block ends with its 28th sample
    unsigned f = (e->xa_param >> 4) & 3, range = e->xa_param & 0x0F;
    int32_t k1 = (int8_t)e->cdxa_k[2 * f], k0 = (int8_t)e->cdxa_k[2 * f + 1];
    int32_t t = (int32_t)((uint32_t)d << (16 - bits)) >> range; // to the top of 16 bits, by the range
    int32_t v = t + ((e->xa_s1 * k0 + e->xa_s2 * k1 + 32) >> 6);
    e->xa_s2 = e->xa_s1;
    e->xa_s1 = audio_sat16(v);
    *out = e->xa_s1;
    return true;
}

// The next input sample of channel `ch` (A_D): a FIFO byte, offset binary to
// two's complement, or a CD-XA-decoded sample.  False when there is none.
static bool easc_input(asc_t *asc, int ch, int16_t *out) {
    if (asc->easc_ch[ch].fifo_ctl & EASC_FIFO_DC)
        return easc_cdxa_next(asc, ch, out);
    if (asc->fifo_count[ch] == 0)
        return false;
    *out = (int16_t)(((int)fifo_pop(asc, ch) - 128) << 8);
    return true;
}

// One output sample of channel `ch` (A_C) at 44.1 kHz.  Without SRC each
// output period reads one input sample; with it the phase advances by the
// time increment and the history takes a new sample each whole step, the
// output convolved from it.  A starved channel repeats its last value.
static int16_t easc_channel_sample(asc_t *asc, int ch) {
    easc_chan_t *e = &asc->easc_ch[ch];
    if (easc_starved(asc, ch))
        return e->last;
    if (!(e->fifo_ctl & EASC_FIFO_SRC)) {
        int16_t x;
        if (easc_input(asc, ch, &x))
            e->last = x;
        return e->last;
    }
    e->src_phase += e->time_incr;
    while (e->src_phase >= 0x10000u) {
        int16_t x;
        if (!easc_input(asc, ch, &x)) {
            e->src_phase -= e->time_incr; // wait at this phase for the next sample
            return e->last;
        }
        memmove(&e->history[0], &e->history[1], sizeof e->history - sizeof e->history[0]);
        e->history[EASC_SRC_TAPS - 1] = x;
        e->src_phase -= 0x10000u;
    }
    // Interpolate the tap row between the two nearest of the 64 phases
    unsigned pos = e->src_phase * EASC_SRC_PHASES; // phase in 1/64 steps, 16-bit fraction
    unsigned p = pos >> 16, frac = (pos >> 6) & 0x3FF;
    int64_t acc = 0;
    for (int k = 0; k < EASC_SRC_TAPS; k++) {
        int32_t a = easc_src_taps[p][k], b = easc_src_taps[p + 1][k];
        int32_t c = a + (((b - a) * (int32_t)frac) >> 10);
        acc += (int64_t)e->history[k] * c;
    }
    e->last = audio_sat16((int32_t)(acc >> 14));
    return e->last;
}

// Record mode: channel A takes an ADC sample every 1,015 (22 kHz) or 2,030
// (11 kHz) crystal clocks.  No ADC is connected: it reads mid-scale.
static void easc_record_tick(asc_t *asc) {
    unsigned period = (asc->play_rec_a & EASC_PR_22K) ? EASC_REC_22K_CLKS : EASC_REC_11K_CLKS;
    asc->rec_clks += EASC_CLKS_PER_OUT;
    if (asc->rec_clks >= period) {
        asc->rec_clks -= period;
        fifo_push(asc, 0, 0x80);
    }
}

// One EASC output frame: each channel's sample through its left and right
// scale factors, the two summed per side (Left = A*ScaleLeftA + B*ScaleLeftB).
static void easc_produce_frame(asc_t *asc, int16_t *left, int16_t *right) {
    int32_t ch_out[2];
    bool recording = (asc->play_rec_a & EASC_PR_REC) != 0;
    for (int ch = 0; ch < 2; ch++)
        ch_out[ch] = (ch == 0 && recording) ? 0 : easc_channel_sample(asc, ch);
    if (recording)
        easc_record_tick(asc);
    const easc_chan_t *a = &asc->easc_ch[0], *b = &asc->easc_ch[1];
    *left = audio_sat16((ch_out[0] * a->scale_l + ch_out[1] * b->scale_l) >> 7);
    *right = audio_sat16((ch_out[0] * a->scale_r + ch_out[1] * b->scale_r) >> 7);
    asc_update_irq(asc);
}

// The EASC's interrupt request: a channel asserts it while its FIFO is less
// than half full (record mode, channel A: more than half full) and its
// half-full interrupt is not masked, as long as the chip runs.
static bool easc_irq_wanted(const asc_t *asc) {
    if (!asc_running(asc))
        return false;
    for (int ch = 0; ch < 2; ch++) {
        if (asc->easc_ch[ch].int_ctl & EASC_INT_MASK)
            continue;
        bool rec = ch == 0 && (asc->play_rec_a & EASC_PR_REC);
        if (rec ? asc->fifo_count[0] > FIFO_HALF_THRESHOLD : asc->fifo_count[ch] < FIFO_HALF_THRESHOLD)
            return true;
    }
    return false;
}

// The EASC's FIFO status ($804, read-only, never cleared by a read): HFx
// while the FIFO is less than half full (channel A recording: not more than
// half full), FEx while it is empty or full.
static uint8_t easc_fifo_status(const asc_t *asc) {
    uint8_t st = 0;
    for (int ch = 0; ch < 2; ch++) {
        uint16_t n = asc->fifo_count[ch];
        bool rec = ch == 0 && (asc->play_rec_a & EASC_PR_REC);
        bool hf = rec ? n <= FIFO_HALF_THRESHOLD : n < FIFO_HALF_THRESHOLD;
        bool fe = n == 0 || n == FIFO_SIZE;
        st |= (uint8_t)((hf ? 1 : 0) | (fe ? 2 : 0)) << (2 * ch);
    }
    return st;
}

// A channel's mode change: clear the SRC history and phase and restart the
// CD-XA decoder (the chip's house-keeping on a FIFO control write).
static void easc_housekeep(easc_chan_t *e) {
    memset(e->history, 0, sizeof e->history);
    e->src_phase = 0;
    e->xa_in_byte = e->xa_left = 0;
    e->xa_s1 = e->xa_s2 = 0;
}

// === Frame production ========================================================

// Produces one stereo frame of chip output in DAC units scaled to int16.
// FIFO mode: channel A drives the left DAC; in stereo (ascChipControl bit 1)
// channel B drives the right, in mono channel A feeds both converters.
// Wavetable mode, stereo: voices 0+1 sum to the left channel, 2+3 to the
// right, each voice scaled to half full-scale so a two-voice sum spans int16
// exactly.  Mono: all four voices are summed and sent to both channels (ASC
// spec, "Four Voice Synthesis (mono)"), scaled so the four-voice sum spans
// int16.
static void asc_produce_frame(asc_t *asc, int16_t *left, int16_t *right) {
    if (asc->easc) {
        easc_produce_frame(asc, left, right);
        return;
    }
    if (asc->mode == MODE_FIFO) {
        uint8_t a = fifo_pop(asc, 0);
        uint8_t b = fifo_pop(asc, 1); // both FIFOs drain regardless of routing
        fifo_check_irq(asc);
        bool stereo = (asc->control >> 1) & 1;
        *left = (int16_t)(((int)a - 128) << 8);
        *right = stereo ? (int16_t)(((int)b - 128) << 8) : *left;
        return;
    }

    // Wavetable synthesis: in mode 2 all four voices free-run — the phase
    // accumulators advance every sample clock with no enable gate (the boot
    // chime never touches $805). ascWaveOneShot ($805) selects one-shot
    // stop-at-wrap behavior per voice, which no shipped code path exercises
    // yet; it is stored but not otherwise modeled.
    int32_t pair[2] = {0, 0};
    for (int v = 0; v < WAVE_VOICE_COUNT; v++) {
        // Extract 9-bit integer from 9.15 fixed-point phase accumulator
        int index = (asc->wave_phase[v] >> 15) & WAVE_INDEX_MASK;
        // Wavetable bytes are offset-binary (0x80 = zero), same DAC
        // convention as the FIFO path; the Sound Manager's beep writes a
        // 0x80-centered sine that wraps to garbage under a plain int8 cast.
        int sample = (int)asc->ram[v * WAVE_TABLE_SIZE + index] - 128;
        pair[v >> 1] += sample;
        // Advance phase accumulator by the voice's frequency increment
        asc->wave_phase[v] = (asc->wave_phase[v] + asc->wave_incr[v]) & PHASE_MASK;
    }
    if ((asc->control >> 1) & 1) {
        *left = audio_sat16(pair[0] << 7);
        *right = audio_sat16(pair[1] << 7);
    } else {
        *left = *right = audio_sat16((pair[0] + pair[1]) << 6);
    }
}

// Produces `n` frames: each folded to the board's speaker, through the
// volume, into the push batch.
static void asc_produce(asc_t *asc, int n) {
    for (int i = 0; i < n; i++) {
        int16_t left, right;
        asc_produce_frame(asc, &left, &right);
        // Board-level speaker fold: SE/30 mixes both channels into the
        // speaker, IIx/IIcx take left. The board mix is a passive analog
        // combine, so it averages rather than saturating — with the DACs'
        // offset-binary DC bias a digital sum would rail at INT16_MIN and
        // flatten the waveform.
        int16_t mono = (asc->mix == ASC_MIX_SUM) ? (int16_t)(((int32_t)left + right) >> 1) : left;
        // The speaker hears it through the chip's 3-bit volume (audio_out.h)
        if (++asc->batch_pos >= AUDIO_PUSH_BATCH)
            asc->batch_pos = 0;
        if (audio_batch_put(&asc->out, audio_volume_apply(mono, get_volume(asc))))
            asc_flush(asc);
    }
}

// Whether every sample from now on repeats the last one with no status
// change, until the guest touches the chip: FIFO mode, both FIFOs empty and
// no half-empty latch armed (the EASC: playing, both channels starved).
static bool asc_idle(const asc_t *asc) {
    if (asc->easc)
        return asc_running(asc) && !(asc->play_rec_a & EASC_PR_REC) && easc_starved(asc, 0) && easc_starved(asc, 1);
    return asc->mode == MODE_FIFO && asc->fifo_count[0] == 0 && asc->fifo_count[1] == 0 && !asc->fifo_above_half[0] &&
           !asc->fifo_above_half[1];
}

// The delay in cycles from `base` to the next producer event: one sample
// period, or, when the chip is idle, the periods up to the frame that fills
// the push batch -- the batch pushes when one event per sample would have
// pushed it.
static uint64_t asc_next_delay(asc_t *asc, uint64_t base) {
    const asc_rate_t *r = asc_rate(asc);
    asc->idle_frames = 0;
    if (!asc_idle(asc) || asc->batch_pos >= AUDIO_PUSH_BATCH - 1)
        return asc_period_cycles(asc, r, &asc->period_frac);
    int n = AUDIO_PUSH_BATCH - asc->batch_pos;
    asc->idle_frames = (uint8_t)n;
    asc->idle_frac0 = asc->period_frac;
    asc->idle_start = base;
    uint64_t delay = 0;
    for (int i = 0; i < n; i++)
        delay += asc_period_cycles(asc, r, &asc->period_frac);
    return delay;
}

// Arms the producer event at absolute CPU cycle `when` (one already past
// fires at the next dispatch)
static void asc_arm_fifo_drain(asc_t *asc, uint64_t when) {
    scheduler_new_cpu_event_at(asc->scheduler, asc->ev_fifo_drain, 0, when);
}

// Scheduler callback: the ASC sample-rate producer. One frame per tick of
// emulated time — the chip's DAC consuming FIFO bytes / walking wavetable
// phase accumulators — so FIFO IRQ thresholds fire sample-exactly with or
// without a host audio sink (the ROM POST requires it headlessly); an idle
// batch's event produces all the frames it covers.  The resulting mono
// speaker frames are batched and pushed to audio_out.
static void asc_fifo_drain_callback(void *source, uint64_t data) {
    asc_t *asc = (asc_t *)source;
    (void)data;
    int n = asc->idle_frames ? asc->idle_frames : 1;
    asc->idle_frames = 0;

    // Only produce while the chip is running (FIFO or wavetable mode)
    if (!asc_running(asc))
        return;
    asc_produce(asc, n);

    // Re-schedule for the next sample period, from this one's deadline
    asc_schedule_fifo_drain(asc, true);
}

// Schedules the next producer event one sample period (or an idle batch,
// asc_next_delay) at the current ASC
// rate after the drain event now being dispatched was due (`from_deadline`,
// the chain), or after now (a start or a rate switch).
static void asc_schedule_fifo_drain(asc_t *asc, bool from_deadline) {
    if (!asc->scheduler)
        return;
    uint64_t base = from_deadline ? scheduler_event_deadline(asc->scheduler) : scheduler_cpu_cycles(asc->scheduler);
    asc_arm_fifo_drain(asc, base + asc_next_delay(asc, base));
}

// A guest access inside an idle batch: produce the frames whose sample times
// have passed, and go back to one event per sample from the next one, at the
// cycle the batch had it.
static void asc_catch_up(asc_t *asc) {
    if (!asc->idle_frames || !asc->scheduler)
        return;
    const asc_rate_t *r = asc_rate(asc);
    uint64_t now = scheduler_cpu_cycles(asc->scheduler);
    uint32_t frac = asc->idle_frac0;
    uint64_t due_at = asc->idle_start + asc_period_cycles(asc, r, &frac); // the batch's first frame
    int due = 0;
    // The batch's last frame is its event's own: at most n - 1 come early
    while (due < asc->idle_frames - 1 && due_at <= now) {
        due++;
        due_at += asc_period_cycles(asc, r, &frac);
    }
    remove_event(asc->scheduler, asc->ev_fifo_drain);
    asc->idle_frames = 0;
    asc_produce(asc, due);
    // The next frame keeps its cycle; the accumulator stands after its period
    asc->period_frac = frac;
    asc_arm_fifo_drain(asc, due_at);
}

// Cancels any pending FIFO drain event
static void asc_cancel_fifo_drain(asc_t *asc) {
    if (!asc->scheduler)
        return;
    asc->idle_frames = 0;
    remove_event(asc->scheduler, asc->ev_fifo_drain);
}

// Writes one byte to a wavetable phase or increment register (big-endian,
// byte-at-a-time).  The registers are 24-bit: the top byte of the 32-bit
// window (byte_pos 0) is reserved, reads back 0 and is discarded here -- the
// masking keeps `*reg` a valid 24-bit phase/increment after any byte write.
static void write_wave_reg(uint32_t *reg, int byte_pos, uint8_t data) {
    int shift = (3 - byte_pos) * 8;
    uint32_t mask = ~((uint32_t)0xFF << shift);
    *reg = (*reg & mask) | ((uint32_t)data << shift);
    *reg &= PHASE_MASK; // keep only lower 24 bits
}

// ============================================================================
// Memory Interface
// ============================================================================

// A byte read from the ASC address space (SRAM + registers): the guest's, or
// an inspection's (`peek`), which reports the same value but leaves the
// read-clears FIFO IRQ status (and the CB1 line it drives) untouched.
static uint8_t easc_reg_read(asc_t *asc, uint32_t addr, bool peek);

static uint8_t asc_reg_read(asc_t *asc, uint32_t addr, bool peek) {
    if (asc->easc)
        return easc_reg_read(asc, addr, peek);
    // SRAM region (0x000-0x7FF): direct read regardless of mode
    if (addr < ASC_RAM_SIZE) {
        if (!peek)
            LOG_OBJ(asc->object, 5, "read ram[0x%03X] = 0x%02X", addr, asc->ram[addr]);
        return asc->ram[addr];
    }

    // Register region
    switch (addr) {
    case REG_VERSION:
        return asc->version;

    case REG_MODE:
        return asc->mode;

    case REG_CONTROL:
        return asc->control;

    case REG_FIFO_CONTROL:
        return asc->fifo_control;

    case REG_FIFO_IRQ: {
        // Read-clears: capture current flags then reset them
        uint8_t flags = asc->fifo_irq_status;
        // A FIFO-only block reports its FIFO levels as levels: half-empty in
        // bits 0/2 and EMPTY in bits 1/3 -- the boot-sound code of the V8
        // ROMs waits for half-empty before its first byte (into a FIFO never
        // filled past half, so never crossing the line) and for both bits
        // when it lets the sound run out.
        if (asc->fifo_only) {
            if (asc->fifo_count[0] < FIFO_HALF_THRESHOLD)
                flags |= FIFO_IRQ_A_HALF;
            if (asc->fifo_count[0] == 0)
                flags |= FIFO_IRQ_A_FULL;
            if (asc->fifo_count[1] < FIFO_HALF_THRESHOLD)
                flags |= FIFO_IRQ_B_HALF;
            if (asc->fifo_count[1] == 0)
                flags |= FIFO_IRQ_B_FULL;
        }
        if (peek)
            return flags;
        asc->fifo_irq_status = 0;
        asc_update_irq(asc); // deassert CB1 since flags are now cleared
        LOG_OBJ(asc->object, 4, "read fifo_irq_status = 0x%02X (cleared)", flags);
        return flags;
    }

    case REG_WAVE_CONTROL:
        return asc->wave_control;

    case REG_VOLUME:
        return asc->volume;

    case REG_CLOCK_RATE:
        return asc->clock_rate;

    case REG_PLAY_REC_A:
        return asc->play_rec_a;

    case REG_PLAY_REC_B:
        return asc->play_rec_b;

    case REG_TEST:
        return asc->test_reg;

    default:
        break;
    }

    // Wavetable phase/increment registers (0x810-0x82F)
    if (addr >= REG_WAVE_BASE && addr < REG_WAVE_BASE + WAVE_VOICE_COUNT * 8) {
        int reg_index = (addr - REG_WAVE_BASE) / 4;
        int byte_pos = (addr - REG_WAVE_BASE) % 4;
        int voice = reg_index / 2;
        bool is_incr = (reg_index & 1);

        uint32_t val = is_incr ? asc->wave_incr[voice] : asc->wave_phase[voice];
        int shift = (3 - byte_pos) * 8;
        return (uint8_t)((val >> shift) & 0xFF);
    }

    if (!peek)
        LOG_OBJ(asc->object, 1, "read unknown addr 0x%03X", addr);
    return 0;
}

static void easc_write_byte(asc_t *asc, uint32_t addr, uint8_t data);

// Handles byte writes to the ASC address space (SRAM + registers)
static void asc_write_byte(void *device, uint32_t addr, uint8_t data) {
    asc_t *asc = (asc_t *)device;
    asc_catch_up(asc); // the samples due before this write first
    if (asc->easc) {
        easc_write_byte(asc, addr, data);
        return;
    }

    // SRAM region (0x000-0x7FF): behaviour depends on current mode
    if (addr < ASC_RAM_SIZE) {
        if (asc->mode == MODE_FIFO) {
            // In FIFO mode, the address within each channel's range is irrelevant.
            // All writes to 0x000-0x3FF feed FIFO A; 0x400-0x7FF feed FIFO B.
            int ch = (addr < CH_B_BASE) ? 0 : 1;
            fifo_push(asc, ch, data);
            LOG_OBJ(asc->object, 5, "fifo push ch%d byte=0x%02X count=%d", ch, data, asc->fifo_count[ch]);
        } else {
            // In off or wavetable mode, writes go directly to SRAM
            asc->ram[addr] = data;
            LOG_OBJ(asc->object, 5, "write ram[0x%03X] = 0x%02X", addr, data);
        }
        return;
    }

    // Register region
    switch (addr) {
    case REG_VERSION:
        // Read-only register; ignore writes
        LOG_OBJ(asc->object, 1, "write to read-only VERSION register ignored");
        break;

    case REG_MODE: {
        uint8_t old_mode = asc->mode;
        LOG_OBJ(asc->object, 2, "mode = %d", data);
        if (asc->fifo_only)
            data = MODE_FIFO; // the block knows no other mode
        asc->mode = data;
        // Start or stop the sample-rate producer when the chip starts/stops
        // running (FIFO or wavetable mode; mode 0 = off)
        bool was_active = (old_mode == MODE_FIFO || old_mode == MODE_WAVETABLE);
        bool now_active = (data == MODE_FIFO || data == MODE_WAVETABLE);
        if (now_active && !was_active)
            asc_schedule_fifo_drain(asc, false);
        else if (!now_active && was_active) {
            asc_cancel_fifo_drain(asc);
            asc_flush_tail(asc); // deliver any tail frames before going quiet
        }
        break;
    }

    case REG_CONTROL:
        LOG_OBJ(asc->object, 4, "control = 0x%02X (stereo=%d)", data, (data >> 1) & 1);
        asc->control = data;
        break;

    case REG_FIFO_CONTROL: {
        // Detect rising edge on bit 7 to trigger FIFO clear
        bool old_strobe = asc->fifo_control & 0x80;
        bool new_strobe = data & 0x80;
        asc->fifo_control = data;
        if (!old_strobe && new_strobe)
            fifo_clear(asc);
        break;
    }

    case REG_FIFO_IRQ:
        // Writable for hardware diagnostics; the diagnostic ROM writes test
        // patterns and reads them back to verify register accessibility.
        LOG_OBJ(asc->object, 4, "write fifo_irq_status = 0x%02X", data);
        asc->fifo_irq_status = data;
        asc_update_irq(asc);
        break;

    case REG_WAVE_CONTROL:
        LOG_OBJ(asc->object, 4, "wave_control = 0x%02X", data);
        asc->wave_control = data;
        break;

    case REG_VOLUME:
        LOG_OBJ(asc->object, 4, "volume = 0x%02X (level=%d)", data, (data >> 5) & 7);
        asc->volume = data;
        break;

    case REG_CLOCK_RATE:
        LOG_OBJ(asc->object, 4, "clock_rate = %d", data);
        if ((data & 3) != (asc->clock_rate & 3)) {
            // Rate switch: flush at the old rate and retime the producer
            // event (the next flush moves the host stream to the new rate)
            asc_flush_tail(asc);
            asc->clock_rate = data;
            asc->period_frac = 0; // the remainder was in the old rate's units
            if (asc->mode == MODE_FIFO || asc->mode == MODE_WAVETABLE) {
                asc_cancel_fifo_drain(asc);
                asc_schedule_fifo_drain(asc, false);
            }
        } else {
            asc->clock_rate = data;
        }
        break;

    case REG_PLAY_REC_A:
        LOG_OBJ(asc->object, 4, "play_rec_a = 0x%02X", data);
        asc->play_rec_a = data;
        break;

    case REG_PLAY_REC_B:
        LOG_OBJ(asc->object, 4, "play_rec_b = 0x%02X", data);
        asc->play_rec_b = data;
        break;

    case REG_TEST:
        asc->test_reg = data;
        break;

    default:
        // Wavetable phase/increment registers (0x810-0x82F)
        if (addr >= REG_WAVE_BASE && addr < REG_WAVE_BASE + WAVE_VOICE_COUNT * 8) {
            int reg_index = (addr - REG_WAVE_BASE) / 4;
            int byte_pos = (addr - REG_WAVE_BASE) % 4;
            int voice = reg_index / 2;
            bool is_incr = (reg_index & 1);

            uint32_t *reg = is_incr ? &asc->wave_incr[voice] : &asc->wave_phase[voice];
            write_wave_reg(reg, byte_pos, data);
            LOG_OBJ(asc->object, 4, "wave voice %d %s byte %d = 0x%02X (val=0x%06X)", voice, is_incr ? "incr" : "phase",
                    byte_pos, data, *reg & PHASE_MASK);
        } else {
            LOG_OBJ(asc->object, 1, "write unknown addr 0x%03X = 0x%02X", addr, data);
        }
        break;
    }
}

// === EASC register file =======================================================

// A channel's FIFO control block register ($F00-$F09 / $F20-$F29) or CD-XA
// coefficient ($F10-$F17 / $F30-$F37): the channel and offset, or false.
static bool easc_block_reg(uint32_t addr, int *ch, unsigned *off) {
    if (addr < EASC_REG_BASE || addr >= EASC_REG_BASE + 2 * EASC_CH_STRIDE)
        return false;
    *ch = (int)((addr - EASC_REG_BASE) / EASC_CH_STRIDE);
    *off = (addr - EASC_REG_BASE) % EASC_CH_STRIDE;
    return *off <= EASC_INT_CTL || (*off >= EASC_CDXA_BASE && *off < EASC_CDXA_BASE + 8);
}

// A byte read from the EASC's address space.  The FIFO space reads the RAM,
// except channel A's FIFO while recording, which the CPU drains; the status
// register reports levels and a read leaves it standing.
static uint8_t easc_reg_read(asc_t *asc, uint32_t addr, bool peek) {
    if (addr < ASC_RAM_SIZE) {
        bool rec_a = addr < CH_B_BASE && asc_running(asc) && (asc->play_rec_a & EASC_PR_REC);
        if (!rec_a || peek)
            return rec_a ? asc->ram[CH_A_BASE + asc->fifo_rptr[0]] : asc->ram[addr];
        uint8_t b = fifo_pop(asc, 0);
        asc_update_irq(asc);
        return b;
    }
    switch (addr) {
    case REG_VERSION:
        return asc->version;
    case REG_MODE:
        return asc->mode & 3;
    case REG_CONTROL:
        return 0; // the overrun flag: the model never overruns
    case REG_FIFO_CONTROL:
        return asc->fifo_control & 0x80;
    case REG_FIFO_IRQ:
        return easc_fifo_status(asc);
    case REG_VOLUME:
        return asc->volume & 0xE0;
    case REG_CLOCK_RATE:
        return 3; // hardwired: 44.1 kHz
    case REG_PLAY_REC_A:
        return asc->play_rec_a & (EASC_PR_REC | EASC_PR_22K);
    case REG_TEST:
        return asc->test_reg & 0x80;
    default:
        break;
    }
    int ch;
    unsigned off;
    if (easc_block_reg(addr, &ch, &off)) {
        const easc_chan_t *e = &asc->easc_ch[ch];
        switch (off) {
        case EASC_WP_HI:
            return (uint8_t)(asc->fifo_wptr[ch] >> 8);
        case EASC_WP_LO:
            return (uint8_t)asc->fifo_wptr[ch];
        case EASC_RP_HI:
            return (uint8_t)(asc->fifo_rptr[ch] >> 8);
        case EASC_RP_LO:
            return (uint8_t)asc->fifo_rptr[ch];
        case EASC_INCR_HI:
            return (uint8_t)(e->time_incr >> 8);
        case EASC_INCR_LO:
            return (uint8_t)e->time_incr;
        case EASC_SCALE_L:
            return e->scale_l;
        case EASC_SCALE_R:
            return e->scale_r;
        case EASC_FIFO_CTL:
            return e->fifo_ctl;
        case EASC_INT_CTL:
            return e->int_ctl;
        default:
            return e->cdxa_k[off - EASC_CDXA_BASE];
        }
    }
    if (!peek && addr >= REG_VERSION && addr < EASC_REG_BASE)
        LOG_OBJ(asc->object, 4, "easc: read reserved addr 0x%03X", addr);
    else if (!peek)
        LOG_OBJ(asc->object, 1, "easc: read unknown addr 0x%03X", addr);
    return 0;
}

// A FIFO pointer write: the pointer takes the byte, and the fill count
// follows the two pointers.
static void easc_set_pointer(asc_t *asc, int ch, unsigned off, uint8_t data) {
    uint16_t *ptr = (off <= EASC_WP_LO) ? &asc->fifo_wptr[ch] : &asc->fifo_rptr[ch];
    bool hi = (off == EASC_WP_HI || off == EASC_RP_HI);
    *ptr = (uint16_t)((hi ? ((unsigned)data << 8) | (*ptr & 0xFF) : (*ptr & 0xFF00) | data) & FIFO_MASK);
    asc->fifo_count[ch] = (uint16_t)((asc->fifo_wptr[ch] - asc->fifo_rptr[ch]) & FIFO_MASK);
}

// A byte write to the EASC's address space.  FIFO writes feed channel A
// below $400 and B above (A[10] alone decides) while the chip runs, and reach
// the RAM directly while it is quiescent; wavetable mode is gone.
static void easc_write_byte(asc_t *asc, uint32_t addr, uint8_t data) {
    if (addr < ASC_RAM_SIZE) {
        int ch = (addr & CH_B_BASE) ? 1 : 0;
        if (!asc_running(asc))
            asc->ram[addr] = data;
        else if (!(ch == 0 && (asc->play_rec_a & EASC_PR_REC))) // a recording FIFO is read-only
            fifo_push(asc, ch, data);
        return;
    }
    int ch;
    unsigned off;
    switch (addr) {
    case REG_MODE: {
        bool was = asc_running(asc);
        LOG_OBJ(asc->object, 2, "easc: mode = %d", data & 3);
        asc->mode = data & 3; // 0 quiescent, 1 run; 2 and 3 are reserved (no wavetable)
        bool now = asc_running(asc);
        if (now && !was)
            asc_schedule_fifo_drain(asc, false);
        else if (!now && was) {
            asc_cancel_fifo_drain(asc);
            asc_flush_tail(asc); // deliver any tail frames before going quiet
        }
        asc_update_irq(asc);
        return;
    }
    case REG_FIFO_CONTROL: {
        bool old_strobe = asc->fifo_control & 0x80;
        asc->fifo_control = data & 0x80;
        if (!old_strobe && (data & 0x80)) {
            fifo_clear(asc);
            asc_update_irq(asc);
        }
        return;
    }
    case REG_VOLUME:
        LOG_OBJ(asc->object, 4, "easc: volume = 0x%02X (level=%d)", data, (data >> 5) & 7);
        asc->volume = data & 0xE0;
        return;
    case REG_PLAY_REC_A:
        LOG_OBJ(asc->object, 2, "easc: channel A %s at %s", (data & EASC_PR_REC) ? "record" : "play",
                (data & EASC_PR_22K) ? "22 kHz" : "11 kHz");
        if ((data ^ asc->play_rec_a) & EASC_PR_REC)
            asc->rec_clks = 0;
        asc->play_rec_a = data & (EASC_PR_REC | EASC_PR_22K);
        asc_update_irq(asc);
        return;
    case REG_TEST:
        asc->test_reg = data & 0x80;
        return;
    case REG_VERSION:
    case REG_CONTROL: // a write clears the overrun flag, which the model never sets
    case REG_FIFO_IRQ:
    case REG_CLOCK_RATE:
        return; // read-only
    default:
        break;
    }
    if (easc_block_reg(addr, &ch, &off)) {
        easc_chan_t *e = &asc->easc_ch[ch];
        switch (off) {
        case EASC_WP_HI:
        case EASC_WP_LO:
        case EASC_RP_HI:
        case EASC_RP_LO:
            easc_set_pointer(asc, ch, off, data);
            asc_update_irq(asc);
            return;
        case EASC_INCR_HI:
            e->time_incr = (uint16_t)((data << 8) | (e->time_incr & 0xFF));
            return;
        case EASC_INCR_LO:
            e->time_incr = (uint16_t)((e->time_incr & 0xFF00) | data);
            return;
        case EASC_SCALE_L:
            e->scale_l = data;
            return;
        case EASC_SCALE_R:
            e->scale_r = data;
            return;
        case EASC_FIFO_CTL:
            LOG_OBJ(asc->object, 3, "easc: channel %c FIFO control = 0x%02X", 'A' + ch, data);
            if (data != e->fifo_ctl)
                easc_housekeep(e);
            e->fifo_ctl = data & (EASC_FIFO_SRC | EASC_FIFO_DC);
            return;
        case EASC_INT_CTL:
            e->int_ctl = data & EASC_INT_MASK;
            asc_update_irq(asc);
            return;
        default:
            e->cdxa_k[off - EASC_CDXA_BASE] = data;
            return;
        }
    }
    if (addr >= REG_VERSION && addr < EASC_REG_BASE)
        LOG_OBJ(asc->object, 4, "easc: write reserved addr 0x%03X = 0x%02X", addr, data);
    else
        LOG_OBJ(asc->object, 1, "easc: write unknown addr 0x%03X = 0x%02X", addr, data);
}

// ============================================================================
// Lifecycle: Constructor
// ============================================================================

// === machine.sound surface (sound_surface.h) =================================
//
// The ASC's chip-register detail -- mode and the two FIFOs -- is NOT part of
// the shared surface; it hangs off a `machine.sound.asc` child, the way the
// capture sink already does.  What belongs on machine.sound is what every
// engine has, and a Mac Plus has no ASC FIFO to report.
//
// in_enabled is false: the ASC is output-only, and unlike the AWACS machines
// that is a property of the chip rather than a gap in the model.

static uint32_t asc_snd_sample_rate(void *ctx) {
    return asc_rate_hz((asc_t *)ctx);
}
static uint32_t asc_snd_volume(void *ctx) {
    return (uint32_t)get_volume((asc_t *)ctx);
}
static bool asc_snd_muted(void *ctx) {
    // The ASC has no mute bit: silence is volume 0 or a stopped mode.
    asc_t *a = (asc_t *)ctx;
    return get_volume(a) == 0 || a->mode == 0;
}
static bool asc_snd_out_enabled(void *ctx) {
    return ((asc_t *)ctx)->mode != 0; // 0 = off, 1 = FIFO, 2 = wavetable
}
static bool asc_snd_in_enabled(void *ctx) {
    (void)ctx;
    return false; // the ASC is an output-only part
}
static uint64_t asc_snd_frames(void *ctx) {
    return ((asc_t *)ctx)->out.meter.frames;
}
static int32_t asc_snd_peak(void *ctx) {
    return ((asc_t *)ctx)->out.meter.peak;
}
static uint64_t asc_snd_overruns(void *ctx) {
    (void)ctx;
    return 0; // no over/underrun detection on the ASC FIFO path yet
}

// POC*, "Power On Clear" -- see asc.h.  Everything before the scheduler
// pointer is the chip's own state; it goes back to what asc_init gives it.
void asc_power_on(asc_t *asc) {
    if (!asc)
        return;
    asc_cancel_fifo_drain(asc); // the producer stops with the chip
    uint8_t version = asc->version; // a silicon property, not state
    memset(asc, 0, offsetof(asc_t, scheduler));
    asc->version = version;
    asc->out.count = 0; // frames from before the power cycle are not the new run's
    asc->fifo_last[0] = 0x80; // DAC hold-last-byte: offset-binary silence
    asc->fifo_last[1] = 0x80;
    if (asc->easc) {
        asc->play_rec_a = EASC_PR_22K; // channel A: play, 22 kHz
        asc->clock_rate = 3; // reads 44.1 kHz
    }
    if (asc->fifo_only) {
        asc->mode = MODE_FIFO; // FIFO-only: running from power-on
        asc_schedule_fifo_drain(asc, false);
    }
    // The interrupt output follows the cleared status.  irq_active was cleared
    // with the rest, so tell the receiver explicitly; a FIFO-only block then
    // asserts it for its empty FIFOs.
    line_notify(&asc->irq);
    asc_update_irq(asc);
}

// The checkpointed plain-data prefix, up to the first host pointer
CHECKPOINT_PREFIX(asc_t, scheduler);

asc_t *asc_init(struct object *node, scheduler_t *scheduler) {
    asc_t *asc = (asc_t *)malloc(sizeof(asc_t));
    if (!asc)
        return NULL;
    memset(asc, 0, sizeof(asc_t));

    asc->scheduler = scheduler;
    asc->irq = (line_t){.compute = irq_level, .drv = asc}; // unconnected until the board connects it
    asc->mix = ASC_MIX_CH_A; // machines override via asc_set_mix

    // Original ASC silicon identifier (SE/30 uses 344S0053)
    asc->version = 0x00;

    // DAC hold-last-byte state starts at offset-binary silence
    asc->fifo_last[0] = 0x80;
    asc->fifo_last[1] = 0x80;

    // Register the FIFO drain event type for checkpoint save/restore
    if (scheduler)
        asc->ev_fifo_drain = scheduler_new_event_type(scheduler, asc, "fifo_drain", &asc_fifo_drain_callback);

    // No producer event is scheduled here, restore or not.  A fresh chip is
    // off (mode 0).  A restored running chip already has its pending
    // fifo_drain event in the checkpoint's event queue, which
    // scheduler_restore_events re-inserts once every source exists --
    // scheduling another here ran two drain chains at twice the sample rate.

    // Open the shared host audio stream: mono int16 at the chip's rate
    audio_out_open(asc_rate_hz(asc), 1);

    // Object-tree binding: `machine.sound` facade + shared capture sink
    const sound_surface_t surface = {
        .sample_rate = asc_snd_sample_rate,
        .volume = asc_snd_volume,
        .muted = asc_snd_muted,
        .out_enabled = asc_snd_out_enabled,
        .in_enabled = asc_snd_in_enabled,
        .frames = asc_snd_frames,
        .peak = asc_snd_peak,
        .overruns = asc_snd_overruns,
        .ctx = asc,
    };
    asc->object = sound_object_new_as(node, &surface, "asc");
    if (asc->object) {
        struct object *detail = object_new(&asc_detail_class, asc, "asc");
        if (detail) {
            object_set_category(detail, M_CAT_ADVANCED);
            object_attach(asc->object, detail);
        }
    }

    return asc;
}

// Load a saved asc over one as built (asc_init without its checkpoint).
void asc_load(asc_t *asc, checkpoint_t *checkpoint) {
    checkpoint_load_prefix(checkpoint, asc, asc_t);
    // The host audio stream follows the restored chip's rate
    audio_out_open(asc_rate_hz(asc), 1);
}

// ============================================================================
// Register port
// ============================================================================

// The register port's entries (reg_port.h): `reg` is the offset in the
// chip's own 4 KB space -- the sample RAM, then the register file.
static uint8_t asc_port_read(void *chip, unsigned reg, bool peek) {
    return asc_reg_read(chip, reg, peek);
}
static void asc_port_write(void *chip, unsigned reg, uint8_t value) {
    asc_write_byte(chip, reg, value);
}
const reg_port8_t asc_reg_port = {.read = asc_port_read, .write = asc_port_write};

// Frees all resources associated with an ASC instance
void asc_delete(asc_t *asc) {
    if (!asc)
        return;
    // Drop everything the scheduler still holds for this object before any
    // of it is torn down.
    scheduler_forget_source(asc->scheduler, asc);
    if (asc->object) {
        // sound_object_delete(), not a hand-rolled detach-and-delete: the node
        // owns a malloc'd sound_surface_t copy AND an attached detail child
        // (machine.sound.asc), and plain object_delete() frees neither -- it is
        // not recursive.  sound.c has always called this; asc.c grew its own
        // three lines and leaked both on every teardown.
        sound_object_delete(asc->object);
        asc->object = NULL;
    }
    free(asc);
}

// ============================================================================
// Lifecycle: Checkpointing
// ============================================================================

// Saves ASC plain-data state to a checkpoint (everything before the pointer fields)
void asc_checkpoint(asc_t *restrict asc, checkpoint_t *checkpoint) {
    if (!asc || !checkpoint)
        return;
    checkpoint_save_prefix(checkpoint, asc, asc_t);
}

// ============================================================================
// Wiring
// ============================================================================

// The interrupt output (see the header).
line_t *asc_irq(asc_t *asc) {
    return &asc->irq;
}

// Selects the board's speaker mix (SE/30 sums L+R; IIx/IIcx take left).
// Not checkpointed — machines call this unconditionally after asc_init.
void asc_set_mix(asc_t *asc, asc_mix_t mix) {
    asc->mix = mix;
}

void asc_set_version(asc_t *asc, uint8_t version) {
    asc->version = version;
}

void asc_set_easc(asc_t *asc) {
    asc->easc = true;
    asc->version = EASC_VERSION;
    asc->play_rec_a = EASC_PR_22K; // channel A: play, 22 kHz
    asc->clock_rate = 3; // reads 44.1 kHz
    audio_out_open(asc_rate_hz(asc), 1); // the stream at the fixed output rate
}

void asc_set_fifo_only(asc_t *asc) {
    asc->fifo_only = true;
    asc->mode = MODE_FIFO; // running from power-on (asc_power_on)
    asc_update_irq(asc);
}

// ============================================================================
// Object-model surface: `machine.sound` on ASC machines
// ============================================================================
//
// A read-only facade over the guest-owned chip state (rate/volume/mode),
// plus the deterministic capture surface shared with the Plus module:
// `sound.capture.*` (attached from audio_out) and `sound.match`.

static asc_t *asc_self_from(struct object *self) {
    return (asc_t *)object_data(self);
}

static DEF_GETTER(asc_attr_mode) {
    return val_uint(1, asc_self_from(self)->mode);
}

// Side-effect-free debug views of the FIFO engine, read from the model state
// directly for stall diagnosis.  (The guest-visible FIFO-IRQ status register
// 0x804 is read-clears; memory.peek inspects it through the register port's
// peek, which leaves it standing.)
static DEF_GETTER(asc_attr_fifo_count_a) {
    return val_uint(1, asc_self_from(self)->fifo_count[0]);
}
static DEF_GETTER(asc_attr_fifo_count_b) {
    return val_uint(1, asc_self_from(self)->fifo_count[1]);
}
static DEF_GETTER(asc_attr_fifo_irq_status) {
    return val_uint(1, asc_self_from(self)->fifo_irq_status);
}
static DEF_GETTER(asc_attr_fifo_armed_a) {
    return val_bool(asc_self_from(self)->fifo_above_half[0]);
}
static DEF_GETTER(asc_attr_fifo_armed_b) {
    return val_bool(asc_self_from(self)->fifo_above_half[1]);
}

// The ASC's own register view, attached as `machine.sound.asc`.  These are
// chip internals, not the shared sound contract: a machine without an ASC has
// nothing to report here, which is why they hang off a child rather than
// sitting on machine.sound (sound_surface.h).
static const member_t asc_detail_members[] = {
    {.kind = MK_ATTR,
     .name = "mode",
     .doc = "Chip mode (0 = off, 1 = FIFO, 2 = wavetable)",
     .attr = {.type = VK_UINT, .get = asc_attr_mode, .set = NULL}           },
    {.kind = MK_ATTR,
     .name = "fifo_count_a",
     .doc = "Bytes currently in FIFO A (debug view, no side effects)",
     .attr = {.type = VK_UINT, .get = asc_attr_fifo_count_a, .set = NULL}   },
    {.kind = MK_ATTR,
     .name = "fifo_count_b",
     .doc = "Bytes currently in FIFO B (debug view, no side effects)",
     .attr = {.type = VK_UINT, .get = asc_attr_fifo_count_b, .set = NULL}   },
    {.kind = MK_ATTR,
     .name = "fifo_irq_status",
     .doc = "FIFO IRQ status flags without the read-clears side effect",
     .attr = {.type = VK_UINT, .get = asc_attr_fifo_irq_status, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "fifo_armed_a",
     .doc = "Half-empty latch armed for FIFO A (filled above half since last fire)",
     .attr = {.type = VK_BOOL, .get = asc_attr_fifo_armed_a, .set = NULL}   },
    {.kind = MK_ATTR,
     .name = "fifo_armed_b",
     .doc = "Half-empty latch armed for FIFO B (filled above half since last fire)",
     .attr = {.type = VK_BOOL, .get = asc_attr_fifo_armed_b, .set = NULL}   },
};

// The FIFOs' drain (saved)
static const event_decl_t asc_events[] = {
    {"fifo_drain", true },
    {NULL,         false}
};

void asc_made(struct object_emit *e) {
    object_emit_child(e, "asc", &asc_detail_class, NULL);
}

static const class_desc_t asc_detail_class = {
    .events = asc_events,
    .name = "asc_registers",
    .members = asc_detail_members,
    .n_members = sizeof asc_detail_members / sizeof asc_detail_members[0],
};
