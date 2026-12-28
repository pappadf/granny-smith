# Storage

This document describes the **delta-file** storage engine that backs each emulated disk. The engine is `src/core/storage/storage.c` (`storage.h`). It is built for OPFS, where in-place seeks and writes within a single file are fast.

## 1. Responsibilities & design

* Every disk image is backed by three files: a **base** (the original image, read-only), a **delta** (all modifications), and a **journal** (preimage crash recovery).
* The delta file contains a fixed header, two bitmaps (current and committed), two cluster tables (current and committed), and a data area of slots. The first write to any block of a 32 KB cluster gives that cluster the next slot at the end of the file, so the delta grows with what the guest wrote, not with the highest block it wrote.
* Reads check a bitmap: bit set → read from delta, bit clear → read from base.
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
status_t storage_rollback_to_commit(storage_t*);              // §3.5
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
| `journal_path` | Path to preimage journal (created if missing). |
| `block_count` | Number of logical blocks. |
| `block_size` | Bytes per block: a multiple of 4 in `[512, STORAGE_MAX_BLOCK_SIZE]` (512 default, 532 for a ProFile). |
| `resume` | Reopen a delta closed cleanly (`storage_close_clean`) at its current state rather than at its last commit (§3.6). |
| `lazy` | Create the delta and journal on the first write instead of at `storage_new`, when they do not exist yet. A read-only image's scratch pair is lazy, so a probe or a mount never puts a file on disk. |

`storage_checkpoint` needs a checkpoint stream (NULL is an error); a commit without one is `storage_clear_rollback`.

**Views.** `storage_export_view_begin` snapshots the read side on the emulator thread (the held run written out, a copy of the bitmap and cluster table, a handle of its own on the delta) for an export to stream on the I/O worker; the storage is write-locked until `storage_export_view_end`. `storage_read_view_begin` takes the same snapshot without the lock, for a browser of an attached disk (`image_live_source`, image.h): `storage_view_read_blocks` reads it on any thread while the guest keeps writing. A block in the delta reads as its slot holds it when read; one first written since reads from the base, so the view can be a mix of two moments, which its readers tolerate. `storage_changes` counts every write, rollback and load, and tells the image layer when a view is out of date.

## 3. Behaviour

### 3.1 Filesystem Layout

Delta and journal files are created in the delta directory the caller
chooses — the per-machine checkpoint directory by default, else the scratch
root (`image_scratch_dir()`); never beside the disk image:

```
/opfs/images/hd/a3f7c012.img                       # Original disk image (read-only, immutable)
/opfs/checkpoints/<machine>/8f2a41c09b3d7e15.delta    # All modifications (header + bitmaps + block data)
/opfs/checkpoints/<machine>/8f2a41c09b3d7e15.journal  # Preimage journal (crash recovery, cleared on checkpoint)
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
  [32..39] slots_committed: uint64_t (slots in use at the last commit)
  [40..43] clean: uint32_t ("CLEN" after storage_close_clean, else 0)
  [44..47] reserved
  [48..55] slots_used: uint64_t (slots in use when the header was last written)
  [56..63] generation: uint64_t (commits since the delta was created)

[64 .. +bm]                  Current bitmap (1 bit per block)
[.. +bm]                     Committed bitmap
[.. +4·C]                    Current cluster table (uint32_t per cluster: 0 = no slot, k = slot k−1)
[.. +4·C]                    Committed cluster table
[data_offset ..]             Slots (cluster_blocks × block_size bytes each), in allocation order
```

`data_offset` is the metadata's size rounded up to a sector. Where `bm = ceil(block_count / 8)` and `C = cluster_count`: for an 800K floppy the metadata is under 1 KB; for a 2 GB disk it is about 1.5 MB, fixed, and the data area grows by one 32 KB slot per cluster first written.

