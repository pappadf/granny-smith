# Floppy — the drives and the IWM/SWIM controller (`floppy.c`)

`src/core/peripherals/floppy.c` models the Sony drives a Macintosh floppy
controller cables — the drive set: the drives, their media, the track
cache, the mechanics (motor, head, settles) and the Sony drive protocol, one
sense table and one control-strobe table for every controller
(`sony_drive_sense`, `sony_drive_strobe`).  `floppy_gcr.c` holds the GCR
track encoder and the media geometry (the 6-and-2 GCR codec under it is
`src/core/storage/gcr.c`).  `iwm.c` is the IWM (Mac Plus) and the SWIM, an
IWM with the ISM beside it (SE/30 and the II family): its own allocation
(`iwm_t`) beside the drive set, which reaches the drives only through the
protocol.  The SWIM III and the New Age are models of their own
([swim3.md](swim3.md), [new_age.md](new_age.md)) driving the same drive set
(the SWIM III through the same sense and strobe tables), and so is the
IIfx's and Quadra 900's SWIM IOP (`iop_swim.c`), which is handed the drive
set at bind (`iop_swim_attach_drives`).

The drive set knows two facts about its controller: whether it times the
drive mechanics (the motor spin-up and the step and speed settles the drive
reports on /READY and /STEP — the IWM and the SWIM do, their drivers poll
them), and whether its drive is a SuperDrive (every controller but the IWM):
a SuperDrive answers the SuperDrive sense registers (5, 13, 15) and keeps a
GCR/MFM mode latch the MFM-mode commands set and a motor-off clears.  /READY
reads 0 once a disk is in place and the motor is on and up to speed.  This
page records the model's timing choices that deliberately depart from the
drive specification.

## 1. Responsibilities & design

The drives are modelled once, as a drive set every controller drives
through the Sony drive protocol, and the controllers are models of their
own beside it: the IWM and the SWIM here, the SWIM III, the New Age and the
SWIM IOP on their own pages. A controller reaches the drives only through
the protocol's one sense table and one strobe table, so a drive behaves
the same behind every controller. The sections below record the model's
choices, and above all its timing choices where they depart from the drive
specification.

## 2. Key types & files

| File | Holds |
|---|---|
| `src/core/peripherals/floppy.c`, `floppy.h`, `floppy_internal.h` | `floppy_t`, the drive set: drives, media, the track cache, the mechanics, `sony_drive_sense`/`sony_drive_strobe`, the object classes, checkpoint |
| `src/core/peripherals/floppy_gcr.c`, `floppy_geometry.h` | the GCR track encoder, the media geometry, sector read and write |
| `src/core/storage/gcr.c` | the 6-and-2 GCR codec |
| `src/core/peripherals/iwm.c` | `iwm_t`, the IWM and the SWIM (the IWM with the ISM beside it) |
| `src/core/peripherals/iop_swim.c` | the IIfx's and Quadra 900's SWIM IOP (`iop_swim_attach_drives`) |

## 3. Behaviour

### 3.1 Register windows

The controller maps nothing itself (`floppy_init` takes no memory map), and
knows no address: it is a register port (`floppy_reg_port`, whose chip is
the drive set; `iwm_reg_read(iwm, reg, peek)`), its four select pins for the
IWM and the SWIM alike.  The boards decode the window: the 68000 compacts through
one row (`board_io_row_iface`), CPU A12..A9 on the pins, a wide cycle open
bus; the GLUE, MDU, V8, MCU and MEMC islands with a `BOARD_IO_REG` row on the
same lines; the IIfx's and the Quadra 900's SWIM IOP through its bypass
window (`iop_set_bypass_port`).

### 3.2 select that reaches no drive

