# SWIM III — the shared floppy controller model (`swim3.c`, `swim3_xfer.c`)

SWIM III is Apple's third-generation Sony floppy controller: every Power
Macintosh 6100/7100/8100, the 7500/8500/9500 family, the Network
Servers and the beige G3 carry one, always driving a single internal manual-inject
SuperDrive.  The chip is the same part everywhere; what differs per board
is how it is decoded, which DMA engine feeds it and where its interrupt
lands.  So the chip lives once, in `src/core/peripherals/swim3.c` and
`swim3_xfer.c`, and each board supplies a small backend (§2).

Sources: Apple SWIM3 ERS v1.2 (3/24/93); the ISM ASIC specification rev
4.1 and SWIM2 ERS rev 3.1 for lineage; Apple, *Power Macintosh Computers*
Developer Note (1994), pp. 15–23 and Table 3-7; Apple, *Guide to the
Macintosh Family Hardware*, 2nd ed., for the GCR sector format and speed
zones; Linux `drivers/block/swim3.c` and Open Firmware's own `swim3`
package for how the Grand Central boards drive it. The chip's hardware
reference page is [swim3.md](../../../reference/hardware/swim3.md)
(section 2 for the register file, section 3 for behaviour); this document
covers the emulator model.

## 1. Responsibilities & design

The chip is modelled once and works at the sector level, not the flux level
(§3.4.1), with the disk's rotation modelled so that headers and sectors
pass under the head at the rate the guest expects. It owns no bus, no DMA
and no interrupt line: a board supplies those through a backend
(`swim3_backend_t`, §3.1). The drive and the medium are the shared floppy
drive model of [floppy.md](floppy.md).

## 2. Key types & files

| Part | File | What it owns |
|---|---|---|
| register file + drive protocol | `src/core/peripherals/swim3.c` | the 16 registers, their readback / read-to-clear semantics, the interrupt contract, the Sony drive-register sense/strobe protocol, head routing |
| transfer engine | `src/core/peripherals/swim3_xfer.c` | header hunt, sector read and write, whole-track format, raw capture, the GCR nibble stream (the codec, shared with the IWM/SWIM track codec and the MOOF reader, is `src/core/storage/gcr.c`), the rotational model |
| drive and media | `src/core/peripherals/floppy.c` | head position, motor, the disk image, the drive's bay (`<controller>.drive[0]`, e.g. `machine.board.amic.floppy.drive[0]`) |
| board backend | `src/machines/pdm/swim3.c`, and the mac-io cell Grand Central and Heathrow share, `src/machines/ppc/macio.c`, over the DBDMA byte ring `src/machines/ppc/swim3_dbdma.c` | register stride, the DMA byte movers, the interrupt sink |

## 3. Behaviour

### 3.1 The backend contract (`swim3_backend_t`)

```c
bool (*dma_running)(void *ctx);            // a channel is open for the transfer
bool (*dma_get)(void *ctx, uint8_t *out);  // one byte to write, or false
bool (*dma_put)(void *ctx, uint8_t value); // one read byte toward memory, or false
void (*set_irq)(void *ctx, bool level);    // the chip's IRQ pin
```

The engine sees only "one byte, yes or no".  A `false` is what the chip's
own FIFO would report — an underrun on write, an overrun on read — and
ends the transfer with the matching Error bit.  The PDM answers from the
AMIC floppy channel (`pdm_amic_fd_dma_*`); Grand Central (TNT) and
Heathrow (the beige G3) answer from a byte ring in front of DBDMA channel
1 (`ppc/swim3_dbdma.c`), which turns the engine's push into the DBDMA
engine's pull.

