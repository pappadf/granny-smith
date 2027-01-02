# Checkpointing

A checkpoint is the running machine written to one file: what the machine
**is** (its description: every object's construction parameters, keyed by
the object's path) and the **state** of each of its objects (one block per
object, found by the object's path). A restore builds the machine the
description names, exactly as a boot builds one, and then each object reads
its own block over itself. The file format is `src/core/checkpoint.c`; the
other files are in §2.

## 1. Responsibilities & design

Both kinds use one format (`checkpoint_kind_t`); they differ in settings:

| | Quick (`CHECKPOINT_KIND_QUICK`) | Consolidated (`CHECKPOINT_KIND_CONSOLIDATED`) |
|---|---|---|
| Made by | The browser's autosave, `checkpoint.snapshot(reason)` | `checkpoint.save(path)` |
| Written | Into a memory buffer, published by the I/O worker as `<machine dir>/state.checkpoint`; a large machine's streamed to `state.checkpoint.tmp` and renamed (below) | Streamed to `<path>.tmp`, renamed over `<path>` at a clean close |
| Blocks | Raw | RLE-encoded when 64 bytes or more (a per-record flag) |
| Main ROM | Named by its path when that path persists (under `/opfs/` in the browser) and still holds the ROM; carried otherwise | Always carried |
| A writable disk | The commit generation the save made; the blocks stay in the delta files, which must still exist, and keep that commit, at restore | Every block of the disk, its image object's block |
| A read-only disk | Nothing: its base is named | Every block of the disk, once, as a file of the checkpoint (`medium.<id>`) |

Card ROMs are always carried. Whether the main ROM's path holds it is read
and compared once per path and ROM, then only checked to be the same file
(size and modification time) at each save (`rom_hint_holds`, `system.c`): a
machine restored from a file that carries its ROM keeps the saved machine's
path as its hint, which in another browser holds nothing, so its autosave
carries the ROM (E4-12). A quick save commits every writable disk's
delta (`storage_clear_rollback`) and records the delta's new **commit
generation** (`storage_generation`) in the
disk's description entry: the checkpoint's disk is the delta at that
commit. A disk keeps the commits of the last published state file until the
next one is published, so the pair of state file and disks changes in one
moment, the file's rename: a host that dies anywhere in a save, or a save
whose file cannot be written, leaves the last file with the disks it names
([storage.md](storage/storage.md) §3.5 has the order and what is synced
when). A quick restore rolls the delta back to the recorded generation, and
drops later ones. A checkpoint whose delta no longer keeps its commit
(two or more quick saves back), or never reached it, is refused before the
running machine is touched (the probe asks the delta and journal files,
`storage_has_commit`). A consolidated save touches no storage.

## 2. Key types & files

| File | Role |
|------|------|
| `src/core/checkpoint.[ch]` | The file format: header, description, files, blocks, index; block I/O and the bounded readers |
| `src/core/checkpoint_class.c` | The `checkpoint` object: `save`, `load`, `snapshot`, `probe`, `clear`, `auto` |
| `src/core/checkpoint_blocks.[ch]` | The walk that saves and loads one block per object, by path |
| `src/core/description.[ch]` | The description: a tree of (name, class, parameters), its JSON form, parameter field tables |
| `src/core/machine_params.[ch]` | Typed views of the description: the root's parameters, a slot's seat, a bay, the startup device, the resources it names by content |
| `src/machines/machine_config.c` | The resolver of a boot: a boot document to a description |
| `src/machines/runtime/machine_build.[ch]` | The build engine; `machine_save_blocks` / `machine_load_blocks`; the dry run (`machine_describe`) and `machine_validate` |
| `src/core/system.c` | `system_checkpoint` (save), `system_checkpoint_publish` (a quick save's write), `system_checkpoint_load` (validate, destroy, build, load), the resolver of a restore (`read_description`) |
| `src/core/storage/image_class.[ch]` | A bay's medium as its `image` object: built from its description entry, at a restore and at a run-time insert |
| `src/core/storage/media.[ch]` | A machine's media: their entries at a save, the ejected media's files, the image probe; the description's list of ejected writable media; the drive-activity lights; the running machine's drives and bays (floppy insert, SCSI attach, `system_media_open`) |
| `src/core/storage/checkpoint_machine.[ch]` | The per-machine directory (`/opfs/checkpoints/<id>-<created>/`, or `--checkpoint-dir`), and what lives in it: the quick checkpoint and its policy (`system_quick_checkpoint`, `system_background_checkpoint`), `find_valid_checkpoint_path`, clearing the directory |

## 3. Behaviour

### 3.1 The file

```
header        "GSCHKPT4", build id, kind, offset and size of each section
description   the machine's description, as one JSON document
files         files the checkpoint carries, by id (ROMs, read-only and ejected disks)
blocks        one part per object, each a contiguous run of records
index         one entry per part: name (an object path), offset, size, flags
```

- The header is the signature (`GSCHKPT` and one ASCII format digit, 8
  bytes), the build id (20 bytes), the kind (1 byte), a flag byte (bit 0:
  the machine was running when saved, an annotation for the caller of a
  load; bit 1: the machine had switched itself off, and its load leaves it
  off) and two reserved bytes, five little-endian u64 (description offset and size, files offset
  and size, index offset), the index entry count (u32) and the CRC-32
  of everything after the header (u32; consolidated only, 0 in a quick one).
  `checkpoint_validate_records` compares it before the running machine is
  given up, so a saved file damaged on disk or in transit is refused, not
  loaded. A new format is a new digit; the web app recognises a checkpoint by
  the magic.
- **The index is a trailer**, written last, after the blocks. A layout with
  the index ahead of the blocks would have to know every block's offset and
  size before the first block is written; but a block's size is known only
  once it is written (a consolidated block is RLE-encoded as it streams, a
  disk's block is as long as the disk's written blocks), so a writer would
  have to reserve the index and seek back to fill it, or write every block
  twice. With the index last both writers make one pass: the quick writer
  appends to its memory buffer, the consolidated one streams to its file,
  and the header -- the only thing that points forward -- is laid down at
  close (quick) or rewritten over its placeholder (consolidated). A reader
  loses nothing: it reads the header, then the index from where the header
  says, before any part. Before any part is read, the reader checks that
  the sections are in order and inside the file, that the index fills the
  tail exactly, and that every part lies in the blocks section with a
  terminated, unique name and no unknown flag. At most 4096 parts; a part
  name is at most 63 bytes (`CHECKPOINT_PART_NAME_MAX`).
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
  buffer. The reader's seeks are lazy: skipping a payload or opening a part
  only moves the read position, and the file follows at the next read --
  forward by at most the buffer's size by reading through it, otherwise by
  one `fseeko`. musl's `fseeko` (the wasm build's libc) throws the read
  buffer away, so a reader that sought over every record re-read a megabyte
  from OPFS per record, and a consolidated checkpoint (one record per
  512-byte disk block) took minutes to load in the browser while glibc
  hid it. `checkpoint_read_seek_count` counts the seeks the readers make;
  the unit suite (`checkpoint`, `record_walk_does_not_seek_per_record`)
  bounds it for a 20,000-record part. The framing walk
  (`checkpoint_validate_records`) calls `checkpoint_busy_heartbeat` every
  4,096 records. The writer is held to the same rule: a record's compressed
  size precedes its data, so a block of up to one 4 MB RLE piece is encoded
  before its size is written, and only a longer one (RAM) goes back to patch
  the size in -- each patch writes the stdio buffer out twice, which done per
  disk record made a save take minutes in the browser
  (`checkpoint_write_patch_count`, bounded by the same test). A quick write's buffer starts at 8 MB and is kept between saves
  (doubling while small, past 64 MB growing by a sixteenth); opening a
  checkpoint for reading frees a grown idle buffer first.
- **A large machine's quick checkpoint streams.** Built in the buffer, a
  quick save needs a second, contiguous, RAM-sized allocation: about 860 MB
  for a 768 MB G3, which the browser's 2 GB heap often cannot give once
  other machines have run in the page (E7-09). A machine with more RAM than
  `CHECKPOINT_LARGE_RAM_BYTES` (128 MB, `checkpoint.h`) has its quick save
  written straight to `state.checkpoint.tmp` on the emulator thread
  (`checkpoint_open_write_streamed`) and renamed over `state.checkpoint` in
  `checkpoint_close`, which then calls the publish callback as the worker's
  completion would. The guest waits for the write (about a second for
  800 MB); headless, a 768 MB G3's snapshot peaks at 828 MB resident where
  the buffered one took 1602 MB. A consolidated save already streams and
  costs no RAM-sized buffer either way.

### 3.2 The description

The description (`machine_desc_t`, `src/core/description.h`) is what the
machine **is**: a tree of entries nested as the machine's objects are, each
entry an object's class and its **construction parameters** (a map of plain
values: numbers, strings, booleans, lists and maps of them; never a host
pointer, never a block's state). An entry is found by the object's
canonical path (`machine`, `machine.scsi.bus.device[3]`,
`machine.scsi.bus.device[3].image`).  It is the one authoritative copy of
what a machine is built with:

- **The resolver produces it.** A boot's resolver (`machine_config_resolve`,
  with `system_describe_rom`) turns the boot document into the root's
  parameters and an entry for each bay; a restore's resolver
  (`read_description`) reads the checkpoint's and checks it as a boot checks
  a document. Defaults, the offer registries and the host's clock are
  consulted by the resolvers, never by a constructor.
