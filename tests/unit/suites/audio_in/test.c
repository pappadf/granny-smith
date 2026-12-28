// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// Unit tests for audio_in.c.  The host microphone's DSP: the 100 Hz
// high-pass removes a DC offset, the sensitivity normaliser brings voiced
// speech-level input to the PlainTalk target and holds its gain through
// silence, the resampler passes a speech-band tone at unity and rejects
// what would alias, equal rates pass through, and a reset re-seeds.  The
// guest-side source: silence is the converter's dither alone, the tone is
// the deterministic sawtooth, the gain scales it, the meter reports a
// quarter-second window, and `listening` is the codec's input gate.

#include "audio_in.h"
#include "object.h"
#include "test_assert.h"
#include "value.h"

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define PI 3.14159265358979323846

static audio_in_dsp_t g_d;

// RMS of n samples
static double rms(const int16_t *s, uint32_t n) {
    double a = 0;
    for (uint32_t i = 0; i < n; i++)
        a += (double)s[i] * s[i];
    return sqrt(a / n);
}

// RMS of the left channel of n stereo pairs, skipping the first `skip`
static double rms_l(const int16_t *lr, uint32_t n, uint32_t skip) {
    double a = 0;
    for (uint32_t i = skip; i < n; i++)
        a += (double)lr[2 * i] * lr[2 * i];
    return sqrt(a / (n - skip));
}

// A block of a tone: `amp` peak at `hz`, sample rate `rate`, starting at sample `t0`
static void tone(int16_t *s, uint32_t n, double hz, double amp, uint32_t rate, uint32_t t0) {
    for (uint32_t i = 0; i < n; i++)
        s[i] = (int16_t)lrint(amp * sin(2 * PI * hz * (t0 + i) / rate));
}

TEST(highpass_removes_dc) {
    memset(&g_d, 0, sizeof g_d);
    int16_t s[480];
    // A DC offset under a quiet room: after a second the offset is gone
    for (int b = 0; b < 100; b++) {
        for (int i = 0; i < 480; i++)
            s[i] = 3000;
        audio_in_condition(&g_d, s, 480, 48000);
    }
    double mean = 0;
    for (int i = 0; i < 480; i++)
        mean += s[i];
    ASSERT_TRUE(fabs(mean / 480) < 4.0);
}

TEST(normaliser_reaches_the_target_and_holds_in_silence) {
    memset(&g_d, 0, sizeof g_d);
    static int16_t s[480];
    // Room tone first, so the floor is learned low
    for (int b = 0; b < 20; b++) {
        for (int i = 0; i < 480; i++)
            s[i] = (int16_t)((i * 7919) % 31 - 15);
        audio_in_condition(&g_d, s, 480, 48000);
    }
    // A loud "voice" (a 500 Hz tone 20 dB hot): the gain comes down to the target
    for (int b = 0; b < 100; b++) {
        tone(s, 480, 500, 12000, 48000, (uint32_t)b * 480);
        audio_in_condition(&g_d, s, 480, 48000);
    }
    // PlainTalk target: 0.150 Vpp of 1.7176 Vpp full scale, RMS = pp/4
    double target = 0.150 / 1.7176 * 65536.0 * 0.25;
    double got = rms(s, 480);
    ASSERT_TRUE(got > target * 0.7 && got < target * 1.4);
    float gain = g_d.cond.gain;
    ASSERT_TRUE(gain < 1.0f);
    // Silence holds the gain: it does not wind up into the noise floor
    for (int b = 0; b < 100; b++) {
        memset(s, 0, sizeof s);
        audio_in_condition(&g_d, s, 480, 48000);
    }
    ASSERT_TRUE(fabsf(g_d.cond.gain - gain) < 0.001f);
}

