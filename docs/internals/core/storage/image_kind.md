# Images: one model for every drive

One image model behind every drive: floppy (IWM, SWIM, SWIM3, New Age,
IOP SWIM), SCSI hard disk and CD-ROM, ATA hard disk and ATAPI CD-ROM, the
Lisa's Sony drive and ProFile. Each image is one base file plus one delta,
with one object-model node (`image`) and one identify (`files.identify`).
The kind table and the one kind-aware open live in
`src/core/storage/image_kind.c` (`image_kind.h`); the rest of the image
layer is `image.c`, `image.h`, `image_internal.h`, `storage.c`,
`format_registry.c`, `storage_class.c` (the image tools under `files`),
`src/core/vfs/vfs_class.c` (the `files` node, identify), `archive.c`. Callers are
`src/core/storage/media.c` (`system_media_open`, the image table, the checkpoint's media),
the device models
`src/core/peripherals/{floppy,floppy_gcr,iwm,swim3_xfer,iop_swim,new_age,scsi,scsi_bus,ata}.c`,
`src/machines/lisa/{lisa,lisa_fdc,lisa_profile}.c` and
`src/machines/gossamer/gossamer_ata.c`.

## 1. Responsibilities & design

### 1.1 One rule for every medium

**A medium is an array of sectors, each sector 512 data bytes plus T tag
bytes, with T ∈ {0, 12, 20}.** The storage unit, which is the block of the
base view, the delta and the journal, is one sector stored **tag first**:
`[T tag][512 data]`, so `block_size = 512 + T`. Tag-first is the order both
media use on the wire: a GCR sector's data field is 12 tag bytes and then 512
data bytes [1], and a ProFile block is 20 tag bytes and then 512 data
bytes [2]. With this order the ProFile's 532-byte block becomes the general
case rather than a special one.

"Block size" means two different things, and the two are kept apart:

- the **medium sector**, always 512 data bytes plus T tag bytes. It belongs
  to the medium and is fixed when the medium is opened;
- the **device logical block**: 512 on SCSI or ATA disks, 2048 on a CD
  (changeable with MODE SELECT, `scsi_cdrom.md`), 524 on the GCR wire,
  532 on the ProFile wire. It belongs to the device and is mapped onto
  medium sectors by the device. A CD's 2048-byte block is 4 sectors, so
  `STORAGE_MAX_BLOCK_SIZE` (1024) needs no change. Raw 2352-byte CD images
  stay unsupported.

### 1.2 Kinds

The **device** chooses the kind when it opens the medium; the file's size does
not decide it. One table in `image_kind.c` holds everything kind-specific:

| Kind | Devices | T | Accepts (also the identify predicate, §4.4) | Writable | Presentation | Raw export layout |
|---|---|---|---|---|---|---|
| `floppy` | Mac floppy controllers, Lisa FDC | 12 when the size is 400K or 800K (GCR media); 0 for 720K or 1440K | sector count 800, 1600, 1440 or 2880 | per insert | none | data only (`.dsk`) |
| `hd` | SCSI HD, ATA HD | 0 | opens, not floppy-sized, ≥ 400 KB, not a CPU ROM the ROM table knows (the 512 KB IIci ROM and every larger ROM pass the size floor) | always | bare-volume wrapper (`image_wrap_volume`) | data |
| `cd` | SCSI CD, ATAPI CD | 0 | ISO 9660, or a partition map or bare volume | never | none | data |
| `profile` | Lisa ProFile | 20 | a whole number of 532-byte units, a LisaEm DiskCopy, or blank <!-- lint-allow: LisaEm --> | per insert | none | units (532, tag-first: the raw ProFile file) |

Floppy *format* (GCR 400K or 800K, MFM
720K or 1440K) is derived from the sector count plus the drive's own
reformat tracking (`floppy_media_current`). It is device state, see §3.6.

## 2. Key types & files

The model's types: `image_t` (`image.h`, `image_internal.h`) is one open
medium; `image_kind_t` and its table (`image_kind.c`) hold what differs
between kinds; `image_node_t` (`image_class.h`) binds a bay to its `image`
node. The I/O calls are `disk_read_data`/`disk_write_data`,
`disk_read_tag`/`disk_write_tag` and `disk_read_units`/`disk_write_units`.

| File | Holds |
|---|---|
| `src/core/storage/image_kind.c`, `image_kind.h` | `image_kind_t` and the kind table, the one kind-aware open |
| `src/core/storage/image.c`, `image.h`, `image_internal.h` | `image_t`, one open medium, and the `disk_read_*`/`disk_write_*` calls |
| `src/core/storage/image_class.c`, `image_class.h` | `image_node_t`: a bay's medium as its `image` object |
| `src/core/storage/storage.c`, `format_registry.c` | the delta store and the base-file formats |
| `src/core/storage/storage_class.c`, `src/core/vfs/vfs_class.c` | the image tools under `files`, and `files.identify` |
| `src/core/storage/media.c` | `system_media_open`, the image table, the checkpoint's media |

## 3. Behaviour

### 3.1 Tags live in the delta

Tags are stored in-band: each delta block is a whole `[tag][data]` unit.
That keeps one mechanism for every medium: data and tag are journaled and
committed together, and the storage engine needs nothing special (block
size `512+T`; 524 and 532 are both multiples of 4, as `storage_new`
requires). The delta header records `block_size`, which is `512+T`, so the
delta describes itself.

Consequences:

- **Checkpoints.** A quick checkpoint needs nothing extra, because the
  tags are in the delta's blocks. A consolidated checkpoint carries them
  inside the block stream: an 800K floppy's tags are 1600 × 12 = 19 KB.
- **DiskCopy export.** The export streams blocks and splits them into the
  data section and the tag section. The checksums are computed as
  [3] specifies (`image_export_run_dc42`). MOOF export reads tags the same way. Raw and
  `.dmg` exports of a floppy write the data plane only.
- **API.** Three planes, all on one `storage_t`:
  - data plane `disk_read_data/disk_write_data(img, off, buf, len)`: 512-strided
    data bytes. When T = 0 the data bytes are the blocks. When T > 0 the data parts are gathered, and a write keeps
    each sector's existing tag. Partition, HFS and wrapper readers use this
    plane.
  - tags `disk_read_tag/disk_write_tag(img, sector, buf, len)`: a
    sector's tag, read from or written into its block. The floppy
    controllers read a sector's data, then its tag.
  - blocks `disk_read_units/disk_write_units(img, first, buf, count)`: raw
    `[tag][data]`. The ProFile moves these (its wire block is its stored
    block); export and checkpoint stream the storage's blocks.

### 3.2 Bases: adapting files to the unit

The format registry peels wrappers. Afterwards the medium layer
composes a base view with `512+T`-byte units:

| Innermost source | T = 0 | T = 12 or 20 |
|---|---|---|
| raw 512-multiple (any wrapper: UDIF, NDIF, QCOW2, gzip…) | direct | **zero-tag pad view**: each unit is T zero bytes followed by the data sector |
| DiskCopy 4.2 with a tag section (incl. MOOF → in-memory DiskCopy) | data view  | **merge view**: unit i = `tags[i·T]` + `data[i·512]`, the LisaEm ProFile view (`format_registry.c`) with interleave 1 <!-- lint-allow: LisaEm --> |
| LisaEm ProFile DiskCopy <!-- lint-allow: LisaEm --> | n/a | interleaving view (532, tag-first) |
| raw 532-multiple (ProFile) | n/a | direct |

A DiskCopy whose tag size differs from the kind's T is read through the
data view and padded with zero tags. A 400K or 800K DiskCopy that a kind
with T = 0 opens drops its tags (no kind does so). The base file is never
written in either case.

### 3.3 Read-only, writable, blank

- **writable ⇔ a persistent delta.** A writable image always has
  `<delta_dir>/<id>.{delta,journal}`. A read-only image is write-protected:
  `disk_write_data` refuses a write, and its scratch pair is **lazy**
  (`storage_config_t.lazy`) — created only by the first write to the
  storage, which a read-only image never has. Identify, probes, VFS mounts
  and CDs create no files. (A consolidated restore that rebuilds a read-only
  disk without its base builds it as a blank of its recorded geometry with a
  delta of its own, `image_medium_open`.)
- **Write-protect is enforced twice.** The device reports it to the guest:
  the IWM/SWIM sense, SCSI DATA PROTECT, Lisa FDC status `$20`. The image
  refuses the write as a backstop. The Lisa FDC and the SWIM ISM write path
  check it too.
- **`insert` is writable by default** everywhere; on a floppy or a
  CD bay `writable=false` asks for a write-protected disk.  SCSI and ATA
  hard-disk bays have no such option: a hard disk is always attached
  writable (CD-ROMs are always read-only).  A floppy insert that does not say `writable=`
  keeps a medium's own write protection: a MOOF capture whose INFO records
  it opens read-only (`image_open_opts_t.honour_media_lock`);
  `writable=true` overrides it.
- **Blank images** (`image_create_blank_kind(kind, blocks, instance)`) are
  writable images with no base: a delta where `image_delta_dir` puts it,
  unwritten blocks read as zeros, and a checkpoint entry with no source and
  its geometry, which the restore rebuilds. Creating a blank *file*
  is a separate verb and stays file-level: `files.create(path, kind, size)`
  (`image_create_file_kind`), `size` being the data bytes, the image
  node's `size`.
- **CD** is always read-only, whatever the caller asks.

### 3.4 Ownership, eject, delta placement

- **One owner.** Each bay's `image` object holds the medium in
  it (`image_class.h`), the ProFile's included: a child of the bay, built
  from its description entry `<bay>.image` (at a restore, and at an insert:
  `image_mounted`); there is no machine-wide media table. Devices borrow
  the pointer.
- **One eject.** Every eject — host or guest, on every device, the Lisa
  diskette included — drops the device's pointer and hands the image to
  `ejected_release` (`media.h`), which takes the bay's `image`
  object and its entry away: a writable disk with writes in its
  delta is closed cleanly and listed in the description (`machine.ejected`), so
  inserting the same file again continues from its state; any other image
  is closed. A SCSI CD keeps
  its (empty) drive. The guest's PREVENT MEDIUM REMOVAL still refuses
  (`scsi_eject_device` `-2`). The host may eject a hard disk on every bus,
  but only while the machine has not run: once it has executed an instruction
  (`system_hd_eject_refusal`, `media.c`) every hard-disk bay's eject (SCSI
  `device[N]`, ATA `device[N]`, the Lisa's `machine.disk`) refuses with
  "shut the machine down first", since the guest may have the disk mounted
  and pulling it out crashes the Mac. A disc and a floppy stay the
  guest's to eject (and to lock).
- **One delta directory rule.** `image_delta_dir(path)` in
  `image_kind.c` decides where a delta goes, using
  `platform_path_is_volatile`.

### 3.5 Export

`image.export` (`image_export_leaf` in `image_class.c`, over `image_export_begin` / `run` / `end`)
always runs as an I/O job. The destination's name still picks the format:

| Destination | floppy (T=12) | floppy (T=0) | hd / cd | profile |
|---|---|---|---|---|
| `.dmg` | data plane, UDIF | data, UDIF | data, UDIF | refused (UDIF is 512-sector) |
| `.dc42` `.diskcopy` (`.image` for a floppy) | data + tags | data, no tags | refused | refused (a LisaEm ProFile DiskCopy is read for compatibility only) <!-- lint-allow: LisaEm --> |
| `.moof` | sectors + tags (GCR only) | refused | refused | refused |
| anything else | data only (`.dsk`) | data | data | units (532, the raw ProFile layout) |

Every export takes an optional `codec` and runs as an I/O job.

### 3.6 What stays device-side

- Floppy: track and zone geometry, the GCR track cache, current-format
  tracking (`floppy_media_current`), motor and head, DiskCopy identity defaults set on
  insert (`image_set_diskcopy_identity`, the Lisa).
- SCSI: INQUIRY identity, chosen from the drive catalog **by the SCSI
  device** rather than inside `system_media_open`, since ATA does not use it. Also
  the logical block size, MODE SELECT, PREVENT, unit attention.
- ATA: task-file state and the IDENTIFY data.
- ProFile: the handshake, the synthesised device-info block, PRAM (which
  stays on the ProFile's node, `machine.disk`).

## 4. Object-model / shell surface

### 4.1 One image node

One class, `image` (`image_class.c`), using the ops shape
`{image(dev, slot)}`, is mounted as the `image` child of every bay (a
device node). The node exists only while an image is loaded; `find
role=image` gives every one the machine holds. There is no list of open
images: an image exists only as the child of a bay.

| Member | Type | Meaning |
|---|---|---|
| `kind` | enum | `floppy` · `hd` · `cd` · `profile` |
| `source` | string | the path the image was opened from; `""` for a blank one |
| `export_name` | string | the file name for an export: the source's, its ending changed where the export would not write what it says (`image_export_name`) |
| `encoding` | string | wrapper layers: `raw`, `dc42`, `bin+ndif`, `moof+dc42`… |
| `size` | uint | data bytes = `sectors × 512` (tags excluded) |
| `sectors` | uint | 512-byte sectors |
| `tag_bytes` | uint | T: 0, 12 or 20 |
| `writable` | bool | the guest may write it (false = write-protected) |
| `capture` | bool | a bit-level capture (a MOOF) is kept beside the sectors; a GCR drive reads its tracks (`image_moof.h`) |
| `delta` | string | instance stem; `""` when read-only |
| `reads` / `writes` / `read_errors` | uint, volatile | I/O counters |
| `export(path, [codec])` | → `true` or error | I/O job; §3.5 |

The node has no `present` member: a node that resolves holds an image.
It has no `eject` either: the bay's `eject` is the one way to take it out.
A floppy's format is the drive's `format` (§4.2). A drive hands the
class its ops (`image_node_t {ops, dev, slot}`, `image_class.h`).

### 4.2 Device nodes (device-specific state lives here)

Every device node carries `present` (an image is loaded) and
`insert(path, [writable])` / `eject()` with the same result types; the
`writable` default is `true` everywhere -- for a floppy, unless the
medium records its own write protection -- plus its own state:

| Device node | Device-specific members |
|---|---|
| `machine.floppy.drive[N]` (Mac and Lisa alike) | `index`, `track`, `side`, `motor_on`, `format` (`gcr400`/`gcr800`/`mfm720`/`mfm1440`, current); the Mac's also `track_data(track, [side])`: a GCR track's disk bytes as the head sees them (the drive's buffer, or what it would build now) |
| `machine.<scsi bus>.device[N]` | `id`, `type`, `vendor`, `product`, `revision`, `block_size`, `read_only`, `info()`; `medium_present` → `present` |
| `machine.board.grackle.heathrow.ata.channel[c].device[d]` (U = cell·2 + device; only a unit the description configures) | `type` (`hd`/`cd`) |
| `machine.disk` (Lisa ProFile) | `pram_init/pram_save/pram_load` |

Every device the configuration declares is a bay with a node, empty or
not, so its `insert` is the attach.  Bus-addressed attach verbs stay for
an id no bay is at: `<scsi>.bus.attach_hd/attach_cdrom`,
`<ata>.attach_hd/attach_cdrom`, and the default-configuration shorthands
`machine.attach_hd/attach_cdrom`. All of them reach the image layer
through one call, `image_open_kind`.

### 4.3 Resulting paths

| Machine | Floppy | Hard disk | CD |
|---|---|---|---|
| Plus … Quadra (IWM/SWIM/New Age/IOP) | `machine.floppy.drive[N].image` | `machine.scsi.bus.device[N].image` (`machine.scsi[n]` on the MCU boards) | `machine.scsi.bus.device[3].image` |
| PDM, TNT (SWIM3) | `machine.board.amic.floppy.drive[0].image`, `machine.board.pci_bridge[0].gc.floppy.drive[0].image` | `<…>.scsi[n].bus.device[N].image` under the AMIC or Grand Central | likewise |
| Gossamer (pmg3dt/pmg3mt) | `machine.board.grackle.heathrow.floppy.drive[0].image` | `machine.board.grackle.heathrow.ata.channel[c].device[d].image` or `machine.board.grackle.heathrow.scsi.bus.device[N].image` | `machine.board.grackle.heathrow.ata.channel[c].device[d].image` (the ATAPI back end's image, also reachable at `machine.board.grackle.heathrow.ata.atapi.bus.device[U].image`) |
| Lisa / XL | `machine.floppy.drive[0].image` | `machine.disk.image` | — |
| every machine | `find role=image`: the same nodes, in tree order | | |

### 4.4 `files.identify(path)`

Identify is `files.identify` (`vfs_class.c`), with the kinds' accept
rules in `image_kind.c` (`image_kind_fits`).
`files` is a root service that exists before any machine. It opens the file read-only, with no kind (T = 0, no wrapper) --
more than once in practice: the archive probe, the size, the image layer
and, for a 532-byte layout, a ProFile open each open it -- then asks the
archive layer and the kind table. It always returns a map: a
file that is no image is a map with `opens: false` and a reason, not an
error.

| Field | Type | Meaning |
|---|---|---|
| `opens` | bool | the image layer opens it |
| `refusal` | string | why a container will not open, or what the file is when nothing here reads it (a 7-Zip or RAR archive, a cut-off zip or `.dmg`), else `""` (not named `error`: a map with that key is a failure under the result contract) |
| `notice` | string | what was repaired to read a damaged disk, or why its system cannot start ([image_recover.md](../vfs/image_recover.md)); else `""` |
| `archive` | string | `sit`/`cpt`/`zip`/`tar`/`hqx`/`bin`/`gz` when the archive layer recognises it, else `""` |
| `encoding` | string | wrapper layers peeled |
| `file_size`, `size`, `sectors` | uint | host bytes; disk data bytes; 512-byte sectors |
| `tags` | uint | tag bytes per sector the file *carries* (DiskCopy tag section, 532-byte layout), else 0 |
| `floppy` | string | `gcr400`/`gcr800`/`mfm720`/`mfm1440` when floppy-sized, else `""` |
| `boot_blocks` | bool | the disk opens with Mac boot blocks (`LK`), which a Mac ROM requires of a floppy it starts from |
| `map` | string | `apm` or `""` |
| `hybrid` | bool | ISO 9660 plus an HFS side |
| `rom` | string | the ROM table's name for the file when it is a known CPU ROM (`rom_identify_data` over at most 4 MB), else `""`; such a file fits no drive |
| `volumes` | list | `{partition, name, filesystem, powerpc_booter}`, one per `Apple_HFS` partition; `filesystem` is the volume's label, `HFS`, `HFS+` or `HFSX`; `partition` is the number **as attached as a hard disk** (after the wrapper), which is what an Open Firmware path names |
| `fits` | list | kinds whose accept predicate (§1.2) passes, in order `floppy`, `hd`, `cd`, `profile` |
| `kind` | string | the one kind an upload of no stated kind is filed as: ISO 9660 → `cd`; floppy-sized → `floppy`; 532-byte layout only → `profile`; else `hd` when it fits; else `""` |

At the REPL the map prints in readable form. `files.partmap` dumps the raw
partition table, not the identity. `system_find_media` (`files.find_media`)
applies the floppy rule (`image_layout`: a floppy's four sizes); the web
validates an upload with a single `files.identify` call.

## 5. Checkpointing

Each medium is its bay's `image` object; that object's entry in the
checkpoint's description holds the medium's parameters (source, kind,
flags, sectors, tag bytes, instance, source key, DiskCopy identity), and the
medium's storage is the object's block ([checkpointing.md](../checkpointing.md),
"Media").

- The restore reopens with the recorded kind, so it gets the same T, the
  same base view and the same presentation.
- A medium's entry is at the path of the bay's image object, which also
  resolves a blank image and two entries of the same file. The restore's
  build makes each image object from its entry, handing the medium to its
  bay, before any block loads.
- A change of format is caught by `checkpoint_validate_build_id`.

## 6. Testing

- `tests/unit/suites/image`, `image_tags`, `image_sidecars`, `storage` and
  `floppy` check the kinds, tags, deltas and the drives' use of them.
- `object-storage`, `media-bays`, `media-eject-reinsert`, `media-refusals`,
  `image-export-raw` and the `checkpoint-floppy-*` rows run the model on a
  machine.

## 7. Known debts

None recorded.

## 8. See also

- [image.md](image.md), [storage.md](storage.md), [source.md](source.md),
  [bare-volume-wrapper.md](bare-volume-wrapper.md).
- [checkpointing.md](../checkpointing.md), "Media".

## References

1. *Inside Macintosh*, Volume II: The Disk Driver (sector tags; 12 tag bytes per GCR sector); see also [iwm-floppy.md](../../../reference/hardware/iwm-floppy.md), "Sector Format".
2. Lisa ProFile block layout: [lisa.md](../../../reference/machines/lisa/lisa.md) §13 and [profile.md](../../../reference/machines/lisa/profile.md).
3. [diskcopy42.md](../../../reference/formats/diskcopy42.md) (data then tag section; checksums).
4. [image.md](image.md), [storage.md](storage.md), [source.md](source.md), [bare-volume-wrapper.md](bare-volume-wrapper.md).