- **The build reads it.** The root entry is the `machine` node's parameters
  (`machine_build_params_t` carries the description and the typed reads
  every family makes: its RAM, floppy drives, slot table, and the ROM bytes
  the resolver found for the content id it names); a bus reads the slots, a
  SCSI bus its bays, a bay's medium is built from its entry.
- **It follows the machine.** Once built, each object the build made is an
  entry with its class and its parameters (`machine_build_describe`), and
  the slot table holds the seats the buses made; a run-time attach or
  eject edits it. So what a checkpoint writes is the machine as it is at
  that moment.
- **Each entry holds its object's parameters.** A class's build operations
  carry a field table (`object_build_ops_t.fields`, `PARAM_FIELD`) naming
  each member of its parameter struct; the build writes them to the
  object's entry (`params_put`): a VIA's clock and straps, the scheduler's
  clock and CPI, the CPU's model, a SCSI bus's controller, the RTC's
  parameter-memory seed and power-on `seconds`, a card's seat.  A member
  that points at a static table of the model (a PRAM defaults table, the
  ROM's bytes) is in no table: the model says it.
- **The objects show it.** An object's parameters read back as its
  attributes -- `machine.ram_kb`, `machine.floppies`,
  `<bay>.image.writable` -- wherever the class has no member of that name
  (`object_set_params_provider`), and all of them as `<object>.meta.params`.
  `machine.config` is the whole tree.

What the root entry (`machine`) holds (`machine_params.h`):

| Parameter | What it is |
|---|---|
| `model` | The profile id |
| `ram_kb` | RAM in KB |
| `rom` | The ROM by content: `{id, size, crc64, checksum, path, path2}`, the id `rom-<size>-<crc64>`, the paths a hint. While the machine exists, `files.rm` and `files.mv` refuse those paths (or a folder holding them): a quick checkpoint names the ROM by its file, and Resume needs it (`system_path_holds_rom`; E4-01) |
| `floppies` | How many floppy drives the machine has |
| `options` | Every declared option's value, by option id |
| `startup` | The startup device: `{none, bay, type, partition}` |
| `nvram` | Open Firmware variables, in the order set |
| `clock` | The clock's power-on value (Mac seconds): the host's local time when the boot's resolver read the document; `children()` hands it to the RTC as its construct-time `seconds`, beside its parameter-memory seed |
| `builtin_sense`, `builtin_monitor`, `builtin_connected`, `builtin_startup` | The built-in video port's strap: the code its sense lines read, its monitor row, whether its display is the one shown, its startup mode's slot record |
| `slots` | Each declared slot's definite seat (card, monitor, sense, ROM choice, options, or empty), and each card's ROM by content (`rom_content`, `rom_hint`) |
| `ejected` | The writable media ejected with their writes (below) |

A **bay** (a SCSI or ATA device, the Lisa's ProFile) is the entry at its
canonical path, `{type, label, model}`: `type` is `hd` or `cd`, `model` a
CD-ROM drive's model. There are no bus ids. A bay's **medium** is the
entry `<bay>.image`, class `image`, with the medium's parameters (below).

A child's entry is derived, not read: `children()` computes each object's
parameters from its parent's (ultimately the root's), and the build
records them in the entry; a restore's validation recomputes them in the
dry run and refuses a description whose entry differs
(`params_match`), naming the entry and the field.  The build does not
take an inner entry's parameters as given because they are a function of
the root's: reading them instead would let a file build a machine no
document resolves to (a VIA clocked differently from its scheduler, a bus
seating a card the slot table does not), and `children()` would stop being
the one place a machine's shape is decided.  Comparing keeps the entries
authoritative as a record -- a tool reads any object's parameters from the
file -- and catches a file written by a build whose derivation differs.

The built-in video port's strap is the root's, not the display chip's:
the sense lines are the logic board's connector, and the chip that reads
them differs per board (DAFB, V8, CIVIC, Platinum, an RBV, a PCI function
seated as a built-in slot), so the resolver names the port once and each
board hands the strap to whichever device it builds there.

The slot table is total from the resolver on: a boot's resolver settles
every declared slot's seat from the document's entry, the slot's
declaration and the offered ROMs (`machine_slots_settle`: the card, its
monitor and sense, whether it runs Apple's declaration ROM or the
substitute, or empty), and reads each card's ROM -- a NuBus card's
declaration ROM (`declrom_resolve_chip`), a PCI card's FCode
(`prom_load_card`) -- into the resources the description names it from.
The buses take the seats as they stand and the cards their ROM bytes, on a
boot as on a restore (whose ROMs are the checkpoint's files): the build
seats nothing and reads no ROM file.

The description is written as one JSON document (`desc_encode`): each entry
`{"class": …, "params": {…}, "children": {name: entry, …}}`, the root's at
the top. A restore parses it before anything exists (`desc_decode`); a
malformed one is refused. The ROM comes from the files section, else from
the path hint if its size and CRC-64 match; otherwise the restore is
refused, naming the ROM. Each card ROM must be carried. The result is the
description and the bytes it names (`machine_resources_t`), so the machine
is built from what the saved one was built from, never from a default or
an offer registry. The ROM is saved from the bytes in the machine's memory,
never re-read from its file.

### 3.3 Blocks, by object path

There is no list of parts and no per-machine save function. An object has a
block when its lifecycle (`object_life_t`, `src/core/object/object.h`) has
both `save` and `load`:

- `checkpoint_blocks_save` walks the tree under `machine` and writes the
  block of every such object under its canonical path
  (`checkpoint_part_begin`), **children first** (an object after its whole
  subtree).
- The lifecycle is the class's, called with the object's data; for an object
  whose class several devices share (a sound surface, an I2C bus), the
  build operations carry it (`object_build_ops_t.life`), called with what
  the construct returned (`machine_object_life` in `machine_build.c`).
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

#### 3.3.1 What a load may do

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
nothing a block holds can change what an object was built as.

#### 3.3.2 `check`: the block before anything is built

An object's `check` (`object_life_t.check(params, cp, path, facts)`) is a
pure test of a saved block against the object's parameters -- sizes,
counts, ranges, everything its `load` would otherwise have to reject -- run
before the running machine is touched. It reads the block through the same
bounded readers `load` uses, from a reader positioned at it
(`checkpoint_part_peek`), and touches no object.
An object whose block depends on what it holds (`has_block`: a bay's image
has one only for a writable medium) is checked when the file carries its
block; validation then requires none.

Some conditions span two blocks: a 53C8xx's "start pending" flag holds only
if exactly one `script-start` event of that chip is in the scheduler's
queue. A check cannot see the other block, so it **emits facts** about its
own -- named numbers keyed by an object's path (`check_fact_set`,
`check_fact_add`) -- and a class lists **invariants**
(`object_life_t.invariants`): pure functions over every fact the checks of
one restore emitted. Validation runs each invariant of each class the
description builds once, after every block's check; a file that violates one
is refused there, and a load never tidies. Today:

| Check | Facts it emits |
|---|---|
| `memory` | (none: the RAM record is the size the description builds) |
| `image` (`storage_check_snapshot`) | (none: the disk snapshot's version, a geometry the storage accepts, and its payload the file's kind -- every block in a consolidated file, the commit generation in a quick one) |
| `platinum`, the AV's CIVIC (`checkpoint_check_record_sizes`) | (none: the registers' record and the VRAM's are each the size this build saves) |
| the V8 / Sonora board (`v8_board_check`, `v8_video_check`) | (none: the latches, the soldered RAM's hidden half where the board has one, Sonora's registers, then the video's registers, strap and VRAM, each the size this build saves, and nothing after them) |
| the TNT board's clock synthesiser (`tnt_control_check`) | (none: Control's registers, and nothing after them) |
| `scheduler` (`scheduler_check_block`) | One per pending event, counted: (`<source path>`, `event:<name>`) |
| a PCI card (`card_check`, then its device's `checkpoint_check`) | A 53C8xx: (`<card path>`, `53c8xx.start_pending`) and `53c8xx.select_timeout_armed`. Control: none (its registers and VRAM, and nothing after them) |
| a NuBus card (`card_check`, then its card's `checkpoint_check`) | (none: the video cards' VRAM, registers and display head (the Macintosh II Video Card saves no head), the SE/30's and the RBV's built-in video included -- the RBV's VRAM only where the card owns its buffer -- and the 8\*24 GC's three memories, each the size this build saves) |

| Invariant (class) | Holds when |
|---|---|
| 53C8xx start and select time-out vs the queue (`pci_card`) | Each 53C8xx's `start_pending` equals its `event:script-start` count, and `select_timeout_armed` its `event:select-timeout` count |

The debug consistency pass checks the same relation over the live queue
after a load and after a power-on; the invariant is what refuses a file
before anything is built.

### 3.4 Save

`system_checkpoint(path, kind)`:

1. Open for writing (`checkpoint_open_write`).
2. Bring the media up to the moment (`media_save_begin`: a quick save
   commits every writable disk, attached or ejected, and records each one's
   commit generation in its entry), then write the description as JSON, the
   card ROMs, the main ROM when this kind carries it, and the files a
   consolidated checkpoint carries disks in (`write_description`).
3. Write every object's block (`machine_save_blocks`).
4. Close: append the index, lay down the header, and publish (a quick
   checkpoint through the I/O worker, a consolidated one by renaming
   `<path>.tmp` over `<path>`).

### 3.5 Load

`system_checkpoint_load(path)` validates, then destroys, then builds:

1. **Validate, with the running machine untouched.** The header, build id
   and index (`checkpoint_open_read`); the description, the ROM and each
   card ROM it names by content (`read_description`); the framing of every
   record of every part (`checkpoint_validate_records`); every medium the
   description names (`media_probe`: each must be well formed; a quick
   checkpoint's base must open read-only, be the same source with the same
   `base_crc` (§3.6) and have the same capture fingerprint, and a reused delta's `.delta` and `.journal`
   must exist and keep the commit generation the checkpoint recorded);
   and, from the dry run of the build (`machine_describe`, which lists the
   media the description carries with the rest, and the objects a
   construct makes itself -- a SCSI bus and its `device[n]` bays, a floppy
   controller's `drive[n]`, an ADB bus node, the G3's ATAPI back end, the
   ASC's register view, the AV's audio input -- from each build's `made`
   hook), `machine_validate`: a block for every
   object the description builds that has one, each accepted by its
   class's `check`; each entry holding the parameters the dry run gives
   its object; each pending event one whose source is an object of the
   described machine and whose source's class declares it saved
   (`class_desc_t.events`, which every class whose objects register an
   event type has); every part the index names is exactly one of the dry
   run's paths (a block of no object the description makes is a file of
   another machine, or a damaged one); and every invariant across blocks
   over the facts the checks emitted. A failure here leaves the running machine as it was.
   The floppy controller's `check` applies its load's state test (the FIFO
   count and the MFM sector buffer's position within its length) to a copy,
   so a file it would refuse is refused here.
2. **Destroy** the running machine (`system_replace_begin`: emits
   `machine_replacing`, waits for a quick publish in flight, closes its
   disks), then bring each ejected medium the description lists to the
   checkpoint's state (`media_restore_ejected`): the one resource the
   restore prepares itself, because no object holds it.
3. **Build** the saved one (`system_create(profile, desc, resources,
   checkpoint)`):
   - the build engine builds the whole tree, `children`, `construct` and
     `connect`, as for a boot, but runs no `power_on`; then each medium
     the description carries, in its bay (an `image` object, whose
     construct opens the medium from its entry and hands it to the bay);
   - the parameter-memory records the description implies are set by the
     stores' constructs and replaced by their loads, and the CPU's
     `reset_pending` flag is in its block (a CPU saved before its first
     instruction takes its reset when it next runs);
   - the RAM is built uncleared and read into place by the memory's load;
   - then, the queue frozen, every block is loaded (`machine_load_blocks`),
     the queue unfrozen, and the consistency pass run.
4. A part nothing read fails the load. **Install** the machine
   (`system_install`: `machine_booted` with `"restored": true`).

A failure after the destroy (the host out of memory, a file gone between the
probe and the open) leaves no machine (`machine_shut_down`), and the load can
be retried. Whether the machine was running is not machine state: no block
holds it, and a restored machine is stopped until the caller runs it. The
header's flag byte notes it for that caller (`checkpoint.was_running` after a
load), so the web app runs a machine that was saved running and leaves one
saved paused as it was. The debugger is part of the machine, so
breakpoints, watchpoints and logpoints do not survive a load; the
Checkpoints panel's Load counts them first and says which it removed.

Two kinds of derived state are deliberately not carried, and a restored
run starts them afresh:

- **The software TLB.** The per-page fast-path fill (the SoA arrays) is
  rebuilt from the guest's tables on the first access to each page. A
  guest that changed a page table entry without flushing sees the new entry
  after a restore where a continued run would still see the old one. The
  68030 PMMU's block-descriptor cache (its ATC model), its instruction-cache
  hold and its last user CRP are in the CPU's block, so the windows where
  guests depend on ATC residency (the A/UX 3.0.1 boot) or on the hold (the
  V8-family ROMs) survive a checkpoint.
- **The sub-cycle remainder** of the scheduler's cycle accounting
  (`cycle_frac_x256`) is reset on restore: at most one cycle of drift, and
  none at an integer cycles-per-instruction.

### 3.6 Media

A medium is a child of its bay, with parameters: the bay's `image` object
(`image_class.h`), whose description entry `<bay>.image` holds the
medium's **parameters** (`image_medium_t`, `image.h`, as
`image_medium_value` writes them): its source (the base's source key, and
the path it was opened from as a hint; none for a medium with no base),
whether its delta holds the whole disk (`whole`, below), kind, whether it is writable, its **geometry** (sectors, tag bytes, whether
the base holds whole tagged blocks), the **wrapper's parameters** the attach
found (`image_wrap_params_t`), its delta instance, the delta's commit
generation and the capture CRC.

