# Singer codec + PSC sound frame engine (`src/machines/av/singer.c`)

The AV family's sound datapath: the PSC's dedicated sound DMA engine and
the Singer codec, modelled as a cadenced frame engine — the structural
twin of the VDC field engine. Hardware reference:
[singer.md](../../../reference/machines/av/singer.md), cited by section below
(the double-buffer geometry is its §2.6, the codec registers §2.2–§2.5).

## The frame engine

A scheduler event fires at each frame boundary of the absolute formula
`sample(t) = floor(t · rate / 1e9)`, `frame = sample / sndSize` — the
same formula behind the PSC's free-running `sndPhase`, so the play
position the guest polls and the interrupts it receives can never drift
apart.  Rate = `pSndRate` (24/32/48 kHz), `sndSize` from $218 (240 is
the shipped driver's constant; the ROM chime uses 960); both re-read at
each boundary so reprogramming takes effect on a frame edge.

Per boundary, the engine services the half-buffer that just **finished**
its window (`(frame+1) & 1`):

- **Output** (`pSndOutEn`): read `sndOutBase + half·sndSize·4` — reads
  may address ROM; CycloneBeep plays the chime PCM straight from
  `$408C5D24` — apply `singerCtl` attenuation (1.5 dB ladder as x65536
  integer gains) and `pMute`, and push stereo int16 to `audio_out`
  (guest rate, capture-sink deterministic).  End-of-window emission
  matters: CycloneBeep re-points `sndOutBase` just after the phase
  wraps, and a start-of-window snapshot replays a stale half.
- **Input** (`pSndInEn`): fill `sndInBase + half·sndSize·4` from the
  `machine.board.psc.sound.audioin` source (never into ROM/NuBus space), scaled by
  `singerCtl`'s A/D gain fields (`pLeftGain`/`pRightGain`, the same
  1.5 dB ladder upwards, 0 to +22.5 dB — the shipped `singerCtlInit`
  selects +7.5 dB and the speech front end's AGC drives the field
  ([singer.md](../../../reference/machines/av/singer.md) §2.3), and
  with the converter's **noise floor** added: about an LSB, independently
  per channel, deterministic from the checkpointed sample counter.  The
  noise floor is not cosmetic — a run of mathematically exact zeros
  drives Apple's speech front end's envelope normaliser through a
  division by zero, whose infinities permanently saturate the endpoint
  detector's running cepstral mean.
- **Frame interrupt** (`pFrmIntEn`): latch PSC-VIA2 IFR bit 6
  (`PSCSNDFRM`) **and** pulse DSP EXT1 — the same gated tick.
  A tick that finds the previous EXT1 still latched is a category-one
  overrun (the DSP's own business); the second such tick in a row is
  category two, raised to the host: sticky `pdspFrameOvr` + L5 bit 1
  (level until the host clears the $21C bit).  Ticks are scheduled
  in whole cycles at the ceiling of each frame boundary, and a cadence
  change re-arms the next boundary on the new grid. (Completion and interrupt signalling:
  [singer.md](../../../reference/machines/av/singer.md) §3.5; the DSP side of the tick is
  [dsp3210-board.md](../../../reference/machines/av/dsp3210-board.md) §3.4.)

`singerStat` reads the board-strap presentation `AV_SINGER_STAT`
(BI1/BI3 = input-source code 1 "microphone", BI4 output-port choice,
`pValidData` — [singer.md](../../../reference/machines/av/singer.md) §2.4).  `singerCtl` is a PSC latch; the engine reads the
attenuation/mute fields live.

The codec and the frame engine log under the class `singer` (its
initialisation, `sndComCtl` changes, frame overruns); the microphone source
below logs under `av_audio_in`.

## `machine.board.psc.sound`

`sample_rate`, `out_enabled`, `in_enabled`, `frames`, `overruns`,
`match(reference)`, plus the shared `capture` node
(`machine.board.psc.sound.capture.start/stop`, `frames`, `peak`) — the same
golden-WAV machinery as the ASC machines (`check_sound()` in
tests/integration/lib/mac.lua).

## `machine.board.psc.sound.audioin` — the emulator's first microphone

Read-only state: `listening` (true while the guest has sound input enabled
— the host microphone is attached only then), `level` and `peak` (RMS and
peak |sample| of the last second of input, int16 counts; the codec's dither
floor is about 1), `samples` (frames pulled since power-on); `monitor()`
logs the input level about once a second (needs `log.set class=av_audio_in
level=1`).

Host source surface, mirroring `machine.cuda.i2c.digitizer`:

| source | behavior |
|---|---|
| `none` | default — mic absent, input records the converter's noise floor only |
| `tone` | deterministic 600 Hz sawtooth (integer math, pure function of the checkpointed sample counter) |
| `wav`  | a PCM16 WAV loaded via `machine.board.psc.sound.audioin.load <path>` (prepared offline at the codec rate; playback position checkpointed; `rewind()` restarts) |
| `host` | the platform microphone through the `platform_audio_in_*` seam |

`gain` (percent, default 100) lets bring-up sweep input levels without
re-mastering assets; it is a test-harness knob, applied *before* the
codec's own A/D gain ladder and noise floor.

**Injecting a WAV is one command.** `machine.board.psc.sound.audioin.load <path>` loads
the file, selects the `wav` source and resets the position, so whatever
is listening hears the utterance from the top at that moment — there is
no separate play step, because the *guest's* input DMA is the transport
(the source is a tape the codec reads, not a player). `rewind()` replays
it without re-reading the file. In the browser, drop the WAV into OPFS
via the Filesystem tab and load it by its `/opfs/...` path.

**For demos, `machine.board.psc.sound.audioin.inject <path>`** does everything `load`
does and additionally asks the platform to MONITOR the file through the
host speakers (`platform_audio_in_injected`; the browser plays the same OPFS
file via WebAudio), so an audience hears what the guest was just fed —
e.g. `machine.board.psc.sound.audioin.inject "/opfs/upload/sr-open-the-trash.wav"`
against a listening recognizer both plays the phrase aloud and opens the
Trash. The monitor path never touches the emulated input (headless: the
hook is a silent no-op; tests keep using `load`). Switch back to the
microphone with `machine.board.psc.sound.audioin.source = "host"`.

### The `host` source in the browser

`src/platform/wasm/em_audio_in.c` overrides the seam for the WASM build and
`app/web2/src/state/microphone.svelte.ts` drives it, mirroring the camera
path: a toolbar toggle gated on the `audio_in` capability, and a
`MediaStreamTrack` that attaches the first time the guest's `pSndInEn` goes
on with the toggle on — so the browser's recording indicator does not light
on the toggle alone — and then stays until the toggle goes off.  Unlike the
camera it does not detach when the guest stops listening: a recognizer's
endpointer stops and restarts input continuously, and rebuilding the capture
graph each time shredded the utterance.

Samples cross on a lock-free SPSC ring in the shared wasm heap rather than
the camera's latest-wins slot pair: the guest pulls whole 10 ms half-buffers
on the Singer's frame cadence while the browser produces on its own, so the
two rates need a queue.  The browser captures on **wall** time and the guest
consumes on **emulated** time, so the two clocks drift by definition — the
consumer drops its own backlog when it falls behind, bounding latency, and
reports "no source" on an underrun so the engine presents its noise floor
rather than a torn buffer.  `rd` has exactly one writer and `wr` has exactly
one writer; that, and nothing else, is what makes the ring lock-free.  So a
reset (a new capture rate) is not the page zeroing both indices: it bumps a
request word, and the consumer moves `rd` up to `wr` itself.  The ring is a
power of two, twice `SINGER_MAX_FRAMES`, and both indices run free — the
slot is the index masked, on both sides.  The index arithmetic is two small
pure files (`em_mic_ring.c`, `state/micRing.ts`), each tested at the wrap.

> **The lifecycle notification fires on the GUEST's gate.**  `pSndInEn`
> changing drives `platform_audio_in_state`, exactly as the VDC clock drives
> `platform_video_in_state` — never the `machine.board.psc.sound.audioin` source setter, which
> merely echoes back the selection the caller just made and re-enters the
> frontend's own stream reconciliation.  That inversion raced the toggle
> against itself and left the control switching itself back off.
>
> **A dead capture path does not sound silent — it sounds like white noise.**
> The guest's recorder gains up hard (its tone golden plays back at full
> scale), so it amplifies the codec's own dither into full-scale hiss.  "No
> audio" and "wrong audio" are therefore indistinguishable by ear, which is
> why the mic button's tooltip carries the live transport counters — rate,
> samples in, samples out, underruns, overruns.  Check those FIRST: `in`
> climbing with `out` means samples are genuinely flowing and the problem is
> downstream.  The first bug here was an `AudioWorkletNode` built with
> `numberOfOutputs: 0` and never connected onward — a node with no path to
> the destination is not in the rendering graph, so its `process()` never
> runs and not one sample is captured.  Two more of the same family: the
> worklet module must be served as a real file (`addModule()` on a `blob:`
> URL is rejected under the cross-origin isolation SharedArrayBuffer needs,
> and fails *silently* into the deprecated ScriptProcessor), and the stream
> reconciliation must be serialised (its two callers fire within a tick of
> each other, and overlapping runs close each other's AudioContext).
>
> `tests/e2e/web2-specs/av-microphone.spec.ts` covers all of it against
> Chromium's fake capture device — the only thing that can, since none of
> these layers exist outside a browser.

**The capture is deliberately raw.**  `getUserMedia` is asked for
`echoCancellation: false, noiseSuppression: false, autoGainControl: false`.
Those are voice-call processing, and a browser AGC in front of the emulator
is exactly the defect that made recorded speech-recognition assets unusable —
levels 6-12 dB hot with the dynamics flattened, which Apple's recognizer
rejects.

**The AudioContext runs at the browser's NATIVE rate**, not the codec's.
Asking for 24 kHz looks tidier and would leave the C side at 1:1, but a real
capture device routed into a context whose `sampleRate` does not match the
track's delivers *silence* — the graph runs, the worklet is pulled, full
quanta arrive, and every sample is ~0.  Chromium's fake device adopts
whatever rate is requested, so an e2e against it passes while every real
microphone fails.  The negotiated rate is published to the C side, which
does the conversion itself.

The C side then applies the PlainTalk microphone's own characteristics, the
same chain the offline asset generator applies, so live audio and recorded
assets reach the guest looking alike:

* a **100 Hz high-pass** — the electret, its preamp and the codec's AC
  coupling do not pass the proximity rumble a laptop or headset mic delivers;
* the **PlainTalk channel filter** — a fixed first-order darkening
  (`GS_MIC_CHANNEL_A`).  The recognizer's acoustic models were trained
  through the PlainTalk capsule and the Singer analog path, not through a
  flat digital channel; measured on the real recognizer, flat input sits at
  the models' *bright edge* (+2–4 dB of extra tilt is total, silent
  recognition failure, while 12 dB of darkening still recognizes).  The
  constant was calibrated by sweeping tilt against four synthesized voices
  and picking the value that recovers the failing ones without moving the
  reference.  It is host-independent: every host delivers roughly flat
  digital audio, so the correction toward the trained channel is the same
  everywhere;
* a **spectral-tilt normaliser** — the tilt sibling of the sensitivity
  normaliser, for the per-microphone brightness spread the fixed filter
  cannot know.  It measures the voiced-band hi/lo balance around 1 kHz,
  compares it with the reference asset's balance through the channel
  filter (`GS_MIC_BAL_TARGET`), and trims a **darken-only** (0…−6 dB)
  high-shelf.  Darken-only because a dark microphone and a dark *voice*
  are indistinguishable from one signal, and the acceptance region is
  asymmetric (bright is a cliff, dark is tolerated): a deep voice measured
  "too dark" must be left alone, not corrected bright into the cliff — a
  real speaker was measurably pushed there by the symmetric version.  Its
  evidence gates are strict — both bands clearly above the noise floor, a
  speech-plausible balance, three consecutive voiced blocks — so tones,
  hum, clicks and hiss hold it still; and it deliberately has **no
  fast-settle phase**: the fixed filter carries the first utterance, and
  the shelf converges over ~2.5 s of voiced audio so it can never ride the
  spectrum within an utterance the way the first sensitivity normaliser
  rode the level;
* a **sensitivity normaliser** targeting TIL15884's 100-200 mVpp window
  for typical voiced speech.  This models the *fixed* sensitivity of the
  PlainTalk preamp — it cancels the tens of dB of spread between one user's
  microphone and another's, not the dynamics of speech.  It measures voiced
  blocks only, moves over seconds so it neither pumps nor races the guest's
  own AGC (`AnalogGC` → `singerCtl` A/D gain), and holds during silence
  rather than winding up into the noise floor.  It **establishes the gain on
  the first voiced block** and settles over the next 200 ms, then drops to a
  slow drift.  Starting at unity and crawling there instead made it ride the
  level *within* an utterance, because the crawl and the utterance are the
  same length: a live capture of a known-good clip came back 25 dB down at
  speech onset and +6 dB by the end.  The average level was right and the
  dynamics were gone — and the casualty was the first word, which for a
  recognizer listening for an attention word is total failure.  The
  project's microphone test rig measures the first 300 ms after a cold
  start for exactly this.

…and then, when the rates differ, a **polyphase windowed-sinc resampler**
(48-tap Kaiser, 128 fractional phases, designed when the ratio changes and
carrying its tail across blocks).  Equal rates keep a straight 1:1 copy.
What this filter does is audible, so it is measured rather than asserted —
the project's microphone test rig probes it with steady tones:

| 48 kHz → 24 kHz | passband ≤ 8 kHz | 16 kHz folded onto 8 kHz |
|---|---|---|
| box filter (until 2026-08) | −1.25 dB | **−6.0 dB** |
| polyphase | −0.00 dB | **−81.6 dB** |

The stopband was the real defect: with only ~6 dB of rejection, everything a
microphone picks up between 12 and 24 kHz — hiss, fans, sibilance, switching
noise — folded back into the speech band nearly unattenuated.  At 44.1 kHz
the box was worse in a second way, spanning 1 or 2 input samples alternately,
which makes it a *time-varying* filter.  This mattered less while the DSP's
own `int32` conversion defect (in the DSP3210 model, since fixed) was
destroying recordings anyway; once that
was fixed it was the only crude resampler left in the chain.

Mono is fanned to both channels because that is what the hardware presents:
the PlainTalk plug's middle contact drives the left and right inputs with the
same blended signal.  No noise floor is added here — the codec model already
contributes its own, and a live microphone brings a room with it.

### Diagnosing a live microphone

Two surfaces exist for the case that is otherwise unanswerable from outside
— someone speaks, the level meter waves, and the recognizer never matches.

`machine.board.psc.sound.audioin.capture` is the mirror of `machine.board.psc.sound.capture`: it
records what the SOURCE delivered, ahead of the codec's A/D gain, and writes
a WAV that goes straight back in through `machine.board.psc.sound.audioin.load`.  That turns
an unreproducible live session into a file, and the round trip is exact
(capture → load → capture differs only by the ±1 LSB dither).  In a browser,
`files.download /tmp/mic.wav` hands it to the user.

```
machine.board.psc.sound.audioin.capture.start
… speak …
machine.board.psc.sound.audioin.capture.stop "/tmp/mic.wav"
```

`machine.board.psc.sound.audioin.advise` judges the incoming audio once a second against
what PlainTalk needs (`log.set class=av_audio_in level=3` to see it):

```
audioin advice: level 1250 rms (+0.4 dB vs target, ok)  peak 5319 x2.37 = 12613 (ok)
                tilt -3.5 dB (fyi) -> in the window the recognizer wants
```

The **clipping** test is the one a level meter cannot replace: a source that
looks clean on its own (peak 21145, no railed samples) is hard clipped by
the time it reaches the converter, because the A/D ladder multiplies it by
2.37× at the driver's default setting.  A real user recording read "level
ok" and `CLIPS` in the same second.

The **tilt** figure is reported but not judged, deliberately.  Averaged over
a whole utterance offline it separated a recognised asset (−11 dB) from a
rejected recording (−20 dB); measured per second in the emulator the ranges
overlap (−7.0/−3.5 against −5.3/−9.7), so no threshold is honest.  The
thresholds that ARE enforced come from the PlainTalk contract and from the
finding that assets 6–12 dB hot are rejected — but they are calibrated
against one accepted signal and one rejected one, so passing them is not a
promise of recognition.  It is not: the rejected recording was corrected to
match the asset in both level and spectrum and was still rejected, 12 takes
out of 12, while the asset recognised in the same session.

The PlainTalk microphone rig exercises the conditioning without a
browser.  `connected` drives the mic-present sense;
`samples`/`position` expose progress.  The loaded WAV is checkpointed
with the machine; the host mic is checkpoint-ephemeral.

## Tests

`suite-av`: `av-chime` (power-on chime golden: the ROM's chime PCM played
end to end, 28 passes of the double buffer), `av-audio-in-device` (plug
contract + tone landing in the guest double buffer), plus the DSP rows
that ride the frame tick (`av-dsp-boot`, `av-dsp-determinism`).

The guest-driven sound rows exercise the same engine from above:
`av-beep` (SysBeep through the sdev/DSP output path), `av-tts`
(TeachText Speak All), and `av-sound-in` — the Sound cdev's "Add…"
recorder capturing the `tone` source through `.AppleSoundInput` and
playing it back out, i.e. input and output in one round trip.  The
Sound Manager's record path applies AGC, so what comes back is the
600 Hz sawtooth driven to full scale.
