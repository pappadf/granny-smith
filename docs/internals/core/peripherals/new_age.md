# New Age — the AV floppy controller model (`new_age.c`)

New Age is the floppy controller of the Quadra 840AV and Centris 660AV: an
NEC µPD72070 strapped into Apple mode, driving one internal SuperDrive. It
is a 765-family part — a command/result protocol through a status register
and a data register — and nothing like the IWM/SWIM/SWIM3 lineage. The chip
model, `src/core/peripherals/new_age.c`, is board-independent; the AV
supplies a small backend (§2).

The hardware is described in the reference page
[new-age.md](../../../reference/machines/av/new-age.md) (§2 registers, §3
behaviour, §4 the shipped driver's sequences); this document covers the
emulator model. Where the shipped driver and the specification disagree,
the model follows the driver, and says so at the site.

## 1. Responsibilities & design

The chip model owns the protocol and the transfer engine and nothing that
depends on the board: the decode, the DMA byte movers and the interrupt
come through a backend (`new_age_backend_t`, §3.1). It works at the sector
level over the shared floppy drive and geometry code, the same layer SWIM3
uses, so a medium's format and rotation are the drive's, not the
controller's. Where the shipped driver and the specification disagree, the
model follows the driver (§3.5).

## 2. Key types & files

| Part | File | What it owns |
|---|---|---|
| chip | `src/core/peripherals/new_age.c` | the three-phase host protocol, the Apple-mode command set, the drive command latches (enable, motor, GCR/MFM mode), the sector-level transfer engine, the /CSTIN poller |
| drive and media | `src/core/peripherals/floppy.c` (`FLOPPY_TYPE_NEW_AGE`) | head position, motor, the disk image, the drive's object surface |
| geometry and rotation | `src/core/peripherals/floppy_gcr.c` (`floppy_geometry.h`) | the medium's sector layout, sector read/write, the revolution time and the header arithmetic — shared with SWIM3 (the format a medium currently carries is the medium's, `floppy_media_set_format`, see [floppy.md](floppy.md)) |
| board backend | `src/machines/av/new_age.c` | the `$50F2A000` decode, the PSC channel-3 byte movers with terminal count, the PSC-VIA2 bit-5 interrupt |

## 3. Behaviour

### 3.1 The backend contract (`new_age_backend_t`)

```c
int  (*dma_put)(void *ctx, uint8_t value);  // NEW_AGE_DMA_NONE / _OK / _TC
int  (*dma_get)(void *ctx, uint8_t *out);   // the same, memory -> device
void (*set_irq)(void *ctx, bool level);     // the INT pin
```

Each mover moves one byte and reports whether it did, and whether that byte
carried **terminal count**. TC is the board's: the chip ends a transfer
normally on TC, and without it runs to EOT and ends abnormally with
ST0 = $40 / ST1 = $80. On the AV the PSC terminates a register set's count
on its last byte, so the backend reads `av_psc_dma_remaining()` before
moving the byte. This has to be per set, not "the channel went idle": the
driver's whole-track read (`MFMTrack`) arms **both** PSC register sets
before it launches the first of two Read Data commands — the first set
must deliver TC at the end of the first command while the second set is
already armed for the next.

`new_age_t` is plain data first — the controller's checkpoint block is that
prefix, up to `fd` — followed by the drive, scheduler and backend pointers,
bound with `new_age_bind()` when the machine is built (the drive when the
board connects it).  A restore binds nothing.

### 3.2 The host protocol

Two registers: STR (read) / DRR (write) and the data register. The board
maps them as register 0 and 1 (`NEW_AGE_REG_STATUS`, `NEW_AGE_REG_DATA`).

| Phase | STR | Notes |
|---|---|---|
| idle | RQM | |
| command | RQM, CB | one byte per write; the last ("launch") byte starts the command |
| execution | CB | data commands only: RQM stays low until the result phase |
| result | RQM, DIO, CB | one byte per read; the first read drops INT |

The execution phase's RQM-low matters. The driver's `WriteToFDC` waits for
RQM after every byte it writes, so for the launch byte it is waiting for
the transfer to finish; its DMA-done poll that follows (a ~4 ms
TimeDBRA loop) then runs against a command that is already in its result
phase. A model that left RQM up during execution would put the whole
transfer inside that short poll.