- **A bay exists because the description configures it**, whether or not a
  medium is in it; its medium is its `image` child, there exactly while it
  holds one. A bay's `insert` opens the medium and takes it, and the image
  object follows (`image_mounted`): its entry is added and the engine
  builds the object (`machine_build_child`), adopting the image the bay
  opened rather than opening it twice. Every eject -- a bay's `eject`, and
  the guest's own eject commands -- ends in `ejected_release`, which takes
  the object and its entry away (`image_unmounted`,
  `machine_destroy_child`). So `machine.config` and every checkpoint
  describe the media in the bays as they are.
- **A restore builds each medium in the build itself**, from its entry: the
  restore's checkpoint is `machine_build`'s argument (`NULL` for a boot),
  which the image object's construct -- the one construct that reads it --
  asks for (`machine_build_restore`), opens the medium from
  (`media_restore_image`) and hands to its bay silently (the bay's `hold`),
  before any block loads, so a bay holds an image when its block loads
  exactly when it held one at the save.
- **A bus's run-time `attach_hd` / `attach_cdrom`** adds the bay to the
  description (`system_storage_add_bay`: its entry at its canonical path),
  and the medium it attaches is the bay's `image` child as above. The bays
  themselves are their controller's entries (`device[n]` of a SCSI bus,
  `drive[n]` of a floppy controller), objects for as long as the
  controller is: a bay's state (a target's device record, a drive's
  mechanism) is its controller's block, which the guest addresses by unit,
  so a run-time bay is the controller's entry declared from its description
  entry, not a separately built object.

