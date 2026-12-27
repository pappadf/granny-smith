// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// audio_in.c
// The host microphone's DSP, platform-neutral: the conditioning that makes an
// arbitrary host microphone behave like the Apple PlainTalk microphone the
// guest software was written for, and the polyphase resampler from the
// host's capture rate to the codec's.  The platform keeps the transport (the
// shared ring the browser fills) and calls these on each block it hands the
// guest; the unit tier drives them natively.

#include "audio_in.h"
#include "audio_out.h" // audio_sat16f

#include <math.h>
#include <string.h>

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
// Singer's 24 kHz here.  What that filter does is audible, and the box
// filter this replaced was the only crude resampler left in the chain
// once the DSP's int32 defect was fixed (errata E16).  Measured on the
// box, 48→24:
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
