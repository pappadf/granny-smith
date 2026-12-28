# AWACS + sound engine — the PDM sound path

`src/machines/pdm/awacs.c`.  The sound block AMIC decodes at `$50F14000`
($20 byte registers) plus the AWACS codec behind its command port.  The
codec is the ITT ASCO 2300 data sheet's promised **expanded-command-set
part** — the 16-bit `reg<<12 | data12` addressed register file the plain
24-bit cell spec reserves its Expand bit for — not a plain ASCO part;
everything software-visible — the register file, the double-buffered DMA
engine, the completion flags and interrupts — is AMIC's.  Sources: the
shipping ROM's boot beep, AWACS `sdev` component and `.AppleSoundInput`
driver (disassembly), the ITT ASCO 2300 datasheet, and the Developer Note
pp. 46–48.  Hardware reference:
[awacs.md](../../../reference/machines/pdm/awacs.md), cited by section
below (§1.5 for the codec-family lineage).  The AV family's Singer
(`av/singer.c`, `singer.md`) is the non-expanded face of the same codec
spec and the structural template for the engine.

## 1. Responsibilities & design

`awacs.c` is the PDM's sound path behind AMIC: the codec's command port and the double-buffered output DMA engine, rendering into the shared host audio stream.

## 2. Key types & files

| Name | What it is |
|---|---|
| `awacs.c` | the register file, the codec command port, the output engine |

## 3. Behaviour/algorithms

### 3.1 Register file (byte registers, offsets from `$50F14000`)

(Reference: [awacs.md](../../../reference/machines/pdm/awacs.md) §2.1–§2.9,
register by register.)

| Off | Function |
|---|---|
| `+$00` | codec command handshake: software loads `+$01`/`+$02`, strobes `$C0`; **BUSY (bit 7) clears within the same access** (the serial link is fast at emulated-time scale, and the ROM spins on it with a ~170k-iteration timeout per command otherwise).  `$40` = idle/cancel. |
| `+$01/+$02` | 16-bit command, big-endian: `reg<<12 \| data12`.  Registers are write-only on hardware; the model keeps shadows. |
| `+$04/+$05` | codec status, bits 23:8 of the ASCO status aux field: `+$04` = expand / A/D valid / overflow L,R / error number, **always `$40`** (valid, error 0); `+$05` = revision (7:4) / manufacturer (3:0), **always `$21`** — the original AWACS is revision 2 (Screamer is 3).  No ROM path reads them; MacTest Pro's Sound Status test requires exactly these values. |
| `+$06` | codec status; bit 3 = headphone connected — a plain latch read; nothing sets it (no jack modeled), so the speaker path stays live. |
| `+$08/+$09` | half-buffer length in frames (system software always writes `$0400` = 1024). |
| `+$0C…+$0E` | 24-bit output position: window offset of the current fetch pointer, 64-byte granularity, advancing in real time while RUN is set; **0 when stopped** (the boot beep drains by polling `(value & $3FFC0) == 0`). |
| `+$10` | bit 0 = output RUN; bits 2:1 = the codec rate for both directions (`%10` = 44 100, else 22 050 — exactly the drivers' read-back predicate). |
| `+$11` | input control: bit 7 = input RUN (starts and stops the input engine, §3.4); subframe select bits 5:2 stored. |
| `+$14` | input flags/enables: bit 6 = half 0 (`window+$C000`) filled, bit 7 = half 1 (`+$E000`), W1C; enables in bits 3:2 gate them into the DMA summary (`$50F2A00A` bit 0). |
| `+$18` | output flags (W1C, never read-to-clear): bit 6 = half 0 (`window+$10000`) complete, bit 7 = half 1 (`+$12000`), bit 5 = underrun/stopped; enables in bits 3:1 gate flags 7:5 with a shift of 4. |

### 3.2 Codec registers (behind the command port)

(Reference: [awacs.md](../../../reference/machines/pdm/awacs.md) §2.10.)

Only 0/1/2/4 are ever addressed: input mux/gain (0), mutes/loopthru (1 —
bit 7 speaker mute honored), headphone attenuation (2), speaker
attenuation (4 — bits 9:6 left, 3:0 right, 0 = loudest, −1.5 dB/step, the
same ladder as Singer's; the chime volume law `(7−vol)×2` rides on it).

### 3.3 The output datapath

(Reference: [awacs.md](../../../reference/machines/pdm/awacs.md) §2.9 for
the DMA window and buffer map, §3.3 for the engine, §4.2 for the boot
beep.)

One 256 KB-aligned physical DMA window (base bytes at `$50F31000/1`) with
fixed half-buffer regions at `+$10000`/`+$12000`.  While RUN is set, a
scheduler event fires per half-buffer period; at each completion the model
**renders the half that just finished** — 16-bit big-endian interleaved
stereo read through the identity page table (the 7100/8100 fixed bank
windows are not host-identity, so no raw RAM-offset shortcut), speaker
attenuation and mute applied — into the shared host stream
(`audio_out.h`), then raises the half's flag (or ERR if the previous flag
is still pending), flips, and re-arms.  Clearing RUN raises the
stopped/underrun flag (bit 5), matching the ROM's stop sequences which
ack it after stopping.

Everything is deterministic (a pure function of guest RAM and the event
cadence), so `pdm-rom-ladder` matches the whole boot chime against a
golden WAV sample-exactly.

### 3.4 The input datapath

(Reference: [awacs.md](../../../reference/machines/pdm/awacs.md) §4.4 for
the driver's sequences.)

The input engine is the output's mirror over the `+$C000`/`+$E000` halves,
with the shared length (`+$08/+$09`) and rate (`+$10`).  While input RUN
(`+$11` bit 7) is set, an event fires per half-buffer period and **fills
the half that just finished recording**: the audio-in source's frames
([audio_in.md](../../core/peripherals/audio_in.md)) when codec register 0's
mux selects the microphone (bit 10; nothing drives the CD and telecom
inputs, which read silence), the A/D gain from register 0's nibbles (the
ASCO ladder, `audio_in_adgain_x65536`), written 16-bit big-endian stereo
into the window; then it raises the half's flag in `+$14` and flips.  RUN's
edges drive the host microphone's gate (`platform_audio_in_state`).

## 4. Object-model / shell surface

`machine.board.amic.sound`: `sample_rate`, `out_enabled`, `frames` (sample frames
rendered), `peak` (loudest |sample| since power-on), `in_enabled` (input
RUN), `match` (golden-WAV compare) — plus the shared
`machine.board.amic.sound.capture` sink and the microphone,
`machine.board.amic.sound.audioin` ([audio_in.md](../../core/peripherals/audio_in.md)).  The host stream
opens at 44 100 Hz (the AWACS master-clock family rate), so a capture
armed before the chime stays valid for golden matching.

## 5. Checkpointing

The AMIC's block holds the register file, the codec registers and the engines' positions; the sound node's block is the audio-in source's state and loaded WAV; host audio is outside checkpoint scope.

## 6. Testing

`pdm-rom-ladder` (the boot chime against a golden WAV) and `suite-pdm` (its `pdm-sound-in-device` row drives the input engine as `.AppleSoundInput` programs it).

## 7. Known debts

- Play-through (codec register 1 bit 6) does not route the input to the
  speaker.

## 8. See also

- [amic.md](amic.md), [pdm.md](pdm.md)
- [davbus.md](../../core/peripherals/davbus.md) — the mac-io machines' AWACS face