A writable attached image's storage is the block of its image object
(`image_class.c`): `image_checkpoint_storage` on save,
`storage_restore_from_checkpoint` on load. A read-only one has no block
(`object_life_t.has_block`): a quick checkpoint names its base, and a
consolidated one carries its disk once, as the file `medium.<id>`, however
many bays hold it. An empty bay has no block either.

A volume attached through the wrapper is wrapped again from the recorded
parameters, without reading the disk (`image_wrap_apply`; see
[bare-volume-wrapper.md](storage/bare-volume-wrapper.md)). How the image is
built:

- **Quick:** the base the key names (the same source, the same geometry) and
  the same delta and journal (`instance`), rolled back to the
  recorded commit generation; a medium with no base is a
  blank of its geometry over the same delta. A read-only one is its base.
- **Consolidated:** a fresh instance in the machine directory, over the base
  when it is still the same source and geometry, else over **no base at
  all** -- a blank of the recorded geometry, which keeps the path as its
  name. A writable one is filled from its block, a read-only one rebuilt
  without its base from its `medium.<id>` file; one over its base reads the
  base. So a consolidated checkpoint restores with every image file gone.

#### 3.6.1 Ejected media

A writable disk ejected with writes in its delta is closed cleanly and
listed in the description's root `ejected` list, as its parameters
(`ejected_release`, `media.h`). A bay's insert (`media_insert_open`)
consults the list: a writable insert of the same source as the same kind
continues the newest such disk from its state, in any bay that takes the
kind, and drops the entry. `machine.ejected` lists them and
`machine.export_ejected` writes one out.

