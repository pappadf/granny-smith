# Storage

This document describes the **delta-file** storage engine that backs each emulated disk. The engine is `src/core/storage/storage.c` (`storage.h`). It is built for OPFS, where in-place seeks and writes within a single file are fast.

## 1. Responsibilities & design

* Every disk image is backed by three files: a **base** (the original image, read-only), a **delta** (all modifications), and a **journal** (one record per commit).
* The delta file contains a fixed header, two bitmaps (current and committed), two cluster tables (current and committed), and a data area of slots. The first write to any block of a 32 KB cluster gives that cluster a slot, so the delta grows with what the guest wrote, not with the highest block it wrote.
* Reads check a bitmap: bit set → read from delta, bit clear → read from base.
* Nothing a commit names is overwritten while anyone may still ask for that commit, and a commit is one checksummed record: a host that dies at any point leaves the disk at the last commit (§3.5).
* There is no consolidation, no directory scanning, and no per-block files.

## 2. Key types & files

### 2.1 The storage directory

`src/core/storage/` is layered; a file includes only from its own layer and
the ones before it, and nothing from `vfs/`, `shell/` or `mailbox/` (the
VFS builds on storage, not the other way round). A long stream reports to
a `progress_fn` (`common.h`) its caller passes, so the engine knows nothing
of I/O jobs either.

