# Recovery of Damaged Disk Images

Many Macintosh disk images in circulation hold a complete system that cannot
be started: a CD rebuilt from its files, a mounted volume copied to a file, a
download cut short. The data is there; something in the structure around it
is not. This layer finds the HFS volume by the evidence of the volume itself
and serves the disk with the missing pieces put back, in memory. The file is
never written.

Sources: [`image_recover.c`](../../../../src/core/vfs/image_recover.c)
(the recovery), [`image_cdraw.c`](../../../../src/core/storage/image_cdraw.c)
(raw CD sectors), `format_unwrap` in
[`format_registry.c`](../../../../src/core/storage/format_registry.c) (its
caller), `source_patch` / `source_pad` in
[`source.c`](../../../../src/core/storage/source.c) (how a repair is served),
[`image_wrap.c`](../../../../src/core/storage/image_wrap.c) (the map and
driver, [bare-volume-wrapper.md](../storage/bare-volume-wrapper.md)).

## 1. Responsibilities & design

What a Macintosh ROM needs to start from a disk, in the order it asks:

1. **A driver**, from a SCSI disk or CD: block 0 is a Driver Descriptor Map
   (`ER`) naming one, in the drive's own blocks (512 bytes on a hard disk,
   2048 on a CD-ROM drive). There is no CD-ROM driver in the ROM. A floppy
   needs none.
2. **The partition map** the driver reads to find the volume.
3. **Boot blocks**: the volume's first 1024 bytes start with `LK`. Their code
   is not needed; the ROM and the System file hold what runs.
4. **A Master Directory Block** (`BD` at byte 1024) that mounts.
5. **The System Folder**: `drFndrInfo[0]` in that block names its directory
   (*Inside Macintosh: Files*, "Master Directory Blocks"). With 0 the ROM
   looks for the System file in the root directory.

The work is split in two:

- **This layer** gives a sound volume at a known place (3–5, and finding the
  volume when 2 is unusable). It is the last step of `format_unwrap`, below
  every opener, so a drive, the Filesystem tab and `files.identify` see the
  same disk.
- **The wrapper** puts a map and a driver in front of it (1–2) when the image
  is attached to a SCSI drive, since that depends on the kind of drive.

### 1.1 Evidence

A repair is made only on the word of a volume that proves itself:

- `mdb_plausible`: the fields of the MDB that lay the volume out agree with
  each other and with the image's size;
- `catalog_there`: a B-tree header node lies where the MDB puts the catalog;
- `volume_opens`: the catalog reads without a malformed record and lists
  something in the root directory. Asked before anything is changed on a
  volume's word. A packed image whose block map is lost (a Disk Copy 6 image
  without its resource fork) passes the first two and fails this one; it
  stays the unreadable file it is.

A volume *holds a system* when the folder its MDB names has a file of type
`zsys` (`ZSYS` before System 7) with a resource fork. A volume without one is
a data disk: nothing is repaired about its start-up, and nothing is said.

A sound image is told by its first blocks (a recognised layout, `LK`, a named
System Folder) and is not read further; its source comes back as it was.

### 1.2 What is left alone

- a disk with a PC boot record (`55 AA`), unless it has an Apple partition map;
- a disk with an A/UX partition: A/UX reads the map itself, and its CD has a
  system and no boot blocks by design (it starts from a floppy);
- MFS, HFS Plus without its HFS wrapper, HFSX, UFS and ISO 9660 volumes;
- archives, whatever they hold: an uncompressed member is no disk here;
- a bit-level capture (MOOF), which the drive reads itself;
- images whose blocks carry tags in-band (ProFile).

## 2. Key types & files

| File | Holds |
|---|---|
| `src/core/vfs/image_recover.c`, `image_recover.h` | `image_recover`: the evidence, the search and the repairs |
| `src/core/storage/image_cdraw.c`, `image_cdraw.h` | the wrapper format `cdraw`: the user data of raw CD sectors |
| `src/core/storage/format_registry.c` | `format_unwrap`, which calls it (`format_set_recovery`), and `format_unwrapped_t.note` |
| `src/core/storage/source.c` | `source_patch`, `source_view`, `source_pad`: a repair as a byte source |

## 3. Behaviour

### 3.1 Defects and what is done

