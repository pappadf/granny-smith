// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// Unit tests for audio_in.c, the host microphone's DSP: the 100 Hz
// high-pass removes a DC offset, the sensitivity normaliser brings voiced
// speech-level input to the PlainTalk target and holds its gain through
// silence, the resampler passes a speech-band tone at unity and rejects
// what would alias, equal rates pass through, and a reset re-seeds.

#include "audio_in.h"
#include "test_assert.h"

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

int main(void) {
    RUN(highpass_removes_dc);
    RUN(normaliser_reaches_the_target_and_holds_in_silence);
    RUN(resampler_passes_speech_and_rejects_alias);
    RUN(equal_rates_pass_through_and_reset_reseeds);
    fprintf(stderr, "audio_in: all tests passed\n");
    return 0;
}
