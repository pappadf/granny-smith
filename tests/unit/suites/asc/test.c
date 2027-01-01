// SPDX-License-Identifier: MIT
// Copyright (c) pappadf
//
// Apple Sound Chip unit test.
//
// Links the real asc.c against recording stubs and pins three layers:
//
//  1. The ROM POST register vectors — Apple's USTNonCritTsts.a `sndrnold` /
//     `sndrdold` tables (standard old-silicon ASC, the SE/30/IIx/IIcx part):
//     every (register, data, writable-mask) tuple must read back what POST
//     expects, including the ascFifoInt write-through diagnostic case and
//     the old/new-silicon volume probe. Plus the POST SRAM pattern test in
//     wavetable mode.
//  2. The FIFO IRQ state machine — half-empty latch-on-transition (fires on
//     the downward crossing only), overflow latch on push, read-clears with
//     CB1 release, the FIFO-clear strobe, and hold-last-byte on underflow.
//  3. The sample-rate producer — int16 frame conversion, per-board speaker
//     mix (SE/30 sum vs IIx/IIcx channel A), wavetable free-run voice sum,
//     push batching, flush on mode-off, and ascClockRate rate switching.
//  4. Checkpoint restore — a running chip restored from a checkpoint does not
//     schedule a producer event of its own (F-719).

#include "asc.h"
#include "audio_out.h"
#include "checkpoint.h"
#include "memory.h"
#include "object.h"
#include "sound_surface.h"
#include "test_assert.h"
#include "value.h"
#include "via.h"

#include "stub_event_type.h"
#include <stdint.h>
#include <stdio.h>
#include <string.h>

// Register offsets from the ASC base (mirrors asc.c / SoundPrivate.a)
#define R_VERSION 0x800
#define R_MODE    0x801
#define R_CONTROL 0x802
#define R_FIFOCTL 0x803
#define R_FIFOINT 0x804
#define R_ONESHOT 0x805
#define R_VOLUME  0x806
#define R_CLOCK   0x807
#define R_WAVE    0x810

// ============================================================================
// Recording stubs
// ============================================================================

// --- scheduler: capture the producer event so tests can tick it manually ---
typedef void (*event_callback_t_local)(void *, uint64_t);
static event_callback_t_local s_cb;
static void *s_cb_src;
static uint64_t s_period; // the most recent period, in cycles
static uint64_t s_period_sum; // every scheduled period since fresh()
static uint64_t s_period_n;
static int s_cancels;
// The ASC dates its chain from each event's deadline: the stub's cycle clock
// (now), and the cycle the pending event is due at
#define STUB_FREQ 25000000u // the IIci's clock: the default rate's period carries a remainder
static double s_now;
static uint64_t s_due;
// One sample period at the rate under test (cycles): how far tick(1) moves time
static double s_sample;

event_t *scheduler_new_cpu_event_at(scheduler_t *sch, sched_event_t ev_, uint64_t data, uint64_t when) {
    (void)sch;
    (void)data;
    s_cb = (event_callback_t_local)stub_ev_callback(ev_);
    s_cb_src = stub_ev_source(ev_);
    s_period = when - (uint64_t)s_now;
    s_period_sum += s_period;
    s_period_n++;
    s_due = when;
    return NULL;
}
uint64_t scheduler_event_deadline(scheduler_t *sch) {
    (void)sch;
    return (uint64_t)s_now;
}
uint64_t scheduler_cpu_cycles(scheduler_t *sch) {
    (void)sch;
    return (uint64_t)s_now;
}
uint32_t scheduler_frequency(const scheduler_t *sch) {
    (void)sch;
    return STUB_FREQ;
}
bool has_event(scheduler_t *sch, sched_event_t ev) {
    (void)sch;
    (void)ev;
    return false;
}
void remove_event(scheduler_t *sch, sched_event_t ev_) {
    event_callback_t callback = stub_ev_callback(ev_);
    (void)callback;
    void *source = stub_ev_source(ev_);
    (void)source;
    (void)sch;
    (void)callback;
    (void)source;
    s_cb = NULL;
    s_cancels++;
}
void scheduler_forget_source(scheduler_t *sch, void *source) {
    (void)sch;
    (void)source;
}

sched_event_t scheduler_new_event_type(scheduler_t *sch, void *source, const char *event_name,
                                       event_callback_t callback) {
    (void)sch;
    (void)source;
    (void)event_name;
    (void)callback;
    return stub_event_type(source, event_name, callback);
}

// The drain period is frequency * den / num cycles, not an integer: each
// event waits the integer part or one more, the remainder carried so the mean
// is exact.
#define ASSERT_PERIOD(period) ASSERT_TRUE(s_period == (uint64_t)(period) || s_period == (uint64_t)(period) + 1)

// Sample periods (cycles) of the clock-rate settings: C16M / 704, 22,050, 44,100
#define PERIOD_MAC   (STUB_FREQ * 704.0 / 15667200.0)
#define PERIOD_22050 (STUB_FREQ / 22050.0)
#define PERIOD_44100 (STUB_FREQ / 44100.0)

// Advance emulated time by n sample periods, firing every producer event due
// by then (the drain re-schedules itself; an idle batch is one event)
static void tick(int n) {
    double target = s_now + n * s_sample + 0.5;
    while (s_cb && (double)s_due <= target) {
        s_now = (double)s_due;
        s_cb(s_cb_src, 0);
    }
    s_now = target - 0.5;
}

// --- VIA: record the CB1 interrupt line (active-low) ---
static bool s_cb1 = false;
static int s_cb1_falls;

