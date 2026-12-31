# Sound Subsystem

This document explains the Macintosh Plus audio model, the shared host
stream and `machine.sound` surface every sound engine uses, and the
emulator's current WebAudio implementation. It focuses on the **AudioWorklet path fed from a SharedArrayBuffer ring, with micro rate trim and silence-aware depth management** that is active today.

The platform boundary is a single parameterized stream shared by all machines —
`platform_audio_open` / `platform_audio_push` / `platform_audio_set_rate`,
carrying interleaved **int16** frames (mono or stereo) at a runtime-settable
source rate — fronted core-side by `src/core/peripherals/audio_out.c`, which also hosts the
deterministic capture sink for golden-WAV tests (§3.5). The Plus PWM path
described here and the ASC producer (`asc.c`'s sample-rate drain
event renders FIFO/wavetable frames, batches them, and pushes with the
board's speaker mix — SE/30 sums both channels, IIx/IIcx/IIci/IIsi take
channel A) share that stream; see [asc.md](../../../reference/hardware/asc.md) for the chip model.
The DBDMA-fed codec of the TNT and beige G3 machines is the third engine on
it ([davbus.md](davbus.md)); the PDM's AMIC and the AV Singer are the others.
The ASC's interrupt output is chipset-agnostic, a line (`asc_irq`) the
board connects: GLUE machines adapt it to VIA2 CB1, the IIci/IIsi wire it to the RBV's
RvSndIRQ flag (bit 4), and the IIfx routes it to OSS interrupt
source 8 (OSSIntSound). So every supported Mac model
boots with its chime through this one pipeline.



## 1. Responsibilities & design

The emulator streams audio through an AudioWorklet pull model reading an int16 frame ring in the shared wasm heap, which the emulation thread fills directly. Key mechanisms:

* **Fixed latency target** (~83ms, ≈5 Plus VBLs of source frames).
* **PI micro rate trim** (±2000 ppm) keeps ring depth stable despite emulator speed variations.
* **Silence-aware depth trim** by the worklet prevents latency accumulation when the emulator runs fast during silence.
* **Always-write discipline** ensures stream continuity — silent buffers are never skipped at the push point, preventing glitches at silence-to-sound transitions.
* **Single-writer discipline** — push side owns `write_idx`, worklet owns `read_idx` — eliminates cross-thread races.

Linear interpolation plus a one-pole LPF provide basic quality at low CPU cost.


## 2. Key types & files

| File | Holds |
|---|---|
| `src/core/peripherals/audio_out.c`, `audio_out.h` | the core side of the shared host stream: `platform_audio_open`/`_push`/`_set_rate`, the volume helpers, the deterministic capture sink |
| `src/core/peripherals/sound_surface.c`, `sound_surface.h` | the `machine.sound` surface every engine claims |
| `src/core/peripherals/sound.c`, `sound.h` | `sound_t`, the Macintosh Plus PWM engine |
| `src/core/peripherals/asc.c`, `asc.h` | the ASC and the EASC (§3.15) |
| `app/web2/src/audio/` | the AudioWorklet consumer and the ring |

### 2.1 Glossary

* **VBL (Vertical Blank / Vertical Retrace)**: Interval between screen refreshes; synchronizes sound buffer stepping on the Mac Plus.
* **Underrun**: No audio scheduled at the time it needs to play, causing a gap.
* **Drift**: Long-term divergence between emulated sample clock and wall-clock due to mismatched frame rates.
* **PI Controller**: Proportional-Integral feedback loop used for micro rate trim.
* **Silence Depth Trim**: Worklet-side mechanism to discard excess silent data from the ring buffer during sustained silence, preventing latency accumulation.
* **Single-Writer Discipline**: Design principle ensuring each shared state slot is written by only one thread/context.


## 3. Behaviour

### 3.1 Macintosh Plus Sound Hardware (Summary)

References: 
- [1] Guide to the Macintosh Family Hardware (Second Edition)
- [2] Inside Macintosh Volume IV (1986)

Key facts:

