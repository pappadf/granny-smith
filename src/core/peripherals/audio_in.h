// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// audio_in.h
// The host microphone's DSP (audio_in.c): PlainTalk conditioning and the
// resampler from the host's capture rate to the codec's.  Platform-neutral;
// the platform owns the transport and one audio_in_dsp_t.

#ifndef AUDIO_IN_H
#define AUDIO_IN_H

#include <stdint.h>

// The conditioner's state: the 100 Hz high-pass, the PlainTalk channel, the
// tilt split, and the sensitivity and tilt normalisers' running estimates.
typedef struct audio_in_cond {
    float hp_x1, hp_x2, hp_y1, hp_y2; // 100 Hz Butterworth state
    float ch_y1; // PlainTalk channel one-pole state
    float lo_y1; // tilt split one-pole state (shared measure/apply)
    float gain; // the sensitivity normaliser's current gain
    float floor_est; // running noise floor (RMS counts)
    float level_est; // running voiced level (RMS counts)
    float bal_est; // running voiced hi/lo band balance
    float shelf; // tilt corrector's current high-shelf gain (1 = neutral)
    uint32_t voiced_blocks; // voiced blocks seen since the stream opened
    uint32_t voiced_run; // CONSECUTIVE voiced blocks (reset by silence)
    int primed;
} audio_in_cond_t;

#define AUDIO_IN_RS_TAPS   48 // taps per output sample (even)
#define AUDIO_IN_RS_PHASES 128 // fractional positions the bank is sampled at

// A microphone's DSP: the conditioner, the high-pass's coefficients (for the
// rate they were designed at), and the resampler's filter bank and tail.
typedef struct audio_in_dsp {
    audio_in_cond_t cond;
    struct {
        float b0, b1, b2, a1, a2;
        uint32_t rate;
    } hp;
    struct {
        float h[AUDIO_IN_RS_PHASES][AUDIO_IN_RS_TAPS];
        uint32_t src, dst; // the ratio the bank was designed for
        int16_t hist[AUDIO_IN_RS_TAPS]; // input tail from the previous block
    } rs;
} audio_in_dsp_t;

// Condition `n` mono samples at `rate` Hz in place: 100 Hz high-pass, the
// PlainTalk channel, the sensitivity and spectral-tilt normalisers.
void audio_in_condition(audio_in_dsp_t *d, int16_t *s, uint32_t n, uint32_t rate);

// Resample `need` conditioned mono samples in `in` at `src` Hz to `frames`
// output samples at `dst` Hz, fanned out to both channels of `lr`.
void audio_in_resample(audio_in_dsp_t *d, const int16_t *in, uint32_t need, int16_t *lr, uint32_t frames, uint32_t src,
                       uint32_t dst);

// Both, in order: what the platform does with each block it hands the guest.
void audio_in_process(audio_in_dsp_t *d, int16_t *block, uint32_t need, int16_t *lr, uint32_t frames, uint32_t src,
                      uint32_t dst);

// Forget the microphone: the next block re-seeds the conditioner, and the
// resampler starts with an empty tail.
void audio_in_reset(audio_in_dsp_t *d);

#endif // AUDIO_IN_H
