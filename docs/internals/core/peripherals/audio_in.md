# Audio input — the microphone, its conditioning and the guest-side source

`src/core/peripherals/audio_in.c` and `audio_in.h` hold both ends of audio
input, family-independent. The host end is the microphone's signal
processing: the PlainTalk conditioning and the resampler from the host's
capture rate to the codec's; it is platform-neutral, and the platform owns
the transport and one `audio_in_dsp_t`. In the browser the transport is
`src/platform/wasm/em_audio_in.c` with `em_mic_ring.c`, driven by
`app/web2/src/state/microphone.svelte.ts` and `state/micRing.ts`. The guest
end is the audio-in source (`audio_in_source_t`, the `audioin` node): what a
codec's input engine deposits, and the instruments for judging it. Each
codec with an input engine owns one: the AV family's Singer
([singer.md](../../machines/av/singer.md)) and the PDM boards' AWACS
([awacs.md](../../machines/pdm/awacs.md)).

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
and the stream reconciliation is serialised. A host track that ends
(unplugged, permission revoked) turns the toggle off, as the button does,
and either raises a notice while the guest is recording; a track that is
only `muted` stays connected, since the browser can unmute it. The microphone button's tooltip
carries the transport counters — rate, samples in, samples out, underruns,
overruns — because a dead capture path sounds like white noise: the
guest's recorder gains the codec's dither up to full scale.

### 3.4 The source a codec pulls from