A writable disk ejected with nothing in its delta leaves no entry, but its
instance files (`<id>.delta`, `<id>.journal`) stay: a quick checkpoint saved
while it was attached names that instance, and its restore needs both. They
hold metadata only, and go with the machine directory
(`clear_checkpoint_files`).

A disk a consolidated restore rebuilt without its base (the base file is
gone, or is no longer those bytes) has every block in its delta, and its
medium says so: `whole` (`image_medium_t.whole`).  It keeps its source key,
so a later insert of the base, should it come back, continues it like any
other ejected disk; `image_medium_open` opens a whole disk from its delta
alone and never asks for the base, and a quick restore's probe checks its
delta but not the base.  This holds for an attached medium as for an
ejected one: an attached disk rebuilt that way and ejected later is listed
with its key.

A quick save reopens each entry's delta, commits it, closes it cleanly and
records the new generation in the entry; its restore rolls the delta back to
that commit (refusing another generation) and closes it cleanly again. A
consolidated save carries each entry's disk as the file `ejected.<i>` and
commits nothing; its restore builds each afresh (over its base, or over none
from its geometry), fills it from the file, closes it cleanly and records the
new instance in the entry. Either way this happens after the destroy and
before the build, and the entry is on the new machine's list.

An ejected disk's file is free: it can be deleted, renamed or replaced. So
a floppy is made `whole` at its eject (every block copied into its delta,
at most 1.4 MB): saves, restores and `machine.export_ejected` need its file
no more. Its entry carries `base_crc`, a fingerprint of the file's bytes
taken at the insert, because a key is a path and a size (in the browser no
time) and another disk can have the same one (a hard disk's samples the
file: its first 256 KB, where a volume keeps its dates, and 64 blocks up to
its end): a quick restore refuses an attached disk whose file has other
bytes, and an insert continues the entry only when the bytes match too, as an ordinary disk over its file; a
different disk opens as it is and the entry stays listed. `files.mv` gives
the entry its file's new path (`ejected_moved`).