* The sound circuitry shares timing with video: 370 sound buffer *words* are scanned per video frame.
* Nominal vertical scan (VBL) frequency: ≈ 60.147 Hz (sometimes cited ~60.15 Hz).
* Effective sample rate: 370 samples / frame × 60.147 frames / second ≈ **22,254.5 Hz** (exact: 22.2545 kHz)
* Audio format: mono, 8‑bit PWM from the high byte of each 16‑bit word; low byte used for disk speed info.
* Buffer organization: 370 words (each word: [sound byte | disk speed byte]).
* Buffer locations:
  - Main sound buffer: top of RAM - 0x300 [2]
  - Alternate sound buffer: SoundBase - 0x5C00 [1] (switched via `sound_use_buffer()`)
* Volume: 3‑bit value written to VIA data register A (low-order bits), range 0–7.
* Sound on/off: Bit 7 of VIA data register B.

Detailed video timing (from source comments):
* Visible display: 342 horizontal scan lines, 15,367.65 µs
* Vertical blanking: 28 scan lines, 1,258.17 µs
* Full frame: 370 scan lines, 16,625.8 µs → 60.15 Hz
* Pixel clock: 15.6672 MHz (≈0.064 µs per pixel)
* Horizontal timing: 512 visible pixels (32.68 µs) + 192 blanking pixels (12.25 µs) = 704 pixels/line (44.93 µs) → 22.25 kHz horizontal scan rate, matching sound sample rate

Implications for emulation:

* Each vertical blank (VBL) must yield exactly **370 samples** to maintain the historically accurate rate.
* If the emulated VBL cadence drifts from the host display / scheduling cadence, long‑term sample *rate* mismatch appears (even if short‑term buffering hides it) and manifests as recurring underruns or time drift.


### 3.2 Sample Production in the Emulator

Functions: `sound_vbl(sound_t* sound)` and the `pwm_scan` event chain (`sound_scan_batch`) in `src/core/peripherals/sound.c`.

