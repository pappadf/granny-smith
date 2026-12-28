# Host audio input — microphone conditioning and transport

`src/core/peripherals/audio_in.c` and `audio_in.h` hold the host
microphone's signal processing: the PlainTalk conditioning and the resampler
from the host's capture rate to the codec's. They are platform-neutral; the
platform owns the transport and one `audio_in_dsp_t`. In the browser the
transport is `src/platform/wasm/em_audio_in.c` with `em_mic_ring.c`, driven by
`app/web2/src/state/microphone.svelte.ts` and `state/micRing.ts`. The guest
side, the AV family's Singer codec and its `audioin` node, is
[singer.md](../../machines/av/singer.md).

## 1. Responsibilities & design

Live audio and the recorded speech assets must reach the guest looking
alike, because Apple's speech recognizer was trained through the PlainTalk
microphone and the Singer analog path, not through a flat digital channel.
The host capture is therefore taken raw and conditioned here, in the same
chain the offline asset generator applies, then resampled to the codec
rate.

## 2. Key types & files

| Name | What it is |
|---|---|
| `audio_in_dsp_t` | the conditioner's and resampler's state, one per platform stream |
| `AUDIO_IN_RS_TAPS` | the resampler's taps per output sample (48) |
| `AUDIO_IN_MIC_CHANNEL_A`, `AUDIO_IN_MIC_BAL_TARGET` | the PlainTalk channel filter and the tilt normaliser's target |
| `em_audio_in.c`, `em_mic_ring.c` | the WASM transport and its ring arithmetic |
| `microphone.svelte.ts`, `micRing.ts` | the browser capture and the producer side of the ring |

## 3. Behaviour/algorithms

### 3.1 Conditioning

In order:

- a **100 Hz high-pass**: the electret, its preamp and the codec's AC
  coupling do not pass the proximity rumble a laptop or headset microphone
  delivers;
- the **PlainTalk channel filter**, a fixed first-order darkening
  (`AUDIO_IN_MIC_CHANNEL_A`). Measured on the real recognizer, flat input sits at
  the models' bright edge: 2–4 dB of extra tilt is a silent recognition
  failure, while 12 dB of darkening still recognizes. The constant is
  calibrated by sweeping tilt against four synthesized voices, and is the
  same on every host;
- a **spectral-tilt normaliser** for the per-microphone brightness spread:
  it measures the voiced-band balance around 1 kHz against the reference
  asset's (`AUDIO_IN_MIC_BAL_TARGET`) and trims a darken-only (0 to −6 dB)
  high-shelf. Darken-only because a dark microphone and a dark voice are
  indistinguishable from one signal, and the recognizer tolerates dark but
  not bright. Its evidence gates (both bands above the noise floor, a
  speech-plausible balance, three consecutive voiced blocks) hold it still
  on tones, hum, clicks and hiss; it has no fast-settle phase, and converges
  over about 2.5 s of voiced audio, so it never rides the spectrum within an
  utterance;
- a **sensitivity normaliser** targeting the 100–200 mVpp window of the
  codec's input for typical voiced speech. It models the PlainTalk preamp's
  fixed sensitivity — it cancels the spread between microphones, not the
  dynamics of speech. It measures voiced blocks only, holds during silence,
  sets its gain on the first voiced block and settles over the next 200 ms,
  then drifts slowly, so it neither pumps nor races the guest's own AGC and
  the first word of an utterance arrives at the right level.

Mono is fanned to both channels: the PlainTalk plug's middle contact drives
the left and right inputs with the same signal. No noise floor is added;
the codec model contributes its own.

### 3.2 Resampling

When the rates differ, a polyphase windowed-sinc resampler (48-tap Kaiser,
128 fractional phases, designed when the ratio changes, carrying its tail
across blocks); equal rates copy 1:1. Measured with steady tones at
48 kHz → 24 kHz: passband ≤ 8 kHz flat (−0.00 dB), and 16 kHz folded onto
8 kHz at −81.6 dB.

### 3.3 The browser transport

The browser captures with `echoCancellation`, `noiseSuppression` and
`autoGainControl` off: voice-call processing in front of the emulator leaves
recorded speech 6–12 dB hot with its dynamics flattened, which the
recognizer rejects. The AudioContext runs at the browser's native rate,
because a capture device routed into a context of another rate delivers
silence; the negotiated rate is published to the C side, which resamples
(§3.2).

A toolbar toggle, gated on the `audio_in` capability, attaches the
`MediaStreamTrack` the first time the guest's `pSndInEn` goes on with the
toggle on, and keeps it until the toggle goes off: a recognizer stops and
restarts input continuously.

Samples cross on a lock-free single-producer, single-consumer ring in the
shared wasm heap. The browser produces on wall time and the guest consumes
whole 10 ms half-buffers on emulated time, so the consumer drops its own
backlog when it falls behind and reports "no source" on an underrun, and
the engine presents its noise floor. Each index has exactly one writer; a
reset bumps a request word and the consumer moves `rd` up to `wr` itself.
The ring is a power of two, twice `SINGER_MAX_FRAMES`, with free-running
indices masked on both sides.

The AudioWorklet node must be connected onward (a node with no path to the
destination never runs), its module must be served as a real file
(`addModule()` on a `blob:` URL is refused under cross-origin isolation),
and the stream reconciliation is serialised. The microphone button's tooltip
carries the transport counters — rate, samples in, samples out, underruns,
overruns — because a dead capture path sounds like white noise: the
guest's recorder gains the codec's dither up to full scale.

## 4. Object-model / shell surface

None of its own; the guest-facing node is
`machine.board.psc.sound.audioin` ([singer.md](../../machines/av/singer.md)).

## 5. Checkpointing

None: the host microphone is checkpoint-ephemeral.

## 6. Testing

`tests/e2e/web2-specs/av-microphone.spec.ts` (the browser path against
Chromium's fake capture device); the ring arithmetic is unit-tested at the
wrap on both sides (`em_mic_ring.c`, `micRing.ts`). The project's
microphone test rig measures the first 300 ms after a cold start and the
resampler's response.

## 7. Known debts

None recorded.

## 8. See also

- [singer.md](../../machines/av/singer.md) — the Singer codec and the `audioin` node
- [sound.md](sound.md) — host audio output
