# The AV family — Quadra 840AV and Centris/Quadra 660AV

`src/machines/av/av.c` and `av.h` hold the AV family ("Cyclone"/"Tempest"):
the board object, YMCA, MUNI, the I/O island and the interrupt routing.
The machines bind it through an `av_board_t` (per-machine hooks) and an
`av_board_desc_t` (per-machine data), in `q840av.c` and `q660av.c`
([q840av.md](q840av.md), [q660av.md](q660av.md)). The chips have their own
pages: [psc.md](psc.md), [civic.md](civic.md), [singer.md](singer.md),
[dsp.md](dsp.md), [vdc.md](vdc.md), [enet.md](enet.md). Hardware reference:
[av.md](../../../reference/machines/av/av.md) (family),
[q840av.md](../../../reference/machines/av/q840av.md),
[q660av.md](../../../reference/machines/av/q660av.md).

## 1. Responsibilities & design

YMCA is the memory controller that defines the generation; the PSC
([psc.md](psc.md)), which absorbs VIA2, the interrupt controller and every
DMA channel, gives the platform its character. The family's traits, each a
modelling decision ([av.md](../../../reference/machines/av/av.md) §1–§5 for
the hardware):

- **One ROM, two machines.** Both boards run the same 2 MB image (checksum
  `$5BF10FD1`) mapped at `$40800000` — the first `rom_size = 0x200000` profile
  in the tree. The only identity input is a 4-bit strap nibble the ROM reads
  out of YMCA (§2.4 of the family reference): `$F` = Quadra 840AV (Cyclone,
  40 MHz), `$B` = Centris/Quadra 660AV (Tempest, 25 MHz).
- **Access-triggered ROM overlay** (a modelling choice: the hardware
  trigger is undetermined, [reference av.md](../../../reference/machines/av/av.md) §3.5).  Out of reset the ROM is
  readable at `$00000000`; the first access to the ROM aperture drops the
  overlay, RAM
  appears at zero and the aperture becomes direct ROM pages. Unlike GLUE/MDU
  there is no VIA overlay bit, and unlike the MCU family there is no software
  disable **at all** — `YMCA_EPROMmode` is never written and `vOverlay` does
  not exist on this platform (PA4 is reused as `vReqAEnable`). The reset PC
  (`$0000002A`, from ROM offset 4) is a `JMP $40800074`, so the drop happens
  on the very first instruction fetch, before any RAM is touched. (Overlay
  hardware: [av.md](../../../reference/machines/av/av.md) §3.5.)
- **No VIA2, no ASC, no SWIM, no SONIC, no IOPs.** The PSC replaces all of
  them. The machine has no VIA2 object (no `machine.via2`), and the IPL-2
  path is the PSC's 3-register pseudo-VIA2 window. VIA1 itself is the generic 6522
  (`src/core/peripherals/via.c`) at island offset 0.
- **CPU-ID register** at `$5FFFFFFC` reads `$A55A2830` and must **not** be
  writable — `GetCPUIDReg` write-probes it, so writes are dropped and the
  probe reads back the constant. Modelled as its own page-sized device window
  at `$5FFFF000`.
