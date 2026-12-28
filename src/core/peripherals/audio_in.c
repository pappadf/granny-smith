// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// audio_in.c
// Audio input -- see audio_in.h.  Two halves:
//
//   * The host microphone's DSP, platform-neutral: the conditioning that
//     makes an arbitrary host microphone behave like the Apple PlainTalk
//     microphone the guest software was written for, and the polyphase
//     resampler from the host's capture rate to the codec's.  The platform
//     keeps the transport (the shared ring the browser fills) and calls
//     these on each block it hands the guest; the unit tier drives them
//     natively.
//   * The guest-side source (machine.audioin): what a codec's input engine
//     deposits -- silence, a tone, a loaded WAV or the host microphone --
//     with the instruments for judging it.  Every codec with an input engine
//     owns one (the AV Singer, the PDM AWACS); nothing in it is a codec's.

#include "audio_in.h"
#include "audio_out.h" // audio_sat16f, audio_wav_write

#include "checkpoint.h"
#include "common.h"
#include "log.h"
#include "object.h"
#include "object_order.h"
#include "platform_hooks.h"
#include "value.h"
#include "vbuf.h" // gs_grow

#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

LOG_CLASS(audio_in, .role = "audio_in");

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

// ===========================================================================
// Conditioning: an arbitrary browser microphone → a PlainTalk microphone
// ===========================================================================
//
// A PlainTalk mic is a line-level electret with a built-in preamp, and the
// guest's whole input chain is calibrated for it: TIL15884 gives 100-200
// mVpp for typical voiced speech against an A/D that clips at 1.44 V RMS
// (= 4.073 Vpp) at 0 dB gain, which the driver runs at +6..+7.5 dB — so
// full scale referred to the jack is 1.7-2.0 Vpp.  Getting this wrong is
// not cosmetic: assets 6-12 dB hot made Casper's AGC wind the codec gain
// down and the recognizer never matched.
//
// Browser microphones vary by tens of dB, so two things are applied here:
//
//   1. A 100 Hz high-pass.  The electret, its preamp and the codec's AC
//      coupling do not pass the proximity rumble a laptop or headset mic
//      delivers; leaving it in eats headroom in the band that matters.
//   2. A SLOW sensitivity normaliser.  This models the FIXED sensitivity of
//      the PlainTalk preamp — it exists to cancel the spread between one
//      user's microphone and another's, not to compress speech.  It tracks
//      the level of voiced frames only and moves in seconds, so it neither
//      pumps nor fights the guest's own AGC (AnalogGC → singerCtl A/D gain),
//      which adapts far faster.  Silence holds the gain rather than winding
//      it up into the noise floor.
//
//   3. The PLAINTALK CHANNEL: a fixed first-order darkening filter.  The
//      recognizer's acoustic models were trained through the PlainTalk
//      capsule and the Singer analog input path, not through a flat digital
//      channel — and the acceptance region measured on the real recognizer
//      is lopsided around flat input: +2..4 dB of extra brightness is total
//      failure while 12 dB of darkening still recognizes, i.e. flat sits at
//      the models' bright EDGE.  This filter moves every host's audio toward the channel
//      the models expect; it is host-independent because every host delivers
//      roughly flat digital audio.
//   4. A SLOW spectral-tilt normaliser.  Microphones differ in brightness
//      the way they differ in sensitivity, so this is the tilt sibling of
//      the gain normaliser and follows the same discipline learned from it:
//      voiced-blocks-only evidence, a settle phase then a slow drift, hold
//      in silence, and a hard clamp — so it can never ride the balance
//      WITHIN an utterance the way the first gain normaliser rode the
//      level.  It starts neutral: the fixed channel filter above carries
//      the systematic correction from the first word, and this stage only
//      trims the per-microphone residual over the following utterances.
//
// Deliberately NOT done here: adding a noise floor (singer.c already models
// the converter's own, and a live mic brings its own room tone), and peak
// normalisation (it is what flattens speech dynamics).

// Full scale referred to the mic jack, in volts peak-to-peak:
// 1.44 V RMS * 2*sqrt(2) / 10^(7.5/20).
#define AUDIO_IN_MIC_FS_VPP    1.7176f
#define AUDIO_IN_MIC_TARGET_PP 0.150f // middle of TIL15884's 100-200 mVpp window

// The target in int16 peak-to-peak counts.
#define AUDIO_IN_MIC_TARGET_COUNTS (AUDIO_IN_MIC_TARGET_PP / AUDIO_IN_MIC_FS_VPP * 65536.0f)

// Voiced-frame detection: a block counts toward the level estimate only if
// it is this far above the running noise floor.  Speech sits ~20 dB or more
// over room tone; anything closer is silence and must not drive the gain.
//
// The floor is SEEDED FROM THE FIRST BLOCK OBSERVED, never from a constant.
// Both constants fail, in opposite directions, and both were caught by
// micrig rather than by review:
//
//   seeded HIGH — a quiet microphone's speech never clears the threshold, so
//     no block ever counts as voiced, the normaliser never engages, and the
//     user is inaudible with nothing to indicate why;
//   seeded LOW  — a normal room's TONE clears the threshold immediately, so
//     silence is treated as speech and amplified to speech level.  That is
//     aggressive static in the guest's recorder, and it is what shipped.
//
// Seeding from observation lands in the right ballpark for either
// microphone on the first block.  The estimate then falls fast (a pause
// re-learns a lower floor within ~0.2 s) and rises slowly (a burst of speech
// never becomes "the floor"), so a mic that starts mid-word recovers as soon
// as the speaker draws breath.
#define AUDIO_IN_MIC_VOICED_OVER_FLOOR 6.0f

// The PlainTalk channel model: one-pole darkening y = (1-a)x + a*y'.
// Calibrated against the recognizer itself:
// the value must keep the reference voice recognized while moving flat input
// away from the models' bright edge.  DC gain is unity and, at 24 kHz, the
// loss at 500 Hz is ~0.1 dB, so the level normaliser's target math is
// unaffected.  It is a fixed per-sample coefficient applied at the
// producer's rate, so at 44.1 or 48 kHz its corner sits about an octave
// higher and live input reaches the guest ~1-2 dB brighter above 3 kHz than
// the 24 kHz calibration; the recognizer was measured to accept that as
// often as the calibrated path, so the constant is kept as tuned.
#define AUDIO_IN_MIC_CHANNEL_A 0.45f

// Tilt normaliser: band balance is measured around this split, and the
// corrective high-shelf is clamped to this range.  The target balance is
// what the reference asset (the voice the recognizer demonstrably accepts)
// measures through the high-pass + channel filter above — i.e. "what a
// PlainTalk microphone would have delivered", not any particular host.
#define AUDIO_IN_MIC_TILT_SPLIT_HZ 1000.0f
// The corrector is DARKEN-ONLY.  From one signal a dark microphone and a
// dark voice are indistinguishable, and a deep voice measured "too dark"
// would otherwise be corrected bright — cancelling the channel filter and
// pushing the speaker toward the models' bright cliff (this happened: a
// real speaker's balance sits well below the synthetic reference's, and
// the first live capture came back brighter than the old, unconditioned
// one).  The acceptance region is asymmetric — bright is a cliff at
// +2..4 dB, dark is tolerated past 12 dB — so only the bright direction
// needs correcting, and only darkening is safe to apply.
#define AUDIO_IN_MIC_TILT_MAX 1.0f // never brighten
#define AUDIO_IN_MIC_TILT_MIN 0.5f // up to -6 dB of darkening for bright mics
#define AUDIO_IN_MIC_BAL_TARGET                                                                                        \
    0.42f // hi/lo voiced RMS ratio of the reference asset
          // (sr-open-the-trash.wav through HP+channel)

// 2nd-order Butterworth high-pass at `fc`, recomputed when the rate moves.

// Designed in double and stored in float: the coefficients want the
// precision, the running state provably does not — micrig measures the
// designed -28.00 dB at 20 Hz either way.
static void mic_hp_design(audio_in_dsp_t *d, uint32_t rate, double fc) {
    double K = tan(M_PI * fc / (double)rate);
    double Q = 0.70710678118654752;
    double n = 1.0 / (1.0 + K / Q + K * K);
    d->hp.b0 = (float)n;
    d->hp.b1 = (float)(-2.0 * n);
    d->hp.b2 = (float)n;
    d->hp.a1 = (float)(2.0 * (K * K - 1.0) * n);
    d->hp.a2 = (float)((1.0 - K / Q + K * K) * n);
    d->hp.rate = rate;
}