A drive select (the IWM SELECT line, or the ISM's DRIVE1/DRIVE2 enables,
through a board's drive-select line, `floppy_drive_sel_in`) can reach no drive:
`FLOPPY_NO_DRIVE`, or a position past the drives the machine cables
(`n_drives`). Every path that acts on the selected drive resolves it through
one chokepoint, `floppy_cabled_drive` / `floppy_cabled_disk`
(`floppy_internal.h`), which return NULL then: the sense lines float high
(/DRVIN "no drive"), commands and data writes go nowhere, a data read finds
no disk.

### 3.3 drive that is not enabled

In IWM mode a drive takes commands, and drives its sense line, only while
its /ENBL is low (the IWM's ENABLE state bit): "For any communication with
the drive, the /ENBL line must be low" (Apple 3.5″ drive specification
§3.2.14).  With ENABLE clear an LSTRB strobe commands nothing
(`floppy_disk_control`) and the sense reads 1, RD being high-impedance
(`floppy_disk_status_at`).  In ISM mode the ISM's DRIVE1/DRIVE2 enables
decide instead (`floppy_ism_selects`).

### 3.4 /RESET

`floppy_reset` is the board's /RESET reaching the controller (`iwm_reset`).  The IWM's
eight state bits (CA0–CA2, LSTRB, ENABLE, SELECT, Q6, Q7 — the chip's own,
latched from the address lines) and its mode register clear; a SWIM's ISM
register file resets and it returns to IWM mode.  SEL (VIA1 PA5), the
media, the head position and any step or speed settle in flight are kept.
/RESET also drives /ENBL1 and /ENBL2 inactive, and a drive whose /ENBL is
high presets its control latches (motor off, DIRTN 0; drive specification
§3.2.14), so both drives' latches preset too.  The drive has no reset pin:
/ENBL is the only way the reset reaches it.

The same rule holds outside a reset.  `floppy_enbl_update` tracks which
drive the controller enables — in IWM mode the Motor-On state bit with
Drive-Sel, in ISM mode the mode register's MotorOn with Drive1/Drive2 — and
presets the latches of a drive that loses its enable: Motor-On cleared, the
select moved to the other drive, or the switch between the IWM and ISM
register sets with the motor bit clear in between.  At power-on every drive
starts with its motor off.  The guest drivers expect this: after each such
drop they send MotorOn again and wait for the spin-up.

The motor-off timer holds an enable low after Motor-On clears: the IWM's
for 2^23 FCLK periods (mode bit 2 = 0; about 1.2 s at 7 MHz, 1.05 s at
8 MHz, mode bit 4), the ISM's for about half a second (Setup bit 7).  While
it runs the drive stays enabled — it takes commands, drives its sense line,
and the IWM status register's enable bit (bit 5) reads 1 — and keeps its
latches; when it runs out the enable goes high and the drive presets them.
Enabled again in time, the drive never lost them; another drive enabled
moves the enable there and lets the held one go at once.  Every ROM measured
disables the IWM timer (mode $1F, $57), so the timer is not reached by a
boot.

The SWIM's switch from the IWM register set into the ISM's carries only the
phase lines over (the ISM phase register's low nibble and the IWM's CA0–CA2
and LSTRB state bits are the same four lines); Setup, Mode, Error and the parameter RAM keep what the
driver programmed (they reset on /RESET only).  In ISM mode the four
address lines select one of the sixteen ISM registers directly; no IWM
register or state line is reached.

### 3.5 The ISM's data rate

In ISM mode the read head delivers one byte into the two-byte FIFO every
16 µs (MFM at 500 kbit/s), on a scheduler slot of its own while ACTION is
set, and the FIFO is primed when ACTION rises.  Reading rHandshake or rMark
also refills the FIFO from the sector buffer, so a read runs at the rate the
guest polls, about twice the disk's.  The register is not yet pure: with
it pure, System 6.0.8's driver on a IIci cannot mount a 1.4 MB disk, because
after an address mark it polls for the next byte for about 10 µs of emulated
time, shorter than a byte, a SWIM register access costing the boards' I/O
islands two CPU cycles.  Charged twelve, the pure register mounts the disk;
the SWIM's real access time on these boards is not established.  The write shifter takes each byte as it is
written: writes are not paced.

### 3.6 Step settle time

After each step command the drive's `/STEP` sense line reads 0 (step in
progress) until the head has settled; a scheduler event ends the settle
period (`STEP_SETTLE_TIME_NS` in `floppy_internal.h`).