- **256 KiB I/O island at `$50F00000`**, mirror mask `$3FFFF`, which also
  serves the non-serialized alias at `$50F40000`. Decode: VIA1 `$0000`,
  PSC-VIA2 window `$2000`, SCC `$4000`, Ethernet address PROM `$8000`,
  53C96 `$18000` (+ Curio's rDMA port at `$18100`), MACE `$1C000`, New Age
  `$2A000`, clock synthesizer `$2E000`, MUNI `$30000`, YMCA `$30400`,
  Sebastian `$30800`, PSC `$31000`, CIVIC `$36000`. CIVIC also answers at
  `$50036000` (the decoder ignores A20–A23 within `$50xxxxxx`), registered as
  a separate region. (Decode: [av.md](../../../reference/machines/av/av.md)
  §3.2/§3.3.)
- **Interrupts**: VIA1→IPL 1, the PSC-VIA2
  window→IPL 2 (**SCSI and floppy arrive here**, not at the PSC level
  registers), MACE→3, SCC/Singer/DMA-complete→4, DSP→5, 60.15 Hz→6, NMI→7.
  The family instantiates the shared `machine_irq_update` engine with its
  own routing table ([av.md](../../../reference/machines/av/av.md) §5.1).

## 2. Key types & files

| Device | Where | Notes |
|---|---|---|
| PSC | [psc.c](../../../../src/machines/av/psc.c) | interrupt controller + 7-channel DMA + sound/DSP latches — [psc.md](psc.md) |
| CIVIC + Sebastian | [civic.c](../../../../src/machines/av/civic.c) | frame buffer, bit-serial registers, RAMDAC — [civic.md](civic.md) |
| Cuda | [cuda.c](../../../../src/core/peripherals/cuda.c) | ADB/PRAM/RTC behind VIA1's shift register — [cuda.md](../../core/peripherals/cuda.md) |
| New Age | [new_age.c](../../../../src/machines/av/new_age.c) | µPD72070 FDC: the shared chip model (`core/peripherals`) on PSC DMA channel 3 and VIA2 bit 5, driving one internal SuperDrive — [new_age.md](../../core/peripherals/new_age.md) |
| Ethernet | [enet.c](../../../../src/machines/av/enet.c) | the shared MACE core (`core/peripherals/mace.c`) on PSC channels 1/2 and level 3, the Apple address PROM, the AAUI port cabled to the AppleTalk network (EtherTalk) — [enet.md](enet.md) |
| SCSI | 53C96 (`core/peripherals`) | at `$18000`, `$10` stride; real DMA on PSC channel 0, which the HAL polls |
| SCC | `scc.c` (`core/peripherals`) | single base `$50F04000`, offsets bCtl/aCtl/bData/aData = 0/2/4/6 |

`av_board_desc_t` carries the per-board data: the identity nibble, the
clock, `muni_present`, the soldered RAM and SIMM wiring, and `vram_size`
(840AV 2 MB, 660AV 1 MB; [civic.md](civic.md) §3.6).

## 3. Behaviour/algorithms

### 3.1 YMCA (`$50F30400`)

(Hardware reference: [av.md](../../../reference/machines/av/av.md)
§2.3–§2.6.)

Every YMCA register is **one bit wide, accessed as a longword with the value
in bit 31** — which is why the ROM writes `0` or `-1` everywhere. `av.c` stores
one bit per longword slot. The machine-ID straps (`+$38/$3C/$40/$44`) read the
board's nibble; the speed and width registers latch and read back. Their
electrical semantics are undocumented, and the ROM only ever writes three fixed
patterns per clock grade, so accept-and-readback is the correct model, not a
shortcut.

**The bank registers drive the RAM decode** (`av_ymca_remap`). Bank `n`'s
block holds a boundary in MB (bits A20–A26) and a size code: the bank appears
at its boundary in a window of `1 MB << (code − 1)` (code 0 = off), repeating
through it when it is smaller. The ROM sizes memory against exactly that:

- `@YMCASplit` (and power-on) put bank `n` at `n × 16 MB` with 16 MB windows;
- `YMCASizeBanks` finds each bank's size where its signature wraps, twice
  (standard, then wide mode — width is not modelled, both passes agree);
- `YMCAMerge` packs the banks it can use largest first from 0. A bank whose
  size is not a power of two has no code and is switched off.

A bank's ten bits are written boundary first, `Sz2` last, so the decode is
rebuilt on each bank's `Sz2` write; windows it leaves decode nothing, so
they do not echo.

The installed RAM is the board's banks (`av_ram_banks`): the soldered bank
(660AV: 4 MB as bank 0) and SIMMs of 4/8/16/32 MB, slot `k` on banks
`simm_first_bank + 2k`/`+1` (a 32 MB SIMM is two 16 MB banks). Which banks
the slots are wired to is undocumented; it only decides the order of equal
banks. The flat RAM image holds the banks in merged order, so after
`YMCAMerge` the decode is the image at 0 — what the 040 walker, DMA and
checkpoints address. A total that is no SIMM population of the board is not
in the profile's list, and the build refuses it: RAM presented as one flat
block would leave banks the ROM switches off (28 MB flat is 16 + 12, and a
12 MB bank has no size code).

### 3.2 MUNI (`$50F30000`)

(Hardware reference: [av.md](../../../reference/machines/av/av.md) §5.4.)

Two latches the boot ROM touches: `IntCntrl` (+`$00`) and `Control` (+`$08`),
and the block-attempt enables (+`$0C`, `BlkAttmpt`) the Slot Manager and
`_SlotBlockXferCtl` read-modify-write for a card that can be a block-transfer
slave: written bit n enables slot n+1, and a read returns the mask shifted
left by one (bit n = slot n). The 840AV's slots C, D and E are declared
(`machine.nubus`; their `/NMRQ` lines reach the PSC's SInt bits 3–5), and
so is the 660AV's one slot, `$E`, when its NuBus adapter option is installed
([q660av.md](q660av.md) §2). Whether MUNI is present is the board
descriptor's `muni_present`, which the 660AV's adapter option sets.
The load-bearing behavior is the **absence** case: a 660AV without the NuBus
adapter has no MUNI at all, so reads *and* writes of the whole MUNI window
(`$50F30000`–`$50F303FF`) raise a bus error. That is what makes the ROM's `TestForMUNI` clear `MUNIExists`;
a model that answers the read instead leaves the flag wrongly set. The
speed-programming write in `JumpIntoROM` runs under a temporary bus-error
handler and is skipped harmlessly.

### 3.3 The SCSI interrupt

PSC-VIA2 IFR bit 0 is sometimes described as a "SCSI mirror" of bit 3.
Driving it as a second interrupt source breaks the boot: the ROM's level-2
dispatcher is pattern-indexed, and the extra bit produces IFR combinations
(`$09`/`$29`) it never expects; the SCSI service then runs from the wrong
table entry and the SCSI Manager's next select is never issued.
`av_scsi96_irq` therefore drives only bit 3.

## 4. Object-model / shell surface

`machine.board` is the AV board (overlay, YMCA, MUNI); its chips are its
children (`machine.board.psc`, with `psc.sound`; CIVIC; the DSP). The
840AV's NuBus slots are `machine.nubus`.

## 5. Checkpointing

The board's block is the overlay flag, the YMCA registers and the three MUNI
latches. Its load marks the overlay's decode stale and, once the overlay has
dropped, decodes RAM from the loaded bank registers. The chips save their
own blocks.

## 6. Testing

- `tests/unit/suites/psc/` — the DMA engine against the known-good
  register sequences the shipping drivers issue, the Ethernet channels'
  chain-mode receive included.
- `tests/unit/suites/mace/` — the shared MACE core ([enet.md](enet.md)).
- `tests/integration/av-ethertalk-afp/` — EtherTalk end to end: `.ENET`
  opens (its three MACE loopback self-tests pass through PSC channels 1/2),
  the Chooser lists the emulated AppleShare server over Ethernet, and the
  840AV mounts it and copies a 410 KB file off it.
- `tests/integration/av-appletalk-afp/` — the same over LocalTalk (PSC
  channel 5).
- `tests/unit/suites/civic/` — the bit-serial codec, sense protocol, CLUT and
  VBL ack dance.
- `tests/integration/suite-av/` — identity, RAM sizing, video bring-up
  (ROM only), the chime, DSP boot and determinism, the audio-in plug
  contract, checkpoint round-trip, plus the System 7.1 hard-disk desktop
  boot, video-in, beep, TTS, sound-record and speech-recognition rows for
  both machines, and the floppy rows (mount, 800K, write/eject, format and
  a cold boot from the 7.6 install floppy). Every row gates on `have_media()`; the 2 MB ROM and the
  7.1 AV hard-disk image are in the project's test corpus, so the
  gating is a stale-checkout guard rather than a pending-data placeholder.

## 7. Known debts

Not modelled: GeoPort serial receive DMA (transmit DMA is, for LocalTalk:
[psc.md](psc.md)); Ethernet beyond the emulator's AppleTalk network (the
cable carries EtherTalk to the built-in AppleTalk servers only); the
DSP's external-memory wait states ([dsp.md](dsp.md) §3.1).

## 8. See also

- [psc.md](psc.md), [civic.md](civic.md), [singer.md](singer.md),
  [dsp.md](dsp.md), [vdc.md](vdc.md), [enet.md](enet.md)
- [core/peripherals/cuda.md](../../core/peripherals/cuda.md),
  [core/peripherals/new_age.md](../../core/peripherals/new_age.md)
- [mcu.md](../mcu/mcu.md) — the 040 Quadras before the AV generation