void audio_in_condition(audio_in_dsp_t *d, int16_t *s, uint32_t n, uint32_t rate) {
    if (!n)
        return;
    if (d->hp.rate != rate)
        mic_hp_design(d, rate, 100.0);
    if (!d->cond.primed) {
        d->cond.gain = 1.0f;
        d->cond.floor_est = -1.0f; // seeded from the first block's RMS below
        d->cond.level_est = 0.0f;
        d->cond.bal_est = 0.0f;
        d->cond.shelf = 1.0f; // neutral: the fixed channel filter carries day one
        d->cond.voiced_blocks = 0;
        d->cond.primed = 1;
    }

    // Tilt split one-pole coefficient for this rate.
    float k2 = 1.0f - (float)exp(-2.0 * M_PI * (double)AUDIO_IN_MIC_TILT_SPLIT_HZ / (double)rate);
    // The application pass below re-runs the split filter over the same
    // samples, so it must start from the same state this pass starts from.
    float lo_state_in = d->cond.lo_y1;

    // High-pass, apply the PlainTalk channel, and measure this block's RMS
    // and band balance from the channel-filtered signal.
    double sum2 = 0.0, losum2 = 0.0, hisum2 = 0.0;
    for (uint32_t i = 0; i < n; i++) {
        float x = (float)s[i];
        float y = d->hp.b0 * x + d->hp.b1 * d->cond.hp_x1 + d->hp.b2 * d->cond.hp_x2 - d->hp.a1 * d->cond.hp_y1 -
                  d->hp.a2 * d->cond.hp_y2;
        d->cond.hp_x2 = d->cond.hp_x1;
        d->cond.hp_x1 = x;
        d->cond.hp_y2 = d->cond.hp_y1;
        d->cond.hp_y1 = y;
        // The fixed channel: unity at DC, first-order rolloff toward Nyquist.
        float c = (1.0f - AUDIO_IN_MIC_CHANNEL_A) * y + AUDIO_IN_MIC_CHANNEL_A * d->cond.ch_y1;
        d->cond.ch_y1 = c;
        // Band split for the tilt measurement (pre-shelf, i.e. the raw
        // microphone's balance as seen through the channel).
        d->cond.lo_y1 += k2 * (c - d->cond.lo_y1);
        float hi = c - d->cond.lo_y1;
        losum2 += (double)d->cond.lo_y1 * (double)d->cond.lo_y1;
        hisum2 += (double)hi * (double)hi;
        s[i] = audio_sat16f(c);
        sum2 += (double)c * (double)c;
    }
    float rms = (float)sqrt(sum2 / (double)n);
    float lo_rms = (float)sqrt(losum2 / (double)n);
    float hi_rms = (float)sqrt(hisum2 / (double)n);

    // Track the noise floor downward quickly and upward slowly, so a quiet
    // room is learned fast but a burst of speech never becomes "the floor".
    if (d->cond.floor_est < 0.0f)
        d->cond.floor_est = rms; // first block: seed from what is actually there
    else if (rms < d->cond.floor_est)
        d->cond.floor_est += (rms - d->cond.floor_est) * 0.05f;
    else
        d->cond.floor_est += (rms - d->cond.floor_est) * 0.002f;
    if (d->cond.floor_est < 4.0f)
        d->cond.floor_est = 4.0f;

    // Only voiced blocks move the level estimate; silence holds it.
    //
    // The estimate tracks the UPPER envelope — fast up, slow down — because
    // "this microphone's sensitivity" means the level of representative
    // voiced speech, and the first block over the threshold is not that.  It
    // is the onset: a measured trace of a real utterance opens at 56 counts
    // RMS and reaches 1970 three blocks later.  Seeding from that first
    // block sets the estimate 30x low, and the gain that follows from it
    // overshoots just as far.
    if (rms > d->cond.floor_est * AUDIO_IN_MIC_VOICED_OVER_FLOOR) {
        if (d->cond.level_est <= 0.0f)
            d->cond.level_est = rms;
        else if (rms > d->cond.level_est)
            d->cond.level_est += (rms - d->cond.level_est) * 0.5f; // attack
        else
            d->cond.level_est += (rms - d->cond.level_est) * 0.05f; // release
        d->cond.voiced_blocks++;
        d->cond.voiced_run++;

        // Track this microphone's spectral balance — but only from blocks
        // whose balance is PLAUSIBLE FOR SPEECH.  Voiced speech through any
        // reasonable microphone lands within a couple of octaves of the
        // reference balance; a test tone, a hum, or hiss lands decades away
        // (a 500 Hz tone over hiss measures ~0.01, a whistle ~100).  Such
        // blocks must hold the estimate, not slam the shelf to its clamp.
        // Three further guards, each caught by a rig check:
        //   - both bands clearly above the noise floor (a tone's "other
        //     band" is the room hiss AT the floor, and tone/hiss can land
        //     anywhere, including inside the balance gate);
        //   - a run of ≥3 consecutive voiced blocks (an isolated click or a
        //     burst edge is broadband for one block and looks speech-like);
        //   - the balance gate itself.
        if (d->cond.voiced_run >= 3 && lo_rms > d->cond.floor_est * 1.5f && hi_rms > d->cond.floor_est * 1.5f) {
            float bal = hi_rms / lo_rms;
            if (bal > 0.08f && bal < 5.0f) {
                if (d->cond.bal_est <= 0.0f)
                    d->cond.bal_est = bal;
                else
                    d->cond.bal_est += (bal - d->cond.bal_est) * (d->cond.voiced_blocks < 20 ? 0.3f : 0.05f);
            }
        }
    } else {
        d->cond.voiced_run = 0;
    }

    // Move the gain toward what puts the voiced level at the target.  A
    // speech RMS of about a quarter of the peak-to-peak is the usual crest
    // for ordinary speech, which is what the target window describes.
    //
    // ESTABLISH THE SENSITIVITY WITHIN THE FIRST FEW BLOCKS, then hold it.
    // This models a fixed preamp, so what it must never do is ride the
    // level WITHIN an utterance — and starting at unity and crawling at 2%
    // a block (a ~0.5 s time constant) did exactly that, because the crawl
    // and the utterance are the same length.  Measured on a live capture of
    // a known-good clip: the path was 25 dB down at speech onset, still
    // 18 dB down 300 ms in, and +6 dB by the end.  The AVERAGE level came
    // out right (voiced RMS 1001 against the asset's 1143) while the
    // dynamics were destroyed, and the casualty was the first word.  For a
    // recognizer listening for an attention word, eating the first word is
    // total failure: Casper never matched, and never even printed "Pardon
    // me?", because it never heard "Computer".
    //
    // Jumping straight to the target on the FIRST voiced block is not the
    // answer either — that block is the onset, so the jump lands ~30x too
    // high and then decays, which is the same defect with the sign flipped.
    // What works is the upper-envelope estimate above plus a fast settle
    // over the first 200 ms, which converges within a few blocks and is not
    // hostage to any single one.
    // Three voiced blocks (30 ms) before touching the gain at all: one block
    // is the onset and nothing else, and acting on it alone still threw a
    // 14x spike before the envelope pulled it back.
    if (d->cond.level_est > 0.0f && d->cond.voiced_blocks >= 3) {
        float want = (AUDIO_IN_MIC_TARGET_COUNTS * 0.25f) / d->cond.level_est;
        if (want > 64.0f)
            want = 64.0f; // don't chase a dead microphone into hiss
        if (want < 0.02f)
            want = 0.02f;
        d->cond.gain += (want - d->cond.gain) * (d->cond.voiced_blocks < 20 ? 0.5f : 0.02f);
    }

    // Move the shelf toward what corrects this microphone's balance to the
    // reference target.  Unlike the gain there is NO fast-settle phase: the
    // fixed channel filter already carries the systematic correction from
    // the first word, so this stage may converge gently across an utterance
    // or two.  A fast phase here would re-create the ride-within-the-
    // utterance defect the gain normaliser was cured of — in spectrum
    // instead of level.
    if (d->cond.bal_est > 0.0f && d->cond.voiced_blocks >= 3) {
        float want = AUDIO_IN_MIC_BAL_TARGET / d->cond.bal_est;
        if (want > AUDIO_IN_MIC_TILT_MAX)
            want = AUDIO_IN_MIC_TILT_MAX;
        if (want < AUDIO_IN_MIC_TILT_MIN)
            want = AUDIO_IN_MIC_TILT_MIN;
        // 0.004 per 10 ms block ≈ a 2.5 s time constant of VOICED audio:
        // most of one utterance passes before half the correction is in.
        d->cond.shelf += (want - d->cond.shelf) * 0.004f;
    }

    // Apply the corrective high-shelf (y = lo + shelf*hi, re-splitting from
    // the same state the measurement pass started from) and the gain.
    float lo = lo_state_in;
    for (uint32_t i = 0; i < n; i++) {
        float x = (float)s[i];
        lo += k2 * (x - lo);
        float v = (lo + d->cond.shelf * (x - lo)) * d->cond.gain;
        s[i] = audio_sat16f(v);
    }
}