Per emulated VBL:
1. `sound_vbl` anchors the scan at word `VBL_OFFSET = 0` and starts a chain of 370 scheduler events, one per scanline (352 CPU cycles apart, timed against the frame's anchor so the chain never drifts into the next frame). Each event reads the next buffer word from emulated RAM — the progressive PWM scan, so software that streams into the buffer mid-frame meets the scan where the hardware would. The hardware reads word k during the horizontal blanking of line k, counting from the start of vertical blanking, so the scan is at word 0 when the VBL interrupt fires. Games that refill the whole buffer once per frame depend on this (Dark Castle writes words 40..369 then 0..39 just after the VBL interrupt; any later anchor splices old and new data twice per frame, heard as a 60 Hz click). A CPU running faster than the original (accelerated pacing) reaches each of its buffer writes that much sooner after the interrupt, so for each frame `sound_vbl` divides the words' spacing by the CPU's speed (`scheduler_cpu_speed_x256`): the scan and the program race as at 1×, and the 370 words read are the same.
  - The ROM Sound Driver starts *writing* at an offset of 87 or 90 words into the sound buffer, chosen from the machine type byte in ROM (offset $08 from ROM base at $02AE: 0x57 = 87 or 0x5A = 90). That is the driver's write phase, not the scan position.
  - The following code from the original ROM illustrates this logic:

    ```assembly
    ; System 6 sound buffer offset selection
    e03e5bd6  2078  MOVEA.L   $02AE,A0         ; rom base
    e03e5bda  4a28  TST.B     $8(A0)           ; machine type byte
    e03e5bde  41fa  LEA       *-$E0,A0
    e03e5be2  6706  BEQ.b     6
    e03e5be4  30bc  MOVE.W    #$57,(A0)
    e03e5be8  6004  BRA.b     4
    e03e5bea  30bc  MOVE.W    #$5A,(A0)
    ```
   - Sound data is in big-endian 16-bit words; high (even address) byte contains the sound sample, low (odd address) byte contains disk-speed information.
2. Each 8-bit offset-binary byte is expanded to a signed int16 mono frame (`(b - 128) << 8`) and batched; a batch of 64 frames, and the partial batch at the frame's last word, is forwarded unconditionally via `audio_out_push(frames, n)` → `platform_audio_push`; each frame goes through the 3-bit volume first (`audio_volume_apply`, §3.5). With sound disabled the event chain is parked: nothing is read or emitted, and no event runs. The hardware's scan keeps moving, and its position is a function of the time since the VBL anchor, so when sound is enabled mid-frame the chain restarts at word `(now − anchor) / spacing + 1` (352 cycles at 1×) of the frame against the anchored slot; past the frame's last word it waits for the next VBL. Silence detection and depth management happen in the platform layer (`em_audio.c` and the worklet), not here.

Note: On cold boot the emulator initializes the mixer volume to 4 (a reasonable audible level) so the boot chime is audible even before the guest sets the VIA volume register.


### 3.3 Data Flow Overview

#### 3.3.1 Current (AudioWorklet + SharedArrayBuffer ring)

```
pwm_scan event chain (sound_scan_batch)          (C)
  -> audio_out_push(frames, n)                  (C, core — capture-sink tap)
    -> platform_audio_push()                    (C, platform boundary, emulation thread)
        - Detects silence (all samples equal)
        - memcpy of the int16 frames into the shared ring (s_aring)
        - Release-store of write_idx; counts silent_frames;
          bumps push_seq

AudioWorkletProcessor ('gs-audio-worklet', AudioRingConsumer) process()
executes per render quantum (~128 frames @ output rate):
  - reset_gen moved, or {rate} message: stream restart — read_idx = write_idx,
    re-gate, gain ramp from 0
  - More than a ring's worth outstanding (the producer lapped it): resync to
    the target depth behind the newest frames
  - If not yet "started" and available < target (~83 ms) -> output silence
    (gate), unless the stream went quiet with data pending
  - Micro rate trim: PI controller computes stepAdj to keep ring depth near target
  - If have < 2 source frames: count underrun, output 0
  - Resample (linear interpolation, per channel) + one-pole LPF + DC blocker
    + gain (0.9 of full scale, ramped in from 0 at start) + clamp to ±1
  - Advance fractional source position & consume ring frames traversed
  - Ring ran dry: re-arm the start gate
  - Silence-aware depth trim: once the consecutive silent frames cover the
    whole ring depth, trim it back to the target (crossfaded)
  - Every 32 quanta: publish the fill level (fill_pm) for the governor
```

Ring buffer semantics:
* Capacity: 65,536 frames (power-of-two), interleaved int16, in static storage
  in the wasm heap (`s_aring`, `em_audio.c`), behind a control block whose
  layout `em_shm_layout.h` fixes for both sides.
* Indices are free-running frame counts; depth (source domain):
  `(write_idx - read_idx)`, the slot an index names is `idx & mask`.
* Underrun counter — incremented for any starvation (`have < 2`), worklet-side.
* Consecutive silent frame count (`silent_frames`) — the push side adds each
  silent chunk's frames and resets it to 0 on a non-silent chunk. Identifies
  how much of the newest audio is silence.

**Single-writer discipline**: each index has one writer — the producer owns
`write_idx`, the worklet owns `read_idx`. A full ring is the consumer's to
notice (the producer overwrites the oldest frames), and a new stream is
*requested* by the producer (`reset_gen`) and carried out by the worklet.
Only the worklet whose id is in the ring's `owner` word consumes, so a
retired worklet cannot touch `read_idx`. Earlier designs where several
parties wrote the read index caused audible glitches.


### 3.4 WebAudio Integration (Current Worklet Implementation)

Implemented in `src/platform/wasm/em_audio.c` (compiled into `build/main.mjs`); the worklet processor is web2's `app/web2/src/audio/gsAudio.worklet.ts`, a thin shell around `AudioRingConsumer` (`audioRing.ts`, unit-tested there), which the page bundles and hands over as `Module.gsAudioWorkletUrl`. The *control plane* is proxied to the main thread (AudioContext / AudioWorklet are main-thread-only under `PROXY_TO_PTHREAD`); the *data plane* is not:

* `audio_init_on_main()` (from `em_audio_init()` at startup)
  - Creates / reuses `AudioContext`.
  - Loads the worklet module from `Module.gsAudioWorkletUrl` and hooks the
    page's first pointer/key gesture to resume a suspended context.
  - The worklet *node* is created lazily by the first `open`.
* `audio_open_on_main(rate, channels)` (from `platform_audio_open`)
  - `platform_audio_open` first requests a fresh stream (`reset_gen`), so
    frames from a previous machine or stream shape never play into the new one.
  - Same channel count: an in-place rate change (worklet stream restart).
  - Different channel count (or first call): (re)creates the node with
    `outputChannelCount: [channels]`, the source rate, the wasm heap (a
    SharedArrayBuffer under `-pthread`) and the ring's address, and writes the
    new worklet's id into the ring's `owner` word; the old node is told to
    stop.
* `audio_set_rate_on_main(rate)` (from `platform_audio_set_rate`)
  - Posts `{rate}` to the worklet: flush ring, re-gate at target depth, brief
    gain ramp — a stream restart, per the rate-switching design.
* `platform_audio_push(frames, nframes)` — runs on the emulation
  thread, with no main-thread round trip: a silence scan (all samples equal),
  a `memcpy` into the ring in at most two spans, then the release-store of
  `write_idx` and relaxed stores of the silent-push count and
  `push_seq`; never blocks.
* `platform_audio_ring_fill()` — the ring's fill against the target depth for
  the accelerated-mode governor: an atomic read of the worklet's periodic
  report (`fill_pm`), or "no signal" when nothing was pushed for half a second.

Autoplay unlock: Modern browsers (especially Safari) start `AudioContext` in a suspended state until a user gesture. The audio code resumes the context on the page's first pointer or key gesture (and opportunistically when it creates the node).

### 3.5 Platform Audio API & Deterministic Capture

Every engine pushes through `audio_out_push`, metered by `audio_meter_push`
(the frame count and peak `machine.sound` reports); the 68K engines (Plus
PWM, ASC) batch 64 mono frames in an `audio_batch_t` first. A pushed frame is
what the speaker plays: every engine applies the guest's volume before the
push — the Plus PWM and the ASC their 3-bit level through
`audio_volume_apply` (a gain of *v* / 7, rounded half away from zero), the
codec machines their attenuation ladder — so a capture or a recording gets
louder or quieter with the guest's volume, and the host plays the frames as
they come.

### 3.6 Resampling & Filtering

We must convert from source rate ≈ 22,254.5 Hz to the AudioContext output rate (commonly 44,100 or 48,000 Hz). Current method: **linear interpolation**.

Pseudo:
```
step     = srcRate / dstRate  // ≈ 0.504 for 44.1k, ≈ 0.463 for 48k
pos = 0
for each output frame:
   i0 = floor(pos)
   i1 = i0 + 1
   frac = pos - i0
   s0 = src[i0] / 32768.0   // int16 frames from audio_out
   s1 = src[i1] / 32768.0
   sample = s0 + (s1 - s0) * frac
   pos += step
```

Properties (worklet path):
* Linear interpolation executed sample-by-sample inside `process()`.
* Followed by a one-pole low-pass smoothing filter (`lpfY += a*(x - lpfY)`) with cutoff ~8 kHz to soften PWM edges.
* Then a DC blocker (~20 Hz high-pass, the speaker's AC coupling), so an underrun or the start gate's zero fill never steps against a DC offset — an audible click.
* A fixed gain of 0.9 of full scale, not 1.0, ramped in from 0 when a stream
  starts, and every sample is clamped to ±1: the DC blocker overshoots a
  full-scale square wave (every edge steps from a level that has drooped
  toward zero), and the Plus's beep at volume 7 peaked at 1.08 before the
  headroom.


### 3.7 Buffering & Latency Strategy

Policy: **target latency = 5 VBLs ≈ 1850 source samples ≈ 83 ms** by default; the page may set `Module.gsAudioTargetLatency` (0.02–0.25 s), which web2 takes from its `?audio_latency=<ms>` URL parameter.

#### 3.7.1 Start Gate

The processor outputs silence until ring depth ≥ targetFrames, then flips `started=true`. This prevents early thin playback with insufficient buffering. Two refinements: a stream that has evidently ended short of the target (data pending but no push for 12 quanta, ~32 ms) opens the gate anyway, so sounds shorter than the cushion still play; and when the ring runs dry the gate re-arms, so every sound — not only the first after page load — starts with the cushion.

#### 3.7.2 Micro Rate Trim (PI Controller)

A proportional-integral controller adjusts the resampling step to keep ring depth hovering at the target:

```
error = avail - target          // + => overfull, - => draining
errI  = 0.995 * errI + 0.005 * error   // slow integral
adj   = (error/target) * Kp + (errI/target) * Ki
adj   = clamp(adj, -0.002, +0.002)     // ±2000 ppm
stepAdj = baseStep * (1 + adj)
```

Parameters: `Kp = 0.005`, `Ki = 0.001`, clamp ±0.002 (±2000 ppm). The wider ±2000 ppm window (vs the earlier ±500 ppm) allows the worklet to compensate for up to ~0.2% speed mismatch between the emulator and real-time, which is common in practice.

#### 3.7.3 Silence-Aware Depth Trim

**Problem**: When the emulator runs faster than real-time, it produces more VBLs (and thus more audio buffers) than real time elapses. During silence, this excess accumulates in the ring buffer. When real sound eventually arrives, it sits behind a wall of silence and plays with noticeable delay.

**Solution**: Two coordinated mechanisms prevent this:

1. **Push side** (`platform_audio_push`): Classifies each chunk as silent/non-silent and keeps the count of consecutive silent frames in the ring (`silent_frames`, reset on any non-silent push). All buffers (including silence) are always written to the ring to maintain stream continuity for the worklet's resampler and LPF.

2. **Worklet** (`process()`): After the normal output loop, if the ring is deeper than targetFrames and the consecutive silent frames are at least the ring's depth, trims the depth back to targetFrames by advancing `read_idx`, crossfading over 32 output frames from the last sample played.  The comparison is against the depth itself, in frames, so the whole skipped span is silence whatever size the producer's pushes are (they are 64-frame batches today, so a count of pushes would cover only a few milliseconds); the crossfade stays as a guard.

**Why trim in the worklet, not the push side**: The worklet owns `read_idx`. Manipulating it from another thread races with the worklet's read-modify-write of the index during `process()`, causing the worklet to overwrite the other side's changes — which manifested as audible glitches in earlier SharedArrayBuffer-based designs.

**Why always write (never skip)**: Earlier designs skipped silent buffers on the push side. This created gaps in the sample stream, causing the worklet's LPF and resampler state to lose continuity. The result was clicks/hiccups at silence-to-sound transitions (e.g., the boot beep).


### 3.8 Underrun Detection & Recovery

Worklet logic:
* Underrun condition: `have < 2` source samples available during the output loop.
* On underrun: increment the consumer's `underruns` counter and output zero for that output frame.
* All underruns are counted equally — there is no longer a distinction between "silent" and "non-silent" underruns.


### 3.9 Drift Between Host VBL and Macintosh VBL

Potential mismatch:
* Host display timer (e.g. 59.94 Hz, 59 Hz, or 60.00 Hz) vs required 60.147 Hz.
* If host provides fewer VBL ticks per second than needed, raw sample production runs *slow* relative to real Macintosh time → cumulative deficit.
* The micro rate trim (§3.7.2) compensates for up to ±0.2% mismatch. Beyond that, the ring gradually drains or fills.

Additional protection:
* If the emulator runs *fast* during silence: the depth trim (§3.7.3) prevents unbounded latency growth.
* If the emulator runs *fast* during active audio: the ring overfills; the producer overwrites the oldest frames, and the worklet, finding more than a ring's worth outstanding, resyncs to the target depth behind the newest. The rate trim also speeds up consumption, and the worklet's fill report (`fill_pm`) is the accelerated-mode governor's back-pressure signal.


### 3.10 Silence Handling

* Detection: All samples in a chunk are identical (any DC level) → classified as silent.
* All chunks (silent or not) are always written to the ring buffer. This maintains continuous sample flow for the worklet's resampler and LPF.
* The consecutive silent frame counter (`silent_frames` in the ring, kept by the push side) is the signaling mechanism. It is:
  - Increased by each silent push's frame count (saturating).
  - Reset to 0 on any non-silent push.
  - Read by the worklet to decide whether depth trimming is safe.
* The worklet trims only when that count is at least the ring's current depth, so the entire ring content is silence before trimming, whatever the push size.


### 3.11 Volume Handling

* The engines apply the guest's volume before the push (§3.5): the Plus PWM
  and the ASC multiply each frame by *v* / 7 (`audio_volume_apply`), the
  codec machines apply their 1.5 dB attenuation ladder. The frames in the
  ring, a capture and a recording all carry it.
* The worklet's gain is constant (0.9 of full scale); it ramps in from 0 over
  the first render quantum of a stream (`gainStep = (target - current) /
  frames`).


### 3.12 Logging & Diagnostics

Worklet path currently has minimal logging (can be expanded):
* Node creation: `[audio] worklet open rate=...Hz ch=... targetLatency=83.0ms (SAB ring)`.
* The underrun count lives inside the worklet (`AudioRingConsumer.underruns`);
  the silent-push count and the indices are in the ring's control block, and
  the worklet publishes the fill level (`fill_pm`, per mille of the target
  depth) every 32 quanta.


### 3.13 Security / Cross-Origin Considerations

The audio data path is a SharedArrayBuffer (the wasm heap under `-pthread`), and the emulator runs with pthreads (`PROXY_TO_PTHREAD`); both require cross-origin isolation (COOP/COEP) for the page as a whole. Use the integrated dev server which sets these headers:

* `make run` → runs `scripts/dev-server.py` (serves on http://localhost:8080 with COOP/COEP)

Autoplay policies: A user gesture is required to start audio in many browsers. Use the Run button or press a key/click inside the page; the UI resumes the `AudioContext` automatically on first gesture.

Testing: headless golden-WAV capture tests (§3.5) exercise the producer path deterministically; see `tests/integration/suite-plus/` (the `plus-beep` row).


### 3.14 High-Level Pseudocode (Current Implementation)

```pseudo
=== Push side (platform_audio_push, emulation thread) ===

  detect silence (all samples equal)
  memcpy nframes × channels int16 samples into the ring at write_idx & mask
  release-store write_idx += nframes      // overwrites the oldest if full
  silent_frames = sil ? silent_frames+n : 0; push_seq++

=== Worklet onmessage (audio thread) ===

  {rate}: srcRate = rate; flush pending (next process() restarts the stream)
  {stop}: retire — never touch the ring again

=== Worklet (process(), audio thread) ===

  if owner != me: retire
  w = acquire write_idx; r = read_idx
  if reset_gen moved or flush pending: r = w; started = false; gain -> 0
  avail = w - r                                // in frames, free-running
  if avail > capacity: r = w - targetFrames    // the producer lapped us
  every 32 quanta: publish fill_pm = avail / targetFrames
  if !started and avail < targetFrames and the stream is not quiet:
    output zeros; return

  // PI rate trim
  error = avail - targetFrames
  errI = 0.995 * errI + 0.005 * error
  adj = clamp(Kp * error/target + Ki * errI/target, ±2000ppm)
  stepAdj = baseStep * (1 + adj)

  // Output loop
  for each output frame:
    if have < 2: underruns++; output 0; continue
    per channel: linear interpolate two source samples,
                 one-pole LPF, DC blocker, gain
    advance frac += stepAdj; consume passed source frames
  if the ring ran dry: started = false; r = w2

  // Silence depth trim
  depth = w2 - r
  if depth > targetFrames and silent_frames >= depth:
    advance r by (depth - targetFrames); crossfade 32 frames
  store read_idx = r
```


### 3.15 The ASC producer

- **Power-on state.** The model comes up with `ascMode` 0 (off) and
  `ascClockRate` 0. The 1986 specification gives FIFO mode and, for chip
  version 0, 44.1 kHz instead; no shipped ROM can tell, since each writes
  both before reading them ([asc.md](../../../reference/hardware/asc.md)
  §13.1). A FIFO-only block runs FIFO mode from power-on, and the EASC
  reads clock rate 3 (44.1 kHz).
- **Rate.** `ascClockRate` 0 is C16M ÷ 704 = 15,667,200 / 704 =
  22,254.545 Hz exactly; 2 and 3 are 22,050 and 44,100 Hz. Each rate is a
  ratio *num* / *den*: the drain event waits ⌊*f* · *den* / *num*⌋ CPU
  cycles for a CPU clock of *f* Hz and carries the remainder
  (`period_frac`, in 1/*num* cycles, reset on a rate switch), so the mean
  period is exact. Each event is dated from the cycle the previous one was
  due at (`scheduler_event_deadline`), so the dispatch's overshoot does not
  add to the period. The host stream and a WAV header carry the
  whole-hertz figure (22,255).
- **Idle batching.** While the chip runs in FIFO mode with both FIFOs empty
  and no half-empty latch armed (the EASC: both channels starved), every
  sample repeats the last one and no status changes. The producer then
  schedules one event for the frames up to the next full push batch instead
  of one per sample. A guest write inside such a batch first produces the
  samples whose times have passed and re-arms the next one at its own time
  (`asc_catch_up`), so the frames pushed, and when, are the per-sample ones;
  only the number of scheduler events changes.
- **EASC.** The Quadra 700/900/950 build the chip as the Enhanced ASC
  (`asc_params_t.easc`, VERSION `$B0`): no wavetable mode (modes 2 and 3 do
  not run the chip), a fixed 44.1 kHz output, per-channel FIFO control
  blocks at `$F00`/`$F20` (pointers, SRC time increment, left/right scale
  factors in 1.7 fixed point, FIFO control, interrupt mask) and CD-XA
  coefficients at `$F10`/`$F30`. Per output sample each channel reads an
  input sample — a FIFO byte or a CD-XA 8/4/2-bit decoded one (a parameter
  byte, then 28 samples, low bits first, shifted by the range and added to
  the filter's prediction) — directly, or through the SRC (a 12-point
  Blackman-windowed sinc, Q14 taps at 64 phases, linearly interpolated); a
  channel whose FIFO is empty repeats its last value. The two channels are
  summed per side through their scale factors. FIFO status (`$804`) reports
  levels and is not cleared by a read; the interrupt is level-sensitive:
  asserted while the chip runs and an unmasked channel is less than half
  full (channel A recording: more than half full). Record mode fills FIFO A
  at the ADC clock (1,015 or 2,030 crystal clocks a sample); no ADC is
  connected, so it records mid-scale. The ROM's boot chime is CD-XA 4:1
  through the SRC.

## 4. Object-model / shell surface

`sound_surface.c` makes the one `machine.sound` node every engine presents:
the engine fills a `sound_surface_t` of callbacks (sample rate, volume, mute,
output and input enables, frames, peak, overruns, and the setters it
supports), and `sound_object_new_as` makes the node with the engine's class
(`pwm_sound`, `asc`, `psc_sound`, `amic_sound`, `davbus`, or the generic
`sound`), with the capture child (`sound.capture`) and `sound.match`.
Chip-register detail that only one engine has hangs off a child of its own
(`machine.sound.asc`), not on the shared node.

The platform boundary (`src/platform/*/platform.h`) is three functions, shared
by every machine:

```c
void platform_audio_open(uint32_t src_rate_hz, int channels /*1|2*/);
void platform_audio_push(const int16_t *frames, int nframes);
void platform_audio_set_rate(uint32_t src_rate_hz);   // e.g. ascClockRate
```

Producers do not call these directly — they go through `audio_out.c`
(`audio_out_open/push/set_rate`), a thin core-side front that forwards to the
platform sink and hosts the **capture sink** for deterministic audio testing
(the audio analog of the `machine.screen.match` screenshot machinery):

* `machine.sound.capture.start` / `machine.sound.capture.stop [file.wav]` —
  record the producer output **at guest rate** (pre-resampling, the guest's
  volume applied)
  between two points in a test script; bounded by instruction budgets, hence
  bit-reproducible on every host and in CI.
* `machine.sound.match <golden>.wav` — sample-exact comparison (PCM int16 WAV;
  channels + rate must match, zero tolerance on sample data). On mismatch it
  reports the first divergent sample index (and its timestamp) and writes the
  capture next to the golden as `<golden>.actual.wav` so it can be auditioned
  and diffed.

Goldens are regenerated by passing a path to `capture.stop` (then auditioned
once before committing); see `tests/integration/suite-plus/` (the `plus-beep` row).

In headless builds the `platform_audio_*` functions are no-op stubs — the
capture sink sits ahead of the platform boundary, so headless tests exercise
the exact frames the browser worklet would receive.

A second sink sits beside the capture: `audio_out_set_record_sink` installs
the screen recorder's while a recording runs, and every push reaches it with
the stream's channel count and rate; the recorder places the samples on
emulated time
([record.md](../record/record.md) §3.4).


## 5. Checkpointing

The sound subsystem supports state checkpointing for save/restore functionality:

Structure layout considerations:
* The `sound_t` struct is organized with plain data first (volume, enabled flag, the scan position and frame anchor, which buffer the chip plays) followed by pointers (buffer, memory map, scheduler) and transient host-side state.
* This layout lets the checkpoint write the contiguous plain-data prefix, up to the first pointer (`checkpoint_save_prefix`).

Checkpoint operations:
* **Save**: `sound_checkpoint()` writes only the plain-data prefix. Buffer pointer, memory map, scheduler and the pending push batch are NOT serialized; a `pwm_scan` event in flight is the scheduler's, saved with it.
* **Restore**: `sound_load()` reads the plain-data prefix over the sound device as built (`sound_init()` takes no checkpoint) and re-points `buffer` at the main or alternate buffer the saved state names. The actual buffer contents are NOT restored here—RAM is the memory map's block and already contains both main and alternate sound buffers.
* Nothing is re-driven after a restore: the load reads its own block and calls no other device.

Design rationale:
* Pointers would be invalid after restore (different address space).
* Buffer contents live in emulated RAM and are handled by `memory_map_checkpoint`.
* Only sound-specific state (volume/enabled) needs explicit serialization.


For questions or to propose changes, open an issue or extend this document with new experiments, depth traces, or quality metrics.

## 6. Testing

- `tests/unit/suites/asc` and `audio_wav` cover the ASC and the WAV
  capture; `audio_in` the input side.
- The golden-WAV rows capture the producers deterministically: the
  `plus-beep` row of `suite-plus`, `sound-frames`, `recorder-audio`,
  `av-sound-roundtrip`, and the boot chimes the suites assert.

## 7. Known debts

### 7.1 Current Limitations

| Area | Current Approach | Limitation |
|------|------------------|-----------|
| Resampling | Linear + micro step trim | Modest HF loss vs polyphase |
| Scheduling | AudioWorklet pull (SharedArrayBuffer ring) | Page needs COOP/COEP (SharedArrayBuffer, pthreads) |
| Latency | 5 VBL (~83 ms) by default, page-settable | Not dynamically lowered under perfect conditions |
| Jitter Resilience | Rate trim + silence depth trim | Non-silent starvation still audible gap |
| Drift Correction | PI rate trim ±2000 ppm | ~0.2% max; larger drifts cause underrun/overflow |
| Filtering | One-pole LPF @ ~8 kHz | Not brick-wall; still PWM residue |
| Volume Curve | Linear 0–1 | Not perceptually uniform |
| Threading | Worklet | Adds complexity vs simple main-thread fallback |


### 7.2 Planned / Potential Improvements

1. **Enhanced Diagnostics**: Periodic depth / underrun / ppm adjustment logs.
2. **Dynamic Target Latency**: tightening the (page-settable) target when the stream is stable.
3. **Better Resampler**: Polyphase FIR or windowed sinc for cleaner HF; optional toggle.
4. **Perceptual Volume Curve**: dB-ish mapping (e.g. approximate -30 dB to 0 dB across 0–7).
5. **Multi-Stage Filtering**: Higher order low-pass or noise shaping to tame PWM spectral edges.
6. **Fallback Auto-Select**: Detect absence of SAB and transparently revert to a main-thread scheduler.


### 7.3 Troubleshooting Quick Reference

| Symptom | Likely Cause | Mitigation |
|---------|--------------|-----------|
| No sound at boot | AudioContext suspended (no user gesture) | Click/press key before or during boot |
| Frequent early underruns then stabilize | Startup before buffer primed | Normal; start gate handles this |
| Repeating underruns during active sound | Ring draining; host too slow | Rate trim should compensate up to ±0.2% |
| Sound increasingly delayed over time | Silence accumulating in ring | Verify silence depth trim is active (`silent_frames` counting up during silence) |
| Click/hiccup at silence-to-sound transitions | Stream discontinuity | Ensure all buffers are written (never skipped) |


## 8. See also

- [davbus.md](davbus.md): the TNT and G3 codec engine.
- [audio_in.md](audio_in.md): host audio input.
- [asc.md](../../../reference/hardware/asc.md) (reference): the ASC.
- [record.md](../record/record.md): recording sound with the screen.
