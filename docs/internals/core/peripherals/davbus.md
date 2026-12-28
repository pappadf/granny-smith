# DAVbus sound cell and the AWACS codec

The **DAVbus** sound cell is the sound block of the Grand Central (TNT:
7500/8500/9500 and kin) and Heathrow (beige G3) I/O controllers: five 32-bit
little-endian registers at the controller's `+$14000`, a command port to the
codec, and DBDMA channels that move the samples. It is modelled once, in
[src/core/peripherals/davbus.c](../../../../src/core/peripherals/davbus.c) /
[davbus.h](../../../../src/core/peripherals/davbus.h), for both controllers.
The codec behind it — AWACS on the TNT machines, Screamer on the beige G3 —
shares its command semantics with the PDM's sound block, so what the codec
itself defines lives in
[src/core/peripherals/awacs.c](../../../../src/core/peripherals/awacs.c) /
[awacs.h](../../../../src/core/peripherals/awacs.h) and both families use it.

| Family | Glue | Output | Input |
|---|---|---|---|
| TNT | Grand Central (the mac-io sound cell, `machines/ppc/macio.c`) | DBDMA channel 8 | channel 9, from the audio-in source |
| Beige G3 | Heathrow (Screamer; a TDA7433 after the codec, `post_gains`) | DBDMA channel 8 | its audio-in channel, from the audio-in source |
| PDM | `machines/pdm/awacs.c` (AMIC face, its own DMA) | — | — |

The PDM uses only `awacs.c`; its register file and DMA are its own.

## 1. Responsibilities & design

`davbus.c` is the register block, the codec command port and the pacing of
the DBDMA output channel, written once for Grand Central and Heathrow; the
shared mac-io layer (`src/machines/ppc/macio.c`) builds it as a child of
either controller. What the codec's shadow registers mean (mutes,
attenuations, which output the listener hears) is in `awacs.c`, which the
PDM's own sound block shares. The cell owns no host audio: it renders into
the shared host stream of [sound.md](sound.md).

## 2. Key types & files

| File | Holds |
|---|---|
| `src/core/peripherals/davbus.c`, `davbus.h` | `davbus_t` (registers, codec shadows, pacing state: plain data) and `davbus_host_t` (scheduler, DBDMA engine and channels, CPU clock, staging buffer, the sound node) |
| `src/core/peripherals/awacs.c`, `awacs.h` | the codec semantics shared with the PDM: gains, mutes, `awacs_output_atten` |
| `src/machines/ppc/macio.c` | `macio_sound_build`: the cell as a mac-io child of Grand Central or Heathrow, and its checkpoint |
| `src/machines/gossamer/heathrow.c` | Heathrow's byte-lane window onto the block at `+$14000` |

## 3. Behaviour

### 3.1 Registers

`davbus_read32` / `davbus_write32` decode the block by `offset & $FF0`:

- **Sound control** (`+$00`): the sub-frame selects and the sample-rate code
  (bits 10:8: 44,100, 29,400, 22,050, 17,640, 14,700, 11,025, 8,820 or
  7,350 Hz). The two status bits CNTLERR (11) and PORTCHG (12) are
  write-1-to-clear; nothing raises them, so they are never stored.
- **Codec control** (`+$10`): an expanded-mode command, applied at once
  (NEWECMD never reads back set). EMODESEL (bits 23:22) selects the codec on
  the sub-frame — the one modelled codec sits on sub-frame 0, and a command
  for another is ignored and logged — then a 10-bit address and 12-bit data.
  The data lands in the codec's shadow registers (`davbus_t.codec`).
- **Codec status**, **clip count**: read-only.
- **Byte swap** (`+$40`): bit 0 says the sample data is little-endian.

### 3.2 The codec (`awacs.c`)

The shadow registers this model interprets are register 1 (the speaker and
headphone mutes), register 2 (output A, "volume A": headphones and line) and
register 4 (output C, "volume C": speaker), each holding a 4-bit left and
right attenuation code on the 1.5 dB ladder (`audio_atten_1p5db_x65536`).
`awacs_speaker_gains` gives output C's gains and mute (the PDM path);
`awacs_output_gains` gives the output the listener hears — C while it is
unmuted, otherwise A, which is the only one some machines drive (the beige
G3's driver keeps C muted and feeds its speaker through A) — and
`awacs_output_atten` its left code, which the sound node's `volume` reports.

### 3.3 Output pacing

The DBDMA engine moves whatever the device port accepts, so the output port
is a **frame-credit gate**. A pacing tick converts the scheduler cycles
elapsed since the last grant into frames at the codec rate — exactly, with a
running remainder (`tick_cycles`, `tick_frac`) — adds them to the port's
credit (capped at 100 ms of frames) and kicks the channel; the engine then
drains exactly the frames granted, and the port renders them (through the
codec's gains and the family's `post_gains`) into the host stream.

The tick arms itself only while the guest plays: the first port call that
stalls on credit arms it, and it disarms when the channel goes idle, which
forfeits any credit left. When it arms from idle with no credit outstanding
it stamps the grant time first, so the first grant of a playback covers the
time since the playback started, not the idle period before it. Everything
the guest observes — completion interrupts, `resCount`, ring progress —
advances in emulated time at the codec rate. The input channel, where the
family attaches it, gets the same grants and delivers silence.

### 3.4 Host stream

The cell opens the shared host stream stereo at the codec's reset rate; a
capture with no samples yet takes the rate the guest then programs, so a
boot-long capture is not split by the first rate change. Rendering meters
the frames pushed (`audio_meter_t`, the sound node's `frames` and `peak`);
the meter is host-side and not checkpointed.


### 3.5 The record path

The input channel is paced by the same tick as the output (its own frame
credit).  Its port fills whole frames from the audio-in source
([audio_in.md](audio_in.md)): the microphone when codec register 0's mux
(bits 11:9, one-hot) selects it (bit 10), silence on the inputs nothing
drives; the A/D gain from register 0's nibbles (bits 7:4 left, 3:0 right,
the ASCO ladder); 16-bit stereo in the cell's byte order (`+$40` bit 0).  A
sub-frame tail of a descriptor reads as silence.  The channel running or
not drives the host microphone's gate (`platform_audio_in_state`), checked
at each tick.
## 4. Object-model / shell surface

The cell is the `sound` child of Grand Central or Heathrow (on the beige
G3, `machine.board.grackle.heathrow.sound`): the shared sound surface
([sound.md](sound.md)) with the class `davbus`. Its `volume` reports the left
attenuation code of the output the listener hears (§3.2), and `frames` and
`peak` come from the host-side meter.

## 5. Checkpointing

`davbus_t` is plain data, and the mac-io sound node saves and loads it whole
(`sound_life` in `macio.c`). `davbus_host_t` is wiring, rebuilt when the
machine is built. The meter is host-side and not saved.

## 6. Testing

- `tests/unit/suites/davbus` pins the pacing against a stub DBDMA engine.
- `tests/integration/gossamer-device-tree` checks the `davbus@14000` node
  Open Firmware builds.
- The TNT and G3 boot rows (`suite-tnt`, `suite-gossamer`) play the startup
  sound through the cell.

## 7. Known debts

- Play-through (codec register 1's loopthru) does not route the input to
  the output.
- **One codec.** Only the codec on sub-frame 0 is modelled; commands for
  another sub-frame are logged and dropped.
- CNTLERR and PORTCHG are never raised.

## 8. See also

- [sound.md](sound.md): the shared host stream and sound surface.
- [audio_in.md](audio_in.md): host audio input, where a machine has one.
- [awacs.md](../../../reference/machines/pdm/awacs.md) (reference): the codec.