void via_input_c(via_t *via, int port, int c, bool value) {
    (void)via;
    ASSERT_EQ_INT(port, 1);
    ASSERT_EQ_INT(c, 0);
    if (s_cb1 && !value)
        s_cb1_falls++;
    s_cb1 = value;
}

// The board's receiver: the active-high interrupt onto active-low CB1
static void asc_to_cb1(void *ctx, bool active) {
    (void)ctx;
    via_input_c((via_t *)0x1, 1, 0, !active);
}

// --- audio_out: record everything the producer pushes ---
static int16_t s_frames[65536];
static size_t s_nframes;
static int s_last_push_len;
static int s_pushes;
static uint32_t s_open_rate;
static int s_open_channels;
static uint32_t s_set_rate;

static uint32_t s_cur_rate; // the stream's rate, as audio_out_rate reports it

void audio_out_open(uint32_t src_rate_hz, int channels) {
    s_open_rate = src_rate_hz;
    s_cur_rate = src_rate_hz;
    s_open_channels = channels;
}

void audio_out_push(const int16_t *frames, int nframes) {
    memcpy(&s_frames[s_nframes], frames, (size_t)nframes * sizeof(int16_t));
    s_nframes += (size_t)nframes;
    s_last_push_len = nframes;
    s_pushes++;
}

void audio_out_set_rate(uint32_t src_rate_hz) {
    s_set_rate = src_rate_hz;
    s_cur_rate = src_rate_hz;
}

uint32_t audio_out_rate(void) {
    return s_cur_rate;
}

struct object *audio_out_capture_attach(struct object *parent) {
    (void)parent;
    return NULL;
}

value_t audio_out_match_value(const char *golden_wav) {
    (void)golden_wav;
    value_t v;
    memset(&v, 0, sizeof(v));
    return v;
}

// --- machine.sound surface: inert ------------------------------------------
// asc.c presents machine.sound through the shared surface (sound_surface.h)
// rather than its own class.  This suite links only asc.c, so the surface is
// stubbed the same way audio_out is: sound_object_new_as returns NULL, which
// asc_init already treats as "no object tree", and the ASC register model --
// the only thing under test here -- is unaffected.
struct object *sound_object_new_as(struct object *node, const sound_surface_t *s, const char *cls) {
    (void)node;
    (void)s;
    (void)cls;
    return NULL;
}
void sound_object_delete(struct object *o) {
    (void)o;
}

// --- object model / values: inert (object_new returns NULL → no attach) ---
struct object *object_new(const class_desc_t *cls, void *instance_data, const char *name) {
    (void)cls;
    (void)instance_data;
    (void)name;
    return NULL;
}
void object_delete(struct object *o) {
    (void)o;
}
void object_destroy(struct object **slot) {
    if (slot)
        *slot = NULL;
}
void object_attach(struct object *parent, struct object *child) {
    (void)parent;
    (void)child;
}
void object_detach(struct object *child) {
    (void)child;
}
void *object_data(struct object *o) {
    (void)o;
    return NULL;
}
void object_set_label(struct object *o, const char *label) {
    (void)o;
    (void)label;
}
void object_set_category(struct object *o, uint16_t category) {
    (void)o;
    (void)category;
}
void object_set_order(struct object *o, int order) {
    (void)o;
    (void)order;
}
struct object *machine_object(void) {
    return NULL;
}
value_t val_uint(uint8_t width, uint64_t u) {
    (void)width;
    (void)u;
    value_t v;
    memset(&v, 0, sizeof(v));
    return v;
}

// The object.h offset getters the class tables point at (never read here)
value_t obj_bool_field_get(struct object *self, const member_t *m) {
    (void)self;
    (void)m;
    value_t v;
    memset(&v, 0, sizeof(v));
    return v;
}
value_t obj_field_uint_get(struct object *self, const member_t *m) {
    (void)self;
    (void)m;
    value_t v;
    memset(&v, 0, sizeof(v));
    return v;
}
value_t obj_u8_field_get(struct object *self, const member_t *m) {
    (void)self;
    (void)m;
    value_t v;
    memset(&v, 0, sizeof(v));
    return v;
}
value_t val_bool(bool b) {
    (void)b;
    value_t v;
    memset(&v, 0, sizeof(v));
    return v;
}

// --- memory map / checkpoint: unused paths (asc_init gets map == NULL) ---
void memory_map_add(memory_map_t *mem, uint32_t addr, uint32_t size, const char *name, const memory_interface_t *iface,
                    void *device) {
    (void)mem;
    (void)addr;
    (void)size;
    (void)name;
    (void)iface;
    (void)device;
}
// --- checkpoint: one recording stream; a save appends, a restore replays ---
static uint8_t s_cp_buf[65536];
static size_t s_cp_w, s_cp_r;

void system_write_checkpoint_data_loc(checkpoint_t *cp, const void *data, size_t size, const char *tag,
                                      const char *file, int line) {
    (void)cp, (void)tag, (void)file, (void)line;
    ASSERT_TRUE(s_cp_w + size <= sizeof(s_cp_buf));
    memcpy(s_cp_buf + s_cp_w, data, size);
    s_cp_w += size;
}

void system_read_checkpoint_data_loc(checkpoint_t *cp, void *data, size_t size, const char *tag, const char *file,
                                     int line) {
    (void)cp, (void)tag, (void)file, (void)line;
    ASSERT_TRUE(s_cp_r + size <= s_cp_w);
    memcpy(data, s_cp_buf + s_cp_r, size);
    s_cp_r += size;
}

// ============================================================================
// Harness helpers
// ============================================================================