| Layer | Files |
|---|---|
| sources | `source.{c,h}`, `source_cache.c` (the chunk cache, the scratch directory) |
| containers | `format_registry.{c,h}`, `image_chunkmap.{c,h}`, `image_ndif`, `image_qcow2`, `image_udif`, `udif_writer`, `image_dc42`, `image_moof`, `resource_fork`, `gcr` |
| engine | `storage.{c,h}` (this document) |
| image | `image.{c,h}`, `image_internal.h`, `image_kind.{c,h}`, `image_wrap.{c,h}`, `gsdisk/` |
| disk layout | `image_apm.{c,h}`, `image_volume.{c,h}`, `mac_disk_layout.h` |
| media | `image_class.{c,h}`, `media.{c,h}`, `checkpoint_machine.{c,h}` (a machine's checkpoint directory and manifest) |
| surface | `storage_class.{c,h}`: the image tools under `files` (the node itself is `vfs/vfs_class.c`) |

### 2.2 API Summary

```c
status_t storage_new(const storage_config_t*, storage_t**);
status_t storage_delete(storage_t*);
status_t storage_close_clean(storage_t*);                     // §3.6
status_t storage_read_block(storage_t*, uint64_t byte_offset, void* out_block);  // block_size bytes
status_t storage_read_blocks(storage_t*, uint64_t byte_offset, void* out, size_t count);
status_t storage_write_block(storage_t*, uint64_t byte_offset, const void* in_block);
status_t storage_checkpoint(storage_t*, checkpoint_t*);
status_t storage_restore_from_checkpoint(storage_t*, checkpoint_t*);
status_t storage_apply_rollback(storage_t*);
status_t storage_clear_rollback(storage_t*);
void storage_published(storage_t*);                           // §3.5
status_t storage_rollback_to(storage_t*, uint64_t generation); // §3.5
status_t storage_save_state(storage_t*, void* ctx, storage_write_callback_t cb);
status_t storage_load_state(storage_t*, void* ctx, storage_read_callback_t cb);
storage_export_view_t *storage_export_view_begin(storage_t*); // an export's private read view
int storage_export_view_write(storage_export_view_t*, void* ctx, storage_write_callback_t cb,
                              progress_fn progress, void* progress_ctx); // told as it streams; may stop it
void storage_export_view_end(storage_export_view_t*);
storage_export_view_t *storage_read_view_begin(storage_t*);   // a browser's unlocked read view
status_t storage_view_read_blocks(storage_export_view_t*, uint64_t first, void* out, size_t count);
uint64_t storage_view_block_count(const storage_export_view_t*);
uint64_t storage_changes(const storage_t*);
```

`storage_config_t` fields:

| Field | Meaning |
| ----- | ------- |
| `base` | The original image as a read-only byte source (`source.h`), or NULL for a blank disk. A DiskCopy header, an NDIF chunk map or an archive member is a source of its own, so no offset is needed. |
| `delta_path` | Path to delta file (created if missing). |
| `journal_path` | Path to commit journal (created if missing). |
| `block_count` | Number of logical blocks. |
| `block_size` | Bytes per block: a multiple of 4 in `[512, STORAGE_MAX_BLOCK_SIZE]` (512 default, 532 for a ProFile). |
| `resume` | Reopen a delta closed cleanly (`storage_close_clean`) at its current state rather than at its last commit (§3.6). |
| `transient` | No later process opens these files (a scratch instance, deleted with its image): nothing waits for the disk. |
| `lazy` | Create the delta and journal on the first write instead of at `storage_new`, when they do not exist yet. A read-only image's scratch pair is lazy, so a probe or a mount never puts a file on disk. |

`storage_checkpoint` needs a checkpoint stream (NULL is an error); a commit without one is `storage_clear_rollback`.

**Views.** `storage_export_view_begin` snapshots the read side on the emulator thread (the held run written out, copies of the bitmap and the cluster table, a handle of its own on the delta) for an export to stream on the I/O worker. The export is of that moment, and the guest writes on: until `storage_export_view_end` the slots the export's table names are pinned, so a write to a block it reads moves the cluster, as for the last commit's (§3.4), and none of them is given out again. If the storage is deleted and its files opened again meanwhile, the stream fails rather than mix two moments. `storage_read_view_begin` takes a snapshot that pins nothing, for a browser of an attached disk (`image_live_source`, image.h): `storage_view_read_blocks` reads it on any thread while the guest keeps writing. A block in the delta reads as it is there when read; one first written since reads from the base, so the view can be a mix of two moments, which its readers tolerate. The guest may move a cluster to another slot meanwhile (§3.4), so the views follow a cluster table they share with the storage, under its lock, and hold the lock across the read: a slot is used again only after that table has left it. `storage_changes` counts every write, rollback and load, and tells the image layer when a view is out of date.

## 3. Behaviour

### 3.1 Filesystem Layout

Delta and journal files are created in the delta directory the caller
chooses — the per-machine checkpoint directory by default, else the scratch
root (`image_scratch_dir()`); never beside the disk image:

```
/opfs/images/hd/a3f7c012.img                       # Original disk image (read-only, immutable)
/opfs/checkpoints/<machine>/8f2a41c09b3d7e15.delta    # All modifications (header + bitmaps + block data)
/opfs/checkpoints/<machine>/8f2a41c09b3d7e15.journal  # Commit journal (one record per commit)
```

In the browser, the web app copies uploaded and URL-fetched images into `/opfs/images/<category>/` before attaching them, so the base image is OPFS-backed and survives a reload; the core itself opens whatever path it is given. See `docs/internals/core/checkpointing.md` for details.

### 3.2 Delta File Format

The browser charges a file's logical length against the origin's quota, holes included, so a delta that placed block N at `N × block_size` cost the size of the disk the first time the guest wrote its last sector (HFS writes its alternate MDB there when a volume is initialised). Version 2, what every new delta is, places blocks by cluster:

```
[0 .. 63]                    Header (64 bytes, little-endian)
  [0..3]   magic: "GSDL"
  [4..7]   version: uint32_t = 2
  [8..15]  block_count: uint64_t
  [16..19] block_size: uint32_t (512 default; 532 for a Lisa ProFile)
  [20..23] cluster_blocks: uint32_t (blocks per cluster; 64 = 32 KB at 512 B)
  [24..31] cluster_count: uint64_t (= ceil(block_count / cluster_blocks))
  [32..39] slots: uint64_t (slots in use when the tables were last written)
  [40..43] clean: uint32_t (earlier builds' clean-close mark; written 0)
  [44..47] log: uint32_t ("CLOG": the journal holds commit records, §3.3)
  [48..55] oldest: uint64_t (version 3: the oldest commit that may be asked for)
  [56..63] generation: uint64_t (the commit these tables are)

[64 .. +bm]                  Current bitmap (1 bit per block)
[.. +bm]                     Committed bitmap
[.. +4·C]                    Current cluster table (uint32_t per cluster: 0 = no slot, k = slot k−1)
[.. +4·C]                    Committed cluster table
[data_offset ..]             Slots (cluster_blocks × block_size bytes each), in any order
```

`data_offset` is the metadata's size rounded up to a sector. Where `bm = ceil(block_count / 8)` and `C = cluster_count`: for an 800K floppy the metadata is under 1 KB; for a 2 GB disk it is about 1.5 MB, fixed, and the data area grows by one 32 KB slot per cluster first written.

- **Read** block N: bitmap bit clear → base. Else its data is at `data_offset + ((table[N / cb] − 1) × cb + N % cb) × block_size`.
- **Write** block N: a cluster with no slot gets one, and a cluster whose slot the last commit needs unchanged moves to another (§3.4). The blocks of a slot that were never written keep their bitmap bit clear and still read from the base.

The header records `block_size`, so a delta is self-describing: reopen validates the size it was written with. `block_size` is a multiple of 4 in `[512, STORAGE_MAX_BLOCK_SIZE]` (1024). The image layer stores one sector per block, its tags first: 512 covers a disk without tags (Mac SCSI HD, CD, MFM floppy); 524 a 400K/800K GCR floppy (12 tag bytes + 512 data); 532 the Lisa ProFile's block (20 tag bytes + 512 data).

The bitmap and table that count are in memory, the current ones and the last commit's. The file's own are commit `generation`, the base the journal's records apply to; both of its copies are the same, and this build reads the committed one. They are rewritten only when the journal is folded into them (§3.3).

**Version 3** is version 2 whose own tables are no longer a commit: slots they name have been used again, so the file means nothing without its journal. A build that does not know the journal's records refuses it, rather than read those tables; the next fold makes it version 2 again. While a delta is still version 2, such a build opens it at commit `generation`.

**Byte order.** Every multi-byte field is little-endian: the header (written field by field), the journal's records, and the cluster tables (arrays of `uint32_t` stored in place, which `storage.c` asserts at build time is little-endian on the host — every target is). A bitmap is a byte stream with no byte order: block N is bit `N & 7` (least significant first) of byte `N >> 3`.

**Version 1** (still opened, never created) is a 24-byte header (magic, version 1, `block_count`, `block_size`, reserved), the two bitmaps, and a block area with block N at `24 + 2·bm + N × block_size`. Opening one rewrites it as version 2, in a file beside it that is renamed over it once whole.

### 3.3 Journal Format

The journal is a sequence of records, one per commit:

```
[0..3]   magic: "GSCL"
[4..7]   kind: uint32_t (1 commit, 2 clean close, 3 oldest-commit mark)
[8..11]  length: uint32_t, this header included
[12..15] crc: uint32_t, CRC-32 of the record with this field 0, continued from the record before it
[16..23] generation: uint64_t
[24..31] oldest: uint64_t (the oldest commit still kept)
[32..39] slots: uint64_t (slots in use)
[40..43] pieces: uint32_t
[44..47] reserved
then per piece: [uint32_t index][64 bytes]
```

A piece is 64 bytes of the committed state's metadata: the bitmap, padded to 64 bytes, then the cluster table. A commit's record has the pieces that differ from the commit before it, so it is a few KB where the tables of a 2 GB disk are 1.5 MB. The first record whose magic, length or checksum is wrong ends the journal. The checksum continues the record before, so a record left over from an earlier use of the file is not taken for the next one.

**Folding.** When a published commit (§3.5) finds the journal 256 KB long, its state is written over the file's own tables and the journal emptied. The order: a record of kind 3, synced (nothing before this commit can be asked for from here on, as the tables are about to be torn); the tables and the header, synced; the truncation. Until the truncation the journal still holds every piece that differs, so tables half written read right through it; records older than the tables, should the truncation not reach the disk, are ignored.

### 3.4 Reads & Writes

**Read:** Validate alignment, compute the LBA. If the bitmap bit is set, read the block from the delta's data area — from the held write run when it is there (below), else from the file. Otherwise, read it from the base. `storage_read_blocks` reads a run of blocks the same way, one read per stretch: modified blocks contiguous in the delta in one read, unmodified ones in one read of the base. If no base exists, or the block lies past the end of a base shorter than the geometry, return zeros. A block that is there and cannot be read — from the delta or the base — is an error (`STATUS_E_IO`, buffer zeroed), never silent zeros.

**Write:**
1. Find the block's place. A cluster with no slot gets one. A cluster whose slot is the last commit's, in which the commit names this block, moves: its 32 KB are read, the block replaced in them, and the whole goes to another slot (copy on write), where the cluster's further writes until the next commit go too. A block the commit does not name goes into the commit's own slot, whose bitmap still says it is not there. A free slot is used before the file grows.
2. Hold the block for its place in the delta's data area (below).
3. Set the bitmap bit (in memory only — flushed at checkpoint time, after the block data, so the on-disk bitmap never names a block still held or in the delta's stdio buffer).

**Write runs.** The guest writes a block at a time, and in the browser every host file call is a round trip to the file system's thread (~1.4 ms): a Finder copy's 512-byte writes were each one. So the engine holds a run of writes in memory, one buffer of up to 256 KB of blocks adjacent in the delta. A write that lands right after the run joins it, and a write to a block the run already holds replaces it in place. A write anywhere else, or a full run, sends the run out in one host write and starts a new one. A file's blocks written in order land in adjacent slots, since a cluster gets the next slot on its first write.

Nothing reads the file past the run: a block read serves what the run holds from memory and the rest from the file, without writing the run, and a commit, an export, a save state and a clean close write the run first. A rollback drops the run unwritten: it holds only writes being rolled back. What is held is always uncommitted, so a crash loses nothing a commit promised. A run that cannot be written stays held, and the operation that tried (a commit, a write that needed the run out) fails with `STATUS_E_IO`, so a write the guest was told succeeded is never silently lost. The next flush tries again.

Measured in the browser (`perf-disk-copy`: an 8500, booted from an xz UDIF of its disk, duplicates its 37 MB System Folder in the Finder), the copy takes 11.5 s against 86 s writing a block at a time (medians of 3). A disk thread that queued the writes and wrote the same runs behind the guest was built and measured against this: 10.7 s. That 7 % was not worth a second thread touching the delta, so it was dropped.

### 3.5 Commits and crashes

**The order of a commit** (`commit_state`), each step on the disk before the next begins:

1. The held run and every other write to the delta (`fsync`). All of it is in slots, or in blocks of a slot, that no commit names.
2. The record, appended to the journal (`fsync`). The commit exists from the moment this record is whole on the disk; until then the last one does.

Nothing else is written, and nothing in place. So a host that dies anywhere in it, losing any part of what was not synced, leaves one commit or the other. In the browser `fsync` is the OPFS access handle's `flush()`, which WasmFS runs on its file thread while the emulator thread waits. A commit after a large copy would wait for all of it, so a delta that has commits is also synced after every 8 MB written to it. Measured in Chromium with a profile on an SSD-backed disk, a `flush()` takes 0.1 ms after 2 KB of writes, 0.3 ms after 128 KB and 3 ms after 8 MB (medians of 15, worst 7 ms); a browser context without a profile (Playwright's default) keeps OPFS in memory and measures nothing. A sync that fails fails every commit after it: the host may have dropped the data, and a second sync would not say so.

**A quick save** commits every writable disk and then publishes one state file, which names each disk's commit. The state file's rename is the one moment the save happens, for all of them:

1. Each disk commits, as above. The commits the state file on the disk names are kept.
2. The state file is written under a temporary name and synced, on the I/O worker while the guest runs on, renamed over the last one, and its directory synced (OPFS has no such call).
3. `storage_published()` tells each disk that only its last commit can be asked for now.

A host that dies before the rename leaves the last state file, and disks that still have its commits; after it, the new one and the new commits. `storage_rollback_to()` goes to the commit a state file names and drops any later one. A save that fails at any step (no space for the state file, one disk that would not commit) leaves the last one just as usable, and the next save starts from there.

**Slots are used again** only when no commit that may be asked for names them. A slot the current tables leave is noted with the last commit that names it; `storage_published()` moves the oldest commit kept forward in memory, the next commit's record says so on the disk, and only then are the slots of older commits free. The disk therefore never offers a commit whose slots have been written over, and since that record is synced after the state file's rename, on a file system that orders its metadata the rename is on the disk by then even without a directory sync. The first time after a fold that slots of the file's own tables come free, the header is made version 3 (§3.2) first. A delta so has room for its data, plus the clusters overwritten in about the last two saves.

**Rollback.** `storage_apply_rollback()` returns to the last commit: its tables again, the held run dropped, the slots allocated since free, the file cut to the slots in use. No data moves.

### 3.6 Opening

`storage_new()` reads the file's own tables, applies the journal's records in order, and is at the last commit; a delta cut short while it was being created holds nothing and is created again. Records after the last whole one are cut off. A bitmap that names a block whose cluster has no slot is a damaged file (`STATUS_E_INVAL`).

**Deltas of earlier builds** have no log mark, and their journal holds preimages, `[uint32_t LBA][block]` each, of committed blocks that were overwritten in place. `legacy_open()` puts the preimages back, writes the state as this build keeps it and sets the mark, in an order that can be cut short and run again. Those builds rewrote the tables in place, the current pair first (bitmap, bitmap, table, table, header), so a commit cut short is recovered:

- the current table was written: forward, to the new commit, whose data was in the file before any table;
- it was not: back, to the commit before, leaving out the blocks in clusters it had no slot for. A block newly written into a cluster that commit did have cannot be told from the commit's own, and reads as written.

A commit cut short that gave no cluster a slot looks like a whole one to any reader, so there is nothing to recover it by.

**Clean close.** `storage_close_clean()` flushes the held write run and appends a record of kind 2, the *current* state as pieces that differ from the last commit, without committing. A reopen with `storage_config_t.resume` of a journal that ends in one is in that state, and a later rollback still returns to the last commit; it cuts the record off, so a crash from then on is not taken for a clean close. A journal without one, or a delta opened without `resume`, opens at its last commit as above. The record is not synced: only this process reopens it. This is what lets an ejected disk keep its writes (`media.h`): the eject closes it cleanly and an insert of the same file resumes it.

## 4. Object-model / shell surface

The engine has no node. The disks it backs are their bays' `image` objects
and the image tools are under `files` ([image_kind.md](image_kind.md)
§4).

## 5. Checkpointing

Every storage snapshot in a checkpoint starts with a 24-byte little-endian header, written field by field: `version` (u32, 4), `has_data` (u8, 1 for consolidated), 3 reserved bytes, `block_count` (u64), `block_size` (u32), 4 reserved bytes.

**Commit generation.** Every commit (`commit_state`: `storage_clear_rollback`, a consolidated load) bumps the delta's generation, recorded in the journal and, for the file's own tables, the header (`storage_generation`; `storage_has_commit` asks the files whether a generation is kept, without opening them as storage). A version-1 delta records none and starts at 0.

**Quick checkpoints:** `storage_checkpoint()` commits (`storage_clear_rollback()`, §3.5) and writes the generation (u64) as the payload: the checkpoint's disk is the delta at that commit. If no blocks were modified since the last commit, nothing is written or synced and the generation stays (zero OPFS I/O): the disk is the same.

**Consolidated checkpoints:** `storage_save_state()` streams every block (from delta where bitmap is set, from base otherwise) into the checkpoint. The stream reads as `storage_read_block` does: a block past the end of a short base streams as zeros, and a block the base holds and cannot read fails the stream with `STATUS_E_IO` — an export or a consolidated checkpoint never embeds zeros in its place. `image_checkpoint_storage` then marks the checkpoint failed, so its `.tmp` is never renamed over a good one.

A restore that has no disk to load a snapshot into skips it. It checks the snapshot's geometry first, as `storage_new` would: a block size outside `[512, STORAGE_MAX_BLOCK_SIZE]` or a block count past `UINT32_MAX` is refused (`STATUS_E_INVAL`), so a crafted checkpoint cannot overrun the skip's stack buffer.

**Restore from quick checkpoint:** `storage_rollback_to()` the generation the payload names: the emulator may have kept running after the checkpoint was saved, and even committed again for a save whose file was never published. A generation the delta does not keep — older than the last published checkpoint's, or never reached — is refused (`STATUS_E_INVAL`), and a checkpoint whose disk it is not is never restored onto it.

**Restore from consolidated checkpoint:** `storage_load_state()` reads every block from the stream and writes into the delta only those that differ from the base (zeros where there is no base), so a restore of a Save State costs what the guest changed, not the whole disk. Then it commits, and keeps no earlier commit. The delta is written in runs like the guest's writes, and the base it compares against is read 4 MB at a time: under WasmFS/OPFS a file call per 512-byte block made opening a Save State with a hard disk take minutes.

## 6. Testing

Unit tests live in `tests/unit/suites/storage/test.c` and exercise:
- Invalid argument handling
- Basic read/write with base image verification
- State save/load round-trip
- Delta persistence across close/reopen
- Rollback; rewriting the same blocks over many saves does not grow the delta; a commit not yet published over stays reachable, older ones are refused
- Earlier builds' deltas: opened, their journal's preimages put back, a commit cut short at each of its writes recovered
- Delta v2: the last block of a 2 GiB disk costs the metadata and one slot; rollback truncates the slots allocated since the commit; a reopen without one lands at the commit; a v1 delta still opens, reads, takes writes and rolls back
- Read views: the delta and the held run seen, the base for a block written since, the guest not locked out, the change count bumped
- Write runs: held writes read back (from memory, without writing the run), a non-adjacent write and every barrier (commit, save state, close) write them out; a run the file will not take is an error where it is written, stays held and is written once it can be
- A child process rewriting committed blocks is SIGKILLed at a random moment, 200 times; reopening gives the committed image back byte for byte

`tests/unit/suites/storage_crash/test.c` is the crash test. It records every write, truncation, sync, creation and rename that the real `storage.c` and `io_worker.c` make while a random guest writes, commits, saves, ejects and restores, and puts the files together again as a crash during each of those calls would leave them: a killed process (what it wrote, in order, the last call in part) and a power cut (any 512-byte sectors of what no sync covers, in any order). Each time the disk must open at the last commit or the one being made, take writes, and return to every kept commit; and the state file of a two-disk quick save must be whole, with both disks opening at the commit it names. `checkpoint-save-crash` (integration) does the last on a whole machine.

## 7. Known debts

- **In the browser the state file's rename cannot be synced.** OPFS promises
  nothing about when a `move()` reaches the disk. A power cut right after a
  save can bring the older state file back; the disks still have its commits
  (§3.5).

## 8. See also

- [image.md](image.md): the image layer above the engine.
- [image_kind.md](image_kind.md): one image model for every drive.
- [source.md](source.md): the byte sources under a base.
- [target-filesystems.md](../vfs/target-filesystems.md): reading files, and their resource forks, out of an image.
- [checkpointing.md](../checkpointing.md): quick and consolidated checkpoints.