On real hardware the step takes about 12 ms (track to track) and the head
then settles for 30 ms (Apple 3.5″ drive specification §2.3.4). The model
uses **10 µs**. The
emulator runs the CPU against an averaged cycles-per-instruction figure, and
the ROM waits for the settle with a fixed-iteration polling loop (about 2,800
instructions on the Plus, about 3,600 on the SE/30) rather than a timer. At
low CPI values that loop expires long before 12 ms of emulated time have
passed, and the ROM reports a seek failure. 10 µs is long enough for
MacTest's post-step check to still see `/STEP` = 0 (a step in progress), and
short enough to settle inside the ROM's loop at any CPI.

### 3.7 Motor speed settle time

Stepping across a speed-zone boundary on a GCR disk changes the target
spindle speed; `/READY` is deasserted for `SPEED_SETTLE_TIME_NS` (5 ms) while
the motor reaches it — scaled from the drive's 150 ms for the same reason as
the step settle. Motor spin-up from rest takes `MOTOR_SPINUP_TIME_NS`
(400 ms).

### 3.8 Inserting a disk

`floppy_insert` accepts only images the image layer classifies as floppy
media — 400K and 800K GCR, 720K and 1440K MFM — and refuses anything else,
whatever the caller validated before it.

Before that, the insert (`do_insert_fd`, `storage/media.c`) refuses a disk the
drive cannot read: drive N is the profile's floppy position N (positions
fill in order), and its `floppy_kind_t` names the largest disk it reads —
a 400K drive reads 400K GCR, an 800K drive 400K and 800K GCR, a
SuperDrive all four layouts. A 1.4 MB disk in a Plus's 800K drive used to
go in, and the Mac ejected it at once. The insert answers false and the
console line gives the reason ("this drive reads 400K and 800K disks
only"); the page checks the same rule first (`floppyFitRefusal`,
`lib/media.ts`) to say why. The guest's own formats are not checked here:
an 800K disk the SuperDrive's guest reformats as 720K MFM stays in.

### 3.9 The format a medium carries

A disk image's size says what class of medium it is (double or high
density) and the format it most likely carries, not the format it carries
now: a double-density disk is 800K GCR or 720K MFM depending on what was
last laid down on it.  The format a controller lays down is the medium's
(`image_set_laid_format`): kept with the image and recorded with its
parameters (`image_medium_t.laid_format`), so it survives an eject, a
re-insert of the ejected disk and a checkpoint.  Every controller reads the
medium through `floppy_media_current` — the laid-down format, else the
size-implied one — and lays one down only where the medium can carry it
(`floppy_media_can_carry`: a format of its own class that the fixed-size
image can hold).  The SWIM's ISM lays MFM down with its first data field;
the SWIM III lays down the encoding its framing names when it formats (its
framing test applies to reads and writes, not to a format); the New Age
with Format A Track; the SWIM IOP with its block-level format, whose
FormatsAllowed lists every format the medium can carry.

### 3.10 Ejecting a disk

Every eject ends in `floppy_drive_eject`: the IWM/SWIM eject command, the
SWIM3, the New Age, the IIfx SWIM IOP and the bay's `eject()`
(`machine.floppy.drive[N].eject`). It writes the modified GCR tracks back
into the image, drops the track cache, and hands the image to
`ejected_release` (`media.h`): a writable disk whose delta holds
writes is closed cleanly and listed in the machine's description (its
`ejected` list, `machine.ejected`), so inserting the same file again
continues from its state; any other image is closed. Either way the bay's
`image` object goes with it and the file is released at once, so it can be
copied, renamed, deleted or replaced. A checkpoint taken while the disk was
in still restores, since the restore's build opens the medium from its
entry in the saved description (`<bay>.image`) and hands it to the drive
before the blocks load. The Lisa's Sony drive is not a `floppy_t`; its eject ends in
`ejected_release` too.