static asc_t *g_asc;
// The chip by its own offsets, through its register port
static uint8_t rd(uint32_t addr) {
    return asc_reg_port.read(g_asc, addr, false);
}
static void wr(uint32_t addr, uint8_t v) {
    asc_reg_port.write(g_asc, addr, v);
}

// Fresh chip wired to the stub scheduler + VIA, all recorders reset
static void fresh(void) {
    if (g_asc)
        asc_delete(g_asc);
    s_cb = NULL;
    s_cb_src = NULL;
    s_period = 0;
    s_period_sum = 0;
    s_period_n = 0;
    s_cancels = 0;
    s_now = 0;
    s_due = 0;
    s_sample = PERIOD_MAC;
    s_cb1 = false;
    s_cb1_falls = 0;
    s_nframes = 0;
    s_last_push_len = 0;
    s_pushes = 0;
    s_open_rate = 0;
    s_open_channels = 0;
    s_set_rate = 0;
    g_asc = asc_init(NULL, (scheduler_t *)0x1);
    ASSERT_TRUE(g_asc != NULL);
    // The interrupt on VIA2 CB1, active low; CB1 idles high
    via_input_c((via_t *)0x1, 1, 0, true);
    line_connect(asc_irq(g_asc), asc_to_cb1, NULL, NULL);
}

// ============================================================================
// 1. ROM POST vectors (USTNonCritTsts.a, standard ASC old silicon)
// ============================================================================

TEST(test_post_register_vectors) {
    // sndrnold / sndrdold: (register, writable-mask, data values). POST
    // writes each datum, delays, reads back through the mask, and requires
    // an exact match.
    static const uint8_t d_mode[] = {0, 1, 2, 0};
    static const uint8_t d_ctl[] = {0, 1, 2, 3, 0};
    static const uint8_t d_fifoctl[] = {0, 1, 2, 0x80, 3, 0x81, 0x82, 0x83, 0};
    static const uint8_t d_fifoint[] = {0, 1, 2, 4, 8, 0};
    static const uint8_t d_oneshot[] = {0, 0x80, 1, 2, 4, 8, 7, 0xb, 0xd, 0xe, 0xf, 0};
    static const uint8_t d_clock[] = {0, 2, 3, 0};
    static const struct {
        uint32_t reg;
        uint8_t mask;
        const uint8_t *data;
        int count;
    } vec[] = {
        {R_MODE,    0xFF, d_mode,    sizeof(d_mode)   },
        {R_CONTROL, 0x7F, d_ctl,     sizeof(d_ctl)    },
        {R_FIFOCTL, 0xFF, d_fifoctl, sizeof(d_fifoctl)},
        {R_FIFOINT, 0xFF, d_fifoint, sizeof(d_fifoint)},
        {R_ONESHOT, 0xFF, d_oneshot, sizeof(d_oneshot)},
        {R_CLOCK,   0xFF, d_clock,   sizeof(d_clock)  },
    };

    fresh();

    // POST's old/new-silicon probe: on the old part, volume bits 2-4 read
    // back as written (the discrete 344S0053 the SE/30/IIx/IIcx carry).
    wr(R_VOLUME, 0x1c);
    ASSERT_EQ_INT(rd(R_VOLUME) & 0x1c, 0x1c);

    // The version register identifies the standard ASC and is read-only
    ASSERT_EQ_INT(rd(R_VERSION), 0x00);
    wr(R_VERSION, 0x5A);
    ASSERT_EQ_INT(rd(R_VERSION), 0x00);

    for (size_t r = 0; r < sizeof(vec) / sizeof(vec[0]); r++) {
        for (int i = 0; i < vec[r].count; i++) {
            wr(vec[r].reg, vec[r].data[i]);
            uint8_t got = rd(vec[r].reg) & vec[r].mask;
            ASSERT_EQ_INT(got, vec[r].data[i]);
        }
    }
}

TEST(test_post_sram_patterns) {
    fresh();

    // POST FIFO-RAM test: mode 2 (wavetable), play mode, volume 0, then two
    // XOR patterns across the full 2 KB — SRAM must read back exactly.
    wr(R_MODE, 2);
    wr(0x80A, 0);
    wr(R_VOLUME, 0);
    static const uint8_t seeds[2] = {0x00, 0xFF};
    for (int p = 0; p < 2; p++) {
        for (int d4 = 0x7ff; d4 >= 0; d4--) {
            uint32_t a = (uint32_t)(0x7ff - d4);
            wr(a, (uint8_t)(seeds[p] ^ (d4 & 0xFF)));
        }
        for (int d4 = 0x7ff; d4 >= 0; d4--) {
            uint32_t a = (uint32_t)(0x7ff - d4);
            ASSERT_EQ_INT(rd(a), (uint8_t)(seeds[p] ^ (d4 & 0xFF)));
        }
    }
    wr(R_MODE, 0);
}

// ============================================================================
// 2. FIFO IRQ state machine
// ============================================================================

TEST(test_fifo_half_empty_latch_on_transition) {
    fresh();
    wr(R_MODE, 1); // FIFO mode: producer event scheduled
    ASSERT_TRUE(s_cb != NULL);
    ASSERT_TRUE(s_cb1); // CB1 idles high

    // Fill channel A to exactly the half threshold — no IRQ on the way up
    for (int i = 0; i < 512; i++)
        wr(0x000, (uint8_t)i);
    ASSERT_EQ_INT(s_cb1_falls, 0);
    ASSERT_EQ_INT(rd(R_FIFOINT), 0);

    // First drain tick crosses below 512 → half-empty latches, CB1 falls
    tick(1);
    ASSERT_EQ_INT(s_cb1_falls, 1);
    ASSERT_EQ_INT(rd(R_FIFOINT), 0x01); // A half-empty; read-clears
    ASSERT_TRUE(s_cb1); // read released CB1
    ASSERT_EQ_INT(rd(R_FIFOINT), 0); // cleared by the previous read

    // Draining the rest does not re-latch (fires on the crossing only)
    tick(511);
    ASSERT_EQ_INT(s_cb1_falls, 1);
    ASSERT_EQ_INT(rd(R_FIFOINT), 0);

    // Refill past the threshold and drain below again → a second latch
    for (int i = 0; i < 512; i++)
        wr(0x000, (uint8_t)i);
    tick(1);
    ASSERT_EQ_INT(s_cb1_falls, 2);
    ASSERT_EQ_INT(rd(R_FIFOINT), 0x01);
}