TEST(resampler_passes_speech_and_rejects_alias) {
    memset(&g_d, 0, sizeof g_d);
    static int16_t in[960], out[2 * 480];
    // 48 -> 24 kHz, a 1 kHz tone: comes through at its level
    double in_rms = 0, out_rms = 0;
    for (int b = 0; b < 10; b++) {
        tone(in, 960, 1000, 8000, 48000, (uint32_t)b * 960);
        audio_in_resample(&g_d, in, 960, out, 480, 48000, 24000);
        in_rms = rms(in, 960);
        out_rms = rms_l(out, 480, 0);
    }
    ASSERT_TRUE(fabs(20 * log10(out_rms / in_rms)) < 0.5);
    // A 16 kHz tone would fold onto 8 kHz: it is attenuated past 40 dB
    memset(&g_d, 0, sizeof g_d);
    for (int b = 0; b < 10; b++) {
        tone(in, 960, 16000, 8000, 48000, (uint32_t)b * 960);
        audio_in_resample(&g_d, in, 960, out, 480, 48000, 24000);
        in_rms = rms(in, 960);
        out_rms = rms_l(out, 480, 0);
    }
    ASSERT_TRUE(20 * log10(out_rms / in_rms) < -40);
    // The stereo pair carries the same sample twice
    for (int i = 0; i < 480; i++)
        ASSERT_EQ_INT(out[2 * i], out[2 * i + 1]);
}

TEST(equal_rates_pass_through_and_reset_reseeds) {
    memset(&g_d, 0, sizeof g_d);
    int16_t block[240], lr[480];
    for (int b = 0; b < 30; b++) {
        tone(block, 240, 700, 9000, 24000, (uint32_t)b * 240);
        int16_t copy[240];
        memcpy(copy, block, sizeof copy);
        audio_in_process(&g_d, block, 240, lr, 240, 24000, 24000);
        // Conditioned in place, then copied to both channels unresampled
        for (int i = 0; i < 240; i++) {
            ASSERT_EQ_INT(lr[2 * i], block[i]);
            ASSERT_EQ_INT(lr[2 * i + 1], block[i]);
        }
    }
    ASSERT_TRUE(g_d.cond.primed);
    audio_in_reset(&g_d);
    ASSERT_TRUE(!g_d.cond.primed);
    ASSERT_TRUE(g_d.cond.gain == 0.0f);
}

// ============================================================================
// The source
// ============================================================================

// The platform's microphone: absent
bool platform_audio_in_connected(void) {
    return false;
}
bool platform_audio_in_frames(int16_t *lr, uint32_t frames, uint32_t rate) {
    (void)rate;
    memset(lr, 0, (size_t)frames * 2 * sizeof *lr);
    return false;
}
bool platform_audio_in_debug(char *buf, size_t buflen) {
    (void)buf, (void)buflen;
    return false;
}
void platform_audio_in_injected(const char *path) {
    (void)path;
}
// The capture's WAV writer (audio_out.c): not exercised here
int audio_wav_write(const char *path, const int16_t *samples, size_t nsamples, uint32_t rate, int channels) {
    (void)path, (void)samples, (void)nsamples, (void)rate, (void)channels;
    return -1;
}

#define SRC_RATE 24000u
static bool s_listening;
static uint32_t codec_rate(void *ctx) {
    (void)ctx;
    return SRC_RATE;
}
static bool codec_listening(void *ctx) {
    (void)ctx;
    return s_listening;
}
static const audio_in_codec_t k_codec = {.rate = codec_rate, .listening = codec_listening};

// A member of `o`'s class by name
static const member_t *member(struct object *o, const char *name) {
    const class_desc_t *c = object_class(o);
    for (size_t i = 0; i < c->n_members; i++)
        if (strcmp(c->members[i].name, name) == 0)
            return &c->members[i];
    ASSERT_TRUE(0);
    return NULL;
}
static void set_attr(struct object *o, const char *name, value_t v) {
    const member_t *m = member(o, name);
    value_t r = m->attr.set(o, m, v);
    ASSERT_TRUE(r.kind != VK_ERROR);
    value_free(&r);
}
static value_t get_attr(struct object *o, const char *name) {
    const member_t *m = member(o, name);
    return m->attr.get(o, m);
}

