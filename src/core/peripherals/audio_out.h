// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// audio_out.h
// The single host-facing audio output stream shared by every machine's sound
// frontend (Plus PWM scan, ASC), plus the deterministic capture sink used by
// headless golden-WAV integration tests (the audio analog of screen.match).
//
// Producers (chip models / VBL scans) push int16 frames in *emulated* time;
// everything real-time (resampling, rate trim, concealment) lives behind the
// platform_audio_* boundary. The capture sink records the producer output at
// guest rate, ahead of any host resampling, so captures are bit-reproducible
// for a given instruction budget and identical across hosts and CI.
//
// One rule for every engine: a pushed frame is what the machine's speaker
// plays, the guest's volume already applied (the codecs' attenuation, the
// Plus's and the ASC's 3-bit volume through audio_volume_apply).  A capture
// or a recording therefore follows the guest's volume, and the host plays
// the frames as they come.

#ifndef AUDIO_OUT_H
#define AUDIO_OUT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "value.h"

struct object;

// --- Stream (producer-facing wrapper over platform_audio_*) ---------------

// Writes interleaved int16 samples as a canonical PCM WAV. 0 on success,
// a negative errno on I/O error. Shared with the input-side capture in singer.c so both
// produce byte-identical files (one's output is fed back through the other).
int audio_wav_write(const char *path, const int16_t *samples, size_t nsamples, uint32_t rate, int channels);

// Reads a PCM int16 WAV (what audio_wav_write writes): 0 with malloc'd
// interleaved *samples (*nsamples of them), the rate and channel count; a negative errno
// with the reason in errbuf.  Shared with the recorder's reader (record_class.c).
int audio_wav_read(const char *path, int16_t **samples, size_t *nsamples, uint32_t *rate, int *channels, char *errbuf,
                   size_t errlen);

// Opens (or re-parameterizes) the host audio stream: source sample rate in Hz
// and channel count (1 = mono, 2 = interleaved stereo).
void audio_out_open(uint32_t src_rate_hz, int channels);

// Changes the source sample rate mid-stream (e.g. ascClockRate write).
// Host-side this is a stream restart: trim to target depth, brief gain ramp.
void audio_out_set_rate(uint32_t src_rate_hz);

// Pushes nframes interleaved int16 frames at the current source rate, the
// guest's volume already applied (see the top of the file).
void audio_out_push(const int16_t *frames, int nframes);

// A second sink beside the capture: called with every push, its channel
// count and the stream's rate (the screen recorder, record.h).  NULL removes
// it.
typedef void (*audio_out_sink_t)(const int16_t *frames, int nframes, int channels, uint32_t rate);
void audio_out_set_record_sink(audio_out_sink_t sink);

// Current stream parameters (0 / 0 before the first open).
uint32_t audio_out_rate(void);
int audio_out_channels(void);

// --- Producer helpers --------------------------------------------------------

// Re-parameterizes the stream only when the engine's rate moved: each
// engine checks before every push, and a set_rate is a host stream restart.
static inline void audio_out_ensure_rate(uint32_t src_rate_hz) {
    if (audio_out_rate() != src_rate_hz)
        audio_out_set_rate(src_rate_hz);
}

// Saturates a 32-bit mix or gain result to an int16 sample.
static inline int16_t audio_sat16(int32_t v) {
    return (int16_t)(v > INT16_MAX ? INT16_MAX : v < INT16_MIN ? INT16_MIN : v);
}

// A sample through the guest's 3-bit volume `vol_0_7` (0 silent, 7 full):
// a linear gain of vol / 7, rounded half away from zero.  The Plus PWM and
// the ASC apply it before the push; the recorder's volume argument to
// recorder.find scales a reference the same way.
static inline int16_t audio_volume_apply(int16_t s, int vol_0_7) {
    if (vol_0_7 >= 7)
        return s;
    if (vol_0_7 <= 0)
        return 0;
    int32_t p = (int32_t)s * vol_0_7 * 2;
    return (int16_t)((p + (p >= 0 ? 7 : -7)) / 14);
}

