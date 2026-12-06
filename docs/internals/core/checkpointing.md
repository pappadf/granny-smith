
# Checkpointing

## Overview

Checkpointing allows the emulator to save its entire state to persistent storage and later restore it, ensuring seamless continuity across sessions or devices. Each subsystem that maintains state requiring preservation must implement a `<subsystem>_checkpoint(...)` function to serialize its internal state to a binary stream. Restoration is handled by the corresponding `<subsystem>_init(...)` function, which deserializes state from the stream. The "system" subsystem orchestrates the overall checkpointing process, coordinating all subsystems.

There are two main types of checkpoints:

- **Quick checkpoint:** Automatically triggered by the emulator at regular intervals or in response to events (such as a browser tab becoming hidden). Quick checkpoints are optimized for speed and may skip serializing state already present in persistent storage (e.g., disk image blocks in the delta file), relying on OPFS auto-persistence. This enables fast, frequent state saves without redundant data.

- **Consolidated checkpoint:** Explicitly created by the user to export the complete machine state into a single file or stream. In this mode, *all* emulator state—including data normally left in persistent storage—is fully serialized. Consolidated checkpoints are slower to create but provide a complete, portable snapshot suitable for backup, transfer, or archival.

Supporting both checkpoint types balances performance and reliability, enabling robust state persistence for both automated recovery and user-driven export.


## Background Checkpoints

Background checkpoints (quick checkpoints saved automatically) are serialised into a buffer on the emulator thread and written to OPFS-backed storage by the I/O worker (the save flow below). With OPFS + pthreads, every `fclose()` is immediately durable — no async sync step or marker protocol is needed. Each machine owns a directory under `/opfs/checkpoints/`; the quick-checkpoint slot, the writable image deltas, and the manifest all live together under that directory and are treated as one atomic unit.

### Per-Machine Directory

```
/opfs/checkpoints/<machine_id>-<created>/
  state.checkpoint        ← machine state (CPU, RAM, peripherals, per-image bitmap + cluster table)
  state.checkpoint.tmp    (briefly, during a checkpoint write)
  <id>.delta              ← writable image delta (one pair per writable image)
  <id>.journal
  manifest.json           ← informational: build id, machine model, mounted images
```

- `<machine_id>` is a 16-hex-char opaque token (8 random bytes) held in `localStorage` under `gs.checkpoint.machine`. Generated on first boot, rotated only on explicit "new machine" actions.
- `<created>` is a UTC timestamp in compact ISO 8601 (`YYYYMMDDTHHMMSSZ`) — purely for human legibility in `ls /opfs/checkpoints/`. Code never parses it.
- `<id>` (per-image instance id) is also 16 hex chars, minted by the image layer in `image_create`. Each writable image gets a fresh one — reusing the same base image for an unrelated machine no longer replays stale deltas.