The drive commands — Seek, Recalibrate, Set Motor Control on, Set Drive
Mode — run in the background like a 765 seek: the chip is idle again at
once and interrupts when the drive's handshake ends. Set Enable Control,
Set Motor Control off, Eject and the DPLL commands interrupt at once.
Sense Interrupt Status collects the one pending cause (two bytes after a
seek-family end, one otherwise, $80 with nothing pending); Sense Drive
Status and Revision answer without interrupting.

The interrupt is a level. Command arrival and the first result read drop
it; nothing the host writes to the PSC's IFR does. The driver's
interrupt-status routine waits for CB to be **clear** after the flag
appears, and its result routine waits for CB to be **set** — the idle and
result-phase values above.

### 3.3 Drive and media

ST3 is built from the drive: `$FF` for a drive the machine does not have
(the driver's drive-absent test at open), and for the SuperDrive bit 3
(2 MB class) and bit 2 (not a Typhoon) set, with media density, write
protection, /Ready, /TK0 and the drive's own GCR/MFM latch in the rest. An
empty drive reads write-protected and not ready.

A command reads the medium only if the opcode's GCR/MFM bit, the drive's
mode latch and the medium's recording agree, and — for MFM — the DRR
selects 500 kbps with conventional (not 1 Mbps perpendicular) recording.
Anything else finds no address mark after the search timeout (400 ms in
GCR, two revolutions in MFM), which is how the driver's GCR-then-MFM probe
ladder (`SetUpFDC`) tells the formats apart.

Sectors move as 512-byte blocks between the image and the DMA channel; the
chip's GCR/MFM encoding is not synthesised (Apple's driver never asks for
tag bytes, so nothing else crosses the bus). Raw Dump is not modelled and
ends with no address mark.

**Rotation** follows emulated time at the drive's speed — 300 rpm for
1.44 MB, 600 rpm for 720 KB (both at 500 kbps), the zone speed in GCR —
because the driver observes it twice: `MFMTrack` starts its whole-track
read at the header it just saw, and the MFM probe walks headers with Read
ID until the sector number wraps. Read ID returns the next header to pass;
Read/Write Data wait for the first sector to come round, then take one
sector time each. The model's track has no interleave; nothing the driver
does observes the physical order. The revolution time and the
next-header arithmetic are the shared ones SWIM3 also uses
(`floppy_media_rev_ns`, `floppy_media_next_header`); New Age passes 600
rpm as its 720 KB speed where SWIM3 passes 300.

**Formatting** consumes the four-byte C/H/R/N entry per sector over DMA
(Format/Write adds each sector's 512 data bytes) and lays down the sectors
whose numbers fit the track. Apple's `<LW7>` GCR erase pass sends $3F for
every sector number and so writes nothing readable. The format byte (GCR)
or sector count (MFM) records the medium's new format with
`floppy_media_set_format()`.

### 3.4 Media change: the /CSTIN poller

The firmware's idle loop compares each drive's /CSTIN with the level it
last reported and interrupts with IC = %11 on a change, then holds off
100 ms. The model polls every 10 ms, only while the chip is idle, no drive
is enabled and no interrupt waits to be collected, and not within 5 ms of
the host's last command byte (so it cannot land between the bytes of a
sequence the host is in the middle of).

A reset forgets the remembered levels. That is what tells the driver
about a disk that is already in the drive when it opens: its open
sequence ends with every drive disabled, the poller then reports the disk
as an insertion, and the driver's interrupt handler posts the disk-insert
event that mounts (or boots from) it. While a disk is mounted the driver
keeps its drive enabled, so polling is suspended until the eject; Eject
interrupts at once, and the medium leaves the drive half a second later,
which the poller reports as the second interrupt.

**A host-side eject is invisible to the guest.** `machine.floppy.drive[N].eject`
takes the medium out of the drive directly, as on every model, but on this
machine nothing tells the driver: its drive is still enabled, so the poller
is suspended, and it goes on believing the disk is in place — and a disk
inserted after that is not reported either, until the guest ejects (or the
machine resets). This is the hardware's behaviour (the AV's SuperDrive is
manual-inject, auto-eject, and the chip cannot poll an enabled drive); eject
from the guest — Put Away, or dragging the disk to the Trash.

### 3.5 Deviations from the specification

