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
initialisation, `sndComCtl` changes, the input engine's configuration, frame
overruns); the microphone source logs under `audio_in`.

## 4. Object-model / shell surface

**`machine.board.psc.sound`.**

`sample_rate`, `out_enabled`, `in_enabled`, `frames`, `overruns`,
`match(reference)`, plus the shared `capture` node
(`machine.board.psc.sound.capture.start/stop`, `frames`, `peak`) — the same
golden-WAV machinery as the ASC machines (`check_sound()` in
tests/integration/lib/mac.lua).

**`machine.board.psc.sound.audioin` — the microphone.** The shared
audio-in source ([audio_in.md](../../core/peripherals/audio_in.md) §4):
`source` (none / tone / wav / host), `gain`, the meter, the advisory, the
capture, `load` / `inject`.  What the Singer adds is around it: each frame
the input engine pulls the half-buffer from the source, taps it (capture,
advisory) with the ladder's current gain, applies the A/D gain
(`singerCtl` bits 12-19, 0 to +22.5 dB in 1.5 dB steps), meters what the
DMA will deposit, and writes it to `sndInBase`'s half.  `listening` is
`pSndInEn`.

## 5. Checkpointing

The sound node's block carries the frame engine's state and the codec latches, then the audio-in source's state and its loaded WAV (`audio_in_source_checkpoint`); the host microphone is not checkpointed.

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

None recorded.

## 8. See also

- [psc.md](psc.md), [dsp.md](dsp.md), [vdc.md](vdc.md)
- [core/peripherals/audio_in.md](../../core/peripherals/audio_in.md), [core/peripherals/sound.md](../../core/peripherals/sound.md)