TEST(test_fifo_overflow_latch_and_write_through) {
    fresh();
    wr(R_MODE, 1);

    // Fill channel B: the write that fills it (byte 1024) latches the full
    // bit (ASC spec: "Fx: Occurs only when FIFO is written into"); byte 1025
    // overflows and is discarded, the bit staying set
    for (int i = 0; i < 1023; i++)
        wr(0x400, (uint8_t)i);
    ASSERT_EQ_INT(s_cb1_falls, 0);
    wr(0x400, 0x55);
    ASSERT_EQ_INT(s_cb1_falls, 1);
    wr(0x400, 0xAA);
    ASSERT_EQ_INT(s_cb1_falls, 1);
    ASSERT_EQ_INT(rd(R_FIFOINT), 0x08); // B full; read-clears + releases CB1
    ASSERT_TRUE(s_cb1);

    // MacTest's diagnostic write-through: a write to ascFifoInt is readable
    // and drives the interrupt line ($0104 case)
    wr(R_FIFOINT, 0x04);
    ASSERT_EQ_INT(s_cb1_falls, 2);
    ASSERT_EQ_INT(rd(R_FIFOINT), 0x04);
    ASSERT_TRUE(s_cb1);
}

TEST(test_fifo_clear_strobe_and_hold_last_byte) {
    fresh();
    wr(R_MODE, 1);

    // Push a byte and drain it: the DAC holds the last byte on underflow
    wr(R_VOLUME, 0xE0); // volume 7
    wr(0x000, 0xC0);
    tick(2); // 1st consumes 0xC0, 2nd underflows → repeats it
    wr(R_MODE, 0); // flush the partial batch
    ASSERT_EQ_INT((int)s_nframes, 2);
    ASSERT_EQ_INT(s_frames[0], (0xC0 - 128) << 8);
    ASSERT_EQ_INT(s_frames[1], (0xC0 - 128) << 8); // volume 7: as the DAC gives them

    // FIFO-clear strobe (bit 7 rising edge) resets fill counts: fill 600,
    // clear, fill 512 — the first tick after must cross the half threshold
    wr(R_MODE, 1);
    for (int i = 0; i < 600; i++)
        wr(0x000, 0x80);
    wr(R_FIFOCTL, 0x80);
    wr(R_FIFOCTL, 0x00);
    s_cb1_falls = 0;
    for (int i = 0; i < 512; i++)
        wr(0x000, 0x80);
    tick(1);
    ASSERT_EQ_INT(s_cb1_falls, 1);
    ASSERT_EQ_INT(rd(R_FIFOINT), 0x01);
}

// ============================================================================
// 3. The sample-rate producer
// ============================================================================

TEST(test_producer_open_batch_and_conversion) {
    fresh();

    // asc_init opened the shared stream: mono at the default rate, C16M /
    // 704 = 22,254.5 Hz, which the stream carries as 22,255
    ASSERT_EQ_INT((int)s_open_rate, 22255);
    ASSERT_EQ_INT(s_open_channels, 1);

    wr(R_MODE, 1);
    wr(R_VOLUME, 0x80); // volume 4

    // Fill A with a known ramp; mono routing (control bit 1 = 0) takes A
    wr(0x000, 0x00);
    wr(0x000, 0x80);
    wr(0x000, 0xFF);
    for (int i = 0; i < 61; i++)
        wr(0x000, 0x80);
    ASSERT_PERIOD(PERIOD_MAC); // a FIFO to play: one event per sample

    // 63 ticks: still below the batch size — nothing pushed yet
    tick(63);
    ASSERT_EQ_INT((int)s_nframes, 0);

    // 64th tick completes the batch → one push of 64 frames
    tick(1);
    ASSERT_EQ_INT((int)s_nframes, 64);
    ASSERT_EQ_INT(s_last_push_len, 64);
    // The frames carry the volume: 4/7, rounded half away from zero
    ASSERT_EQ_INT(s_frames[0], -18725); // 0x00 → full negative, -32768 * 4/7
    ASSERT_EQ_INT(s_frames[1], 0); // 0x80 → offset-binary silence
    ASSERT_EQ_INT(s_frames[2], 18578); // 0xFF → (255-128)<<8 = 32512, * 4/7
}

TEST(test_producer_stereo_mix) {
    // FIFO stereo (control bit 1): A drives left, B right. The board mix
    // folds to the speaker: channel A on IIx/IIcx, the averaged analog
    // L+R mix on the SE/30.
    fresh();
    wr(R_VOLUME, 0xE0); // volume 7: the frames as the DACs give them
    wr(R_MODE, 1);
    wr(R_CONTROL, 0x02);
    asc_set_mix(g_asc, ASC_MIX_CH_A);
    wr(0x000, 0x80); // A: silence
    wr(0x400, 0xFF); // B: full positive
    tick(1);
    wr(R_MODE, 0); // flush
    ASSERT_EQ_INT((int)s_nframes, 1);
    ASSERT_EQ_INT(s_frames[0], 0); // channel A only

    fresh();
    wr(R_VOLUME, 0xE0); // volume 7: the frames as the DACs give them
    wr(R_MODE, 1);
    wr(R_CONTROL, 0x02);
    asc_set_mix(g_asc, ASC_MIX_SUM);
    wr(0x000, 0x80);
    wr(0x400, 0xFF);
    tick(1);
    wr(R_MODE, 0);
    ASSERT_EQ_INT((int)s_nframes, 1);
    ASSERT_EQ_INT(s_frames[0], 16256); // (0 + right) / 2
}