Some entries still need their file: a floppy with a bit-level capture
(MOOF), whose unwritten tracks are read from it, one whose file did not
read at the eject, and a hard disk. Once that file is gone (nothing at its
path, or another source key) a save, quick or consolidated, drops the entry
from the list, and a quick restore does the same with the description it
reads, whose probe does not refuse it. Its delta stays in the machine
directory. An attached disk whose file is gone still fails the probe.

### 3.7 The browser: OPFS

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
  a tab holds the Web Lock `gs-machine:<machine_id>-<created>` for as long
  as it runs under that identity (`claimMachine`). A second tab of the
  browser finds the lock taken and runs under an identity of its own, kept
  in `sessionStorage` (so its reload resumes its own machine), and says so;
  it is never offered, and cannot clear, another tab's autosave, and the
  Checkpoints panel refuses to load or delete an autosave whose lock
  another tab holds;
  `<created>` is a compact UTC timestamp, never parsed. The page calls
  `machine.register(id, created)` once at startup, before any image is
  opened (`system_register_machine` -> `checkpoint_machine_set`); the
  identity cannot change within a process.
- Writable images keep their delta and journal in the machine directory
  (`image_delta_dir`); base images under `/opfs/images/` are never written.
  The web app copies an uploaded or fetched image under `/opfs/images/`
  before attaching it, so the path a quick checkpoint records persists. An
  image attached from a volatile path (`/tmp/...`) keeps its delta in the
  image layer's scratch root and does not survive a reload.