// ===========================================================================
// Rate conversion: browser rate → codec rate
// ===========================================================================
//
// The AudioContext runs at the browser's NATIVE rate (buildGraph explains
// why asking for 24 kHz yields silence on real devices), so almost every
// live capture arrives at 44.1 or 48 kHz and has to come down to the
// Singer's 24 kHz here.  What that filter does is audible, which is why it
// is not a box filter.  A box filter, measured on the box, 48→24:
//
//   passband  -1.25 dB at 8 kHz, -2.0 dB at 10 kHz   (dulls)
//   stopband  16 kHz folded onto 8 kHz only 6 dB down,
//             14 kHz onto 10 kHz only 4.3 dB down    (grit)
//
// The stopband is the real problem: everything a microphone picks up
// between 12 and 24 kHz — hiss, fans, sibilance, switching noise — landed
// back in the speech band essentially unattenuated.  At 44.1 kHz it was
// worse in a second way, because the box spanned 1 or 2 input samples
// alternately: a time-VARYING filter, which modulates as well as aliases.
//
// This is an ordinary polyphase windowed-sinc resampler: one Kaiser-
// windowed low-pass, sampled at AUDIO_IN_RS_PHASES fractional offsets, designed
// once whenever the ratio changes.  It is causal (the centre tap sits
// AUDIO_IN_RS_TAPS/2 input samples back) so it never needs samples the ring has
// not delivered, and it carries its tail across calls — the box filter
// restarted at every block boundary, which is a discontinuity per 10 ms
// frame on top of everything else.  Cost is ~11.5k multiply-adds per
// frame; the budget here is a whole 10 ms.
//
// Equal rates keep the 1:1 copy path: a mic already at the codec rate
// (and the Chromium fake device, which adopts whatever it is asked for)
// must pass through untouched rather than through a filter it does not
// need.

// Cutoff as a fraction of the lower Nyquist.  0.90 puts 48→24's corner
// (-6 dB) at 10.8 kHz; the stopband is not reached until about 13 kHz, so
// what lies between 12 and 13 kHz folds back to 11-12 kHz attenuated 23-73
// dB (-23 dB at 12 kHz, -38 dB at 12.5 kHz).  The guest's own converter is
// already 3.4 dB down at 9 kHz, so passband spent above ~11 kHz buys nothing.
#define AUDIO_IN_RS_KEEP 0.90

// Modified Bessel function of the first kind, order 0 — the Kaiser window's
// only transcendental.  The series converges in a handful of terms for the
// beta we use.
static double rs_i0(double x) {
    double s = 1.0, t = 1.0;
    for (int k = 1; k < 40; k++) {
        double q = x / (2.0 * k);
        t *= q * q;
        s += t;
        if (t < 1e-13 * s)
            break;
    }
    return s;
}

static void rs_design(audio_in_dsp_t *d, uint32_t src, uint32_t dst) {
    // beta 7.0 is about 72 dB of stopband once the transition band is
    // passed (see AUDIO_IN_RS_KEEP for the fold-back inside it).  The phase is
    // the nearest of AUDIO_IN_RS_PHASES, not interpolated: at 44.1 -> 24 kHz the
    // timing error of up to 1/128 sample costs SNR with frequency (about
    // 70 dB at 1 kHz, 58 dB at 4 kHz, 51 dB at 9 kHz); at 48 -> 24 kHz only
    // phase 0 is used and there is no such error.
    const double beta = 7.0;
    const int m = AUDIO_IN_RS_TAPS / 2;
    double fc = 0.5 * (dst < src ? (double)dst / (double)src : 1.0) * AUDIO_IN_RS_KEEP;
    double i0b = rs_i0(beta);

    for (int p = 0; p < AUDIO_IN_RS_PHASES; p++) {
        double frac = (double)p / (double)AUDIO_IN_RS_PHASES;
        double sum = 0.0;
        for (int k = 0; k < AUDIO_IN_RS_TAPS; k++) {
            // Distance, in input samples, from tap k to the point being
            // reconstructed (which sits m samples back — see the header).
            double dist = (double)(k - m) + frac;
            double x = 2.0 * fc * dist;
            double sinc = (fabs(x) < 1e-9) ? 1.0 : sin(M_PI * x) / (M_PI * x);
            double r = dist / ((double)m + 0.5); // |r| < 1 over every tap
            double w = rs_i0(beta * sqrt(1.0 - r * r)) / i0b;
            double v = sinc * w;
            d->rs.h[p][k] = (float)v;
            sum += v;
        }
        // Normalise each phase to unity DC gain.  Without this the phases
        // differ by a fraction of a dB and the difference is a periodic
        // amplitude ripple at the beat between the two rates.
        float inv = (float)(sum != 0.0 ? 1.0 / sum : 1.0);
        for (int k = 0; k < AUDIO_IN_RS_TAPS; k++)
            d->rs.h[p][k] *= inv;
    }
    d->rs.src = src;
    d->rs.dst = dst;
    memset(d->rs.hist, 0, sizeof d->rs.hist);
}

void audio_in_resample(audio_in_dsp_t *d, const int16_t *in, uint32_t need, int16_t *lr, uint32_t frames, uint32_t src,
                       uint32_t dst) {
    if (d->rs.src != src || d->rs.dst != dst)
        rs_design(d, src, dst);

    // Position is computed from `i` rather than accumulated: output g of the
    // whole stream sits at input g*need/frames, and since consecutive blocks
    // are contiguous in both, evaluating i*need/frames per block is exactly
    // that mapping with no drift.  A `pos += step` accumulator truncates
    // once per output instead, which walks ~0.0015 samples off across a
    // block and puts a discontinuity at every block boundary.
    for (uint32_t i = 0; i < frames; i++) {
        uint64_t pos = ((uint64_t)i * need << 16) / frames;
        uint32_t j = (uint32_t)(pos >> 16);
        const float *h = d->rs.h[(pos >> 9) & (AUDIO_IN_RS_PHASES - 1)];
        float acc = 0.0f;
        for (uint32_t k = 0; k < AUDIO_IN_RS_TAPS; k++) {
            int32_t n = (int32_t)j - (int32_t)k;
            acc += h[k] * (float)(n >= 0 ? in[n] : d->rs.hist[AUDIO_IN_RS_TAPS + n]);
        }
        int16_t v = audio_sat16f(acc);
        lr[i * 2] = v;
        lr[i * 2 + 1] = v;
    }

    // Carry the tail so the next block's first taps see real history.
    if (need >= AUDIO_IN_RS_TAPS) {
        memcpy(d->rs.hist, in + need - AUDIO_IN_RS_TAPS, sizeof d->rs.hist);
    } else {
        memmove(d->rs.hist, d->rs.hist + need, (AUDIO_IN_RS_TAPS - need) * sizeof(int16_t));
        memcpy(d->rs.hist + AUDIO_IN_RS_TAPS - need, in, need * sizeof(int16_t));
    }
}