Checkpoints the user creates (the Checkpoints panel's **Create Checkpoint**) are consolidated checkpoints in a directory each under `/opfs/checkpoints/saved/<machine_id>-<now>/` — `state.checkpoint` (written by `checkpoint.save`) and a `manifest.json` copied from the machine's own with a `label` and `"saved": true`. A subdirectory, because the startup sweep (`checkpoint_machine_sweep_others`) removes every `<16 hex>-<stamp>` directory in `/opfs/checkpoints/` but the running machine's own; it leaves other names alone. The panel lists both roots (`app/web2/src/bus/opfs.ts` `scanCheckpoints`).

The C side is told about the active machine via `machine.register(<id>, <created>)`, which the frontend (`app/web2/src/bus/emulator.ts`, from the identity minted in `app/web2/src/lib/machineId.ts`) issues exactly once on startup before any image is opened. The handler routes through `system_register_machine`, which calls `checkpoint_machine_set`.

`checkpoint_machine_set` is called **at most once per process lifetime**. Rotation is a JS-driven page reload; the C side does not support changing machine identity in-place.

### Checkpoint Save Flow

1. **Serialise** on the emulator thread into the quick buffer (one contiguous copy of RAM, the VRAM blocks, the device state, the disk bitmaps), with the index appended and the header laid down at the front at `checkpoint_close`.
2. **Publish** on the I/O worker (`src/core/io/io_worker.h`): write the buffer to `<machine_dir>/state.checkpoint.tmp` in 1 MB chunks (yielding between them so the guest's own disk reads are not queued behind one long write on the filesystem's proxy thread), `fclose` (OPFS auto-persists), then **atomic rename** to `<machine_dir>/state.checkpoint`. The rename is the swap; readers always see a complete file. The emulator thread never waits for it: the tick that serialised goes on with the next frame, and the completion arrives at a later drain as the `checkpoint_saved` event.
3. **One buffer.** While a publish is in flight the buffer is the worker's; an auto-save that comes due meanwhile is skipped and counted (the 750 ms rate limit already says "not yet"). `checkpoint.snapshot` waits for a publish in flight, saves, and waits for its own — a snapshot promises a complete file when it returns. `checkpoint.load`, `checkpoint.clear`, `files.rm` and `files.mv` wait for a publish in flight before touching the directory, so the rename never lands under them. A build without the worker (`--io=sync`, the unit suites) runs the same write inline.

There is no sequence-numbered file scheme any more. A monotonic `generation` counter inside the checkpoint header replaces it for diagnostics; on disk there is only one file.

### Checkpoint Load Flow (on page load)

1. **Compute** the path: `<machine_dir>/state.checkpoint`.
2. **Validate build ID** to reject checkpoints written by an incompatible build.
3. **Offer** the checkpoint to the user (continue or start fresh).

No marker files are needed: OPFS writes are durable the moment the file is closed, and the `tmp`+rename pattern guarantees that `state.checkpoint` is either complete or absent.

### Headless Variant

The headless target has no `localStorage` and no machine-id concept. Pass `--checkpoint-dir=<path>` to point the machine layer at an explicit directory; deltas land there alongside `state.checkpoint`. Tests typically use a per-test temp directory. With no flag, the machine directory stays unset and `image_create` places deltas in its scratch root (`GS_STORAGE_CACHE`, else `/tmp/gs-image-ro/`) — never next to the base image, so shared media such as `tests/data` stay clean. A quick checkpoint taken that way records a `/tmp` instance path and restores only while `/tmp` survives; pass `--checkpoint-dir` for checkpoints meant to last.


## Checkpointing Design

- **Opaque handle:**
  - `checkpoint_t` is an opaque pointer to a checkpoint handle. Its internals are defined in `checkpoint.c`.

- **Stream helpers:**
  - `system_read_checkpoint_data(checkpoint, data, size)` and `system_write_checkpoint_data(checkpoint, data, size)` are macros that wrap typed I/O with a header containing the size and the block's tag for validation; the reader's own file and line name a failing read in the diagnostic.

- **Subsystem serialization:**
  - Each subsystem that persists state provides a `<subsystem>_checkpoint(self, cp)` function. The typical pattern is to write the contiguous POD (plain old data) region in one block, then serialize dynamic buffers separately.

- **API declaration:**
  - Each subsystem declares its checkpoint function in its own header, alongside `*_init` and `delete_*`. The central `system.h` does not list all subsystem checkpoint prototypes; consumers include the relevant subsystem headers as needed.

- **Save/Load commands:**
  - `machine.register(<id>, <created>)`: Activates the per-machine directory `<machine_id>-<created>` under `/opfs/checkpoints/`. **Must be the first checkpoint operation in the process** (called once by the web2 bus at startup, before any image is opened); subsequent calls in the same process are rejected.
  - `checkpoint.save(path)`: Iterates all subsystems and writes a consolidated machine snapshot to the specified file. A consolidated checkpoint is self-contained: every file and every disk is embedded in full (a checkpoint that references its disks is a quick one, `checkpoint.snapshot`). Consolidated checkpoints are self-contained and live wherever the user chooses — they do **not** go under `/opfs/checkpoints/<machine_id>-...`, which is reserved for the single quick-checkpoint slot.
  - `checkpoint.probe()`: Returns true if a valid `state.checkpoint` exists in the current machine directory.
  - `checkpoint.load([path])`: Rebuilds the machine from the named checkpoint file, or auto-loads the latest valid checkpoint for the active machine when the path is omitted. Constructs a new `config_t` via the active machine profile, restoring each subsystem from the stream (the new machine is constructed before the old one is destroyed). The debug object is part of the machine, so the previous machine's breakpoints and logpoints do not survive a load; add them again afterwards. Memory logpoints added after a load fire as they did before it (#172).
  - `checkpoint.clear`: Deletes `state.checkpoint` (and any leftover `*.tmp`) inside the current machine directory, together with the image deltas and journals there that no open image holds — the discarded state's deltas can never be reached again, and would otherwise accumulate one per session; the directory itself is left in place.

- **File format & signature:**
  - One format (`GSCHKPT4`) for both kinds:

    ```
    header        signature, build id, kind, and the offset and size of each section
    description   the machine's description: what to build
    files         files the checkpoint carries, by content id (the ROM)
    blocks        the parts' blocks, each part one contiguous run
    index         one entry per part: name (64 bytes), offset, size, flags
    ```

    The header is `GSCHKPT4` (8 bytes), the build id (20), the kind (1 byte: 0 quick, 1 consolidated) and three reserved bytes, five little-endian u64 (description offset and size, files offset and size, index offset), the index entry count (u32) and four reserved bytes.  The index is the file's tail, written last, so both writers stream; the header is laid down (quick) or rewritten over its placeholder (consolidated) at close.  A reader checks, before any part is read, that the sections are in order and inside the file, that the index exactly fills the file's tail, and that every part lies in the blocks section, has a terminated name, no unknown flag, and a name no other part has.
  - Every record in a part is `size u64, tag u32, encoding u8` and a payload, so a part can be walked without knowing what wrote it: encoding 0 is the bytes raw, 1 is RLE (`compressed size u64` and the codec library's GSRLE chunks).
  - A file in the files section is `id length u32, id, size u64, bytes`, found by its content id (`checkpoint_write_embedded` / `checkpoint_read_embedded`); the description is one blob (`checkpoint_write_description` / `checkpoint_read_description`).  Both are written before the first part.
  - **Quick and consolidated are two settings of one format.**  A consolidated checkpoint carries the ROM and RLE-encodes data blocks of 64 bytes or more; a quick one names a ROM under `/opfs/` (it persists) rather than carrying it, and writes every block raw (the payload is mostly uncompressible RAM).
  - A quick checkpoint is accumulated into a pre-allocated memory buffer behind a header-sized gap; at close the index is appended, the header filled in, and the whole buffer is one file the I/O worker writes and publishes.  The buffer starts at 8 MB and is kept between saves; it doubles while small, and past 64 MB grows to what is needed plus a sixteenth, so a 768 MB machine's buffer is about 860 MB rather than the 1.6 GB doubling asked for.  A restore (`checkpoint_open_read`) frees a grown buffer first, since the restored machine's memory is about to be allocated.
  - A consolidated checkpoint is written as `<path>.tmp` and renamed over `<path>` when `checkpoint_close` finds no error (the partial file is removed otherwise), so a failed save never destroys the checkpoint it would have replaced.  A large block is RLE-encoded 4 MB of raw data at a time (no RLE chunk crosses a piece, so the pieces concatenate into one stream), and the busy heartbeat is bumped between pieces.
  - **Both kinds are read by streaming from the file**, through a 1 MB stdio buffer (a disk is one record per block, and with stdio's default ~1 KB buffer every couple of records was a filesystem call: a synchronous OPFS access-handle round trip in the browser).  A part's blocks are read straight into place, RLE decoded straight from the file into the destination, so neither kind costs a second RAM-sized buffer on the 2 GB wasm heap.
  - The 8-byte signature is the magic `GSCHKPT` and one ASCII version digit, and a new format is a new digit (the web app recognises a checkpoint by the magic and a known digit).  A file with an earlier digit is a checkpoint another build wrote.
  - `checkpoint_check_build_id` tells a checkpoint saved by another build (`CHECKPOINT_BUILD_MISMATCH`) from a file that cannot be read or is not a checkpoint (`CHECKPOINT_BUILD_UNREADABLE`).
  - The `checkpoint` object (methods and attributes) lives in `checkpoint_class.c`; `checkpoint.c` is the file format and I/O only.


## Image Persistence for Quick Checkpoints

Quick checkpoints assume that disk image base files and their delta/journal pairs exist in persistent storage at restore time. In the browser that is arranged by the web app, not the core: an uploaded or URL-fetched image is copied into `/opfs/images/<category>/` (`app/web2/src/bus/upload.ts::persist`) *before* it is attached, so the path the machine opens — and a checkpoint records — is already on OPFS. The core opens the path it is given and does not copy media anywhere.

`/opfs/images/` is **strictly read-only base content**. The writable side — delta and journal — is rooted under the per-machine checkpoint directory (`/opfs/checkpoints/<machine_id>-<created>/<id>.delta` and `<id>.journal`), not next to the base. This is the key bug fix from the storage-isolation rewrite: reusing the same base image for an unrelated machine no longer replays stale deltas, because every `image_create` mints a fresh random instance id (see `docs/internals/core/storage/image.md`).

### How It Works

`fd insert` / `hd attach` open the image at the given path via `image_open_kind` (`image_kind.h`), whose fresh writable instance goes to `image_delta_dir(base)`. `image_delta_dir` returns `checkpoint_machine_dir()` for OPFS-backed bases, so the delta and journal are created under `/opfs/checkpoints/<machine_id>-<created>/`. Quick checkpoints record the per-image `instance_path` so a future restore can reopen the same files via `image_open(base, instance_path)`.

A volatile path (`/tmp/…`) attached from the shell or API stays volatile: the image, its delta and the checkpoint's reference to it are gone after a reload. Copy it under `/opfs/` first to keep it.

Until 2026-09 the core copied every non-OPFS image to a flat, hash-named `/opfs/images/<8-hex>.img` before opening it (`image_persist_volatile`). That code is gone. Files it wrote are left in place: a checkpoint manifest records its base by path, so an old checkpoint still reopens its image.

### Filesystem Layout

```
/                              Memory (default WasmFS root)
├── opfs/                                       Single OPFS mount (persistent)
│   ├── images/                                 Read-only base images
│   │   ├── rom/                                ROM images (named by content id)
│   │   ├── vrom/                               Video ROM images
│   │   ├── fd/                                 Floppy images (400K / 800K / 1.4MB)
│   │   ├── hd/                                 SCSI hard disk images
│   │   └── cd/                                 CD-ROM images
│   ├── checkpoints/                            Per-machine state lives here
│   │   └── <machine_id>-<created>/             One directory per machine
│   │       ├── state.checkpoint                Quick checkpoint (atomic via tmp+rename)
│   │       ├── state.checkpoint.tmp            (briefly, during a write)
│   │       ├── <id>.delta                      Writable image delta (per image)
│   │       ├── <id>.journal                    Writable image preimage journal
│   │       └── manifest.json                   Build/setup metadata (informational)
│   ├── upload/
│   └── (user can create anything here)
└── tmp/                                        Memory mount (volatile)
    ├── gs-image-ro/                            Scratch deltas for read-only mounts
    ├── upload/                                 File upload staging
    └── extract/                                Archive extraction
```

A single OPFS mount at `/opfs` is created in C `main()`. Subdirectories inside `/opfs/images` are created via `mkdir()` on the worker thread; the `<machine_id>-<created>` directory is created lazily by `checkpoint_machine_set()`.

Read-only image opens (`image_open_readonly`, a CD, a write-protected floppy) are write-protected and create no delta: their throwaway pair under `/tmp/gs-image-ro/<random>.{delta,journal}` is made only if a consolidated restore over a missing base writes to it, and is deleted on `image_close`. They never touch `/opfs/images/`.

Which image a drive holds is saved as its **position** in the images part (`checkpoint_write_image_ref`): the images part is saved before any drive refers to it and stamps each image with its position as it goes, and a drive's restore resolves the position in the restored list (`checkpoint_read_image_ref`). A position rather than the file name, because a blank image has none and two drives may hold images of the same file. Every drive's image — the Lisa's ProFile included — is in that list; the ProFile no longer saves its own.


### Details and Best Practices

- **Goals:**
  - Minimize the number of read/write calls for performance (ideally one contiguous write for the plain-data portion of a subsystem).
  - Preserve robustness and debuggability with size validation and source location tagging.

- **Macros and debug metadata:**
  - `system_write_checkpoint_data(cp, data, size)` and `system_read_checkpoint_data(cp, data, size)` are macros that expand to `system_*_checkpoint_data_loc` and automatically capture `__FILE__` and `__LINE__`.
  - The written stream stores a size, the block's tag and its encoding, then the bytes. On read, a mismatch is reported with the reading site, the part and the block's position in it.

- **Struct layout guideline:**
  - Place POD (plain old data) fields first, pointers and non-POD fields last. This allows a single block I/O for the contiguous POD region, then serializes any pointed-to buffers separately. Use `offsetof(struct <type>, first_pointer_field)` to bound the POD region when helpful.
  - Restated for device authors, alongside the scheduler-lifetime and assert rules, in [`../../guide/STYLE_GUIDE.md`](../../guide/STYLE_GUIDE.md) § "Device module conventions".
  - **Layout changes are free.** There is no version field and a build-ID mismatch is rejected outright (`checkpoint.c`; the ID is `__DATE__ " " __TIME__`, force-recompiled every build), so a checkpoint can only ever be restored by the exact binary that wrote it. There is no old format to support. A device's save and its restore must change **together, in the same commit**.

- **The checkpoint is the machine's parts, each the block of one object, found by its path** (`src/core/machine_parts.h`):
  - The parts list is the design, not a stand-in for an object-tree walk.  A checkpoint has to be read back while the machine is being built, before any object tree exists; the object tree is a view of a finished machine.  So every object whose state a checkpoint carries is a *part*, named where it is built.
  - **Objects the build engine makes are parts by their class** (`src/machines/runtime/machine_build.h`): an object whose class has `save` and `load` (`object_life_t`) is registered, keyed by its path, as soon as its construct returns, and the media are the build's first part (`machine_part_images`, which a family need not call).  The engine's `machine_describe` lists every object a build of a description makes, without making any, so `machine_validate` checks a checkpoint against that list before the running machine is destroyed; a debug build checks after every build that the list is exactly what was built (the consistency pass).
  - A part is an object built without the checkpoint and registered with the two sides of its state: `machine_part_obj(cfg, cp, name, save, load, obj)` right after its constructor (`machine_part_device` adds the object's power-on step, run only on a fresh machine -- a line driven to its idle level, a first periodic event).  On a restore nothing is read while the machine is built: once the build is done, `machine_parts_load` opens each part in turn, in the order they were registered, and its `load` reads the block over the object as built.  A load changes no other object's state and nothing runs after the loads: a load reads its own block, may mark stale a cache derived from what it read (resolved pages, the TLB, a display descriptor), and drives no line, calls no receiver and normalises nothing.  A receiver that acts on a level keeps its own copy in its own block (a board latches the VIA port levels it acts on), an aggregator saves its inputs, pointers are set once in `connect`, and a debug-build consistency pass (`src/core/consistency.h`) asserts after every load and power-on that each watched line's level equals its receiver's copy and that the registered invariants (an interrupt controller against the CPU's input, a 53C825A's flags against the queue) hold.  Construction data is never a block: what a machine is built with is its description (below), so nothing is read while it is built.  A part's key is the canonical path of the object whose block it is: `machine_part_object` and `machine_part_node` take the node, `machine_part_keyed` a function that computes the path when the part is saved or loaded (a slot's card, whose node joins the tree when the machine is installed), and `machine_part_blocks` registers a set of objects that changes while the machine runs (its media), which writes and opens one block per object itself.  Periodic events are armed by their constructors unconditionally: the event queue is the scheduler's block (`machine.scheduler`), and loading it replaces whatever the build armed.  So no load may post or cancel an event -- it would land in, or be lost from, the queue the scheduler loads; `system_create` freezes the queue around the loads (`scheduler_freeze_queue`), and a post or cancel then is an assertion (a log line in a release build).  On a save each part is written under its **name in the file's index** (`checkpoint_part_begin`); on a restore `machine_part_begin` finds the part by name (`checkpoint_part_open`) and limits the constructor's reads to it, and `machine_part` checks the part was read to its end (`checkpoint_part_end`).  So the order a machine is built in need not be the order it was saved in, and no constructor ever reads another part's bytes: a part the file does not have fails the restore, naming it, as does a part read short or past its end, and a part in the file that the build never opened (`checkpoint_unread_part`, checked by `system_checkpoint_load`).  The shared part-save functions (`part_save_scc`, `part_save_via`, ...) and the image-list and IRQ parts, are in `src/machines/runtime/machine_checkpoint.h`; a family's own blocks use family-local ones.
  - `system_checkpoint(file, kind)` walks the list (`machine_parts_save`), each part under its name.  There is no per-machine save function.
- **A load validates, then destroys, then builds** (`system_checkpoint_load`): before the running machine is touched it checks the header, build id and index (`checkpoint_open_read`), the description and the ROM it names (`read_description`), the framing of every record in every part (`checkpoint_validate_records`), a block for every object the description builds that saves one, each one its class's `check` accepts (`machine_validate`: the build engine's dry run, below), and every image the checkpoint names (`mac_checkpoint_probe_images`: a quick checkpoint's base must open read-only and be the same source, and each reused delta's files must exist).  A request that fails there leaves the running machine untouched.  Only then is the replace announced (`machine_replacing`) and the running machine destroyed (`system_replace_begin`) -- so its disks' deltas are closed before the restore reopens them -- and the saved one built and installed.  A failure after the destroy (the host out of memory, a file gone between the probe and the open) leaves no machine (`machine_shut_down`); the disks are then at the checkpoint's state, and the load can be retried.  The media are listed in the description (below), so the probe reads them without the disks.
- **The description says what the machine is** (`machine_description_t`, `src/core/machine_build_opts.h`): the model, the RAM size, the floppy drive count, the scalar options, the storage configuration as it is at the save, the built-in video port's monitor sense, monitor and whether it is the connected display, the expansion slots as they were seated, the media, and the ROM by content -- its size, a CRC-64 of its bytes, its checksum id, and the file(s) it was booted from as a hint.  It is the build options as the build resolved them, kept in `cfg->description` when the build options are cleared; the storage and the ROM's content are filled in at each save.  A restore (`system_checkpoint_load`) reads it before anything exists, checks it as a boot checks a document (a model this build has, a RAM size and floppy count the model offers, counts in range, the model's ROM size), and builds from it: `system_create(profile, opts, checkpoint)` runs the family's `init(cfg, checkpoint)` exactly as a boot does, and then each part is loaded over the machine as built.  So no fact of the machine is rebuilt from a default the boot did not use.
  - **The ROM is saved from memory, never re-read from its file.**  The bytes the machine ran are carried in the files section under `rom-<size>-<crc64>` -- always in a consolidated checkpoint, and in a quick one unless the file it was booted from is under `/opfs/`.  A restore takes the carried bytes, else reads the hint and accepts it only when its size and CRC-64 match; otherwise the restore is refused, naming the ROM.  A ROM booted from inside an archive, replaced or deleted since, restores as the ROM that ran.
  - **The slots.**  The description carries every declared slot's definite seat as the bus seated it (card, monitor, ROM choice, mode, options, or empty: `card_slots_seats`), and each seated card's ROM by content (size and CRC-64, and the file it came from); the ROM's bytes are always carried in the files section, under their content id, since the offers a boot found them among are the host's.  A restore's buses take the seats as they stand (`build_opts.slots_definite`) and each card its ROM from them (`build_opts.slot_rom`), never from a catalog lookup, so a checkpoint restores with the ROM file gone or another revision offered.  A card's state (for a PCI device, its config header first) is the block of its node, `<slot holder>.slot[N].card`.  The board's PCI chips (Grackle, Heathrow, Grand Central, each Bandit) carry their config header in their own node's block.  A device's decode is a function of its header, so a loaded header is all a restore of it takes.
  - The built-in video's monitor strap is the description's built-in sense (DAFB, Ariel); Control's is the PCI table's entry for its slot.  Nothing else describes the machine.
  - **The media** are the description's media section, before its fixed part (`checkpoint_images.h`): each attached image's parameters (its base, kind, size, delta instance, source key, capture fingerprint) and the path of the object whose block its storage is -- its bay's image node (`machine.floppy.drive[0].image`, a SCSI device's), or its `files.images` entry for one in no bay -- then the ejected media.  An ejected medium's storage is no object's block, so it is a file of the checkpoint's own, `ejected.<i>`, written as a stream of blocks (`checkpoint_embedded_begin`).
  - The event queue is the scheduler's block.  Every event type a device can schedule is registered when the device is built, and the machine is built before any block loads, so the queue binds whatever was pending at the save.
  - **Everything read from a checkpoint is validated before it is used**, as `machine.boot` validates the same inputs: a slot table entry names a slot of this model, a card in the catalog that fits that slot (`nubus_slot_entry_check`, `pci_slot_entry_check`), a ROM block no larger than the chip it fills; counts are bounded (`checkpoint_read_count`), and so are strings, blobs and sparse buffers (`checkpoint_read_string`, `checkpoint_read_blob`, `checkpoint_read_sparse`, and `checkpoint_read_image_ref` for the image a drive held), so an on-disk length never drives an allocation or a loop; the scheduler's remainders fit the machine's clock and CPI.  A bad entry fails the load.

- **Cross-subsystem state:**
  - If a command or state spans multiple subsystems (e.g., floppy + image paths), keep the serialization logic in `system.c` or at an appropriate orchestration layer to avoid tight coupling inside a device subsystem.

- Disk images and storage backends
  - `image_checkpoint` writes the on-disk filename, a flags byte (`IMAGE_CKPT_WRITABLE`, and `IMAGE_CKPT_WRAPPED` for a bare volume attached through the wrapper — the restore re-wraps it; see `docs/internals/core/storage/bare-volume-wrapper.md`), the kind byte (what the drive presents it as: the restore reopens it as the same), the storage's raw size (`raw_size`, without any wrapper prefix), the per-image `instance_path` stem, and then delegates to `storage_checkpoint`. The `instance_path` field is what lets a future restore reopen the same delta+journal pair without relying on adjacent-to-base sidecars.
  - `storage_checkpoint` inspects `checkpoint_get_kind(checkpoint)` to decide whether to write only the delta's index (quick checkpoints: the bitmap, then `cluster_blocks`, the slots in use and the cluster table of a v2 delta — snapshot version 3; see `docs/internals/core/storage/storage.md` §3, §7) or stream the entire disk (consolidated checkpoints).
  - During restore the image-restore helper (`mac_checkpoint_restore_one_image` in `src/core/storage/checkpoint_images.c`) reads `(name, writable, raw_size, instance_path)` and picks an opener based on `(writable, kind)`:
    - **Consolidated + writable** → `image_create_empty(name, raw_size)` (`image_create_empty_udif` for a `.dmg` name) recreates the base file (only when absent: looked up through the source path opener, so a base inside an archive is found), then `image_open_kind` mints a fresh writable instance in `checkpoint_machine_dir()`, as the kind the entry records; `storage_restore_from_checkpoint` populates the delta from the embedded data — only the blocks that differ from the base (zeros where the base was recreated empty), so a restore costs the size of the changes, not of the disk (`storage_load_state`).
    - **Quick + writable** → `image_open_kind` with the saved `instance` reopens the same delta+journal that were live at save time. `storage_restore_from_checkpoint` rolls the delta back to its last commit, reads the bitmap and cluster table from the checkpoint stream, and sets them as the current state. The delta's block data is already correct (OPFS auto-persisted every write).
    - **Read-only** → `image_open_readonly(name)`. Per-instance scratch under `/tmp/gs-image-ro/` is fresh.
  - Old checkpoints written before the format change become unreadable naturally through `checkpoint_validate_build_id`; no migration code exists.

- Error handling
  - `checkpoint_has_error(cp)` can be checked after a subsystem's read/write; `setup_plus_*` reports and aborts on failure.
  - Subsystems should return early on `NULL` or errored checkpoint handles.

- Compatibility considerations
  - The size and tag in each block header detect struct layout drift; if a struct changes, the reader names the reading site, the part and the block.
  - For non-breaking evolution, consider versioned payloads or write smaller sub-structures with stable layouts.