A codec makes one with `audio_in_source_new(parent, codec)` (its sample
rate and its input gate as `audio_in_codec_t`) and calls it once per input
buffer, in this order: `audio_in_source_pull` (the selected source, the
harness gain, the converter's ±1 LSB dither — deterministic, a function of
the checkpointed sample counter, because a frame of exact zeros sends the
speech front end's envelope normalisation through a division by zero),
`audio_in_source_tap` (the capture and the advisory, on the samples ahead
of the codec's A/D gain, which it passes in), then the codec's own gain,
then `audio_in_source_meter` (on what the DMA will deposit).

## 4. Object-model / shell surface

**`audioin` — the microphone** (under the codec's sound node:
`machine.board.psc.sound.audioin` on the AV Quadras,
`machine.board.amic.sound.audioin` on the PDM boards; class `audio_in`;
written `<sound>.audioin` below).

Read-only state: `listening` (true while the guest has sound input enabled
— the host microphone is attached only then), `level` and `peak` (RMS and
peak |sample| of the last quarter second of input, int16 counts; the
converter's dither floor is about 1), `samples` (frames pulled since
power-on); `monitor = true` logs the input level about four times a second
(needs `log.set class=audio_in level=3`).

Host source surface, mirroring `machine.cuda.i2c.digitizer`:

| source | behavior |
|---|---|
| `none` | default — mic absent, input records the converter's noise floor only |
| `tone` | deterministic 600 Hz sawtooth (integer math, pure function of the checkpointed sample counter) |
| `wav`  | a PCM16 WAV loaded via `<sound>.audioin.load <path>` (prepared offline at the codec rate; playback position checkpointed; `rewind()` restarts) |
| `host` | the platform microphone through the `platform_audio_in_*` seam |

`gain` (percent, default 100) sweeps input levels without re-mastering
assets; it is a test-harness knob, applied *before* the
codec's own A/D gain ladder and noise floor.

The recognizer accepts a wide range of levels. A recording that suits it is
understood from -30 to +12 dB around the 150 mVpp the assets are made to.
What a recording fails on is mostly the pause after "Computer": with 230 to
390 ms "what day is it" is understood at few levels, and cutting the same
recordings' pause to 100 ms made three of five work at every level tried. So a recording
that is understood only in a narrow range of levels says little about the
level.

**Injecting a WAV is one command.** `<sound>.audioin.load <path>` loads
the file, selects the `wav` source and resets the position, so whatever
is listening hears the utterance from the top at that moment — there is
no separate play step, because the *guest's* input DMA is the transport
(the source is a tape the codec reads, not a player). `rewind()` replays
it without re-reading the file. In the browser, drop the WAV into OPFS
via the Filesystem tab and load it by its `/opfs/...` path.

**For demos, `<sound>.audioin.inject <path>`** does everything `load`
does and additionally asks the platform to MONITOR the file through the
host speakers (`platform_audio_in_injected`; the browser plays the same OPFS
file via WebAudio), so an audience hears what the guest was just fed —
e.g. `<sound>.audioin.inject "/opfs/upload/sr-open-the-trash.wav"`
against a listening recognizer both plays the phrase aloud and opens the
Trash. The monitor path never touches the emulated input (headless: the
hook is a silent no-op; tests keep using `load`). Switch back to the
microphone with `<sound>.audioin.source = "host"`.

**The `host` source**

The `host` source is the platform microphone through the
`platform_audio_in_*` seam. The conditioning that makes live audio look like
the PlainTalk microphone, the resampler to the codec rate, and the browser's
transport are [audio_in.md](../../core/peripherals/audio_in.md). The
lifecycle notification fires on the guest's gate: `pSndInEn` changing drives
`platform_audio_in_state`, as the VDC clock drives `platform_video_in_state`;
the source setter never does.

**Diagnosing a live microphone**

Two surfaces exist for the case that is otherwise unanswerable from outside
— someone speaks, the level meter waves, and the recognizer never matches.

`<sound>.audioin.capture` is the mirror of `<sound>.capture`: it
records what the SOURCE delivered, ahead of the codec's A/D gain, and writes
a WAV that goes straight back in through `<sound>.audioin.load`.  That turns
an unreproducible live session into a file, and the round trip is exact
(capture → load → capture differs only by the ±1 LSB dither).  In a browser,
`files.download /tmp/mic.wav` hands it to the user.

```
<sound>.audioin.capture.start
… speak …
<sound>.audioin.capture.stop "/tmp/mic.wav"
```

`<sound>.audioin.advise` judges the incoming audio once a second against
what PlainTalk needs (`log.set class=audio_in level=3` to see it):

```
audioin advice: level 1250 rms (+0.4 dB vs target, ok)  peak 5319 x2.37 = 12613 (ok)
                tilt -3.5 dB (fyi) -> in the window the recognizer wants
```

The **clipping** test is the one a level meter cannot replace: a source that
looks clean on its own (peak 21145, no railed samples) is hard clipped by
the time it reaches the converter, because the A/D ladder multiplies it by
2.37× at the driver's default setting.  A recording can read "level ok" and
`CLIPS` in the same second.

The **tilt** figure is reported but not judged, deliberately.  Averaged over
a whole utterance offline it separated a recognised asset (−11 dB) from a
rejected recording (−20 dB); measured per second in the emulator the ranges
overlap (−7.0/−3.5 against −5.3/−9.7), so no threshold is honest.  The
thresholds that are enforced come from the PlainTalk contract and from the
finding that assets 6–12 dB hot are rejected; they are calibrated against
one accepted signal and one rejected one, so passing them is not a promise
of recognition.

The PlainTalk microphone rig exercises the conditioning without a
browser.  `connected` drives the mic-present sense;
`samples`/`position` expose progress.  The loaded WAV is checkpointed
with the machine; the host mic is checkpoint-ephemeral.

## 5. Checkpointing

The source's state (selection, gain, sample counter, meter, WAV position)
and its loaded WAV are a record pair in its codec's block
(`audio_in_source_checkpoint` / `_load`, sized by
`audio_in_source_saved_size`); the host microphone, the capture and the
advisory are not checkpointed.

## 6. Testing

The unit suite `audio_in` drives the DSP and the source (silence is
dither, the tone, the gain, the meter, `listening`).
`tests/e2e/web2-specs/av-microphone.spec.ts` (the browser path against
Chromium's fake capture device, and the loss of the microphone while the
guest records); `microphoneLoss.test.ts` covers that loss with a fake
track; the ring arithmetic is unit-tested at the
wrap on both sides (`em_mic_ring.c`, `micRing.ts`). The project's
microphone test rig measures the first 300 ms after a cold start and the
resampler's response.

## 7. Known debts

None recorded.

## 8. See also

- [singer.md](../../machines/av/singer.md) — the AV Singer codec's input engine
- [awacs.md](../../machines/pdm/awacs.md) — the PDM AWACS's input engine
- [sound.md](sound.md) — host audio output