// Condition `need` mono samples (in place) and deliver `frames` stereo pairs
// at `dst` Hz: a copy when the rates match, else through the resampler.
void audio_in_process(audio_in_dsp_t *d, int16_t *block, uint32_t need, int16_t *lr, uint32_t frames, uint32_t src,
                      uint32_t dst) {
    audio_in_condition(d, block, need, src);
    if (need == frames) {
        for (uint32_t i = 0; i < frames; i++) {
            lr[i * 2] = block[i];
            lr[i * 2 + 1] = block[i];
        }
    } else {
        audio_in_resample(d, block, need, lr, frames, src, dst);
    }
}

// A new microphone (or rate): the conditioner re-seeds from its first block
// and the resampler forgets the old device's tail.
void audio_in_reset(audio_in_dsp_t *d) {
    memset(&d->cond, 0, sizeof d->cond);
    memset(d->rs.hist, 0, sizeof d->rs.hist);
}

// ===========================================================================
// The audio-in source (machine.audioin)
// ===========================================================================

// Largest WAV the source loads, in stereo frames (an hour at 48 kHz): the
// bound a checkpoint restore holds the stored length to.
#define AIN_WAV_MAX_FRAMES (48000u * 3600u)

// Bytes per loaded WAV frame: interleaved stereo int16
#define AIN_WAV_FRAME_BYTES (2u * (uint32_t)sizeof(int16_t))

// Two minutes of stereo at the highest codec rate (48 kHz) -- 23 MB.  Long
// enough for any spoken diagnostic, bounded so a capture left running in a
// browser tab cannot grow until the tab dies.
#define AIN_CAP_MAX_SAMPLES ((size_t)48000 * 2 * 120)

// The selection (machine.audioin.source).
typedef enum {
    AIN_SRC_NONE = 0, // no microphone (default; input records silence)
    AIN_SRC_TONE, // deterministic sawtooth, pure function of the sample counter
    AIN_SRC_WAV, // a WAV loaded via machine.audioin.load (position checkpointed)
    AIN_SRC_HOST, // the platform microphone through the platform_audio_in seam
} ain_src_t;

struct audio_in_source {
    // --- plain data (checkpointed up to `codec`) ---
    uint8_t src; // ain_src_t
    uint8_t monitor; // periodic level logging
    uint16_t gain; // input gain in percent (100 = unity)
    uint64_t samples; // sample frames pulled since power-on (tone phase, dither)
    // The codec A/D gain the guest last selected, x65536.  The meter reports
    // it because the guest's own AGC drives it: a recording that comes back
    // flat and full-scale is explained by the ladder sitting at its top, and
    // cannot be told apart from a source problem without seeing where the
    // guest parked it.
    uint32_t adgain;
    // Input level meter (machine.audioin.monitor/level/peak).  Measured on
    // exactly the samples the DMA is about to deposit -- after the source,
    // the harness gain, the codec's A/D gain and the dither -- so it reports
    // what the GUEST actually receives, not what a source intended.  The
    // guest's recorder gains its input up hard, so a path delivering
    // nothing comes back as full-scale white noise, indistinguishable by ear
    // from one delivering rubbish; one number here separates them.
    int32_t peak; // peak |sample| in the last completed window
    int32_t level; // RMS in the last completed window
    double sumsq; // accumulator for the window in progress
    uint32_t acc_n;
    int32_t acc_peak;
    uint32_t wav_pos; // playback position in the loaded WAV (frames)
    uint32_t wav_frames; // loaded WAV length in frames (0 = none)

    // --- not checkpointed ---
    audio_in_codec_t codec;
    int16_t *wav; // loaded WAV, interleaved stereo at the codec rate
    struct object *object; // machine...audioin
    struct object *cap_object; // machine...audioin.capture

    // machine.audioin.capture -- the host's ear on what the SOURCE delivered.
    //
    // The mirror of machine.sound.capture, and the tool for a class of
    // failure that is otherwise unreachable: something that only misbehaves
    // with a real microphone, in a real browser, in front of a real person.
    // Nobody can hand over their microphone, but they can hand over the
    // samples it became -- and because this records the source stream (see
    // ain_capture), the WAV it writes goes straight back in through
    // machine.audioin.load and reproduces the session headlessly.  A live
    // capture is a debugging session, not machine state: not checkpointed.
    int16_t *cap; // interleaved stereo, malloc'd, or NULL
    size_t cap_n; // int16 samples used
    size_t cap_max; // int16 samples allocated
    uint32_t cap_rate; // codec rate latched at start
    uint8_t cap_active;
    uint8_t cap_full; // hit the cap; reported once

    // machine.audioin.advise -- a once-a-second verdict on whether the
    // incoming audio is in the shape PlainTalk's recognizer wants: two
    // bandpass filters and the per-second accumulators (ain_advise).
    uint8_t advise;
    uint32_t adv_rate; // rate the biquads were designed for
    double adv_lo_b0, adv_lo_b1, adv_lo_b2, adv_lo_a1, adv_lo_a2;
    double adv_hi_b0, adv_hi_b1, adv_hi_b2, adv_hi_a1, adv_hi_a2;
    double adv_lo_x1, adv_lo_x2, adv_lo_y1, adv_lo_y2;
    double adv_hi_x1, adv_hi_x2, adv_hi_y1, adv_hi_y2;
    double adv_lo_e, adv_hi_e; // band energy, voiced blocks only
    double adv_sumsq; // voiced RMS accumulator
    uint32_t adv_voiced_n; // voiced sample count this second
    uint32_t adv_n; // samples this second
    int32_t adv_peak; // source peak this second
    double adv_floor; // running noise-floor estimate (RMS counts)
};

// The checkpointed plain-data prefix, up to the codec's hooks
CHECKPOINT_PREFIX(audio_in_source_t, codec);
const uint64_t audio_in_source_saved_size = audio_in_source_t_cp_prefix;

static const char *ain_src_name(uint8_t mode) {
    switch (mode) {
    case AIN_SRC_TONE:
        return "tone";
    case AIN_SRC_WAV:
        return "wav";
    case AIN_SRC_HOST:
        return "host";
    default:
        return "none";
    }
}

static uint32_t ain_rate(const audio_in_source_t *a) {
    return a->codec.rate ? a->codec.rate(a->codec.ctx) : 0;
}

// True when the selected source reports a signal: the `connected` attribute.
static bool ain_connected(const audio_in_source_t *a) {
    switch (a->src) {
    case AIN_SRC_TONE:
        return true;
    case AIN_SRC_WAV:
        return a->wav_frames != 0;
    case AIN_SRC_HOST:
        return platform_audio_in_connected();
    default:
        return false;
    }
}

// The converter's noise floor.  A real codec digitises its analogue front
// end continuously, so the captured stream is never a run of mathematically
// exact zeros -- there is always about an LSB of converter and thermal noise,
// on both channels independently.  Modelling it is not cosmetic: Apple's DSP
// speech front end normalises each frame by its own envelope, and a frame of
// exact zeros drives that normalisation through a division by zero.  The
// resulting infinities land in the endpoint detector's running cepstral mean,
// which saturates and never recovers, so the recognizer stops detecting
// speech for the rest of the session.
//
// Deterministic -- a pure function of the checkpointed sample counter, so
// captures stay byte-identical across hosts and across checkpoint restore.
static void ain_dither(audio_in_source_t *a, int16_t *stage, uint32_t nframes) {
    for (uint32_t i = 0; i < nframes * 2; i++) {
        uint32_t h = (uint32_t)((a->samples * 2 + i) * 2654435761u);
        h ^= h >> 13;
        h *= 1274126177u;
        h ^= h >> 16;
        int32_t v = (int32_t)stage[i] + (int32_t)(h % 3u) - 1; // -1, 0, +1
        stage[i] = audio_sat16(v);
    }
}