`swim3_t` is plain data first — the checkpoint block (`swim3_checkpoint`,
or `SWIM3_CP` in a board's own field list) is that prefix — followed by the
drive, scheduler and backend pointers, which the board binds once with
`swim3_bind()` in its connect (directly on the PDM, through
`swim3_dbdma_bind` behind DBDMA).  A restore binds nothing.

### 3.2 Registers

Sixteen byte-wide registers, addressed here by **index**; the board
decodes its own stride (`$200` on the PDM, index = offset >> 9; `$10`
behind Grand Central and Heathrow, index = offset >> 4).  Three indices
read and write different things.

| # | Write | Read |
|---|---|---|
| 0 | Data (FIFO) | Data — the Mac OS driver never uses PIO; the model has none |
| 1 | Timer | Timer — the running count, live |
| 2 | — | Error, **read-to-clear** |
| 3 | ParamData (write precompensation, a nibble per transition pair: `$7` is nominal, no precompensation; the ROM driver writes `$95`) | — |
| 4 | Phase — CA0/CA1/CA2/LSTRB | Phase, **reads back what was written** |
| 5 | Setup | Setup |
| 6 | Zeroes — clears the 1-bits of Mode | Mode |
| 7 | Ones — sets the 1-bits of Mode | Handshake |
| 8 | — | Interrupt, **read-to-clear** |
| 9 | Step | Step |
| 10 | CurTrack | CurTrack — cylinder in 6:0, head in bit 7 |
| 11 | CurSect | CurSect — sector in 6:0, `Last_ID_valid` in bit 7 |
| 12 | Gap (gap-3 pad requests) | FormatByte — the header's 4th byte |
| 13 | FirstSector | FirstSector |
| 14 | SectorsToXfer | SectorsToXfer |
| 15 | IntMask | IntMask |

Readback properties a driver will not get past without:

1. **Phase reads back.**  The Mac OS `InitSWIMChip` loops `$05`, `$06`,
   `$07` through it as the chip-presence test.
2. **Setup reads back**, and `LoadSWIMparams` compares after writing.
3. **IntMask is read-modify-write.**
4. **Interrupt and Error clear on read**, often read with `tst.b` purely
   for the side effect.  Handshake bit 5 mirrors "Error is non-zero".  The
   ERS lists Handshake bit 1 as 0; the model sets it while an enabled
   interrupt is pending, as drivers that poll it expect (observed driver
   behaviour, not an ERS statement).
5. **The Timer counts.**  A loaded value decrements at 1 MHz, the running
   count reads back live, and TIMER_DONE fires at zero.  The Mac OS
   driver never touches it; Copland's floppy plugin and **Open Firmware's
   swim3 package** pace every drive-register access with it (load,
   poll to zero, proceed).

There is no IWM mode and no ISM compatibility: no four-write entry
sequence, no `Q6L/Q7H` addressing.

#### 3.2.1 Mode bits (`Zeroes` / `Ones` / `Mode`)

`$01` EnableInts · `$02` Drive1Enabled · `$04` Drive2Enabled · `$08`
StartAction (GO) · `$10` WriteMode · `$20` HeadSelect (the drive SEL line)
· `$40` FormatMode · `$80` GoStep.

#### 3.2.2 Setup bits

`$02` CopyProtMode (raw) · `$04` GCRMode · `$08` ClockDiv2 · `$10`
DisGCRConv · `$20` IBMDrive · `$40` GCRWrites · `$80` SoftReset.  The
Mac OS driver's per-format values are `$4C` for every GCR format and `$28`
for MFM 720K/1440K (Open Firmware uses `$28` too), which is how the
engine knows which framing the chip is in.

#### 3.2.3 Interrupts

One flag each for the timer (`$01`), step complete (`$02`), an address
header read (`$04`), a transfer done (`$08`) and a Sense-line transition
(`$10`).  A source sets its flag regardless of the mask; the IRQ line
asserts when `EnableInts && (Interrupt & IntMask)`, and reading Interrupt
clears every flag and drops the line.  Where the line goes is the
board's: pseudo-VIA2 device bit 5 on the PDM, Grand Central interrupt 19
on the TNT boards, Heathrow's SWIM3 source on the beige G3.

### 3.3 The drive

Sixteen 1-bit status registers and eight strobe registers, addressed by
`{SEL, CA2, CA1, CA0}` where SEL is Mode bit 5 and CA0–2 are Phase bits
0–2.  A strobe is a rising edge on LSTRB (Phase bit 3).

**A sense read answers on two handshake bits.**  The ERS lists bit 2
"RDData — direct read of drive data" and bit 3 "Sense — direct read of
rddata input"; the Mac OS `.Sony` driver samples bit 2, Open Firmware's
swim3 package and Linux's driver sample bit 3 (`stat & DATA`, `DATA =
0x08`).  The model drives both.  (A model that drove only bit 2 answered
every Open Firmware sense with 0 — "drive present, disk in" by luck,
"single-sided" by the same luck — and the firmware's `open` ended in
`BAD DISK`.)

The emulated drive is a SuperDrive: `rNoDrive` = 0, `rDoubleSided` = 1,
`rMFMDrive` = 1, the `x011` pattern the Mac OS `FindDriveKind` decodes as
`DSMFMGCRDriveKind`.  Drive 2 senses absent at every address.

The drive answers from the drive set's one Sony sense table
(`sony_drive_sense`, `floppy.c`), the table the IWM and the SWIM read too:
direction (0), step (1), motor (2), disk-in-place (8), write-protect (9),
track-0 (10), the SuperDrive's MFM-mode latch (13), ready (14: a disk in
place and the motor on) and HD-versus-DD media (15).  The SWIM III answers
the data heads (4, 12) and the index (11) itself.  Its strobes go to the
drive set's one strobe table (`sony_drive_strobe`): the direction, motor
and eject latches and the SuperDrive's MFM-mode latch, which a motor-off
clears, are the drive's.

**Head routing.**  Addresses 4 and 12 (RdData0 / RdData1) are also the
head select: whatever the SEL/CA lines address at transfer time is the
head whose data the chip decodes.  The model routes whenever Phase or
HeadSelect changes, not only when a sense is read — the Mac OS driver
reads the sense there, Open Firmware just sets the lines and starts the
transfer, and a model that routed only on the read gave side 0 for every
side-1 block.  During a GCR format the driver uses addresses 1 and 15 for
the same purpose (they read back as 1 while it writes from the index).

### 3.4 The transfer engine

#### 3.4.1 Sector level, not flux

The engine models the disk at the **sector** level and reads and writes
the image directly.  SWIM3 does header parsing, sector matching, CRC and
the GCR 6↔8 conversion itself, and the only thing guest software ever
observes is the DMA byte stream, whose contents the ERS specifies byte
for byte:

| Encoding | What a sector read deposits |
|---|---|
| MFM | exactly the 512 decoded data bytes — no header echo, no CRC |
| GCR | 1 sector byte, then 703 six-bit values: 12 tag bytes + 512 data bytes as 699 nibbles, then 4 checksum nibbles |

Then `Gap`-many pad requests (drivers set it to zero).  The cost: media
that depend on flux timing or non-standard sector layouts do not work,
and a damaged image reads as a clean error.  The same trade the IIfx's
`iop_swim.c` and the SE/30's `iwm.c` make.

#### 3.4.2 Rotation is modelled

The head sees one sector's worth of track per (revolution ÷
sectors-per-track): 300 rpm for 1.44 MB and 600 rpm for 720 KB in MFM, the
zone's rpm (394…590) in GCR.  Two
guest behaviours observe it: the drivers' per-sector and per-track
timeouts, and the Mac OS GCR format routine, which self-tunes its
intersector sync count by measuring rotational wrap.

While GO is set in read mode, every header that passes updates
CurTrack/CurSect/FormatByte and raises the ID interrupt.  A header that
matches `FirstSector` (bit 6 = match any) with `SectorsToXfer` non-zero
streams its data field and decrements the counter — and **the remaining
sectors are "accessed continuously"** (ERS register `$E`): once the first
has matched, every following header on the track is the next sector, no
match required.  Open Firmware and Linux read a track's tail in one
transfer this way (`FirstSector = n`, `SectorsToXfer = spt − n + 1`); the
Mac OS driver's one-sector transfers never see the difference.  The
counter is real and visible after an error, not a boolean.

The engine's service slots land exactly on header boundaries; the slot
delay is rounded up and the header index is computed with a small
nudge, because a slot a fraction of a nanosecond early would name the
header just delivered a second time — and a continuous transfer would
hand that duplicate to the driver as the next sector (seen as corrupted
program loads from Open Firmware before the fix).

The revolution time, the header arithmetic (nudge included) and the
sector read/write come from the shared floppy geometry
(`floppy_media_rev_ns`, `floppy_media_next_header`,
`floppy_media_read_sector` / `_write_sector` in `floppy_geometry.h`),
which the New Age model times its media by too.  The spindle speed is the
SuperDrive's, so both controllers see the same rotation: 720 KB at 600 rpm
(the µPD72070 specification; at the 500 kbit/s data rate both MFM densities
use, a 720 KB track holds half the bits of a 1.44 MB one).

#### 3.4.3 Format detection falls out of the geometry

The Mac OS driver's search order is MFM1440K, MFM720K, GCR800K, GCR400K,
GCRonHD, and every wrong-mode attempt has to fail: the engine presents
address fields only when the chip's framing (Setup bit 2) matches the
medium's current format, so a wrong-mode attempt sees nothing and the
driver's timeout fires.  The test applies to reads and writes; a format
framing another encoding than the medium carries lays the new one down,
where the medium can carry it (`floppy_media_can_carry`): GCR framing a GCR
format (800K, or 400K where the image holds no more), MFM framing the
class's MFM format.  The format a medium carries is the medium's
(`floppy_media_current`, [floppy.md](floppy.md)); with none laid down, it
is the one the image's size implies:

| Size | Encoding | Sides | Sectors/track | Format byte |
|---|---|---|---|---|
| 1440 KB | MFM | 2 | 18 | `$02` (512-byte sectors) |
| 720 KB | MFM | 2 | 9 | `$02` |
| 800 KB | GCR | 2 | 12…8 by zone | `$22` |
| 400 KB | GCR | 1 | 12…8 by zone | `$02` |

Sector numbers on the media are 1-based in MFM and 0-based in GCR; the
hardware compares `FirstSector` against the raw header value.

#### 3.4.4 Writes and formats are the same parser

Both put a driver-built byte stream on the DMA channel in which `$99`
introduces a command: `99 0F` pass the next 512 bytes literally, `99 04`
write both CRC bytes, `99 08` end data, `99 A1`/`99 C2`/`99 FB`/`99 FE`
the missing-clock mark bytes, `99 99` a literal `$99`.  In GCR mode the
same escapes work, values below `$40` go through the hardware encode
table, and a byte with the high bit set is a literal pattern.  A write
parses one data field at the sector whose header matched; a format parses
a whole track image and takes each data field's sector number from the
address field that preceded it.

#### 3.4.5 Raw / copy-protect capture

With CopyProtMode set the chip streams two bytes per disk byte — a flag
(`$00`, or `$80` for a mark byte) then the data byte — from the next mark
byte until GO drops or the DMA count exhausts.  The engine synthesises
that stream from the sector model.

## 4. Object-model / shell surface

The controller is the board's floppy controller node (on the PDM
`machine.board.amic.floppy`), the shared floppy-controller class of
[floppy.md](floppy.md) with `type` = `"swim3"`. Its one drive is
`<controller>.drive[0]`, with the shared drive and media surface. The chip
has no members of its own.

## 5. Checkpointing

`swim3_checkpoint`/`swim3_restore` save and load the plain-data prefix of
`swim3_t` up to its first host pointer (`CHECKPOINT_PREFIX(swim3_t, fd)`):
registers, the transfer state and the rotational position. The board
saves the prefix as part of its own block; the drive and medium are saved
by the floppy drive model.

## 6. Testing

- `tests/unit/suites/swim3_dbdma` runs the chip over the DBDMA byte ring.
- `tests/unit/suites/tnt_gc` covers the Grand Central wiring, and
  `tests/unit/suites/floppy` the shared drive model and its zone table.
- `suite-pdm` mounts, launches from, writes, ejects and formats floppies on
  the 6100/7100/8100; `suite-pm7200`, `suite-tnt-1997` and `suite-ans`
  run the Grand Central and Network Server boards' drives;
  `object-floppy` checks the object surface; `ans-device-tree` and
  `gossamer-device-tree` check the `swim3` Open Firmware nodes.

## 7. Known debts

- Write precompensation (`ParamData`) is accepted and ignored.
- Copy-protected media that check flux timing do not work, by design.
- Sense-change interrupts (`$10`) are never raised.

## 8. See also

- [swim3.md](../../../reference/hardware/swim3.md) (reference): the chip (section 2 for the register file, section 3 for behaviour).
- [floppy.md](floppy.md): the shared drive and media model.
- [new_age.md](new_age.md): the PowerBook floppy controller.