| Defect | Hard disk | CD-ROM drive | Floppy | Repair |
|---|---|---|---|---|
| boot blocks: `LK` missing, rest intact | starts | starts | starts | the two bytes are put back |
| boot blocks: missing | starts | starts | starts | the copy in the volume's own System file, `'boot'` resource 1 |
| no System Folder named, exactly one present | starts | starts | starts | it is named (§3.4) |
| … several present | told | told | told | none: the choice is the user's |
| no partition map (a bare volume) | starts | starts | is normal | the wrapper's map and driver |
| partition map zeroed, or its HFS entry wrong | starts | starts | – | the volume is found by its MDB and used alone |
| Driver Descriptor Map zeroed, or naming no driver | starts | starts | – | the wrapper's |
| driver code zeroed | starts | starts | – | the wrapper's |
| a disc's driver on a hard disk, a hard disk's on a disc | starts | starts | – | the wrapper's, for the drive it is in |
| several HFS partitions, no driver | starts | starts | – | the wrapper maps up to four |
| volume header: `BD` missing | starts | starts | starts | the two bytes are put back |
| volume header: damaged | starts | starts | starts | the alternate MDB (§3.3) |
| foreign bytes before the disk, up to 1 MiB | starts | starts | starts | as for a missing map |
| raw 2352-byte CD sectors (or 2448) | starts | starts | – | their 2048 data bytes are served |
| the last sector incomplete | starts | starts | starts | filled with zeros |
| floppy image longer (by up to 64 KB) or shorter than its volume | – | – | starts | the volume's size |
| bare volume cut short | starts | starts | starts | its full size, the missing part reading as zeros: [bare-volume-wrapper.md](../storage/bare-volume-wrapper.md) §3.1 |
| partitioned disk cut short inside an HFS partition (by up to 1 GiB) | starts | starts | – | the length its map gives the last HFS partition, with the volume's alternate MDB; the missing part reads as zeros |
| … files were in the missing part (by the volume bitmap) | told | told | told | none |
| catalog does not read | told | told | told | none: Disk First Aid's work |
| the disk's beginning missing: only a volume's alternate MDB is found, in the last 2 MiB | told | told | told | none |
| a bare HFS Plus volume that names a System Folder | told | told | – | none: a ROM reads HFS only |
| no driver, in an ATAPI CD-ROM drive | – | told | – | none: the supplied driver speaks SCSI |

### 3.2 How a repair is served

Each repair is a `source_patch` (the parent with some bytes replaced), a
`source_view` or a `source_pad` over the file, under the storage engine's
delta. So:

- **guest writes land where the guest thinks they do**: the repaired source
  is the disk's base, with its geometry, and a written block comes from the
  delta from then on, boot blocks and MDB included;
- **an attached image's `export`** writes the disk as the guest has it,
  repairs included: that is how the user gets a repaired copy. A conversion of
  a file (`files.convert`, `files.export_raw`) opens it as it is
  (`image_geometry_t.as_is`) and keeps its bytes;
- **the image's `source_key`** stays the file's; the layers above it append
  what they changed (`#patch…`), so no cache confuses two views.

### 3.3 The alternate MDB

It is rewritten when the catalog or the extents file grows (*Inside Macintosh:
Files*, "Master Directory Blocks"), so its file counts, free-block count and
next catalog ID may be old. The copy is served with bit 8 of `drAtrb`
(unmounted cleanly) clear, which makes the File Manager check and rebuild
them as it mounts the volume (System 7.1 mounts a copy with a wrong next
catalog ID and free-block count and has both right; with the bit set it keeps
the wrong ones). The folder it names may be missing too; §3.4
applies to it.

### 3.4 The System Folder

Only a folder at the volume's top level that holds both a System and a Finder
counts, and only when it is the only one. The volume is then startable where
a real Macintosh would pass it over, which is the purpose; a guest that
un-blesses a folder on its running disk writes that to the delta, and it
stays.

### 3.5 What the user is told

`image_recover` builds one text of whole sentences, `format_unwrapped_t.note`.
The image keeps it (`image_get_notice`), the attach adds what the wrapper
did for a CD, and it is shown once per attach: on the console
(`media_announce`), and by the page as a notice (`sayImageNotice`,
`app/web2/src/bus/media.ts`). A volume that holds a system but cannot be
helped gets the reason instead ("… cannot start the Macintosh: …"). A disk cut
short of free space alone is lengthened without a word.

## 4. Object-model / shell surface

- `<bay>.image.notice`, `files.identify(path).notice`: the text, `""` for a
  sound image.
- `<bay>.image.encoding` ends in `repaired` for a repaired disk, and names
  `cdraw` for raw CD sectors.

## 5. Checkpointing

Nothing is recorded. A restore opens the same file (its key is checked), and
the same bytes give the same repair and the same geometry. A checkpoint that
carries the disk carries it repaired. A disk with a delta made before the
recovery existed whose size a repair changes fails the geometry check.

## 6. Testing

- `tests/unit/suites/image_recover`: each repair, byte for byte, on an HFS
  volume built in memory; sound, data, A/UX and PC disks untouched; mutated
  headers under the address and undefined-behaviour sanitizers.
- `tests/integration/boot-defects`: images derived at setup by
  `scripts/hfs-boot-defect.py`, booted to the Finder as hard disk, CD-ROM and
  floppy on 68K and PowerPC machines; a sound image exported byte for byte.

## 7. Known debts

- Damage inside the volume bitmap, the catalog or the extents file is Disk
  First Aid's work, in the guest.
- Not repaired: an HFS Plus volume's header from its alternate; a volume that
  starts before the image does; the second of two HFS entries when only one
  leads to a volume (the sound one is used); a damaged map on a disc that
  also has an ISO 9660 side, which is served as ISO 9660; a driver that is
  present but fails the ROM's checksum.
- A Disk Copy 6 (NDIF) image that lost its resource fork cannot be read: its
  block map is in that fork.

## 8. See also

- [bare-volume-wrapper.md](../storage/bare-volume-wrapper.md): the map and the driver.
- [image.md](../storage/image.md), [source.md](../storage/source.md): the layers around this one.