void audio_in_source_pull(audio_in_source_t *a, int16_t *stage, uint32_t nframes, uint32_t rate) {
    memset(stage, 0, (size_t)nframes * 2 * sizeof(int16_t));
    switch (a->src) {
    case AIN_SRC_TONE: {
        // 600 Hz sawtooth, +-12000, integer math only (byte-determinism
        // across hosts -- no libm in the sample path).
        uint32_t period = rate / 600;
        if (period == 0)
            period = 1;
        for (uint32_t i = 0; i < nframes; i++) {
            uint32_t ph = (uint32_t)((a->samples + i) % period);
            int16_t v = (int16_t)((int32_t)ph * 24000 / (int32_t)period - 12000);
            stage[i * 2] = v;
            stage[i * 2 + 1] = v;
        }
        break;
    }
    case AIN_SRC_WAV:
        for (uint32_t i = 0; i < nframes && a->wav_pos < a->wav_frames; i++, a->wav_pos++) {
            stage[i * 2] = a->wav[(size_t)a->wav_pos * 2];
            stage[i * 2 + 1] = a->wav[(size_t)a->wav_pos * 2 + 1];
        }
        break;
    case AIN_SRC_HOST:
        platform_audio_in_frames(stage, nframes, rate);
        break;
    default:
        break;
    }
    if (a->gain != 100) {
        for (uint32_t i = 0; i < nframes * 2; i++)
            stage[i] = audio_sat16((int32_t)stage[i] * a->gain / 100);
    }
    ain_dither(a, stage, nframes);
    a->samples += nframes;
}

// ---------------------------------------------------------------------------
// machine.audioin.advise -- is this audio in the shape Casper wants?
// ---------------------------------------------------------------------------
//
// A once-a-second verdict on the incoming signal, for the case that is
// otherwise unanswerable from the outside: the user speaks, the level meter
// waves, and nothing is ever recognised.  The meter says how LOUD the input
// is; this says whether it is USABLE, which is a different question and the
// one people actually have.
//
// WHERE THE NUMBERS COME FROM -- read this before trusting a verdict.  They
// are calibrated against exactly two signals: the synthesized asset that
// the recognizer does accept (tests/data/speech/sr-open-the-trash.wav, and
// suite-av's av-sr-command row proves it), and one real user recording that
// it rejected 12 times out of 12 across two corrections.  That is a sample
// of two.  The level and clipping tests rest on documented behaviour and
// are solid; the SPECTRAL test is a heuristic drawn from a single failing
// example, so treat "tilt" as a hint about microphone technique, never as a
// specification.  Passing every check here does NOT promise recognition --
// the same recording passed all of them, spectrum-matched to the asset, and
// was still rejected.
//
//   level    Voiced RMS of the SOURCE, ahead of the codec's A/D gain.  The
//            PlainTalk contract puts typical voiced speech at 100-200 mVpp
//            (TIL15884), which is ~1400 counts of voiced RMS here; the
//            asset that works measures 1143.  Assets 6-12 dB hot were
//            rejected because the guest's AGC winds the codec gain down in
//            response, so the window is deliberately tight.
//   clip     Source peak times the CURRENT A/D gain setting.  This catches
//            the trap a plain level meter cannot: a source that looks fine
//            on its own (peak 21145, no railed samples) is hard clipped by
//            the time it reaches the converter, because the Singer's ladder
//            multiplies it by 2.37x at the driver's default.
//   tilt     Energy in 1-3 kHz relative to 200-600 Hz.  REPORTED, NOT
//            JUDGED, and that is a finding rather than laziness.  Offline,
//            averaged over a whole utterance, this separated the two
//            signals cleanly (asset -11 dB, rejected recording -20 dB).
//            Measured here -- per second, energy-weighted, over voiced
//            blocks only -- the ranges OVERLAP: the asset reads -7.0 and
//            -3.5, the rejected recording -5.3 and -9.7.  No threshold
//            separates them, so no verdict is issued.  The number is still
//            worth printing (a persistently low figure across many seconds
//            does indicate proximity effect), but a confident flag here
//            would be a detector that produces plausible wrong answers.
#define ADV_LEVEL_LO   500.0 // voiced RMS counts: quieter than this is thin
#define ADV_LEVEL_HI   2500.0 // ...louder than this is the "hot" band
#define ADV_LEVEL_WANT 1200.0 // mid-window; the working asset sits at 1143
#define ADV_CLIP_CEIL  31000 // counts after the A/D gain

// RBJ constant-0-dB-peak bandpass.
static void adv_bp(double fc, double q, uint32_t rate, double *b0, double *b1, double *b2, double *a1, double *a2) {
    double w0 = 2.0 * M_PI * fc / (double)rate;
    double alpha = sin(w0) / (2.0 * q);
    double a0 = 1.0 + alpha;
    *b0 = alpha / a0;
    *b1 = 0.0;
    *b2 = -alpha / a0;
    *a1 = (-2.0 * cos(w0)) / a0;
    *a2 = (1.0 - alpha) / a0;
}

static void adv_design(audio_in_source_t *a, uint32_t rate) {
    // 200-600 Hz and 1-3 kHz, as geometric centre + matching Q.
    adv_bp(346.0, 0.87, rate, &a->adv_lo_b0, &a->adv_lo_b1, &a->adv_lo_b2, &a->adv_lo_a1, &a->adv_lo_a2);
    adv_bp(1732.0, 0.87, rate, &a->adv_hi_b0, &a->adv_hi_b1, &a->adv_hi_b2, &a->adv_hi_a1, &a->adv_hi_a2);
    a->adv_rate = rate;
    a->adv_lo_x1 = a->adv_lo_x2 = a->adv_lo_y1 = a->adv_lo_y2 = 0.0;
    a->adv_hi_x1 = a->adv_hi_x2 = a->adv_hi_y1 = a->adv_hi_y2 = 0.0;
}

// Fold one buffer in, and emit a verdict once a second.  On the SOURCE
// samples, ahead of the A/D gain, because that is the signal the user can
// actually do something about.
static void ain_advise(audio_in_source_t *a, const int16_t *stage, uint32_t nframes, uint32_t rate) {
    if (!a->advise)
        return;
    if (a->adv_rate != rate)
        adv_design(a, rate);

    // This block's RMS decides whether it counts as speech.  Room tone must
    // not drive the level or the tilt: a quiet room would otherwise read as
    // "too quiet" forever, and its spectrum is not the speaker's.
    double sum2 = 0.0;
    int32_t pk = 0;
    for (uint32_t i = 0; i < nframes; i++) {
        double v = (double)stage[i * 2];
        sum2 += v * v;
        int32_t m = stage[i * 2] < 0 ? -stage[i * 2] : stage[i * 2];
        if (m > pk)
            pk = m;
    }
    double rms = sqrt(sum2 / (double)nframes);
    if (a->adv_floor <= 0.0)
        a->adv_floor = rms;
    else if (rms < a->adv_floor)
        a->adv_floor += (rms - a->adv_floor) * 0.05;
    else
        a->adv_floor += (rms - a->adv_floor) * 0.002;
    if (a->adv_floor < 4.0)
        a->adv_floor = 4.0;
    int voiced = rms > a->adv_floor * 6.0;

    if (pk > a->adv_peak)
        a->adv_peak = pk;
    a->adv_n += nframes;

    if (voiced) {
        a->adv_sumsq += sum2;
        a->adv_voiced_n += nframes;
        for (uint32_t i = 0; i < nframes; i++) {
            double x = (double)stage[i * 2];
            double yl = a->adv_lo_b0 * x + a->adv_lo_b1 * a->adv_lo_x1 + a->adv_lo_b2 * a->adv_lo_x2 -
                        a->adv_lo_a1 * a->adv_lo_y1 - a->adv_lo_a2 * a->adv_lo_y2;
            a->adv_lo_x2 = a->adv_lo_x1;
            a->adv_lo_x1 = x;
            a->adv_lo_y2 = a->adv_lo_y1;
            a->adv_lo_y1 = yl;
            double yh = a->adv_hi_b0 * x + a->adv_hi_b1 * a->adv_hi_x1 + a->adv_hi_b2 * a->adv_hi_x2 -
                        a->adv_hi_a1 * a->adv_hi_y1 - a->adv_hi_a2 * a->adv_hi_y2;
            a->adv_hi_x2 = a->adv_hi_x1;
            a->adv_hi_x1 = x;
            a->adv_hi_y2 = a->adv_hi_y1;
            a->adv_hi_y1 = yh;
            a->adv_lo_e += yl * yl;
            a->adv_hi_e += yh * yh;
        }
    }

    if (a->adv_n < rate)
        return;

    // A second with little speech in it gets no verdict: "silence" once a
    // second is noise in the log, none of the tests mean anything without a
    // voice to measure, and a second holding only the first syllable reads
    // as "too quiet" when the utterance is fine.
    if (a->adv_voiced_n >= rate / 5) { // at least 200 ms of speech
        double vrms = sqrt(a->adv_sumsq / (double)a->adv_voiced_n);
        double lvl_db = 20.0 * log10(vrms / ADV_LEVEL_WANT);
        double tilt = (a->adv_lo_e > 0.0 && a->adv_hi_e > 0.0) ? 10.0 * log10(a->adv_hi_e / a->adv_lo_e) : 0.0;
        int64_t after_gain = ((int64_t)a->adv_peak * (int64_t)a->adgain) >> 16;

        const char *lvl = "ok";
        if (vrms > ADV_LEVEL_HI)
            lvl = "HOT";
        else if (vrms < ADV_LEVEL_LO)
            lvl = "QUIET";
        const char *clip = after_gain >= ADV_CLIP_CEIL ? "CLIPS" : "ok";

        const char *advice = " -> in the window the recognizer wants";
        if (after_gain >= ADV_CLIP_CEIL || vrms > ADV_LEVEL_HI)
            advice = " -> too loud: move back from the mic, or lower the input level";
        else if (vrms < ADV_LEVEL_LO)
            advice = " -> too quiet: move closer, or raise the input level";

        LOG_OBJ(a->object, 3,
                "audioin advice: level %.0f rms (%+.1f dB vs target, %s)  peak %d x%.2f = %lld (%s)  "
                "tilt %+.1f dB (fyi)%s",
                vrms, lvl_db, lvl, a->adv_peak, (double)a->adgain / 65536.0, (long long)after_gain, clip, tilt, advice);
    }

    a->adv_lo_e = a->adv_hi_e = 0.0;
    a->adv_sumsq = 0.0;
    a->adv_voiced_n = 0;
    a->adv_n = 0;
    a->adv_peak = 0;
}