The write-back reads each modified buffer with the sector scan the MOOF
importer and the capture use (`moof_scan_track`): as a loop, so a sector
running across the buffer's end — a captured track can put one anywhere —
is found like any other. Every sector it finds that reads (a valid data
checksum, every byte a codeword, the data field repeating the sector
number) is written to the image, those the guest did not touch with the
contents they already had. Only an address field naming the track and side
being flushed counts, and a sector number is written once: of two address
fields naming it, the first copy that reads, as the scan of a capture takes
it. So a header a duplicator laid down naming another track, or a decoy
copy, never writes another track's sector or replaces the one the image
holds. A side the medium does not have (a 400K disk's side 1) has nothing
written back. The per-sector write-through as the guest writes a whole
sector (`iwm_write_through`, a format) follows the same rules: the sector it
completes may have started before the index, and it is written only when its
header names the track and side under the head.

### 3.11 Write protection

`/WRTPRT` reads the image's writability. A disk opened read-only takes no
writes at all: the IWM's write path (`iwm_mode_write`, `iwm.c`) drops the
byte (the head keeps turning, so the position still advances) instead of
storing it into the track buffer. An insert with no explicit `writable=`
opens a MOOF whose INFO chunk records write protection read-only, as the
original disk's tab was ([image.md](../storage/image.md)); `writable=true`
overrides it.

### 3.12 Tracks: what the GCR read path sees

The IWM and the SWIM in IWM mode read a disk as a stream of disk bytes. Each
drive caches one buffer per side and track (`floppy_track_t`), built on first
touch by `iwm_track_data()` from `floppy_media_track()` (`floppy_gcr.c`) and
read in a loop: one revolution, indexed by the drive's `offset`, which every
data-register read advances (a read takes no emulated time, so the position
is continuous from whoever read last — the ROM's address-field search to a
guest routine reading on from there). The buffer is a cache: what it holds is
a function of the image (and, on a weak track, of the draw — "Weak bits"
below), rebuilt on the next touch after an eject, a format change or a
restore; only bytes the guest wrote that never formed a sector
(the residue) exist nowhere else.

`floppy_media_track()` owns the rule for the bytes:

1. **A plain sector image** (or a side a captured disk does not have, side 1
   of a 400K disk): the track is laid down from the image's sectors and tags
   as a Mac formats it — 2:1 interleave, self-sync before each field — and
   padded with sync to the zone's length (9,320 down to 6,224 bytes).
2. **A bit-level capture** (a MOOF; `src/core/storage/image_moof.h`)
   **whose sectors the image still holds**: the captured revolution itself,
   framed as the IWM frames it in steady state (`gcr_frame_revolution`), so
   gaps, marks and fields that are not sectors reach the guest as they were
   on the disk. "Still holds" is a comparison of contents: every sector the
   capture decodes must have the same data and tag in the image; a sector it
   could not decode must still hold what the importer gave it (zeros, or the
   bytes as read for a failing checksum) and must not have been written
   since (`image_block_in_delta`).
3. **Some sectors changed**: the capture with each changed sector's data
   field replaced — from the end of its captured address field through the
   `DE AA` that closes the data field, the gap becoming sync of the same
   length and the field a standard one encoded from the image. That is what a
   drive does when the driver rewrites a sector; the address field, the
   other fields and the gaps stay as captured. A replacement may grow the
   track (a short non-standard field replaced by a 709-byte one), within 2%
   of the capture's length. A data field with no `DE AA` after its values
   ends where a standard one would, or before the sync of the next field's
   mark if that comes sooner (`moof_scan_track`): the replacement never
   takes another field with it, and one that would cover an address field
   is refused.
4. **Otherwise** (every sector changed — a reformat; a changed sector with no
   data field in the capture; a replacement that would cover an address
   field; growth past 2%): laid down from the sectors as in 1.

The rule reads only the capture and the image's current contents, so a
track is the same whatever path brought the image to its state: a guest
write, the eject flush (which rewrites the sectors of a dirty track that
read, those the guest did not write with contents they already had), a
quick or a consolidated checkpoint restore onto the same capture, a VFS
write, a reinsert. The one input that is not content is the delta bit of a
sector the capture could not read: a guest writing zeros there
leaves the content as it was but would leave a readable sector on the real
disk. A consolidated restore clears the delta bit of a block equal to its
base, so after one such a sector reverts to the capture's unreadable field.
That case — all-zero data and tags written to exactly the sectors a capture
could not read — is accepted.

#### 3.12.1 Weak bits

A long run of cells with no flux transition reads differently on every
revolution of a real drive: the read amplifier's gain climbs in the
silence and, a few cells in, turns noise into transitions at random, so the
IWM's framing after the run slips differently each time, so software that
reads such an area once per revolution sees the reads differ; a nibble copy,
which writes the noise back as real data, reads the same every time.

The capture store records each track's **weak runs** when it is built
(`image_capture_weak_runs`): zero runs of at least `IMAGE_WEAK_MIN_RUN`
(12) cells, found on the track as a loop, so a run the index cuts is one
run. Standard captures carry short runs — up to six cells, and one of ten,
on tracks that read correctly as captured — that must stay as they are;
deliberate weak areas run 16 cells and more. The unit suites guard the
threshold against every MOOF in the test corpus.

A cache entry built by rule 2 (the capture as it is, from captured bits)
for a track with weak runs is **weak**: it holds one *draw* of the track
(`image_capture_weak_track`) — the captured bits with every weak run
filled with noise, framed in steady state. Inside a run, a cell more than
three cells after the last transition (captured or invented) becomes a 1
with probability 0.3 (`gcr.h`, "Weak bits"). Each time a guest
data-register read carries `offset` past the end of the buffer
(`iwm_reg_read`, latch and non-latch), the drive's `revolution` counter
advances and the entry is redrawn at the index (`iwm_track_index`); the
first touch draws at the current count. The pre-rolled revolution of draw
N is draw N − 1, so a read running on across the index sees one unbroken
stream. A draw is a pure function of the capture's fingerprint, the track,
the side and N, and the counter moves only on guest reads, so the same
command sequence gives the same draws in any pacing mode. The model is
revolution-granular: two reads of a weak area within one revolution read
the same draw, which a real drive cannot be asked to do either.

What does not change: the content rule's comparison and the sector status
use the noise-free framing (a draw can never move a track from rule 2 to
rule 3); a spliced or synthesised track is never weak; the sector-level
controllers, the VFS and the `.moof` export (which copies the captured
bits, weak runs included) see no noise; an inspection of an unbuilt track
sees the noise-free framing and draws nothing. The time-based RDDATA sense
bit indexes the current draw but never draws one. A guest write into a weak
entry freezes it — its last draw plus the guest's bytes, which the
write-through and the eject's flush read as they stand. The freeze is the
write itself, not `modified`: the write-through clears `modified` as each
sector reaches the image. A drive's counter carries on across disks;
two drives holding the same capture draw independently.

A sector the capture could not read, laid down from sectors (rules 1 and
4), gets a failing data checksum, as does one the image cannot read; and the
sector-level paths — `floppy_media_read_sector()` (SWIM3, New Age) and the
IIfx's IOP SWIM — fail a read of it (`floppy_media_block_unreadable`) rather
than return the zeros the sector view holds. Writing it makes it readable.

#### 3.12.2 Track lengths

A track's length is its buffer's (`floppy_track_len`, keyed on the buffer
being there: `size` means nothing without one). A
captured track is as long as its revolution — Applesauce captures run a
little longer than the zone constants — so the data-register read and its
latch-mode search, the write path, and the time-based RDDATA sense bit all
wrap at the track's own length. `iwm_track_data()` brings the drive's
`offset` (modulo the length) and `write_hdr_start` inside the buffer every
time it hands one out: a head position carried over from a track of another
length, or restored from a checkpoint, is never used to index past the end.
A seek resets `offset` to 0, as it always has.

An inspection (`iwm_track_data_peek`, behind the register peeks) caches
nothing: it sees a built buffer as it is, and for a captured disk builds the
track into a scratch buffer of its own (which reads the image, and so counts
toward its activity light); a plain disk's unbuilt track reads as sync.

### 3.13 The ISM's INDEX signal

With the ISM in its mode and the motor on, the SuperDrive's sense line
reports INDEX: a short 2 ms high spike, then a long low phase
(`floppy_index_signal`, `FLOPPY_INDEX_ISM`). The model gives two spikes per
revolution with 720K and 800K media, as the drive does
([swim.md](../../../reference/hardware/swim.md), "Tachometer / INDEX
Signal"), and one per revolution
with 1440K media, which MacTest's HD tests require. The asymmetric duty
cycle matters: MacTest's speed measurement counts VIA T2 overflows during
the low phase.

## 4. Object-model / shell surface

- The controller is a `floppy_controller` object (on the 68k machines
  `machine.floppy`): `type` (`iwm`, `swim`, `swim3`, `new_age`), and for
  the IWM/SWIM its state — `sel`, `iwm_lines`, `iwm_mode`, `in_ism_mode`,
  `ism_mode`, `ism_setup`, `ism_error`, `ism_phase`, `ism_fifo_count`.
- Each drive is a `floppy_drive` object, `<controller>.drive[N]`: `type`,
  `present`, `track`, `side`, `motor_on`, `format`, its `image`, the
  `track_data` read-out, and the methods `insert` and `eject`.

## 5. Checkpointing

The drive set and each drive are blocks of their own. The drive set's node
(`machine.floppy`) saves its plain data (`floppy_t`'s prefix: the
controller type and the head-select line) and, on an IWM or SWIM, the
chip's (`iwm_t`'s prefix: the IWM lines and mode, the SWIM's ISM registers,
FIFO and sector buffers, the drive the motor-off timer holds), neither of
which holds a pointer. Each drive's object (`machine.floppy.drive[N]`, a
drive the machine cables) saves the drive's plain data (`floppy_drive_t`'s
prefix: head, motor, side, the SuperDrive's mode latch, revolution), its disk's capture
fingerprint, and each track's fields one by one — its `weak` flag and
`draw`, and its residue — so no host pointer (a track's buffer) reaches the
file. (The drives used to sit inside the controller's prefix, whose 320
track-buffer pointers were scrubbed from a copy on every save.)

A checkpoint saves each drive's residues — the buffers the guest wrote that
are `modified` — each with its length; clean buffers are rebuilt from the
image. A restore bounds a residue's length, before allocating it, by the
longest track the disk can have: the zone's length, or the capture's longest
track, plus the 2% a splice may add. The image is rebuilt from its recorded
parameters, so a checkpoint also records each drive's capture fingerprint (the MOOF header's
CRC, or one computed when the file leaves it 0). A quick checkpoint's disk is
its base plus a delta, so a quick restore that reopens a different capture
is refused. A consolidated one carries every block and restores whatever
became of the file, logging the change: with the MOOF gone the disk is
rebuilt from its geometry with no base and so no capture, so the disk's tracks are laid down from the restored
sectors (rule 1) and a sector the capture could not read reads as the zeros
the image holds; onto another capture they are that capture's, by the same
rule. Its residues come back as saved — each is a whole buffer, not a
change to the capture, and holds guest writes the image does not have yet
— bounded then by twice the zone's length, since the capture they were
read from is not there to say. No captured bits go into a checkpoint.

A weak entry is not a residue and is not saved. Each drive's `revolution`
(in its prefix) and each entry's `weak` flag and `draw` (saved field by
field) are in the drive's block, and the first touch after a restore
rebuilds the saved draw — not
the current count's, which reads of another weak track may have moved — so
the guest reads on from the same bytes at the same `offset`.

## 6. Testing

- `tests/unit/suites/floppy`, `gcr` and `moof` cover the drive set, the
  codec and the captures; `lisa_fdc` and `swim3_dbdma` the other
  controllers over the same drives.
- `object-floppy`, `floppy-slots`, `floppy-export`, `checkpoint-floppy-*`
  and the `plus-moof-*` rows run them on machines; every 68k suite mounts,
  writes and ejects floppies.

## 7. Known debts

None recorded.

## 8. See also

- [iwm-floppy.md](../../../reference/hardware/iwm-floppy.md) and [swim.md](../../../reference/hardware/swim.md) (reference): the controllers and the drive.
- [swim3.md](swim3.md), [new_age.md](new_age.md): the sector-level controllers on the same drives.
- [moof.md](../../../reference/formats/moof.md) (reference): the flux captures.