static int16_t g_stage[2 * 6000];

static void source_silence_is_dither(void) {
    audio_in_source_t *a = audio_in_source_new(NULL, &k_codec);
    ASSERT_TRUE(a != NULL);
    value_t v = get_attr(audio_in_source_object(a), "source");
    ASSERT_TRUE(strcmp(v.s, "none") == 0);
    value_free(&v);
    audio_in_source_pull(a, g_stage, 240, SRC_RATE);
    int nonzero = 0;
    for (int i = 0; i < 480; i++) {
        ASSERT_TRUE(g_stage[i] >= -1 && g_stage[i] <= 1);
        nonzero += g_stage[i] != 0;
    }
    ASSERT_TRUE(nonzero > 100); // never a run of exact zeros
    v = get_attr(audio_in_source_object(a), "samples");
    ASSERT_EQ_INT(v.u, 240);
    audio_in_source_delete(a);
}

static void source_tone_is_deterministic_and_gained(void) {
    audio_in_source_t *a = audio_in_source_new(NULL, &k_codec);
    audio_in_source_t *b = audio_in_source_new(NULL, &k_codec);
    set_attr(audio_in_source_object(a), "source", val_str("tone"));
    set_attr(audio_in_source_object(b), "source", val_str("tone"));
    static int16_t other[2 * 6000];
    audio_in_source_pull(a, g_stage, 240, SRC_RATE);
    audio_in_source_pull(b, other, 240, SRC_RATE);
    ASSERT_TRUE(memcmp(g_stage, other, 480 * sizeof(int16_t)) == 0);
    // The 600 Hz sawtooth: 40 samples a period at 24 kHz, -12000 at phase 0
    ASSERT_TRUE(abs(g_stage[0] + 12000) <= 1);
    ASSERT_TRUE(abs(g_stage[20 * 2] - 0) <= 1);
    // Gain 50 %: half the amplitude
    set_attr(audio_in_source_object(b), "gain", val_uint(2, 50));
    audio_in_source_pull(b, other, 40, SRC_RATE); // phase 240 % 40 = 0
    ASSERT_TRUE(abs(other[0] + 6000) <= 1);
    audio_in_source_delete(a);
    audio_in_source_delete(b);
}

static void source_meter_and_listening(void) {
    audio_in_source_t *a = audio_in_source_new(NULL, &k_codec);
    struct object *o = audio_in_source_object(a);
    set_attr(o, "source", val_str("tone"));
    // A quarter second of tone completes one meter window
    for (int i = 0; i < 25; i++) {
        audio_in_source_pull(a, g_stage, 240, SRC_RATE);
        audio_in_source_tap(a, g_stage, 240, SRC_RATE, 65536);
        audio_in_source_meter(a, g_stage, 240, SRC_RATE);
    }
    value_t peak = get_attr(o, "peak"), level = get_attr(o, "level");
    ASSERT_TRUE(peak.i >= 11999 && peak.i <= 12001);
    // A sawtooth's RMS is its amplitude / sqrt(3)
    ASSERT_TRUE(level.i > 6900 && level.i < 6960);
    value_t listening = get_attr(o, "listening");
    ASSERT_TRUE(!listening.b);
    s_listening = true;
    listening = get_attr(o, "listening");
    ASSERT_TRUE(listening.b);
    audio_in_source_delete(a);
}

int main(void) {
    RUN(source_silence_is_dither);
    RUN(source_tone_is_deterministic_and_gained);
    RUN(source_meter_and_listening);
    RUN(highpass_removes_dc);
    RUN(normaliser_reaches_the_target_and_holds_in_silence);
    RUN(resampler_passes_speech_and_rejects_alias);
    RUN(equal_rates_pass_through_and_reset_reseeds);
    fprintf(stderr, "audio_in: all tests passed\n");
    return 0;
}