// Append one buffer to the capture.
//
// Called BEFORE the codec's A/D gain, which is the whole point: this records
// what the SOURCE delivered, which is exactly what machine.audioin.load
// feeds back in.  Capturing after the A/D gain would look more like "what
// the guest heard", but replaying such a file would apply the gain a second
// time (2.37x hot at the Singer's default) -- a trap that would quietly
// invalidate every comparison made with it.  The harness gain and the
// converter's dither ARE included; both are re-applied on replay, so the
// dither differs by its +-1 LSB and nothing else does.
static void ain_capture(audio_in_source_t *a, const int16_t *stage, uint32_t nframes) {
    if (!a->cap_active)
        return;
    size_t want = (size_t)nframes * 2;
    if (a->cap_n + want > AIN_CAP_MAX_SAMPLES) {
        if (!a->cap_full) {
            a->cap_full = 1;
            LOG_OBJ(a->object, 1, "audioin capture: reached the %zu-second cap, still recording nothing further",
                    AIN_CAP_MAX_SAMPLES / (2 * 48000));
        }
        return;
    }
    if (a->cap_n + want > a->cap_max) {
        int16_t *p = gs_grow(a->cap, &a->cap_max, a->cap_n + want, sizeof(int16_t), (size_t)48000 * 2 * 4);
        if (!p) {
            LOG_OBJ(a->object, 0, "audioin capture: out of memory at %zu samples, stopping", a->cap_n);
            a->cap_active = 0;
            return;
        }
        a->cap = p;
    }
    memcpy(a->cap + a->cap_n, stage, want * sizeof(int16_t));
    a->cap_n += want;
}

void audio_in_source_tap(audio_in_source_t *a, const int16_t *stage, uint32_t nframes, uint32_t rate,
                         uint32_t adgain_x65536) {
    a->adgain = adgain_x65536;
    ain_capture(a, stage, nframes);
    ain_advise(a, stage, nframes, rate);
}

void audio_in_source_meter(audio_in_source_t *a, const int16_t *stage, uint32_t nframes, uint32_t rate) {
    for (uint32_t i = 0; i < nframes; i++) {
        int32_t v = stage[i * 2];
        int32_t m = v < 0 ? -v : v;
        if (m > a->acc_peak)
            a->acc_peak = m;
        a->sumsq += (double)v * (double)v;
    }
    a->acc_n += nframes;
    // A quarter-second window: the attributes stay responsive enough to
    // watch live, and a full second would not even complete inside a short
    // scripted run.
    if (a->acc_n < rate / 4)
        return;
    a->peak = a->acc_peak;
    a->level = (int32_t)(sqrt(a->sumsq / (double)a->acc_n) + 0.5);
    if (a->monitor) { // one line per quarter-second window
        // dBFS is the readable form; the raw counts matter because the
        // converter's own dither floor is +-1, so anything at or under ~2
        // counts means NO audio is arriving, however loud it sounds later.
        double pk = a->peak > 0 ? 20.0 * log10((double)a->peak / 32768.0) : -999.0;
        double rm = a->level > 0 ? 20.0 * log10((double)a->level / 32768.0) : -999.0;
        // The platform's own view of the capture, when it has one: the
        // guest-side level says audio is missing, never which side lost it.
        char host[192];
        if (!platform_audio_in_debug(host, sizeof host))
            host[0] = 0;
        LOG_OBJ(a->object, 3, "audioin[%s]: peak %5d (%6.1f dBFS)  rms %5d (%6.1f dBFS) adgain %.2fx %s %s",
                ain_src_name(a->src), a->peak, pk, a->level, rm, (double)a->adgain / 65536.0, host,
                // The dither floor measures 3 counts once a +7.5 dB A/D gain
                // is applied, so anything at or under that is silence.
                a->peak <= 4 ? "<- SILENCE: no audio is reaching the guest" : "");
    }
    a->sumsq = 0.0;
    a->acc_n = 0;
    a->acc_peak = 0;
}

const uint32_t audio_in_adgain_x65536[16] = {
    65536,  77890,  92572,  110022, 130762, 155410, 184706, 219523,
    260904, 310084, 368536, 438006, 520571, 618700, 735326, 873937,
};

void audio_in_apply_gain(int16_t *stage, uint32_t nframes, uint32_t gl, uint32_t gr) {
    if (gl == 65536 && gr == 65536)
        return;
    for (uint32_t i = 0; i < nframes; i++) {
        // A gain of at most +22.5 dB keeps the int16 product inside int32
        stage[i * 2] = audio_sat16((int32_t)(((int64_t)stage[i * 2] * gl) >> 16));
        stage[i * 2 + 1] = audio_sat16((int32_t)(((int64_t)stage[i * 2 + 1] * gr) >> 16));
    }
}

// ---------------------------------------------------------------------------
// The selection and the WAV
// ---------------------------------------------------------------------------

static int ain_set_source(audio_in_source_t *a, const char *name) {
    if (strcmp(name, "none") == 0)
        a->src = AIN_SRC_NONE;
    else if (strcmp(name, "tone") == 0)
        a->src = AIN_SRC_TONE;
    else if (strcmp(name, "wav") == 0)
        a->src = a->wav_frames ? AIN_SRC_WAV : AIN_SRC_NONE;
    else if (strcmp(name, "host") == 0)
        a->src = AIN_SRC_HOST;
    else
        return -EINVAL;
    return 0;
}

