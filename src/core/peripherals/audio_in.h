// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// audio_in.h
// Audio input (audio_in.c), both ends of it, family-independent:
//   * the host microphone's DSP: PlainTalk conditioning and the resampler
//     from the host's capture rate to the codec's.  Platform-neutral; the
//     platform owns the transport and one audio_in_dsp_t;
//   * the guest-side source a codec's input engine pulls from: the
//     machine.audioin node (none / tone / WAV / host microphone), its gain
//     and converter dither, the level meter, the speech advisory and the
//     capture of what the source delivered.  A codec owns one and calls it
//     once per input buffer (audio_in_source_t).

#ifndef AUDIO_IN_H
#define AUDIO_IN_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct object;
struct checkpoint;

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

// ===========================================================================
// The audio-in source (machine.audioin)
// ===========================================================================

// What the source asks of the codec it feeds.
typedef struct audio_in_codec {
    uint32_t (*rate)(void *ctx); // the codec's sample rate now
    bool (*listening)(void *ctx); // the guest has sound input enabled
    void *ctx;
} audio_in_codec_t;

typedef struct audio_in_source audio_in_source_t;

// The node class (its node's data is the source), for a construct's made().
extern const struct class_desc audio_in_class;

// A source with no microphone at unity gain, its node `audioin` (with its
// `capture` child) attached under `parent`.
audio_in_source_t *audio_in_source_new(struct object *parent, const audio_in_codec_t *codec);
void audio_in_source_delete(audio_in_source_t *src);
struct object *audio_in_source_object(audio_in_source_t *src);

// Fill `stage` with `nframes` interleaved stereo frames at `rate` from the
// selected source, with the harness gain and the converter's dither.
void audio_in_source_pull(audio_in_source_t *src, int16_t *stage, uint32_t nframes, uint32_t rate);
// The source taps, on the pulled samples ahead of the codec's A/D gain: the
// capture and the advisory.  `adgain_x65536` is the gain the codec applies
// next (the advisory predicts clipping at the converter from it, and the
// meter reports it).
void audio_in_source_tap(audio_in_source_t *src, const int16_t *stage, uint32_t nframes, uint32_t rate,
                         uint32_t adgain_x65536);
// The level meter, on the samples the DMA deposits (after the codec's gain).
void audio_in_source_meter(audio_in_source_t *src, const int16_t *stage, uint32_t nframes, uint32_t rate);

// The A/D gain ladder of the ASCO-family codecs (the AV Singer, the PDM
// AWACS): sixteen 1.5 dB steps upwards, 0 dB to +22.5 dB, x65536.
extern const uint32_t audio_in_adgain_x65536[16];
// Apply a left/right A/D gain (x65536) to `nframes` stereo frames, saturating.
void audio_in_apply_gain(int16_t *stage, uint32_t nframes, uint32_t gl_x65536, uint32_t gr_x65536);

// Save / restore: the source's state and the loaded WAV.  The record sizes a
// codec's check lists: the state, then the WAV blob's length word.
void audio_in_source_checkpoint(const audio_in_source_t *src, struct checkpoint *cp);
void audio_in_source_load(audio_in_source_t *src, struct checkpoint *cp);
extern const uint64_t audio_in_source_saved_size;

#endif // AUDIO_IN_H