TEST(test_producer_wavetable_free_run) {
    // Wavetable voices free-run in mode 2 (no enable gate — the boot chime
    // never touches $805). In stereo (ascChipControl bit 1) voices 0+1 sum to
    // the left channel, 2+3 to the right; each voice scales to half
    // full-scale. Table bytes are offset-binary (0x80 = zero), the same DAC
    // convention as FIFO mode.
    fresh();
    wr(R_VOLUME, 0xE0); // volume 7: the frames as the DACs give them
    wr(R_CONTROL, 0x02); // stereo
    wr(0x000, 0xC0); // voice 0 table[0] = +64
    wr(0x200, 0x80); // voice 1 table[0] = 0 (silence)
    wr(0x400, 0xFF); // voice 2 table[0] = +127
    wr(0x600, 0x80); // voice 3 table[0] = 0 (silence)
    // Zero increments keep every voice parked on table[0]

    asc_set_mix(g_asc, ASC_MIX_CH_A);
    wr(R_MODE, 2);
    tick(1);
    wr(R_MODE, 0);
    ASSERT_EQ_INT((int)s_nframes, 1);
    ASSERT_EQ_INT(s_frames[0], 64 << 7); // left pair only

    fresh();
    wr(R_VOLUME, 0xE0); // volume 7: the frames as the DACs give them
    wr(R_CONTROL, 0x02); // stereo
    wr(0x000, 0xC0);
    wr(0x200, 0x80);
    wr(0x400, 0xFF);
    wr(0x600, 0x80);
    asc_set_mix(g_asc, ASC_MIX_SUM);
    wr(R_MODE, 2);
    tick(1);
    wr(R_MODE, 0);
    ASSERT_EQ_INT((int)s_nframes, 1);
    ASSERT_EQ_INT(s_frames[0], ((64 << 7) + (127 << 7)) / 2); // (L + R) / 2

    // Mono (the power-on default): all four voices to both channels, so a
    // left-speaker board hears voices 2 and 3 too (ASC spec, "Four Voice
    // Synthesis (mono)"); the four-voice sum spans int16
    fresh();
    wr(R_VOLUME, 0xE0); // volume 7: the frames as the DACs give them
    wr(0x000, 0xC0);
    wr(0x200, 0x80);
    wr(0x400, 0xFF);
    wr(0x600, 0x80);
    asc_set_mix(g_asc, ASC_MIX_CH_A);
    wr(R_MODE, 2);
    tick(1);
    wr(R_MODE, 0);
    ASSERT_EQ_INT((int)s_nframes, 1);
    ASSERT_EQ_INT(s_frames[0], (64 + 127) << 6);

    // Phase advance: increment of 1.0 (integer step) walks the table
    fresh();
    wr(R_VOLUME, 0xE0); // volume 7: the frames as the DACs give them
    wr(R_CONTROL, 0x02); // stereo
    wr(0x000, 0x80 + 10);
    wr(0x001, 0x80 + 20);
    wr(0x002, 0x80 + 30);
    wr(0x200, 0x80); // voice 1 parked on silence
    // Voice 0 increment = 0x008000 (1.0 in 9.15 fixed point)
    wr(R_WAVE + 4, 0x00);
    wr(R_WAVE + 5, 0x00);
    wr(R_WAVE + 6, 0x80);
    wr(R_WAVE + 7, 0x00);
    asc_set_mix(g_asc, ASC_MIX_CH_A);
    wr(R_MODE, 2);
    tick(3);
    wr(R_MODE, 0);
    ASSERT_EQ_INT((int)s_nframes, 3);
    ASSERT_EQ_INT(s_frames[0], 10 << 7);
    ASSERT_EQ_INT(s_frames[1], 20 << 7);
    ASSERT_EQ_INT(s_frames[2], 30 << 7);
}

// Fills FIFO A with n bytes of silence (a FIFO with something to play keeps
// the producer at one event per sample)
static void fill_a(int n) {
    for (int i = 0; i < n; i++)
        wr(0x000, 0x80);
}

TEST(test_producer_rate_switch) {
    fresh();
    wr(R_MODE, 1);
    fill_a(1000);
    ASSERT_PERIOD(PERIOD_MAC);

    // ascClockRate = 3 → 44,100 Hz: event retimed at once; the host stream
    // moves to the new rate with the next batch pushed (audio_out_ensure_rate)
    wr(R_CLOCK, 3);
    s_sample = PERIOD_44100;
    ASSERT_PERIOD(PERIOD_44100);
    tick(64);
    ASSERT_EQ_INT((int)s_set_rate, 44100);

    // = 2 → 22,050 Hz
    wr(R_CLOCK, 2);
    s_sample = PERIOD_22050;
    ASSERT_PERIOD(PERIOD_22050);
    tick(64);
    ASSERT_EQ_INT((int)s_set_rate, 22050);

    // back to the default
    wr(R_CLOCK, 0);
    s_sample = PERIOD_MAC;
    ASSERT_PERIOD(PERIOD_MAC);
    tick(64);
    ASSERT_EQ_INT((int)s_set_rate, 22255);
}