// Minimal PCM16 WAV reader: fmt + data chunks, mono or stereo.  The samples
// are played at the codec rate, so a file at another rate plays at the wrong
// speed and pitch: say so (assets are prepared at the codec rate --
// TEST_DATA.md).
static int ain_load_wav(audio_in_source_t *a, const char *path) {
    FILE *fp = fopen(path, "rb");
    if (!fp)
        return -EIO;
    uint8_t hdr[12];
    if (fread(hdr, 1, 12, fp) != 12 || memcmp(hdr, "RIFF", 4) != 0 || memcmp(hdr + 8, "WAVE", 4) != 0) {
        fclose(fp);
        return -EIO;
    }
    uint16_t channels = 0, bits = 0;
    uint32_t rate = 0;
    uint8_t chunk[8];
    long data_off = 0;
    uint32_t data_len = 0;
    while (fread(chunk, 1, 8, fp) == 8) {
        uint32_t len = RD_LE32(chunk + 4);
        if (memcmp(chunk, "fmt ", 4) == 0 && len >= 16) {
            uint8_t fmt[16];
            if (fread(fmt, 1, 16, fp) != 16)
                break;
            channels = RD_LE16(fmt + 2);
            rate = RD_LE32(fmt + 4);
            bits = RD_LE16(fmt + 14);
            if (len > 16)
                fseek(fp, (long)((len + 1) & ~1u) - 16, SEEK_CUR); // RIFF pads odd chunks to even
        } else if (memcmp(chunk, "data", 4) == 0) {
            data_off = ftell(fp);
            data_len = len;
            fseek(fp, (long)((len + 1) & ~1u), SEEK_CUR); // padded like every chunk
        } else {
            fseek(fp, (long)((len + 1) & ~1u), SEEK_CUR);
        }
    }
    if (!data_off || bits != 16 || (channels != 1 && channels != 2)) {
        fclose(fp);
        return -EIO;
    }
    uint32_t nframes = data_len / (channels * 2u);
    // Longer than a checkpoint would take back: refuse it here instead
    if (nframes > AIN_WAV_MAX_FRAMES) {
        fclose(fp);
        return -EIO;
    }
    int16_t *buf = malloc((size_t)nframes * 2 * sizeof(int16_t));
    uint8_t *raw = malloc(data_len);
    if (!buf || !raw) {
        free(buf);
        free(raw);
        fclose(fp);
        return -EIO;
    }
    fseek(fp, data_off, SEEK_SET);
    if (fread(raw, 1, data_len, fp) != data_len) {
        free(buf);
        free(raw);
        fclose(fp);
        return -EIO;
    }
    fclose(fp);
    uint32_t codec_rate = ain_rate(a);
    if (rate != codec_rate)
        LOG_OBJ(a->object, 1, "audioin: '%s' is %u Hz but the codec runs at %u Hz: it will play at %.0f%% speed", path,
                rate, codec_rate, 100.0 * (double)codec_rate / (double)(rate ? rate : 1));
    for (uint32_t i = 0; i < nframes; i++) {
        int16_t l = (int16_t)(raw[i * channels * 2] | (raw[i * channels * 2 + 1] << 8));
        int16_t r = channels == 2 ? (int16_t)(raw[i * channels * 2 + 2] | (raw[i * channels * 2 + 3] << 8)) : l;
        buf[i * 2] = l;
        buf[i * 2 + 1] = r;
    }
    free(raw);
    free(a->wav);
    a->wav = buf;
    a->wav_frames = nframes;
    a->wav_pos = 0;
    return 0;
}

// ---------------------------------------------------------------------------
// The node: machine.audioin
// ---------------------------------------------------------------------------

static inline audio_in_source_t *ain_self(struct object *self) {
    return (audio_in_source_t *)object_data(self);
}

static DEF_GETTER(ain_attr_source_get) {
    audio_in_source_t *a = ain_self(self);
    return val_str(a ? ain_src_name(a->src) : "none");
}

static DEF_SETTER(ain_attr_source_set) {
    audio_in_source_t *a = ain_self(self);
    if (!a) {
        value_free(&in);
        return val_err("audioin not available");
    }
    if (ain_set_source(a, in.s) < 0) {
        value_t e = val_err("audioin.source: want none|tone|wav|host, got '%s'", in.s);
        value_free(&in);
        return e;
    }
    value_free(&in);
    return val_none();
}

static DEF_GETTER(ain_attr_connected) {
    audio_in_source_t *a = ain_self(self);
    return val_bool(a && ain_connected(a));
}

static DEF_GETTER(ain_attr_listening) {
    audio_in_source_t *a = ain_self(self);
    return val_bool(a && a->codec.listening && a->codec.listening(a->codec.ctx));
}

static DEF_GETTER(ain_attr_gain_get) {
    audio_in_source_t *a = ain_self(self);
    return val_uint(2, a ? a->gain : 100);
}

static DEF_SETTER(ain_attr_gain_set) {
    audio_in_source_t *a = ain_self(self);
    if (!a) {
        value_free(&in);
        return val_err("audioin not available");
    }
    if (in.u > 800) {
        value_free(&in);
        return val_err("audioin.gain: percent 0-800");
    }
    a->gain = (uint16_t)in.u;
    value_free(&in);
    return val_none();
}

static DEF_METHOD(ain_method_load) {
    audio_in_source_t *a = ain_self(self);
    if (!a || argc < 1)
        return val_err("audioin not available");
    if (ain_load_wav(a, argv[0].s) < 0)
        return val_err("audioin.load: cannot load '%s' as a PCM16 WAV", argv[0].s);
    a->src = AIN_SRC_WAV;
    return val_uint(4, a->wav_frames);
}

static DEF_METHOD(ain_method_rewind) {
    audio_in_source_t *a = ain_self(self);
    if (!a)
        return val_err("audioin not available");
    a->wav_pos = 0;
    return val_none();
}

// inject = load, plus the platform monitor hook: in the browser the same
// file is also played through the host speakers so an audience hears what
// the guest was just fed.  `load` stays silent -- tests use it.
static DEF_METHOD(ain_method_inject) {
    audio_in_source_t *a = ain_self(self);
    if (!a || argc < 1)
        return val_err("audioin not available");
    if (ain_load_wav(a, argv[0].s) < 0)
        return val_err("audioin.inject: cannot load '%s' as a PCM16 WAV", argv[0].s);
    a->src = AIN_SRC_WAV;
    platform_audio_in_injected(argv[0].s);
    return val_uint(4, a->wav_frames);
}

static DEF_SETTER(ain_attr_advise_set) {
    audio_in_source_t *a = ain_self(self);
    if (!a) {
        value_free(&in);
        return val_err("audioin not available");
    }
    a->advise = in.b ? 1 : 0;
    a->adv_n = a->adv_voiced_n = 0;
    a->adv_peak = 0;
    a->adv_sumsq = a->adv_lo_e = a->adv_hi_e = a->adv_floor = 0.0;
    value_free(&in);
    return val_none();
}

static DEF_SETTER(ain_attr_monitor_set) {
    audio_in_source_t *a = ain_self(self);
    if (!a)
        return val_err("audioin not available");
    a->monitor = in.b ? 1 : 0;
    value_free(&in);
    return val_none();
}

static const arg_decl_t ain_load_args[] = {
    {.name = "path",
     .kind = VK_STRING,
     .presentation_flags = VFLAG_PATH,
     .doc = "PCM16 WAV prepared at the codec rate (mono or stereo)"},
};