// The same for a float sample on the int16 scale (truncated toward zero).
static inline int16_t audio_sat16f(float v) {
    return (int16_t)(v < -32768.0f ? -32768.0f : (v > 32767.0f ? 32767.0f : v));
}

// What machine.sound reports of a producer's output: the frames pushed and
// the loudest |sample|.  Host-side statistics, not guest state.
typedef struct audio_meter {
    uint64_t frames;
    int32_t peak;
} audio_meter_t;

// Push `nframes` frames of `channels` interleaved samples into the host
// stream, metering them on the way: the one push every engine makes.
static inline void audio_meter_push(audio_meter_t *m, const int16_t *frames, int nframes, int channels) {
    if (nframes <= 0)
        return;
    for (int i = 0; i < nframes * channels; i++) {
        int32_t a = frames[i] < 0 ? -(int32_t)frames[i] : (int32_t)frames[i];
        if (a > m->peak)
            m->peak = a;
    }
    m->frames += (uint64_t)nframes;
    audio_out_push(frames, nframes);
}

// The mono push batch the 68K engines (Plus PWM, ASC) keep: their producers
// run per sample in emulated time, the pushes across the platform boundary
// go in blocks of AUDIO_PUSH_BATCH (64 frames: ~2.9 ms at 22 kHz, small
// against the host worklet's target depth).  Transient, not checkpointed: a
// restore drops at most AUDIO_PUSH_BATCH - 1 frames of host-side audio.
#define AUDIO_PUSH_BATCH 64
typedef struct audio_batch {
    int16_t buf[AUDIO_PUSH_BATCH];
    int count;
    audio_meter_t meter;
} audio_batch_t;

// Push and meter what the batch holds
static inline void audio_batch_flush(audio_batch_t *b) {
    audio_meter_push(&b->meter, b->buf, b->count, 1);
    b->count = 0;
}

// Add one mono frame; true when the batch is full and wants flushing
static inline bool audio_batch_put(audio_batch_t *b, int16_t sample) {
    b->buf[b->count++] = sample;
    return b->count >= AUDIO_PUSH_BATCH;
}

// The 1.5 dB-per-step D/A attenuation ladder as x65536 gains (0 = loudest,
// 15 = -22.5 dB): the ASCO 2300 / AWACS codec's and the AV Singer's, the
// same sixteen values.
extern const uint32_t audio_atten_1p5db_x65536[16];

// --- Capture sink (deterministic, guest-rate, as the speaker plays it) -----

// Starts recording pushed frames. Returns false if already recording.
bool audio_out_capture_start(void);

// Stops recording; optionally writes the capture as PCM int16 WAV to
// wav_path (NULL = keep in memory only, for a following match). Returns the
// number of frames captured, or a negative errno on error (not recording / write failed).
int64_t audio_out_capture_stop(const char *wav_path);

// True while a capture is recording.
bool audio_out_capture_active(void);

// Frames accumulated in the current or last capture.
uint64_t audio_out_capture_frames(void);

// Compares the last (stopped) capture against a golden PCM int16 WAV —
// sample-exact, zero tolerance; channels and rate must match too. On
// mismatch, reports the first divergent sample (index + timestamp) and
// writes the capture next to the golden as "<golden>.actual.wav".
// Returns val_bool(true) on match, val_err(...) otherwise, so the headless
// script runner fails the test on mismatch (same contract as screen.match).
value_t audio_out_match_value(const char *golden_wav);

// --- Object-model surface ---------------------------------------------------

// Attaches a `capture` child node (start/stop methods, active/frames attrs)
// under the given machine sound node; it is deleted with that node's tree.
// Each machine's sound node has its own: a machine's capture node goes with
// it.
struct object *audio_out_capture_attach(struct object *parent);

#endif // AUDIO_OUT_H