// The default rate is C16M / 704 exactly: 153 periods are 6,875,000 ns (the
// smallest whole number of samples that is a whole number of ns), 171,875
// cycles at 25 MHz, with no drift from rounding the period down every time nor
// from the dispatch's overshoot (each period is dated from the last deadline),
// whether the producer runs per sample or idle.
TEST(test_producer_period_no_drift) {
    fresh();
    wr(R_MODE, 1);
    fill_a(1000);
    s_period_sum = 0;
    s_period_n = 0;
    tick(153);
    ASSERT_EQ_INT((int)s_period_n, 153); // per sample while there is data
    ASSERT_TRUE(s_period_sum == 171875ULL);

    // One second at 22,050 Hz is exactly one second of cycles (wavetable
    // mode: never idle, one event per sample)
    fresh();
    wr(R_MODE, 2);
    wr(R_CLOCK, 2);
    s_sample = PERIOD_22050;
    s_period_sum = 0;
    s_period_n = 0;
    tick(22050);
    ASSERT_EQ_INT((int)s_period_n, 22050);
    ASSERT_TRUE(s_period_sum == STUB_FREQ);

    // Idle (both FIFOs empty): far fewer events, the same exact time
    fresh();
    wr(R_MODE, 1);
    s_period_sum = s_due; // the first (batch) event, armed by the mode write
    s_period_n = 0;
    tick(153 * 100);
    uint64_t frames = (uint64_t)s_nframes; // every push is a full batch here
    ASSERT_EQ_INT((int)(frames % 64), 0);
    ASSERT_TRUE(s_period_n <= frames / 64 + 1);
    // The events fired cover `frames` samples, due at whole periods
    ASSERT_TRUE(s_now >= (double)(frames / 153) * 171875.0);
}

// Idle: both FIFOs empty and nothing armed.  One event covers the frames up
// to a full push batch, the frames are the per-sample ones (the last byte
// held), and a guest write inside the batch first produces the samples whose
// times have passed, then the producer goes back to one event per sample.
TEST(test_producer_idle_batch) {
    fresh();
    wr(R_MODE, 1);
    wr(R_VOLUME, 0xE0);
    wr(0x000, 0xC0); // one byte to play, then nothing
    ASSERT_PERIOD(PERIOD_MAC);
    tick(1); // plays 0xC0; the FIFO is empty: the next event covers 63 frames
    ASSERT_TRUE(s_period > 62 * 1123ULL && s_period < 64 * 1124ULL);
    uint64_t events = s_period_n;
    tick(63);
    ASSERT_EQ_INT((int)(s_period_n - events), 1); // one event for the batch
    ASSERT_EQ_INT((int)s_nframes, 64); // the batch pushed when it filled
    for (int i = 0; i < 64; i++)
        ASSERT_EQ_INT(s_frames[i], (0xC0 - 128) << 8); // held
    // A write 10 samples into the next batch: those 10 first, then this byte
    tick(10);
    ASSERT_EQ_INT((int)s_nframes, 64);
    wr(0x000, 0x40);
    ASSERT_TRUE(s_period <= 1124); // re-armed for the rest of the 11th period ...
    ASSERT_TRUE(s_due > (uint64_t)s_now);
    tick(1); // ... which plays the new byte
    wr(R_MODE, 0); // flush
    ASSERT_EQ_INT((int)s_nframes, 64 + 11);
    for (int i = 64; i < 74; i++)
        ASSERT_EQ_INT(s_frames[i], (0xC0 - 128) << 8);
    ASSERT_EQ_INT(s_frames[74], -64 * 256); // (0x40 - 128) << 8
}

TEST(test_producer_stops_when_off) {
    fresh();
    wr(R_MODE, 1);
    ASSERT_TRUE(s_cb != NULL);
    tick(10);
    wr(R_MODE, 0); // cancels the event and flushes the partial batch
    ASSERT_TRUE(s_cb == NULL);
    ASSERT_EQ_INT((int)s_nframes, 10);
    ASSERT_TRUE(s_cancels >= 1);
}

// ============================================================================
// 4. Checkpoint restore
// ============================================================================

// A restored chip's host push batch starts empty while the saved one held
// frames.  The producer's events must not notice: an idle batch runs to the
// end of the push batch as the guest's timeline counts it (checkpointed), so
// the restored chip re-arms exactly as the uninterrupted one does.
TEST(test_idle_batch_ignores_the_host_batch_after_restore) {
    fresh();
    wr(R_MODE, 1);
    wr(0x000, 0xC0); // one byte to play, then nothing
    tick(1); // the host batch holds 1 frame; the pending event covers 63
    event_callback_t_local drain = s_cb;
    uint64_t due = s_due;
    s_cp_w = s_cp_r = 0;
    asc_checkpoint(g_asc, (checkpoint_t *)0x1);
    asc_t *restored = asc_init(NULL, (scheduler_t *)0x1);
    asc_load(restored, (checkpoint_t *)0x1);

    // Both fire the pending batch at its cycle and re-arm the next one
    s_now = (double)due;
    drain(g_asc, 0);
    uint64_t uninterrupted = s_period;
    s_now = (double)due;
    drain(restored, 0);
    ASSERT_TRUE(s_period == uninterrupted);
    ASSERT_TRUE(uninterrupted > 62 * 1123ULL); // a whole idle batch, not one sample
    asc_delete(restored);
}