- **Read** block N: bitmap bit clear → base. Else its data is at `data_offset + ((table[N / cb] − 1) × cb + N % cb) × block_size`.
- **Write** block N: a cluster with no slot gets `slots_used + 1`; a block that is set in the committed bitmap has its preimage journaled before the new data reaches the file, read from the slot it will be replayed into (a committed cluster's slot never moves). The blocks of a slot that were never written keep their bitmap bit clear and still read from the base.

The header records `block_size`, so a delta is self-describing: reopen validates the size it was written with. `block_size` is a multiple of 4 in `[512, STORAGE_MAX_BLOCK_SIZE]` (1024). The image layer stores one sector per block, its tags first: 512 covers a disk without tags (Mac SCSI HD, CD, MFM floppy); 524 a 400K/800K GCR floppy (12 tag bytes + 512 data); 532 the Lisa ProFile's block (20 tag bytes + 512 data).

The current bitmap and table track what has been written; the committed copies are a snapshot at the last successful checkpoint. Both are kept in memory and flushed to the delta at checkpoint time, after the data they point at.

**Byte order.** Every multi-byte field is little-endian: the header (written field by field), the journal's LBAs, and the cluster tables (arrays of `uint32_t` stored in place, which `storage.c` asserts at build time is little-endian on the host — every target is). A bitmap is a byte stream with no byte order: block N is bit `N & 7` (least significant first) of byte `N >> 3`.

**Version 1** (still opened, never created) is a 24-byte header (magic, version 1, `block_count`, `block_size`, reserved), the two bitmaps, and a block area with block N at `24 + 2·bm + N × block_size`.

### 3.3 Journal Format

The journal is an append-only file of preimage entries:

```
[uint32_t LBA, little-endian][block_size bytes block data]   # 4 + block_size bytes per entry
```

The entry stride follows the instance's `block_size` (516 bytes for a 512-byte
disk, 536 for a 532-byte ProFile); the header's `block_size` lets a reopen
recompute it.

Before a committed block is overwritten in the delta, the storage engine appends the old data to the journal and flushes it (write-ahead). It does so when the write run holding the new data goes out (§3.4): the run's committed, not yet journaled blocks are read from the delta in one read — their slots still hold the committed data, since only the run would overwrite it — appended in one write and flushed, and only then is the run written. This enables crash recovery: if the browser closes between checkpoints, the journal can be replayed to restore the delta to its last committed state. A block is journaled once per commit: an in-memory bitmap (one bit per block) records which blocks already have a preimage, so the check on each write is O(1), and a commit clears it with the journal.

### 3.4 Reads & Writes

**Read:** Validate alignment, compute the LBA. If the bitmap bit is set, read the block from the delta's data area — from the held write run when it is there (below), else from the file. Otherwise, read it from the base. `storage_read_blocks` reads a run of blocks the same way, one read per stretch: modified blocks contiguous in the delta in one read, unmodified ones in one read of the base. If no base exists, or the block lies past the end of a base shorter than the geometry, return zeros. A block that is there and cannot be read — from the delta or the base — is an error (`STATUS_E_IO`, buffer zeroed), never silent zeros.