- **The result C at EOT.** The specification's ID-update table advances C
  when a MT = 0 transfer ends at EOT. The model does not: the driver keeps
  the result's C as the head's cylinder and skips the next seek when it
  matches, and every whole-track read ends at EOT — with C+1 the next
  transfer lands on the wrong cylinder and only recovers through retries
  and a recalibrate (seen as a format crawling at one track per 25
  retries before the fix). R still steps and wraps as the table says.
- **Timing** is scaled where a real value would only slow the emulator: the
  drive mode change answers in 50 ms (800 ms max), the eject in 500 ms
  (1.5 s max), a step takes 3 ms and the settle 15 ms (the drive's 12 ms
  track-to-track and 30 ms settle).  Motor spin-up (400 ms) and the mark
  searches are realistic; every driver wait is a TimeDBRA loop several
  times longer than its nominal figure.
- **Tags.** Write Data and the format commands zero a GCR sector's 12 tag
  bytes (TB = 0, which the driver never changes); a tag-carrying image keeps
  no stale tags.  Nothing ever sets TB, so tags never cross the bus.
- **Drive enables.** A drive whose ENBL_B is not asserted is treated as
  absent: ST3 reads `$FF`, it is never ready, and Set Motor Control, Set
  Drive Mode and Eject do not reach it.  Enabling one drive disables the
  other.  The driver always enables before it commands, so it never sees
  this.
- **ST0 bit 1** is /CSTIN in Apple mode (set when the drive holds no
  medium), in every ST0, not the standard-mode drive bit.
- **MSR D0I/D1I** are set for a drive that is installed (the idle MSR of a
  one-drive AV is $84), as the specification's register description reads;
  a note on its Chapter 6 flowchart reads the other way ("If drive is not
  installed, set DxI").  Nothing the machine runs tells the two apart: the
  driver names the bits "drive installed" and learns which drives exist
  from Sense Drive Status (ST3 $FF for none), and traced through System 7.1
  on the 840AV -- a hard-disk boot and a 1.44 MB mount -- and through
  MacTest Pro's floppy test, every MSR read is the ROM driver's and tests
  RQM, DIO, CB or the two busy bits, never D0I or D1I.  The model follows
  the register description, the normative text.
- **GCR EOT** is the last sector number, 0-based, as the driver sends it
  (`11` for a whole zone-0 track); the specification's "8H to CH" range
  fits neither reading for the 8-sector zone.
- **Read A Track** is not modelled: it ends with ND and no data.  The chip
  would read the sectors as they pass (ND only when their order is not
  sequential); the driver never issues it.
- **Specify ND** (non-DMA) is not modelled; a guest that sets it is logged
  and its transfers still use DMA.
- **DRR after a software reset**: the rest of the byte that resets the chip
  is taken as the new rate; the specification leaves it open, and the
  driver rewrites DRR before every rate-dependent command.

## 4. Object-model / shell surface

The controller is the AV board's floppy controller node, the shared
floppy-controller class of [floppy.md](floppy.md) with `type` =
`"new_age"`. Its one drive is `<controller>.drive[0]`, with the shared drive
and media surface. The chip has no members of its own.

## 5. Checkpointing

The wiring — drive, scheduler, backend — is bound once when the machine is
built (`new_age_bind`); a load restores the plain-data part of `new_age_t`
only and binds nothing. The /CSTIN poller is a periodic scheduler event, so
it comes back with the event queue and keeps its phase. The drive and the
medium are saved by the floppy drive model.

## 6. Testing

`tests/integration/suite-av/`: `av-floppy-mount` (1.44 MB MFM on the
840AV), `av-floppy-800k` (GCR on the 660AV), `av-floppy-write-eject`,
`av-floppy-format` (a blank disk initialized from the Finder) and
`av-floppy-boot` (the 7.6 install floppy boots the 840AV with no SCSI
disk). `machine-capabilities` pins the one internal SuperDrive in both
profiles.

## 7. Known debts

- The model follows the shipped driver where it and the specification
  disagree (§3.5); a guest that relies on the specified behaviour there is
  untested.

## 8. See also

- [new-age.md](../../../reference/machines/av/new-age.md) (reference): the chip (§2 registers, §3 behaviour, §4 the shipped driver's sequences).
- [floppy.md](floppy.md): the shared drive, media and geometry.
- [swim3.md](swim3.md): the other sector-level controller on the same layer.