// A running chip's pending fifo_drain event is saved in the scheduler's
// event queue and re-inserted by scheduler_restore_events, so asc_init must
// not schedule another one when it restores a running chip (two drain chains
// would run the producer at twice the sample rate).
TEST(test_restore_running_chip_schedules_no_drain) {
    fresh();
    wr(R_MODE, 1); // FIFO mode: the producer runs
    ASSERT_TRUE(s_cb != NULL);
    tick(5);
    event_callback_t_local drain = s_cb; // asc's fifo_drain callback
    s_cp_w = s_cp_r = 0;
    asc_checkpoint(g_asc, (checkpoint_t *)0x1);
    ASSERT_TRUE(s_cp_w > 0);

    // Restore into a second instance: it is running, yet arms nothing.
    s_period_n = 0;
    asc_t *restored = asc_init(NULL, (scheduler_t *)0x1);
    asc_load(restored, (checkpoint_t *)0x1);
    ASSERT_TRUE(restored != NULL);
    ASSERT_EQ_INT((int)s_cp_r, (int)s_cp_w); // the whole saved block was read
    ASSERT_EQ_INT((int)s_period_n, 0);
    ASSERT_EQ_INT(asc_reg_port.read(restored, R_MODE, false), 1); // and it is running

    // The re-inserted event firing keeps a single chain: it re-arms exactly
    // one event, on the restored chip.
    s_cb_src = NULL;
    drain(restored, 0);
    ASSERT_EQ_INT((int)s_period_n, 1);
    ASSERT_TRUE(s_cb_src == restored);
    asc_delete(restored);
}

// ============================================================================

// A FIFO-only (V8) block drives its interrupt from the FIFO levels: it is
// asserted while either FIFO holds fewer than 512 bytes, so a Sound Manager
// waiting for it on a never-filled FIFO is woken.
TEST(test_fifo_only_level_interrupt) {
    fresh();
    asc_set_fifo_only(g_asc, false);
    asc_power_on(g_asc); // running from power-on
    ASSERT_TRUE(!s_cb1); // asserted (CB1 low) at once: both FIFOs empty
    for (int i = 0; i < 600; i++) {
        wr(0x000, 0x80);
        wr(0x400, 0x80);
    }
    ASSERT_TRUE(s_cb1); // both above half: released
    tick(100);
    ASSERT_TRUE(!s_cb1); // drained below half again
}

// A mono FIFO-only block plays channel A alone: the empty FIFO B does not hold
// the interrupt, so filling A releases it.
TEST(test_fifo_only_mono_interrupt) {
    fresh();
    asc_set_fifo_only(g_asc, true);
    asc_power_on(g_asc);
    ASSERT_TRUE(!s_cb1); // asserted: FIFO A is empty
    for (int i = 0; i < 600; i++)
        wr(0x000, 0x80);
    ASSERT_TRUE(s_cb1); // released with B still empty
    tick(100);
    ASSERT_TRUE(!s_cb1); // A drained below half again
}

// Channel B's latched status bits do not reach a mono block's interrupt
// either: the LC ROM writes back the status it read, whose level bits always
// report B empty.
TEST(test_fifo_only_mono_latched_b) {
    fresh();
    asc_set_fifo_only(g_asc, true);
    asc_power_on(g_asc);
    for (int i = 0; i < 600; i++)
        wr(0x000, 0x80);
    ASSERT_TRUE(s_cb1); // released: A is above half
    wr(0x804, 0x0C); // both of B's bits
    ASSERT_TRUE(s_cb1); // still released
    wr(0x804, 0x0D); // A's half-empty bit with them
    ASSERT_TRUE(!s_cb1); // asserted
    (void)rd(0x804);
    ASSERT_TRUE(s_cb1); // read-clear releases it
}

// ============================================================================
// 5. The Enhanced ASC (343S1036)
// ============================================================================

#define E_A       0xF00 // channel A's FIFO control block
#define E_B       0xF20 // channel B's
#define E_INCR_HI 0x04
#define E_INCR_LO 0x05
#define E_SCALE_L 0x06
#define E_SCALE_R 0x07
#define E_FIFOCTL 0x08
#define E_INTCTL  0x09
#define E_CDXA    0x10

// A fresh EASC at full volume, channel A to the left at 1.0, B silent
static void fresh_easc(void) {
    fresh();
    asc_set_easc(g_asc);
    asc_power_on(g_asc);
    s_sample = PERIOD_44100;
    wr(R_VOLUME, 0xE0);
    wr(E_A + E_SCALE_L, 0x80);
    wr(E_B + E_SCALE_L, 0x00);
}

TEST(test_easc_registers) {
    fresh_easc();
    ASSERT_EQ_INT(rd(R_VERSION), 0xB0);
    ASSERT_EQ_INT(rd(R_CLOCK), 3); // hardwired 44.1 kHz
    wr(R_CLOCK, 0);
    ASSERT_EQ_INT(rd(R_CLOCK), 3);
    ASSERT_EQ_INT(rd(0x80A), 0x02); // power-up: channel A play, 22 kHz
    ASSERT_EQ_INT((int)s_open_rate, 44100); // the stream at the fixed output rate
    // FIFO status: both empty (HF and FE set), and a read does not clear it
    ASSERT_EQ_INT(rd(R_FIFOINT), 0x0F);
    ASSERT_EQ_INT(rd(R_FIFOINT), 0x0F);
    // No wavetable mode: mode 2 does not run the chip
    wr(R_MODE, 2);
    ASSERT_TRUE(s_cb == NULL);
    wr(R_MODE, 1);
    ASSERT_TRUE(s_cb != NULL);
    // The pointers read back through the control block, and track the FIFO
    for (int i = 0; i < 0x123; i++)
        wr(0x000, 0x80);
    ASSERT_EQ_INT(rd(E_A + 0), 0x01);
    ASSERT_EQ_INT(rd(E_A + 1), 0x23);
    ASSERT_EQ_INT(rd(R_FIFOINT), 0x0D); // A less than half full (not empty), B empty
}