**Write:**
1. Give the block's cluster a slot if it has none.
2. Hold the block for its place in the delta's data area (below). A committed block's preimage is journaled when the run goes out (§3.3).
3. Set the bitmap bit (in memory only — flushed at checkpoint time, after the block data, so the on-disk bitmap never names a block still held or in the delta's stdio buffer).

**Write runs.** The guest writes a block at a time, and in the browser every host file call is a round trip to the file system's thread (~1.4 ms): a Finder copy's 512-byte writes were each one. So the engine holds a run of writes in memory, one buffer of up to 256 KB of blocks adjacent in the delta. A write that lands right after the run joins it, and a write to a block the run already holds replaces it in place. A write anywhere else, or a full run, sends the run out — its preimages journaled first — in one host write and starts a new one. A file's blocks written in order land in adjacent slots, since a cluster gets the next slot on its first write.

Nothing reads the file past the run: a block read serves what the run holds from memory and the rest from the file, without writing the run, and every other access to the delta (a commit, an export, a save state, a load, closing the disk) seeks through `delta_seek`, which writes the run first. A rollback drops the run unwritten: it holds only writes being rolled back, and a committed block in it with no preimage yet was never overwritten in the file. What is held is always uncommitted, so a crash loses nothing a commit promised. A run that cannot be written stays held, and the operation that tried (a commit, a write that needed the run out) fails with `STATUS_E_IO`, so a write the guest was told succeeded is never silently lost. The next flush tries again.

Measured in the browser (`perf-disk-copy`: an 8500, booted from an xz UDIF of its disk, duplicates its 37 MB System Folder in the Finder), the copy takes 11.5 s against 86 s writing a block at a time (medians of 3). A disk thread that queued the writes and wrote the same runs behind the guest was built and measured against this: 10.7 s. That 7 % was not worth a second thread touching the delta, so it was dropped.

### 3.5 Crash Recovery (Rollback)

If the browser closes between checkpoints, the delta may contain uncommitted modifications. The journal captures preimages of committed blocks that were overwritten.

`storage_apply_rollback()`:
1. Read each journal entry (LBA + `block_size`-byte preimage).
2. Write the preimage back to the delta where the block lives (its cluster's slot, which a committed cluster never changes).
3. Set current bitmap and table = committed; slots in use = `slots_committed`.
4. Truncate the delta to the end of the committed slots: the slots allocated since hold only blocks the committed bitmap does not name, so they go wholesale, with no journal needed for them.
5. Flush the metadata; truncate the journal.

This restores the delta to its last committed state. The operation is idempotent.

**When to call:** If no checkpoint will be loaded (fresh boot with existing delta), call `storage_apply_rollback()` before normal operation. If a quick checkpoint will be loaded, there is no need: `storage_restore_from_checkpoint()` rolls back itself before checking the commit generation.

### 3.6 Recovery

On startup, `storage_new()` opens the existing delta file (if present), reads the header, bitmaps and tables, and scans the journal to build the in-memory index. A v2 delta reopens at its last commit: anything past `slots_committed` is truncated away, as a rollback would, and a current table that names an uncommitted slot falls back to the committed one. No directory scanning or file enumeration is needed. If the delta doesn't exist, it is created with empty bitmaps.

**Clean close.** `storage_close_clean()` flushes the held write run, writes the *current* bitmaps, tables and slot count, and sets the header's clean mark, without committing and keeping the journal. A reopen with `storage_config_t.resume` of a delta carrying the mark keeps the current tables, slots and journal index, so a later rollback still returns to the last commit; it clears the mark, so a crash from then on is not taken for a clean close. A delta without the mark, or one opened without `resume`, reopens at its last commit as above. This is what lets an ejected disk keep its writes (`media.h`): the eject closes it cleanly and an insert of the same file resumes it.

### 3.7 Resource forks as VFS paths

The image-VFS backend (`src/core/vfs/image_vfs.c`) exposes the two-fork
nature of classic-Mac HFS files in the path itself. For any HFS file
`<file>` with a non-empty resource fork, the following synthetic paths
resolve:

| Path | Kind | Bytes |
|---|---|---|
| `<file>` | file | data fork |
| `<file>/finf` | file (32 B) | Finder info blob (16 B FInfo + 16 B FXInfo) |
| `<file>/rsrc` | directory | enumerates resource types and the `_raw` escape hatch |
| `<file>/rsrc/_raw` | file | raw fork bytes (the entire resource fork) |
| `<file>/rsrc/<TYPE>` | directory | enumerates resource IDs under a type |
| `<file>/rsrc/<TYPE>/<id>` | file | the resource's bytes (verbatim, no length prefix) |
| `<file>/rsrc/<TYPE>/<id>.info` | file | sidecar JSON: `{name, attrs[], size}` |

`<TYPE>` is the four-byte resource type, MacRoman-transcoded to UTF-8 (so
`CODE`, `vers`, `STR ` with trailing space, etc.). `<id>` is the signed
int16 resource ID as base-10, including a leading `-` for negative values
(common for system-reserved resources, e.g. `DRVR/-16` is `.Sony`).

Example shell session:

```
> files.ls "/images/sys.img/System Folder/Finder/rsrc/"
CODE
MENU
vers
STR#
…
_raw

> files.cat "/images/sys.img/System Folder/Finder/rsrc/vers/1.info"
{"name":"","attrs":["purgeable"],"size":50}

> files.cp "/images/sys.img/System Folder/Finder/rsrc/" "/tmp/finder-rsrc/" recursive=true
```

Eligibility rules:

- **Files only.** HFS folders never gain a synthetic `/rsrc/` subtree.
- **Non-empty fork only.** Files with `rsrc_fork.logical_size == 0`
  resolve `<file>/rsrc` and any deeper path as ENOENT.
- **Where a fork exists.** HFS and MFS files, ISO 9660 files with an
  associated file, and archive members serve `rsrc`; UFS partitions and
  host paths have no resource forks, and `<path>/rsrc/...` cleanly returns
  ENOENT on those.
- **Real HFS filenames named `rsrc` or `finf`.** Disambiguated by a
  retry path in `image_vfs.c`: the synthetic interpretation is tried
  first; on miss the full literal component list is retried.

For binary data over the headless TCP shell or JS bridge, prefer
`files.cp <path> <dst>` over `files.cat <path>` — the latter streams
non-printable bytes into the response stream, which is fine for small
text resources but unsafe for arbitrary code/PICT/SND bytes.

The parser lives in `src/core/storage/resource_fork.{c,h}` and exposes
a small C API (`rfork_parse`, `rfork_num_types`, `rfork_id_at`,
`rfork_lookup`, …) that downstream consumers (e.g. the NDIF reader,
`src/core/storage/image_ndif.c`, which finds its chunk map in a `bcem`
resource) call directly without routing through the VFS. Parsed maps are cached LRU-style under `image_vfs.c`
keyed on `(mount, path)` with capacity 8; the cache is invalidated
when the parent mount is destroyed.

## 4. Object-model / shell surface

The engine has no node. The disks it backs are their bays' `image` objects
and the image tools are under `files` ([image_kind.md](image_kind.md)
§4).

## 5. Checkpointing

Every storage snapshot in a checkpoint starts with a 24-byte little-endian header, written field by field: `version` (u32, 4), `has_data` (u8, 1 for consolidated), 3 reserved bytes, `block_count` (u64), `block_size` (u32), 4 reserved bytes.

**Commit generation.** Every commit (`commit_state`: `storage_clear_rollback`, a consolidated load) bumps the delta's generation, kept in its header (`storage_generation`; `storage_peek_generation` reads it from the file without opening the delta). A version-1 delta records none and reads 0.

**Quick checkpoints:** `storage_checkpoint()` commits (`storage_clear_rollback()` copies the current bitmap and table to committed, records the slot high-water mark, bumps the generation, flushes the metadata to the delta, and truncates the journal) and writes the generation (u64) as the payload: the checkpoint's disk is the delta at that commit. If no blocks were modified since the last commit, nothing is flushed and the generation stays (zero OPFS I/O): the disk is the same.

**Consolidated checkpoints:** `storage_save_state()` streams every block (from delta where bitmap is set, from base otherwise) into the checkpoint. The stream reads as `storage_read_block` does: a block past the end of a short base streams as zeros, and a block the base holds and cannot read fails the stream with `STATUS_E_IO` — an export or a consolidated checkpoint never embeds zeros in its place. `image_checkpoint_storage` then marks the checkpoint failed, so its `.tmp` is never renamed over a good one.

A restore that has no disk to load a snapshot into skips it. It checks the snapshot's geometry first, as `storage_new` would: a block size outside `[512, STORAGE_MAX_BLOCK_SIZE]` or a block count past `UINT32_MAX` is refused (`STATUS_E_INVAL`), so a crafted checkpoint cannot overrun the skip's stack buffer.

**Restore from quick checkpoint:** Roll back to the last commit (`storage_rollback_to_commit`: journal replay, post-commit slots truncated away, and the current bitmap and table set to the committed ones whatever they hold), then compare the delta's generation with the payload's: any other generation is refused (`STATUS_E_INVAL`). The emulator may have kept running after the checkpoint was saved: the blocks it overwrote since are restored from their preimages and the slots it allocated are cut away, which leaves the delta's data exactly as it was at its last commit. That is the checkpoint's disk exactly when the generations agree: a delta committed since (a later quick save) or one that never reached the commit (a save whose file was not published) is not, and a checkpoint whose disk it is not is never restored onto it.

**Restore from consolidated checkpoint:** `storage_load_state()` reads every block from the stream and writes into the delta only those that differ from the base (zeros where there is no base), setting their bitmap bits and clearing the others, then commits. It used to write every block, so restoring a Save State cost the whole disk's size in storage, and a second restore of a large machine ran out of the browser's quota. The stream yields a block at a time, but the delta is written a run at a time (blocks whose delta positions are contiguous, up to the 4 MB streaming chunk): a seek and write per block was a filesystem call per 512 bytes, which under WasmFS/OPFS made opening a Save State with a hard disk take minutes. The base it compares against is read the same way, a 4 MB run at a time: a read per block was 20,480 calls to the browser's storage thread for a 10 MB disk, and loading a saved checkpoint took half a minute.

## 6. Testing

Unit tests live in `tests/unit/suites/storage/test.c` and exercise:
- Invalid argument handling
- Basic read/write with base image verification
- State save/load round-trip
- Delta persistence across close/reopen
- Rollback (preimage journal replay); one preimage per block per commit
- Delta v2: the last block of a 2 GiB disk costs the metadata and one slot; rollback truncates the slots allocated since the commit; a reopen without one lands at the commit; a v1 delta still opens, reads, and rolls back
- Read views: the delta and the held run seen, the base for a block written since, the guest not locked out, the change count bumped
- Write runs: held writes read back (from memory, without writing the run), a non-adjacent write and every barrier (commit, save state, close) write them out; a run the file will not take is an error where it is written, stays held and is written once it can be
- Write-ahead under a kill: a child process rewriting committed blocks is SIGKILLed at a random moment, 200 times; reopening and rolling back to the commit gives the committed image back byte for byte

## 7. Known debts

- **A commit is not atomic, and nothing is synced to disk.** The bitmaps,
  tables and header are rewritten in place; a process killed in the middle
  of a commit can leave a delta that does not open. Journal recovery for
  that case and `fsync` are granny-smith issue #547.

## 8. See also

- [image.md](image.md): the image layer above the engine.
- [image_kind.md](image_kind.md): one image model for every drive.
- [source.md](source.md): the byte sources under a base.
- [checkpointing.md](../checkpointing.md): quick and consolidated checkpoints.
