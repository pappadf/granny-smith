# Volume Wrapper and the GSDisk Driver

A **bare volume** is an HFS (or HFS+) volume image with nothing in front of
it: block 0 holds the volume's boot blocks (`LK`), the Master Directory Block
sits at byte 1024 (`BD`), and there is no Driver Descriptor Map, no Apple
Partition Map and no driver. It is the shape most of the archive.org Macintosh
library is stored in (for example
`AppleMacintoshSystem753/System7_5_3.img`, 26,214,400 bytes).

The ROM cannot boot such a disk, nor can the Finder mount it: the Start
Manager's SCSI boot code reads block 0 for a Driver Descriptor Map, loads the
driver it names, and that driver is what puts the disk's volumes in the drive
queue. The ROM's SCSI Manager mounts nothing by itself. Without a map and a
driver, the disk is visible to SCSI probes and to nothing else.

So every SCSI hard-disk attach (a bus's `attach_hd`, such as
`machine.scsi.bus.attach_hd`, a hard-disk bay's `insert`, `machine.attach_hd`,
the `hd=` command-line argument, the web UI's `?hd0=`) **wraps** a bare volume:
the guest sees a disk with a synthesised map and an in-tree driver in front of
the untouched volume.

A **driverless partitioned disk** has the same problem one step later: block 0
is a Driver Descriptor Map naming no drivers (or no DDM at all), block 1 on is
an Apple Partition Map, and the map has an `Apple_HFS` partition but no
`Apple_Driver*` one. Disk Copy 4.2 writes this shape (for example
archive.org's `MacOS9AndSheepShaverForMac` `OS9.img` <!-- lint-allow: SheepShaver -->: a DDM with
`sbDrvrCount 0`, the map at 1–63, `Apple_HFS` at 64, a 16-block `Apple_Free`
tail). The ROM finds no driver and skips the disk. The wrapper handles it by
wrapping just its `Apple_HFS` partition, exactly as if that partition were a
bare volume.

Sources: [`image_wrap.c`](../../../../src/core/storage/image_wrap.c) /
[`image_wrap.h`](../../../../src/core/storage/image_wrap.h) (layout, sniff,
checksum), [`gsdisk/gsdisk_drvr.s`](../../../../src/core/storage/gsdisk/gsdisk_drvr.s)
(the driver), [`gsdisk/gsdisk.mk`](../../../../src/core/storage/gsdisk/gsdisk.mk)
(its build).

## 1. Responsibilities & design

`image_wrap_volume()` wraps an image in two cases:

- **A bare volume** (`image_wrap_is_bare_volume`): the first three blocks show
  a volume header at 1024 (`BD` or `H+`), with neither `ER` at 0 nor `PM` at
  512. A bare HFSX volume (no classic Mac OS mounts it) and a bare MFS volume
  (mounted from floppies only) are not wrapped; the volume classifier
  (`volume_sniff`, `image_volume.c`) names them, and the wrapper declines.
- **A driverless partitioned disk** (`image_wrap_find_driverless_hfs`): `PM`
  at 512; block 0 is not `ER`, or is a DDM with `sbDrvrCount 0`; the whole map
  parses (it must fit in the first 64 blocks, like the wrapper's own); no
  entry is `Apple_Driver*` or `Apple_UNIX_SVR2` (A/UX reads the map itself,
  and would lose its partitions); and exactly one entry is `Apple_HFS`. That
  partition must itself pass the bare-volume sniff. It is clipped to the file
  if the map claims more.
- **A CD's partitioned disc attached as a hard disk** (the same function): a
  DDM whose `sbBlkSize` is 2048 counts in a CD-ROM drive's blocks, and the
  drivers it names and the `Apple_Driver43` / `_CD` / `_ATAPI` partitions it
  carries are a CD-ROM drive's. On a 512-byte hard disk the ROM looks for
  them at a quarter of their offset and loads garbage (the MacTest Pro 68k
  disc gave a sad Mac `0000000F 00000003`), so such a disc counts as
  driverless whatever its DDM and driver partitions say, and its one
  `Apple_HFS` partition is wrapped. A bare HFS disc is a bare volume
  already. Row `iici-cd-as-hd` boots a IIci from the MacTest Pro 68k disc
  attached as its SCSI hard disk.

- **A partitioned disk whose driver the ROM cannot load** (`wrap_plan`,
  `image_wrap_has_driver`): block 0 is empty, or is a DDM that names no
  driver, names code outside the disk or all zero, or counts in another
  block size. Anything else in block 0 (a PC's boot record) is another
  system's disk and is left alone, as is a disk whose map has an A/UX
  partition.
- **Several HFS partitions without a driver** (`IMAGE_WRAP_WHOLE`): the
  prefix goes in front of the whole disk, and its map lists each HFS
  partition (up to four, the drives GSDisk makes) where it lies.

It is called on the SCSI attach paths (`system_media_open` in `media.c`), and
by `files.identify` on its own private copy of the image (to number the
volumes as an attached machine would see them):

- **A CD-ROM attach is wrapped only when the disc can start a Macintosh and
  has no driver for a CD-ROM drive** (§3.6). Every other disc is served as it
  is: a data disc is the guest's own CD-ROM software's business, and it reads
  bare HFS itself.
- What a volume itself lacks (its boot blocks' signature, its System Folder's
  ID, its header) or an unusable map is put right below, before the wrapper
  looks: [image_recover.md](../vfs/image_recover.md).
- **Floppies are never wrapped**: floppies are bare by design.
- **The VFS is unaffected**: browsing goes through the bare-HFS namespace as
  before.
- **Partitioned disks with a driver are never touched**, including a disk the
  wrapper itself produced (its DDM names the GSDisk driver).
- **A driverless disk shows the guest its HFS partition only.** Its own map
  and any other partitions (`Apple_Free`, `Apple_Void`, …) are hidden behind
  the synthesised map. The file keeps them.

## 2. Key types & files

| File | Holds |
|---|---|
| `src/core/storage/image_wrap.c`, `image_wrap.h` | `image_wrap_params_t`, `image_wrap_volume` (the sniff at attach), `image_wrap_apply` (the prefix from the parameters), the layout and the driver-partition checksum |
| `src/core/storage/image_volume.c` | the bare-volume and driverless-disk sniffs and the trimmed-volume sizing, which need no driver |
| `src/core/storage/gsdisk/gsdisk_drvr.s`, `gsdisk.mk` | the GSDisk driver and its build |
| `src/core/storage/media.c` | the SCSI attaches that wrap |

### 2.1 Build

`gsdisk.mk` is included by both `Makefile` (wasm) and `Makefile.headless`,
like `vrom68k.mk`: `m68k-linux-gnu-as -m68000` → `objcopy -O binary` →
`build/gsdisk/gsdisk_drvr.bin` (and, with `CDROM` defined,
`gsdisk_cd_drvr.bin`, §3.6) → `scripts/bin2c.py` →
`build/gsdisk/gsdisk_driver.h`, which `image_wrap.c` includes. There is no
fallback when the assembler is missing. The sniffs and sizing live with
the volume classifier in `image_volume.c`, which does not need the driver,
so the image layer (which calls `image_wrap_extended_blocks`) links without
it.

## 3. Behaviour

### 3.1 Trimmed volumes

Some archive.org images are cut short of the volume they hold: someone dropped
the free allocation blocks at the end, and the alternate MDB with them. The
MDB still claims the full size, so a disk sized from the file is smaller than
its volume. Mac OS then reports "There is a problem with the disk" at
startup, and Disk First Aid says "This is not an HFS disk".

The image layer opens such an image at the length the volume claims, before
it sizes the storage (`image_open_source` in `image.c`):

- `image_wrap_extended_blocks` (`image_volume.c`) runs the same two
  sniffs as the wrapper. For a bare volume, or the `Apple_HFS` partition of a
  driverless disk, it returns where the volume would end by its own header
  (`image_wrap_volume_blocks`): HFS `drAlBlSt + drNmAlBlks × drAlBlkSiz/512 + 2`
  (the alternate MDB and the reserved block); HFS+ `totalBlocks × blockSize/512`.
  A driverless partition is not extended past its map entry. Nothing is
  extended by more than `IMAGE_WRAP_MAX_EXTEND_BLOCKS` (1 GiB): a header
  claiming more is garbage, not a trimmed tail.
- The storage's base becomes `source_pad` over the file. Past the file's
  end it reads zeros, and the second-last block reads as a copy of the
  volume's header, which is where the alternate MDB or volume header
  belongs. Disk First Aid checks the alternate.
- Everything above the source sees an ordinary disk of the full length:
  `raw_size`, the wrapper's partition, guest writes to the tail (kept in the
  delta), export, and checkpoints, whose restore reopens the file and pads it
  the same way. The file is never changed. `image->source_key` stays the
  file's key; the padded source's key appends `#pad<size>`.

A delta created before this change records the file's shorter length, so
reopening it fails the storage's geometry check.

### 3.2 Layout the guest sees

All blocks are 512 bytes. The prefix is a fixed 96 blocks
(`IMAGE_WRAP_PREFIX_BLOCKS`), whatever the driver's size, so a wrapped disk's
layout never shifts between builds.

| Blocks | Content |
|---|---|
| 0 | Driver Descriptor Map: `sbSig 'ER'`, `sbBlkSize 512`, `sbBlkCount` = 96 + volume, one descriptor `ddBlock 64`, `ddSize` = driver blocks, `ddType 1` (Mac OS 68k) |
| 1 | map entry 1: `Apple` / `Apple_partition_map`, blocks 1–63 |
| 2 | map entry 2: `Macintosh` / `Apple_Driver`, blocks 64–95; `pmBootSize` = driver bytes, `pmBootCksum`, `pmProcessor "68000"` |
| 3 | map entry 3: `MacOS` / `Apple_HFS`, blocks 96… (the volume); for a driverless disk, its own entry's boot fields (`pmLgBootStart` through `pmProcessor`) and status bits carried over |
| 64–95 | the GSDisk driver |
| 96… | the volume, byte for byte |

`image_wrap_build_prefix()` produces the 96 blocks; the unit suite
(`tests/unit/suites/image_wrap`) checks them with the in-tree APM parser.

A driverless disk's `Apple_HFS` entry may carry boot fields of its own:
Mac OS X stores the XCOFF BootX of an Old World Mac in the HFS+ startup file
and points `pmLgBootStart`/`pmBootSize`/`pmBootAddr`/`pmBootEntry` at it,
and Open Firmware's `mac-parts` loads it from there
([g3.md](../../../reference/machines/g3/g3.md) §2.8). The wrapper copies them
(`image_wrap_build_prefix_boot()`): `pmLgBootStart` is relative to the
partition, and the wrapped partition is the same volume, so they stay valid
behind the new map.

### 3.3 How the prefix is served

The prefix lives in memory (`image_t.wrap_prefix`, `wrap_blocks`). Only
`disk_read_data` / `disk_write_data` know about it: offsets below the prefix
are served from memory, and everything else is shifted onto the volume, which
starts `wrap_base` bytes into the image's storage (0 for a bare volume, the
`Apple_HFS` partition's start for a driverless disk). So:

- **the file is never modified** — guest writes land in the image's delta as
  for any disk, at the volume's own offsets;
- `raw_size` / `disk_size()` are the prefix plus the volume (the SCSI
  layer's bounds and READ CAPACITY see the whole disk); `wrap_storage_size`
  keeps the storage's own size;
- `files.export_raw` and checkpoints' consolidated data carry the file's
  shape: the bare volume, or the whole partitioned disk;
- a write into the prefix (a partitioning tool rewriting the map) is refused:
  the SCSI layer answers DATA PROTECT before it reaches the image, and
  `disk_write_data` refuses one that gets there anyway (logged at level 1).
  Such a write could not persist: the prefix is rebuilt on every open.

### 3.4 The ROM's side of the contract

Read from the ROMs' `SCSILoad` (the Plus v3 ROM at `$407D62`, the
IIci/Quadra 700 ROMs at `$40807224`; the SE/30 ROM has the IIci's code):

1. For each SCSI id (6→0 on the Plus, 7→0 later) without a driver yet
   (`SCSIDrvrs`), read block 0; require `ER` and a descriptor whose `ddType`
   is the one wanted (1 on a 68k machine).
2. `_NewPtrSys` a block of `ddSize × sbBlkSize` bytes and read `ddSize`
   blocks from `ddBlock` into it (READ(6): `ddBlock` must be < 2²¹, `ddSize`
   < 256).
3. **IIci-era and later only:** read block 1; if it is a `PM` map, walk it
   for an entry of type `Apple_Driver*` whose name starts `Maci` and whose
   `pmPyPartStart` equals `ddBlock`, and verify its checksum: every one of the
   first `pmBootSize` bytes of the loaded driver is added into a 16-bit sum
   that is then rotated left one bit; a 0 result counts as `$FFFF`; it must
   equal `pmBootCksum`. A mismatch disposes the driver and skips the disk.
   (No such entry but an `Apple_HFS` one: the driver runs unchecked.) The
   Plus ROM checks none of this.
4. `JSR` to the driver's **first byte** with **D5 = the SCSI id** and A0 → a
   copy of block 1.

Plain `Apple_Driver` is used rather than `Apple_Driver43`: every ROM accepts it
(the pre-SCSI-Manager-4.3 loaders compare only the first 12 characters), and
it keeps the old, well-defined entry convention.

The same code starts a CD: nothing in these ROMs knows a CD-ROM drive, so a
bootable disc is laid out like a hard disk, with everything the ROM reads
counted in the drive's 2048-byte blocks (the DDM's `sbBlkSize` 2048, its
`ddBlock` and `ddSize`, and a second copy of the map's entries at every
2048th byte).

After `SCSILoad`, the Start Manager walks the drive queue, `_Read`s each
drive's first 1024 bytes through its driver looking for `LK` boot blocks, and
`_MountVol`s the one it boots from.

### 3.5 The driver

`gsdisk_drvr.s`: a fresh implementation against the published Device Manager
contract (*Inside Macintosh: Devices*) and the ROM behaviour above — no Apple
driver code is shipped, harvested from user disks or synthesised into images.
68000 instructions only, so one binary serves every family — the PowerPC
ROMs (PDM, TNT) run it under their 68k emulator exactly as they run Apple's
pre-native drivers; ~1.9 KB (4 blocks).

- **Install** (the first byte, entered from `SCSILoad`): allocate private
  storage (`_NewPtr ,Sys,Clear`); `_DrvrInstall` a DCE at unit `32 + id`
  (refNum `~(32 + id)`); fill in the DCE itself — `_DrvrInstall` only clears
  it and marks it RAM-based — with `dCtlDriver` → the DRVR header,
  `dCtlFlags = $6F20` (`dNeedLock`, `dNeedTime`, status/control/write/read
  enabled, `dOpened`; pointer-based), `dCtlDelay`, `dCtlStorage`; walk the
  partition map over SCSI and give each `Apple_HFS` partition (up to 4) a
  drive queue element (`_AddDrive`; `qType 1`, size in `dQDrvSz2:dQDrvSz`;
  drive number one past the highest queued, at least 5; non-ejectable).
  `dNeedLock` is required, not optional: without it the Device Manager's
  IODone treats `dCtlDriver` as a handle and `_HUnlock`s it.
  The driver avoids `_StripAddress`, which the Plus ROM does not implement.
  Install also picks the SCSI API (below) and keeps the choice in its storage.
- **Prime**: `dCtlPosition` (the Device Manager has already applied
  `ioPosMode`) and `ioReqCount` against the partition; whole blocks go
  straight to/from the caller's buffer as READ(10)/WRITE(10) of up to 64
  blocks, a partial block through a 512-byte bounce buffer
  (read-modify-write). Each READ(10)/WRITE(10) goes through one of two SCSI
  APIs (below) and is retried up to 8 times on a busy bus or bad status (the
  first command after a reset reports a unit attention). Synchronous:
  completes through IODone (or RTS for an immediate call). The DCE's
  `dCtlPosition` is loaded before the drive is looked up, so a call for a
  drive that is not ours (`nsDrvErr`) stores back the position it found.
- **Control**: `killCode` (1) returns `noErr` by RTS, never through IODone,
  as *Inside Macintosh* II requires of KillIO (nothing is ever in progress:
  the driver is synchronous); verify, format, eject → no error (a
  preformatted, non-removable disk); 21/22 → the driver's own drive icon; **65 (`accRun`)**
  → announce drives (below); anything else `controlErr`.
- **Status**: 8 (drive status) → the drive's flag bytes and queue element;
  anything else `statusErr`.
- **Close**: `closErr` — a boot driver is never closed.

**Which SCSI API.** On a ROM that implements SCSI Manager 4.3 (the AV
Quadras, PDM, TNT, Gossamer) the driver uses its `SCSIAction` call
(`_SCSIAtomic` selector 1): one synchronous `SCSIExecIO` per transfer (no
completion routine, polled transfer, autosense off). Everywhere else it uses
the original polled `_SCSIDispatch` calls (Get, Select, Cmd, Read/Write with
an `scInc`/`scStop` TIB, Complete). Install decides once:

- `_SCSIAtomic` (`$A089`) counts as present only when the ROM's Toolbox
  trap table has more than 512 entries (`_InitGraf` and its 512-entry alias
  `$AA6E` differ: equal on the Plus and SE, whose 128K ROM has separate OS
  and Toolbox tables but a 512-entry Toolbox one, and where SCSI Manager 4.3
  never exists) and its `_GetOSTrapAddress` is not `_Unimplemented`'s.
- `SCSIGetVirtualIDInfo` (`$80`) turns the original-API SCSI ID into the
  device's `DeviceIdent` (bus, target, LUN), `SCSIBusInquiry` (`$03`) on that
  bus gives the `SCSIExecIOPB` size the bus wants (at least 176 bytes), and
  the block is allocated once (`_NewPtr ,Sys,Clear`).
- Any failure on the way leaves the driver on the original API.

The original API is not dependable on a SCSI Manager 4.3 ROM. Mac OS 9.0's
driver loader (`'citt'` 46 in its System file), when it loads a driver for a
device other than the boot disk (the 6100's empty internal CD-ROM), ORs bit 1
into byte `$48` of the XPT globals (`SCSIGlobals` + `$1B4`) and never clears
it. The PDM ROM's original-API emulation uses that bit as its
call-in-progress lock, so every later `SCSIGet` returns `scSequenceErr`:
every read failed with `ioErr`, and boot ended in `SysError` (issue #250).
Apple's own 4.3-aware drivers use `SCSIAction` and never meet the lock.

Parameter-block layout (from *Inside Macintosh: Devices*, "SCSI Manager
4.3", and matching Mac OS 9.0's own `SCSIExecIO` users): header
`scsiPBLength` +6, `scsiFunctionCode` +8, `scsiResult` +10, `scsiDevice`
+12, `scsiFlags` +20; `SCSIExecIOPB` `scsiDataPtr` +40, `scsiDataLength`
+44, `scsiCDBLength` +53, `scsiSCSIstatus` +60, `scsiCDB` +68,
`scsiTransferType` +103; `SCSIBusInquiryPB` `scsiIOpbSize` +44 (block 172
bytes); `SCSIGetVirtualIDInfoPB` `scsiOldCallID` +36, `scsiExists` +38
(block 40 bytes).

**Announcing volumes.** A disk-inserted event posted during `SCSILoad` does
not survive startup, so the boot volume is mounted by the Start Manager and
every other volume would stay unmounted. Like Apple's own disk drivers, GSDisk
announces from periodic time instead: with `dNeedTime` set, `accRun` posts a
`diskEvt` for each of its drives that has no mounted volume yet (a walk of the
VCB queue) and has not been announced; once all are, it clears `dNeedTime`.
The second wrapped disk on the bus is mounted this way (the `two-volumes`
row).

**Build stamp.** The driver carries `GSDisk build ` followed by 24 zero
bytes; `image_wrap_build_prefix` writes the emulator's build id there before
computing the checksum, so a guest's disk names the driver that ran.

### 3.6 The CD-ROM variant

`gsdisk_drvr.s` assembles twice (`gsdisk.mk`): as above, and with `CDROM`
defined as `gsdisk_cd_drvr`, for a wrapped CD. The variant

- reads the drive in its own 2048-byte blocks and never changes the drive's
  block size, a partial or misaligned request going through a 2048-byte
  bounce buffer; a partition may start between two of the drive's blocks;
- reports its drives locked and answers a write with `wPrErr`;
- has a disc for an icon.

The prefix has the same 96 blocks, in the layout of Apple's own discs: a DDM
of 2048-byte blocks with the driver at block 16, and the map twice, its
entries every 512 bytes and every 2048. The driver's entry counts 512-byte
blocks in the one and 2048-byte blocks in the other; HFS entries count
512-byte blocks in both. Block 4 is entry 4 of the first and entry 1 of the
second; it holds an entry that reads the same in both.

**Beside Apple's CD-ROM extension.** The ROM loads the driver whether or not
the machine then starts from the disc. When Apple's extension loads later it
takes the drive over, as it does from the driver on Apple's own discs: the
disc is on the desktop once, the drive is locked while it is mounted, and
ejecting it and inserting another work as always (seen with the extensions of
System 7.1 and 7.6). Without the extension GSDisk keeps the disc as a fixed
disk: it can be put away but not ejected from the Finder, a disc inserted
later is not noticed until a restart, and nothing stops the host from pulling
the disc.

## 4. Object-model / shell surface

No node of its own. The wrapper runs inside every SCSI hard-disk attach —
a bus's `attach_hd`, a hard-disk bay's `insert`, `machine.attach_hd`, the
`hd=` argument, the web UI's `?hd0=` — which says on the console that it
wrapped a bare volume or a driverless disk; a wrapped CD says so in the
image's `notice` too. The wrapped disk is the bay's
`image` object ([image_kind.md](image_kind.md)).

## 5. Checkpointing

The wrapper's parameters are facts the attach recorded:
`image_wrap_volume` sniffs the disk once, at attach, into an
`image_wrap_params_t` (the shape, the kind of drive, where the volume starts,
its length, the volume's own map entry for its boot fields, and a whole
disk's partitions) and builds the prefix from
it (`image_wrap_apply`). The image keeps the parameters, a checkpoint
records them with the medium (`image_medium_t.wrap`), and so does an ejected
disk's entry; the saved geometry is the storage's (`wrap_storage_size`). A
restore, and a reinsertion of an ejected disk, wrap the image again from
those parameters (`image_medium_open`) without reading the disk, so the
SCSI device whose bay holds it sees the same disk whatever the disk holds by
then -- a consolidated checkpoint restores with its image file gone, onto a
disk rebuilt from its geometry. Parameters that do not fit the image fail
the restore. The `checkpoint-wrapped-volume` and `checkpoint-media-params`
integration tests cover the missing-file case.

## 6. Testing

- `tests/unit/suites/image_wrap` — the DDM, the three map entries (parsed by
  `image_apm_parse_buffer`), the ROM's driver-partition checks and checksum,
  the build stamp, the bare-volume sniff, and the driverless-disk sniff (found
  with and without a DDM; rejected with a driver in the DDM or the map, with
  zero or two HFS partitions, with an A/UX partition, with a map cut short, and
  on the wrapper's own prefix), and the trimmed-volume sizing (HFS and HFS+
  claims; a bare and a driverless volume extended, clipped to the map entry,
  and left alone when whole, oversized or not a volume).
- `tests/unit/suites/source` — `source_pad`: the parent's bytes, the zero
  tail with its patch, and refused shapes.
- `tests/integration/boot-defects` — wrapped CDs, damaged Driver Descriptor
  Maps and zeroed drivers, booted on 68K and PowerPC machines.
- `tests/integration/scsi-bare-volume` — one machine of every family that
  boots Mac OS from SCSI, each to the Finder off a wrapped volume: the
  archive.org System 7.5.3 volume on the SE/30 (glue), IIci (MDU), Quadra 700
  (MCU), IIfx (OSS), Power Mac 6100 (PDM) and 7500 (TNT); the Plus-only System
  7.0.1 volume on the Plus (compact); and on the Quadra 840AV (AV, the SCSI
  Manager 4.3 ROM) a bare copy of the AV suite's System 7.1 volume, cut out of
  its Apple-partitioned image at setup by `scripts/apm-extract-hfs.py`
  (System 7.5.3 stops with "illegal instruction" on the emulated 840AV behind
  Apple's own driver too). Plus two wrapped disks on one bus and a checkpoint
  round trip. Every boot row also asserts which API the driver chose, and the
  `pm6100-xpt-lock` row sets the Mac OS 9.0 lock bit mid-boot on the 6100 and
  still boots to the Finder. The Lisa/MacXL (ProFile, no SCSI) and the Network Servers (no
  Mac OS) are out of scope. Media: `tests/data/systems/system_7_5_3_25mb_bare.img`
  and `system_7_0_1_10mb_bare_plus.img`. The `driverless` row boots the IIci
  off the 7.5.3 volume put behind a driverless map at setup by
  `scripts/hfs-to-driverless-apm.py` (the OS9.img shape), and takes it through
  a checkpoint round trip. The `trimmed` row boots it off the 7.5.3 volume
  cut off after its last allocation block in use by `scripts/hfs-trim.py`,
  and checks that the disk is the volume's full length.
- `tests/e2e/web2-specs/url-archive-boot.spec.ts` — the web UI's archive.org
  URL booting the same volume.

## 7. Known debts

- The PDM ROM needs a default startup device in PRAM before it boots from
  any SCSI disk (Apple-formatted ones too); the web UI and the test rows set
  it (the RTC's `pram.boot_device`, `find{role = 'rtc'}[1].pram.boot_device`:
  `machine.board.amic.rtc` on the PDM boards).
- The volume must be < 4 GB (the driver computes byte positions in 32 bits,
  as the Device Manager does; `IMAGE_WRAP_MAX_VOLUME_BLOCKS`). A larger bare
  volume is refused, and the attach fails with a message saying so. A
  partitioned disk with a larger volume and no driver (Mac OS X installs one
  on request only) is attached as it is, with a notice that Mac OS 9 and
  earlier cannot use it.
- Up to 4 `Apple_HFS` partitions per disk; a driverless disk with more is
  not wrapped.
- An ATAPI CD-ROM drive (the beige G3's, when one is configured) needs another
  driver than SCSI's. A disc without one cannot start the machine there; the
  attach says so.
- The prefix is synthesised and rebuilt on every open, so it is
  write-protected: a SCSI WRITE that starts in it, or a FORMAT UNIT of a
  wrapped disk, ends in CHECK CONDITION, DATA PROTECT / WRITE PROTECTED
  (tools that rewrite the partition map, such as HD SC Setup's "Update",
  are refused rather than told they succeeded).

## 8. See also

- [image.md](image.md) and [image_kind.md](image_kind.md): the image layer the wrapper sits in.
- [target-filesystems.md](../vfs/target-filesystems.md): the Apple Partition Map parser and the HFS reader.
- [scsi.md](../peripherals/scsi.md): the SCSI hard disk that presents the wrapped image.