TEST(test_easc_level_interrupt) {
    fresh_easc();
    ASSERT_TRUE(s_cb1); // quiescent: no interrupt
    wr(R_MODE, 1);
    ASSERT_TRUE(!s_cb1); // running with both FIFOs less than half full
    wr(E_B + E_INTCTL, 1); // mask B
    ASSERT_TRUE(!s_cb1); // A still asks
    for (int i = 0; i < 600; i++)
        wr(0x000, 0x80);
    ASSERT_TRUE(s_cb1); // A above half, B masked
    rd(R_FIFOINT); // a status read does not change the line
    ASSERT_TRUE(s_cb1);
    tick(100); // drains A below half
    ASSERT_TRUE(!s_cb1);
    wr(E_A + E_INTCTL, 1); // masking A releases it
    ASSERT_TRUE(s_cb1);
    wr(E_A + E_INTCTL, 0); // and unmasking re-asserts it (a new edge)
    ASSERT_TRUE(!s_cb1);
}

TEST(test_easc_playback_scale) {
    fresh_easc();
    wr(R_MODE, 1);
    wr(0x000, 0xC0);
    wr(0x400, 0xFF);
    tick(1);
    wr(E_A + E_SCALE_L, 0x40); // A at 0.5
    wr(E_B + E_SCALE_L, 0x80); // B at 1.0 into the left as well
    wr(0x000, 0xC0);
    wr(0x400, 0x40);
    tick(1);
    wr(R_MODE, 0);
    ASSERT_EQ_INT((int)s_nframes, 2);
    ASSERT_EQ_INT(s_frames[0], 64 << 8); // A alone, the left speaker
    ASSERT_EQ_INT(s_frames[1], (32 << 8) - (64 << 8)); // A / 2 + B
}

// SRC at half the output rate: each input sample lasts two output samples,
// a DC input comes out exactly (every tap row sums to 1.0), and the FIFO
// drains at the input rate
TEST(test_easc_src) {
    fresh_easc();
    wr(E_A + E_FIFOCTL, 0x00);
    wr(E_A + E_INCR_HI, 0x80); // 0x8000: ISR / OSR = 0.5
    wr(E_A + E_INCR_LO, 0x00);
    wr(E_A + E_FIFOCTL, 0x80);
    wr(R_MODE, 1);
    for (int i = 0; i < 300; i++)
        wr(0x000, 0xC0);
    tick(64 * 4);
    ASSERT_EQ_INT((int)s_nframes, 256);
    ASSERT_EQ_INT(rd(E_A + 3) & 0xFF, 128); // read pointer: 256 outputs took 128 inputs
    for (int i = 32; i < 256; i++)
        ASSERT_EQ_INT(s_frames[i], 64 << 8); // past the history's fill: the DC level
}

// CD-XA 4:1: a parameter byte (filter, range) then 28 samples two to a byte,
// the low nibble first, each shifted to the top of 16 bits and down by the
// range, plus the filter's prediction from the last two outputs
TEST(test_easc_cdxa) {
    fresh_easc();
    wr(E_A + E_CDXA + 2, 0x00); // K1[1] = 0
    wr(E_A + E_CDXA + 3, 0x3C); // K0[1] = 60
    wr(E_A + E_FIFOCTL, 0x02); // CD-XA 4-bit, no SRC
    wr(R_MODE, 1);
    wr(0x000, 0x02); // filter 0, range 2
    wr(0x000, 0x21); // D1 = 1, D2 = 2
    wr(0x000, 0x0F); // D3 = -1, D4 = 0
    for (int i = 0; i < 12; i++) // D5..D28 = 0
        wr(0x000, 0x00);
    wr(0x000, 0x10); // next block: filter 1, range 0
    wr(0x000, 0x01); // D1 = 1, D2 = 0
    tick(30);
    wr(R_MODE, 0);
    ASSERT_EQ_INT(s_frames[0], 1024); // 1 << 12 >> 2
    ASSERT_EQ_INT(s_frames[1], 2048);
    ASSERT_EQ_INT(s_frames[2], -1024);
    ASSERT_EQ_INT(s_frames[3], 0);
    ASSERT_EQ_INT(s_frames[28], 4096); // 1 << 12, last output 0
    ASSERT_EQ_INT(s_frames[29], 3840); // 0 + 4096 * 60 / 64
}

int main(void) {
    RUN(test_post_register_vectors);
    RUN(test_post_sram_patterns);
    RUN(test_fifo_half_empty_latch_on_transition);
    RUN(test_fifo_overflow_latch_and_write_through);
    RUN(test_fifo_clear_strobe_and_hold_last_byte);
    RUN(test_producer_open_batch_and_conversion);
    RUN(test_producer_stereo_mix);
    RUN(test_producer_wavetable_free_run);
    RUN(test_producer_rate_switch);
    RUN(test_producer_period_no_drift);
    RUN(test_producer_idle_batch);
    RUN(test_producer_stops_when_off);
    RUN(test_idle_batch_ignores_the_host_batch_after_restore);
    RUN(test_restore_running_chip_schedules_no_drain);
    RUN(test_fifo_only_level_interrupt);
    RUN(test_fifo_only_mono_interrupt);
    RUN(test_fifo_only_mono_latched_b);
    RUN(test_easc_registers);
    RUN(test_easc_level_interrupt);
    RUN(test_easc_playback_scale);
    RUN(test_easc_src);
    RUN(test_easc_cdxa);
    fprintf(stderr, "asc: all tests passed\n");
    return 0;
}
