# Checkpointing

A checkpoint is the running machine written to one file: what the machine
**is** (its description) and the **state** of each of its objects (one block
per object, found by the object's path). A restore builds the machine the
description names, exactly as a boot builds one, and then each object reads
its own block over itself.

| File | Role |
|------|------|
| `src/core/checkpoint.[ch]` | The file format: header, description, files, blocks, index; block I/O and the bounded readers |
| `src/core/checkpoint_class.c` | The `checkpoint` object: `save`, `load`, `snapshot`, `probe`, `clear`, `auto` |
| `src/core/checkpoint_blocks.[ch]` | The walk that saves and loads one block per object, by path |
| `src/machines/runtime/machine_build.[ch]` | The build engine; `machine_save_blocks` / `machine_load_blocks`; the dry run (`machine_describe`) and `machine_validate` |
| `src/core/system.c` | `system_checkpoint` (save), `system_checkpoint_load` (validate, destroy, build, load), the description, quick checkpoints |
| `src/core/storage/checkpoint_images.[ch]` | The media: the description's media list, handing each medium to its bay, the ejected media's files, the image probe |
| `src/core/storage/media_ejected.[ch]` | The machine's list of ejected writable media |
| `src/core/storage/checkpoint_machine.[ch]` | The per-machine directory (`/opfs/checkpoints/<id>-<created>/`, or `--checkpoint-dir`) |

## Two kinds: quick and consolidated

Both kinds use one format (`checkpoint_kind_t`); they differ in settings:

| | Quick (`CHECKPOINT_KIND_QUICK`) | Consolidated (`CHECKPOINT_KIND_CONSOLIDATED`) |
|---|---|---|
| Made by | The browser's autosave, `checkpoint.snapshot(label)` | `checkpoint.save(path)` |
| Written | Into a memory buffer, published by the I/O worker as `<machine dir>/state.checkpoint` | Streamed to `<path>.tmp`, renamed over `<path>` at a clean close |
| Blocks | Raw | RLE-encoded when 64 bytes or more (a per-record flag) |
| Main ROM | Named by its path when that path is under `/opfs/` (it persists); carried otherwise | Always carried |
| A writable disk | The commit generation the save made; the blocks stay in the delta files, which must still exist, at that commit, at restore | Every block of the disk, its image node's block |
| A read-only disk | Nothing: its base is named | Every block of the disk, once, as a file of the checkpoint (`medium.<id>`) |

Card ROMs are always carried. A quick save commits every writable disk's
delta (`storage_clear_rollback`) and records the delta's new **commit
generation** (`storage_generation`, kept in the delta's header) in the
description and in the disk's block: the checkpoint's disk is the delta at
that commit. A quick restore rolls the delta back to its last commit and
refuses it unless that commit is the recorded generation, so a checkpoint
whose delta has been committed since (a later quick save), or never reached
it (a save whose file was not published), is refused, before the running
machine is touched (the probe reads the generation from the delta's
header). A consolidated save touches no storage.

## The file

```
header        "GSCHKPT4", build id, kind, offset and size of each section
description   what to build: the machine's description and its media list
files         files the checkpoint carries, by id (ROMs, read-only and ejected disks)
blocks        one part per object, each a contiguous run of records
index         one entry per part: name (an object path), offset, size, flags
```

- The header is the signature (`GSCHKPT` and one ASCII format digit, 8
  bytes), the build id (20 bytes), the kind (1 byte), a flag byte (bit 0:
  the machine was running when saved, an annotation for the caller of a
  load) and two reserved bytes, five little-endian u64 (description offset and size, files offset
  and size, index offset), the index entry count (u32) and four reserved
  bytes. A new format is a new digit; the web app recognises a checkpoint by
  the magic.
- The **index is a trailer** written last, so both writers stream; the
  header is laid down at close (quick) or rewritten over its placeholder
  (consolidated). Before any part is read, the reader checks that the
  sections are in order and inside the file, that the index fills the tail
  exactly, and that every part lies in the blocks section with a terminated,
  unique name and no unknown flag. At most 4096 parts; a part name is at
  most 63 bytes (`CHECKPOINT_PART_NAME_MAX`).
- Every record is `size u64, tag u32, encoding u8` and a payload: encoding 0
  is raw, 1 is RLE (`compressed size u64` and the codec library's GSRLE
  chunks). A large block is encoded and decoded 4 MB of raw data at a time,
  and `checkpoint_busy_heartbeat` is called between pieces and on every
  block, for the browser's watchdog.
- A file in the files section is `id length u32, id, size u64, bytes`. A
  ROM's id is its content id, `rom-<size>-<crc64>`; a read-only disk's is
  `medium.<hash of its source>.<sectors>` and an ejected medium's
  `ejected.<i>`, each written as a stream of records
  (`checkpoint_embedded_begin` / `_end`, read back with
  `checkpoint_embedded_open` / `_close`).
- **Only the build that wrote a checkpoint reads it.** The build id is
  `__DATE__ " " __TIME__`, recompiled every build, and a mismatch is refused
  (`checkpoint_check_build_id`: `MISMATCH` for another build's checkpoint,
  `UNREADABLE` for a file that is not one). So a block's layout may change
  freely, as long as its save and load change together.
- Both kinds are read by streaming from the file through a 1 MB stdio
  buffer, records straight into place, so neither costs a second RAM-sized
  buffer. A quick write's buffer starts at 8 MB and is kept between saves
  (doubling while small, past 64 MB growing by a sixteenth); opening a
  checkpoint for reading frees a grown idle buffer first.

## The description

The description section is the media list (below), then
`machine_description_t` (`src/core/machine_build_opts.h`): the model, RAM
size, floppy drive count, the option values, the storage configuration (the
bays) as it is at the save, the built-in video port's sense, monitor and
whether it is the connected display, every declared slot's seat and each
seated card's ROM by size, CRC-64 and source path, and the main ROM by size,
CRC-64, checksum id and the path(s) it was booted from.

It is the build options as the build resolved them, kept in
`cfg->description` when the build options are cleared after construction;
the storage list and the ROMs' content are filled in at each save
(`write_description` in `system.c`). The ROM is saved from the bytes in the
machine's memory, never re-read from its file.

A restore reads it before anything exists (`read_description`) and checks it
as a boot checks a document: a model this build has, a RAM size and floppy
count the model offers, counts in range, the model's ROM size. The ROM comes
from the files section, else from the path hint if its size and CRC-64
match; otherwise the restore is refused, naming the ROM. Each card ROM must
be carried. The result is a set of build options (`slots_definite`, each
card's ROM bytes), so the machine is built from what the saved one was built
from, never from a default or an offer registry.

## Blocks, by object path

There is no list of parts and no per-machine save function. An object has a
block when its lifecycle (`object_life_t`, `src/core/object/object.h`) has
both `save` and `load`:

- `checkpoint_blocks_save` walks the tree under `machine` and writes the
  block of every such object under its canonical path
  (`checkpoint_part_begin`), **children first** (an object after its whole
  subtree).
- The lifecycle is the class's, called with the object's data; for an object
  whose class several devices share (a sound surface, an ADB bus node), the
  build operations carry it (`object_build_ops_t.life`), called with what
  the construct returned (`engine_block_life` in `machine_build.c`).
- `checkpoint_blocks_load` walks the same tree. Each object opens its block
  by path (`checkpoint_part_open`), reads it, and must have read it to its
  end (`checkpoint_part_end`). The walk repeats until it meets no object it
  has not loaded, for an object that became visible during the loads.
- A block the file does not have, one read short or past its end, and a
  part no object opened (`checkpoint_unread_part`) each fail the restore,
  naming the path.

Within a block, records are read in the order they were written. Each
carries a 32-bit tag: name a record on both sides
(`system_write_checkpoint_data(cp, p, n, "adb")`) so a swapped pair of
equal-sized records fails at the swap; tag 0 (the three-argument form) means
unchecked. `checkpoint.h` also has the helpers for writing a block once:
`CHECKPOINT_PREFIX` / `checkpoint_save_prefix` for a struct's plain-data
prefix (plain data first, pointers last: the
[style guide](../../guide/STYLE_GUIDE.md), "Device module conventions"), the
`CP_FIELD` X-macro field lists, the `CP_STAGE_*` snapshot structs, and the
bounded readers (`checkpoint_read_count`, `_string`, `_blob`, `_sparse`) so
an on-disk length never drives an allocation or a loop bound. Once a
checkpoint has an error every later read returns zeros and the walk stops.

### What a load may do

A `load` reads its own block over the object as built, and nothing else:

- It changes no other object's state, drives no line, calls no receiver,
  and normalises nothing it read. It may mark stale a cache derived from
  what it read (decoded pages through `memory_decode_changed`, a TLB, a
  display descriptor).
- It posts and cancels no event. The queue is the scheduler's block
  (`machine.scheduler`); the build registered every event type, and
  `system_create` freezes the queue around the loads
  (`scheduler_freeze_queue`), so a post or cancel there is an assertion. A
  saved event names its source by the source object's path
  (`machine_source_key`); event types registered as unsaved are left out.
- A receiver that acts on a level keeps its own copy of it in its own block,
  an aggregator saves its inputs, and pointers between objects are set once
  in `connect`. In a debug build a consistency pass (`src/core/consistency.h`)
  asserts after the loads (and after a power-on) that each watched line's
  level equals its receiver's copy, and that the registered invariants hold.

So the order of the loads does not matter and nothing runs after them: the
restore is exact, with no fix-up pass.

Construction facts are never in a block: they are the description, so
nothing a block holds can change what an object was built as. An object's
`check` (`object_life_t.check`) is a pure test of a saved block against the
object's parameters (sizes, counts, ranges), run before anything is built.

## Save

`system_checkpoint(path, kind)`:

1. Open for writing (`checkpoint_open_write`).
2. Write the description (a quick save commits every writable disk first, so
   the media list records each one's commit generation), the card ROMs, the
   main ROM when this kind carries it, and the files a consolidated
   checkpoint carries disks in (`write_description`).
3. Write every object's block (`machine_save_blocks`).
4. Close: append the index, lay down the header, and publish (a quick
   checkpoint through the I/O worker, a consolidated one by renaming
   `<path>.tmp` over `<path>`).

## Load

`system_checkpoint_load(path)` validates, then destroys, then builds:

1. **Validate, with the running machine untouched.** The header, build id
   and index (`checkpoint_open_read`); the description and its ROMs
   (`read_description`); the framing of every record of every part
   (`checkpoint_validate_records`); every medium the media list names
   (`mac_checkpoint_probe_images`: a quick checkpoint's base must open
   read-only, be the same source and have the same capture fingerprint, and
   a reused delta's `.delta` and `.journal` must exist, the delta at the
   commit generation the checkpoint recorded); and, from the dry
   run of the build (`machine_describe`), a block for every object the
   description builds that has one, each accepted by its class's `check`
   (`machine_validate`). A failure here leaves the running machine as it
   was.
2. **Destroy** the running machine (`system_replace_begin`: emits
   `machine_replacing`, waits for a quick publish in flight, closes its
   disks).
3. **Build** the saved one (`system_create(profile, opts, checkpoint)`):
   - the build engine builds the whole tree, `children`, `construct` and
     `connect`, as for a boot, but runs no `power_on`;
   - the parameter-memory records the description implies are set by the
     stores' constructs and replaced by their loads, and the CPU's
     `reset_pending` flag is in its block (a CPU saved before its first
     instruction takes its reset when it next runs);
   - the RAM is built uncleared and read into place by the memory's load;
   - then the deferred steps, once the whole machine exists: the queue is
     frozen, each attached medium is built and handed to its bay and each
     ejected medium restored onto the ejected list (`media_restore_hold`),
     every block is loaded (`machine_load_blocks`), the queue unfrozen, and
     the consistency pass run.
4. A part nothing read fails the load. **Install** the machine
   (`system_install`: `machine_booted` with `"restored": true`).

A failure after the destroy (the host out of memory, a file gone between the
probe and the open) leaves no machine (`machine_shut_down`), and the load can
be retried. Whether the machine was running is not machine state: no block
holds it, and a restored machine is stopped until the caller runs it. The
header's flag byte notes it for that caller (`checkpoint.was_running` after a
load), so the web app runs a machine that was saved running and leaves one
saved paused as it was. The debugger is part of the machine, so
breakpoints and logpoints do not survive a load.

## Media

A medium is not an object's construction fact: the description's **media
list** names them (`checkpoint_images.h`), ahead of the fixed description,
each as its **parameters** (`image_medium_t`, `image.h`): its source (the
base's source key and the path it was opened from, as a hint; none for a
medium with no base), kind, whether it is writable, its **geometry**
(sectors, tag bytes, whether the base holds whole tagged blocks), the
**wrapper's parameters** the attach found (`image_wrap_params_t`), its delta
instance, the delta's commit generation and the capture CRC:

- each attached image, with the path of the **bay's image node** that holds
  it (`machine.floppy.drive[0].image`, a SCSI or ATA device's `image`);
- each ejected medium, with no node.

A writable attached image's storage is the block of its image node
(`image_class.c`): `image_checkpoint_storage` on save,
`storage_restore_from_checkpoint` on load. A read-only one has no block
(`object_life_t.has_block`): a quick checkpoint names its base, and a
consolidated one carries its disk once, as the file `medium.<id>`, however
many bays hold it. An empty bay has no block either.

On a restore, `media_restore_hold` builds each attached medium from its
parameters (`image_medium_open`) and hands it to the bay whose image node its
entry names (`image_node_hold`), so a bay holds an image when its block loads
exactly when it held one at the save. A volume attached through the wrapper
is wrapped again from the recorded parameters, without reading the disk
(`image_wrap_apply`; see
[bare-volume-wrapper.md](storage/bare-volume-wrapper.md)). How the image is
built:

- **Quick:** the base the key names (the same source, the same geometry) and
  the same delta and journal (`instance`), rolled back to the delta's last
  commit, which must be the recorded generation; a medium with no base is a
  blank of its geometry over the same delta. A read-only one is its base.
- **Consolidated:** a fresh instance in the machine directory, over the base
  when it is still the same source and geometry, else over **no base at
  all** -- a blank of the recorded geometry, which keeps the path as its
  name. A writable one is filled from its block, a read-only one rebuilt
  without its base from its `medium.<id>` file; one over its base reads the
  base. So a consolidated checkpoint restores with every image file gone.

### Ejected media

A writable disk ejected with writes in its delta is closed cleanly and
listed on the machine as its parameters (`ejected_release`,
`media_ejected.h`). A bay's insert (`media_insert_open`) consults the
machine's list: a writable insert of the same source as the same kind
continues the newest such disk from its state, in any bay that takes the
kind, and drops the entry. `machine.ejected` lists them and
`machine.export_ejected` writes one out.

A writable disk ejected with nothing in its delta leaves no entry, and its
instance files (`<id>.delta`, `<id>.journal`) are deleted: they hold nothing
of the disk.  A quick checkpoint saved while it was attached names that
instance, so its probe finds the delta gone and refuses it before the
running machine is touched -- as it refuses one whose delta has been
committed again since (the commit generation).

An entry a consolidated restore rebuilt without its base (the base file is
gone) is a disk whose every block is in its delta, and today it is listed
without its source key, so a later insert of the base, should it come back,
opens afresh rather than continuing it.  Keeping the key needs the entry to
say that its delta holds the whole disk, so that its open does not ask for
the base: a field of `image_medium_t` honoured by `image_medium_open` and by
the restore that rebuilds the entry (`checkpoint_images.c`), not something
the list (`media_ejected.c`) can decide on its own.

A quick save reopens each entry's delta, commits it, closes it cleanly and
records the new generation in the entry; its restore rolls the delta back to
that commit (refusing another generation) and closes it cleanly again. A
consolidated save carries each entry's disk as the file `ejected.<i>` and
commits nothing; its restore builds each afresh (over its base, or over none
from its geometry), fills it from the file, closes it cleanly and records the
new instance in the entry. Either way the entry is listed on the new machine.

## The browser: OPFS

Each machine owns a directory under `/opfs/checkpoints/`:

```
/opfs/checkpoints/<machine_id>-<created>/
  state.checkpoint        the quick checkpoint
  state.checkpoint.tmp    (while one is being published)
  <id>.delta, <id>.journal  each writable image's delta
  manifest.json           informational: build, model, images
```

- `<machine_id>` is 16 hex characters kept in `localStorage`
  (`app/web2/src/lib/machineId.ts`), rotated only by a "new machine" action;
  `<created>` is a compact UTC timestamp, never parsed. The page calls
  `machine.register(id, created)` once at startup, before any image is
  opened (`system_register_machine` -> `checkpoint_machine_set`); the
  identity cannot change within a process.
- `checkpoint_machine_sweep_others` removes every other `<16 hex>-<stamp>`
  directory and leftover `*.tmp` files.
- Writable images keep their delta and journal in the machine directory
  (`image_delta_dir`); base images under `/opfs/images/` are never written.
  The web app copies an uploaded or fetched image under `/opfs/images/`
  before attaching it, so the path a quick checkpoint records persists. An
  image attached from a volatile path (`/tmp/...`) keeps its delta in the
  image layer's scratch root and does not survive a reload.

**Quick save** (`system_quick_checkpoint`): the autosave every ~15 s
(900 ticks) and when the tab is hidden (`em_main.c`, rate-limited to one per
750 ms, skipped while the machine is stopped before its first
instruction), and
`checkpoint.snapshot`. The state is serialised on the emulator thread into
the buffer; the I/O worker writes it to `state.checkpoint.tmp` in 1 MB
chunks and renames it over `state.checkpoint`, so the file is always
complete or absent. Completion is the `checkpoint_saved` event, failure
`checkpoint_failed`. While a publish is in flight the buffer is the
worker's: an autosave that comes due is skipped and counted.
`checkpoint.snapshot` waits for a publish in flight, saves and waits for its
own; `checkpoint.load`, `checkpoint.clear`, `files.rm` and `files.mv` wait
for a publish in flight first. Without the worker (`--io=sync`, the unit
suites) the write runs inline.

**Resume on page load** (`app/web2/src/bus/checkpoint.ts`):
`checkpoint.probe` (a `state.checkpoint` from this build exists), the
resume prompt, then `checkpoint.load` with no path; Discard runs
`checkpoint.clear`, which deletes `state.checkpoint`, leftover `*.tmp` files
and the deltas and journals no open image holds.

**Saved checkpoints.** The Checkpoints panel's Create Checkpoint takes a
snapshot, then a consolidated `checkpoint.save` into
`/opfs/checkpoints/saved/<machine_id>-<now>/state.checkpoint` with a copy of
the machine's manifest carrying a `label`. Save State (the toolbar
download) is a consolidated `checkpoint.save` into the OPFS scratch area,
then `files.download`.

## Headless

There is no machine identity. `--checkpoint-dir=<dir>` makes `<dir>` the
machine directory (`checkpoint_machine_set_dir`): writable deltas and
`state.checkpoint` go there, and `checkpoint.snapshot`, `checkpoint.probe`,
`checkpoint.clear` and a path-less `checkpoint.load` work as in the browser.
Without it no machine directory is set: a quick checkpoint (and so
`checkpoint.snapshot`) writes nothing, and deltas go to the image layer's
scratch root (`GS_STORAGE_CACHE`, else `/tmp/gs-image-ro/`).
`checkpoint.save(path)` and `checkpoint.load(path)` work either way. There
is no autosave: `checkpoint.auto` reads false and refuses a set.