**Quick save** (`system_quick_checkpoint`): the autosave when the machine stops by request (a pause, its own power-off) and every 15 s
of host (wall-clock) time while running, whatever speed the guest runs at,
counted from when a machine attaches, and when the tab is hidden
(`em_main.c`, rate-limited to one per
750 ms, skipped while the machine is stopped before its first
instruction), and
`checkpoint.snapshot`. The state is serialised on the emulator thread into
the buffer; the I/O worker writes it to `state.checkpoint.tmp` in 1 MB
chunks, synced every 4 MB and at the end, and renames it over
`state.checkpoint`, so the file is always complete or absent, after a power
cut too. On the emulator thread each written disk costs two syncs, of what
the guest wrote to it and of its commit record; an unwritten one costs none.
Completion is the `checkpoint_saved` event, failure
`checkpoint_failed` (the page toasts once per run of failures and the CP
light stays red, its tooltip saying why, until a save works). While a
publish is in flight the buffer is the worker's: an autosave that comes due
is skipped and counted.
A machine with more RAM than `CHECKPOINT_LARGE_RAM_BYTES` starts with its
autosave off (each would copy and write all its memory every 15 s):
`checkpoint.auto` reads false for it until it is set true, which turns
the autosave on for that machine until the next one attaches. The page
hears the state as `checkpoint_auto` (`on`, `large_ram`, `limit_mb`,
`attached`), says it once when such a machine starts, and the CP light's
tooltip keeps saying it. Its on-demand saves (`checkpoint.snapshot`,
Create Checkpoint, Save State) work as for any machine.
`checkpoint.snapshot` waits for a publish in flight, saves and waits for its
own, and answers false when that publish failed; `checkpoint.load`,
`checkpoint.clear`, `files.rm` and `files.mv` wait for a publish in flight
first. Without the worker (`--io=sync`, the unit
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
then `files.download`. After a checkpoint is loaded from a file (Open
Checkpoint, a drop, the panel's Load), the page stores the ROM it carried
when the ROM store has no file of its content id (`storeCarriedRom`,
`bus/upload.ts`: `machine.rom.save` to the scratch area, then stored like an
upload); card ROMs are not stored, as every checkpoint carries them. The
machine directory's `manifest.json` is written at every install, a restore
included, so the panel names the model of a machine opened from a file. The panel also lists a checkpoint file saved
straight into `/opfs/checkpoints/` (a file that starts with the
signature), as a self-contained row named after the file; an autosave
row's name and date are its `state.checkpoint`'s last write.

### 3.8 Headless

There is no machine identity. `--checkpoint-dir=<dir>` makes `<dir>` the
machine directory (`checkpoint_machine_set_dir`): writable deltas and
`state.checkpoint` go there, and `checkpoint.snapshot`, `checkpoint.probe`,
`checkpoint.clear` and a path-less `checkpoint.load` work as in the browser.
Without it no machine directory is set: a quick checkpoint (and so
`checkpoint.snapshot`) writes nothing, and deltas go to the image layer's
scratch root (`GS_STORAGE_CACHE`, else `/tmp/gs-image-scratch/`).
`checkpoint.save(path)` and `checkpoint.load(path)` work either way. There
is no autosave: `checkpoint.auto` reads false and refuses a set.

## 4. Object-model / shell surface

The root `checkpoint` object:

| Member | Meaning |
|---|---|
| `save(path)` | write a consolidated checkpoint |
| `load([path])` | validate, then replace the running machine with the saved one; with no path, the machine directory's quick checkpoint |
| `snapshot()` | take a quick checkpoint into the machine directory |
| `probe()` | whether the machine directory holds a valid quick checkpoint |
| `clear()` | clear the machine directory |
| `auto` | the background quick checkpoint (the browser; headless reads false and refuses a set) |
| `was_running` | whether the loaded machine was running when it was saved |
| `build` | the id of this build, which the checkpoints it writes carry |

## 5. Checkpointing

The subsystem has no block of its own: it is the walk that saves and loads
every other object's block (§3.3). Its settings (`auto`, the machine
directory) are host state.

## 6. Testing

- `tests/unit/suites/checkpoint`, `checkpoint_blocks` and
  `checkpoint_manifest` cover the file format, the bounded readers, the
  block walk and the manifest.
- The `checkpoint-*` integration rows cover the behaviours of §3: the
  description's facts, the validation of blocks before anything is built,
  failed restores leaving the running machine alone, portable and carried
  ROMs, card ROMs, media parameters and wrapped volumes, floppies, large
  RAM, logpoints and the network; every machine suite takes a checkpoint
  round trip.

## 7. Known debts

- **A quick checkpoint stalls the emulator thread** for a time that grows
  with RAM: the whole state is written on the emulator thread at each
  background checkpoint. Dirty-page tracking, and writing the background
  checkpoint on a separate thread, are granny-smith issue #548.

## 8. See also

- [object-model.md](object/object-model.md): the build engine and the objects whose blocks a checkpoint holds.
- [storage.md](storage/storage.md): quick and consolidated storage snapshots.
- [image_kind.md](storage/image_kind.md): a bay's medium in the description.
- [web.md](../../guide/web.md): the browser's machine directory and autosave.
