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
| TNT | Grand Central (the mac-io sound cell, `machines/ppc/macio.c`) | DBDMA channel 8 | channel 9, recording silence |
| Beige G3 | Heathrow (Screamer; a TDA7433 after the codec, `post_gains`) | DBDMA channel 8 | its audio-in channel, recording silence |
| PDM | `machines/pdm/awacs.c` (AMIC face, its own DMA) | — | — |

The PDM uses only `awacs.c`; its register file and DMA are its own.

## 1. Registers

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

## 2. The codec (`awacs.c`)

The shadow registers this model interprets are register 1 (the speaker and
headphone mutes), register 2 (output A, "volume A": headphones and line) and
register 4 (output C, "volume C": speaker), each holding a 4-bit left and
right attenuation code on the 1.5 dB ladder (`audio_atten_1p5db_x65536`).
`awacs_speaker_gains` gives output C's gains and mute (the PDM path);
`awacs_output_gains` gives the output the listener hears — C while it is
unmuted, otherwise A, which is the only one some machines drive (the beige
G3's driver keeps C muted and feeds its speaker through A) — and
`awacs_output_atten` its left code, which `machine.sound.volume` reports.

## 3. Output pacing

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

## 4. Host stream and state

The cell opens the shared host stream stereo at the codec's reset rate; a
capture with no samples yet takes the rate the guest then programs, so a
boot-long capture is not split by the first rate change. Rendering meters
the frames pushed (`audio_meter_t`, the `frames` and `peak` of
`machine.sound`); the meter is host-side and not checkpointed.

`davbus_t` (the register file, the codec shadows and the pacing state) is
plain data the family checkpoints whole; `davbus_host_t` is the wiring
(scheduler, DBDMA engine and channels, the CPU clock the pacing is exact
against, the staging buffer) rebuilt at construction. `machine.sound` on
these machines is the shared surface ([sound.md](sound.md)) with the class
`davbus`.

The unit suite `tests/unit/suites/davbus` pins the pacing against a stub
DBDMA engine.
