# Singer codec and the PSC sound frame engine

`src/machines/av/singer.c` models the AV family's sound datapath: the PSC's dedicated sound DMA engine and the Singer codec, as a cadenced frame engine, the structural twin of the VDC field engine ([vdc.md](vdc.md)). The host microphone's conditioning is [audio_in.md](../../core/peripherals/audio_in.md). Hardware reference: [singer.md](../../../reference/machines/av/singer.md) (double-buffer geometry §2.6, codec registers §2.2–§2.5).

## 1. Responsibilities & design

One scheduler event per sound frame services the half-buffer that has just finished: output to the host's audio, input from the selected source, and the frame interrupt that is also the DSP's frame tick. Everything is derived from one absolute formula of emulated time, so the play position the guest polls and the interrupts it receives cannot drift apart.

## 2. Key types & files

| Name | What it is |
|---|---|
| `singer.c` / `singer.h` | the frame engine, the codec, the `sound` and `audioin` nodes |
| `AV_SINGER_STAT` | the board-strap presentation of `singerStat` |
| `SINGER_MAX_FRAMES` | the largest frame the engine services |
| `av_psc_snd_read16/32` (`psc.c`) | the latches the engine reads |

## 3. Behaviour/algorithms

### 3.1 The frame engine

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

The codec and the frame engine log under `psc_sound`, the PSC sound object's gate (its
initialisation, `sndComCtl` changes, frame overruns); the microphone source
below logs under `av_audio_in`.

## 4. Object-model / shell surface

**`machine.board.psc.sound`.**

`sample_rate`, `out_enabled`, `in_enabled`, `frames`, `overruns`,
`match(reference)`, plus the shared `capture` node
(`machine.board.psc.sound.capture.start/stop`, `frames`, `peak`) — the same
golden-WAV machinery as the ASC machines (`check_sound()` in
tests/integration/lib/mac.lua).

**`machine.board.psc.sound.audioin` — the microphone.**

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

`gain` (percent, default 100) sweeps input levels without re-mastering
assets; it is a test-harness knob, applied *before* the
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

The sound node's block carries the frame engine's state and the codec latches; the `wav` source's file and position are checkpointed with the machine, and the host microphone is not.

## 6. Testing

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

## 7. Known debts

- The audio-in source selection and analysis live in `singer.c`; their natural home is a family-independent audio-in file beside `audio_in.c`, with a second user once another family gains sound input.

## 8. See also

- [psc.md](psc.md), [dsp.md](dsp.md), [vdc.md](vdc.md)
- [core/peripherals/audio_in.md](../../core/peripherals/audio_in.md), [core/peripherals/sound.md](../../core/peripherals/sound.md)