static const member_t audio_in_members[] = {
    {.kind = MK_ATTR,
     .name = "source",
     .doc = "Host audio source: none | tone | wav | host (microphone)",
     .attr = {.type = VK_STRING, .get = ain_attr_source_get, .set = ain_attr_source_set}},
    {.kind = MK_ATTR,
     .name = "connected",
     .doc = "True when the source reports a signal (the mic-present sense)",
     .attr = {.type = VK_BOOL, .get = ain_attr_connected, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "gain",
     .doc = "Input gain in percent (100 = unity; bring-up level sweeps)",
     .attr = {.type = VK_UINT, .get = ain_attr_gain_get, .set = ain_attr_gain_set}},
    {.kind = MK_ATTR,
     .name = "advise",
     .doc = "Judge the incoming audio ~1/s (level, clipping, spectrum); needs log.set class=audio_in level=3",
     .attr = {.type = VK_BOOL, OBJ_BOOL_GET(audio_in_source_t, advise), .set = ain_attr_advise_set}},
    {.kind = MK_ATTR,
     .name = "monitor",
     .doc = "Log the input level ~4/s; needs log.set class=audio_in level=3",
     .attr = {.type = VK_BOOL, OBJ_BOOL_GET(audio_in_source_t, monitor), .set = ain_attr_monitor_set}},
    {.kind = MK_ATTR,
     .name = "listening",
     .flags = M_CAT_ADVANCED,
     .doc = "True while the guest has sound input enabled: the host microphone is attached only then",
     .attr = {.type = VK_BOOL, .get = ain_attr_listening, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "level",
     .doc = "RMS of the last quarter second of input, in int16 counts (the codec's dither floor is ~1)",
     .attr = {.type = VK_INT, OBJ_INT_GET(audio_in_source_t, level), .set = NULL}},
    {.kind = MK_ATTR,
     .name = "peak",
     .doc = "Peak |sample| of the last quarter second of input, in int16 counts",
     .attr = {.type = VK_INT, OBJ_INT_GET(audio_in_source_t, peak), .set = NULL}},
    {.kind = MK_ATTR,
     .name = "samples",
     .doc = "Sample frames pulled from the source since power-on",
     .attr = {.type = VK_UINT, OBJ_U64_GET(audio_in_source_t, samples), .set = NULL}},
    {.kind = MK_ATTR,
     .name = "position",
     .doc = "Playback position in the loaded WAV (frames)",
     .attr = {.type = VK_UINT, OBJ_U32_GET(audio_in_source_t, wav_pos), .set = NULL}},
    {.kind = MK_METHOD,
     .name = "load",
     .doc = "Inject a PCM16 WAV as the microphone: selects the wav source and feeds it "
            "from the top to whatever is listening; returns its length in frames", .method = {.args = ain_load_args, .nargs = 1, .result = VK_UINT, .fn = ain_method_load}},
    {.kind = MK_METHOD,
     .name = "rewind",
     .doc = "Replay the loaded WAV from its start (no reload)",
     .method = {.args = NULL, .nargs = 0, .result = VK_NONE, .fn = ain_method_rewind}},
    {.kind = MK_METHOD,
     .name = "inject",
     .doc = "Like load, and additionally monitors the file through the host "
            "speakers (browser) so an audience hears what the guest was fed", .method = {.args = ain_load_args, .nargs = 1, .result = VK_UINT, .fn = ain_method_inject}},
};

const class_desc_t audio_in_class = {
    .name = "audio_in",
    .role = "audio_in",
    .doc = "The audio input: a WAV source, gain, level and injection into the guest",
    .members = audio_in_members,
    .n_members = sizeof(audio_in_members) / sizeof(audio_in_members[0]),
};

// ---------------------------------------------------------------------------
// machine.audioin.capture -- record what the source delivered
// ---------------------------------------------------------------------------

static DEF_GETTER(ain_cap_attr_frames) {
    audio_in_source_t *a = ain_self(self);
    return val_uint(8, a ? (uint64_t)(a->cap_n / 2) : 0);
}

static DEF_GETTER(ain_cap_attr_seconds) {
    audio_in_source_t *a = ain_self(self);
    uint32_t rate = a && a->cap_rate ? a->cap_rate : 24000;
    return val_float(a ? (double)(a->cap_n / 2) / (double)rate : 0.0);
}

static DEF_METHOD(ain_cap_method_start) {
    audio_in_source_t *a = ain_self(self);
    if (!a)
        return val_err("audioin not available");
    a->cap_n = 0;
    a->cap_full = 0;
    a->cap_rate = ain_rate(a);
    a->cap_active = 1;
    LOG_OBJ(a->object, 2, "audioin capture: start (%u Hz stereo, source %s)", a->cap_rate, ain_src_name(a->src));
    return val_bool(true);
}

static DEF_METHOD(ain_cap_method_stop) {
    audio_in_source_t *a = ain_self(self);
    if (!a)
        return val_err("audioin not available");
    a->cap_active = 0;
    uint64_t frames = a->cap_n / 2;
    if (argc >= 1 && argv[0].kind == VK_STRING && argv[0].s && *argv[0].s) {
        if (!a->cap_n)
            return val_err("audioin.capture.stop: nothing captured — was a source connected?");
        if (audio_wav_write(argv[0].s, a->cap, a->cap_n, a->cap_rate, 2) < 0)
            return val_err("audioin.capture.stop: cannot write '%s'", argv[0].s);
        LOG_OBJ(a->object, 2, "audioin capture: wrote %llu frames to %s", (unsigned long long)frames, argv[0].s);
    }
    return val_uint(8, frames);
}

static const arg_decl_t ain_cap_stop_args[] = {
    {.name = "path",
     .kind = VK_STRING,
     .presentation_flags = VFLAG_PATH,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .doc = "Write the capture here as a PCM16 WAV (replayable with audioin.load)"},
};

static const member_t ain_capture_members[] = {
    {.kind = MK_ATTR,
     .name = "active",
     .doc = "True while a capture is recording",
     .attr = {.type = VK_BOOL, OBJ_BOOL_GET(audio_in_source_t, cap_active), .set = NULL}            },
    {.kind = MK_ATTR,
     .name = "frames",
     .doc = "Sample frames accumulated in the current or last capture",
     .attr = {.type = VK_UINT, .get = ain_cap_attr_frames, .set = NULL}                             },
    {.kind = MK_ATTR,
     .name = "seconds",
     .doc = "Length of the current or last capture, in seconds",
     .attr = {.type = VK_FLOAT, .get = ain_cap_attr_seconds, .set = NULL}                           },
    {.kind = MK_METHOD,
     .name = "start",
     .doc = "Begin recording what the audio-in source delivers",
     .method = {.args = NULL, .nargs = 0, .result = VK_BOOL, .fn = ain_cap_method_start}            },
    {.kind = MK_METHOD,
     .name = "stop",
     .doc = "Stop recording; with a path, write it as a WAV. Returns frames",
     .method = {.args = ain_cap_stop_args, .nargs = 1, .result = VK_UINT, .fn = ain_cap_method_stop}},
};

static const class_desc_t audio_in_capture_class = {
    .name = "audio_in_capture",
    .doc = "Record what the audio-input source delivered to the guest",
    .members = ain_capture_members,
    .n_members = sizeof(ain_capture_members) / sizeof(ain_capture_members[0]),
};

// ---------------------------------------------------------------------------
// Lifecycle
// ---------------------------------------------------------------------------

audio_in_source_t *audio_in_source_new(struct object *parent, const audio_in_codec_t *codec) {
    audio_in_source_t *a = calloc(1, sizeof *a);
    if (!a)
        return NULL;
    a->codec = codec ? *codec : (audio_in_codec_t){0};
    a->gain = 100; // unity on a fresh machine
    a->object = object_new(&audio_in_class, a, "audioin");
    if (a->object) {
        object_set_label(a->object, "Audio In");
        object_set_order(a->object, OBJ_ORDER_AUDIO_IN);
        if (parent)
            object_attach(parent, a->object);
        a->cap_object = object_new(&audio_in_capture_class, a, "capture");
        if (a->cap_object) {
            object_set_label(a->cap_object, "Capture");
            object_attach(a->object, a->cap_object);
        }
    }
    return a;
}

void audio_in_source_delete(audio_in_source_t *a) {
    if (!a)
        return;
    object_destroy(&a->cap_object);
    object_destroy(&a->object);
    free(a->cap);
    free(a->wav);
    free(a);
}

struct object *audio_in_source_object(audio_in_source_t *a) {
    return a ? a->object : NULL;
}

void audio_in_source_checkpoint(const audio_in_source_t *a, checkpoint_t *cp) {
    checkpoint_save_prefix(cp, a, audio_in_source_t);
    // The loaded WAV is state (a restore must keep producing the same
    // samples); the host microphone is checkpoint-ephemeral.
    checkpoint_write_blob(cp, a->wav, a->wav ? a->wav_frames * AIN_WAV_FRAME_BYTES : 0, "audio_in.wav");
}

void audio_in_source_load(audio_in_source_t *a, checkpoint_t *cp) {
    free(a->wav);
    checkpoint_load_prefix(cp, a, audio_in_source_t);
    // The WAV's length is the blob's, bounded, not the prefix's word
    uint32_t bytes = 0;
    a->wav = (int16_t *)checkpoint_read_blob(cp, AIN_WAV_MAX_FRAMES * AIN_WAV_FRAME_BYTES, &bytes, "audio_in.wav");
    a->wav_frames = bytes / AIN_WAV_FRAME_BYTES;
    if (bytes % AIN_WAV_FRAME_BYTES || a->wav_pos > a->wav_frames) {
        // A torn frame or a cursor past the end is not what the save wrote
        free(a->wav);
        a->wav = NULL;
        a->wav_frames = 0;
        checkpoint_set_error(cp);
    }
    if (!a->gain)
        a->gain = 100;
}
