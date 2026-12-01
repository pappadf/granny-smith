# Storage

This document describes the **delta-file** storage engine that backs each emulated disk. The previous directory-of-blocks design has been replaced with a simpler model optimized for OPFS, where in-place seeks and writes within a single file are fast.

## 1. Overview

* Every disk image is backed by three files: a **base** (the original image, read-only), a **delta** (all modifications), and a **journal** (preimage crash recovery).
* The delta file contains a fixed header, two bitmaps (current and committed), two cluster tables (current and committed), and a data area of slots. The first write to any block of a 32 KB cluster gives that cluster the next slot at the end of the file, so the delta grows with what the guest wrote, not with the highest block it wrote.
* Reads check a bitmap: bit set → read from delta, bit clear → read from base.
* The base is read through the image cache the image layer puts over it, and a disk thread fills that ahead of the guest and writes the guest's writes to the delta behind it (§12).
* There is no consolidation, no directory scanning, and no per-block files.

## 2. Filesystem Layout

Delta and journal files are created in the delta directory the caller
chooses — under the per-machine checkpoint directory by default, adjacent
to the disk image in the legacy layout:

```
/images/
├── a3f7c012.img              # Original disk image (read-only, immutable)
├── 8f2a41c09b3d7e15.delta    # All modifications (header + bitmaps + block data)
└── 8f2a41c09b3d7e15.journal  # Preimage journal (crash recovery, cleared on checkpoint)
```

In the browser, the web app copies uploaded and URL-fetched images into `/opfs/images/<category>/` before attaching them, so the base image is OPFS-backed and survives a reload; the core itself opens whatever path it is given. See `docs/internals/core/checkpointing.md` for details.

## 3. Delta File Format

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
  [40..63] reserved

[64 .. +bm]                  Current bitmap (1 bit per block)
[.. +bm]                     Committed bitmap
[.. +4·C]                    Current cluster table (uint32_t per cluster: 0 = no slot, k = slot k−1)
[.. +4·C]                    Committed cluster table
[data_offset ..]             Slots (cluster_blocks × block_size bytes each), in allocation order
```

`data_offset` is the metadata's size rounded up to a sector. Where `bm = ceil(block_count / 8)` and `C = cluster_count`: for an 800K floppy the metadata is under 1 KB; for a 2 GB disk it is about 1.5 MB, fixed, and the data area grows by one 32 KB slot per cluster first written.

- **Read** block N: bitmap bit clear → base. Else its data is at `data_offset + ((table[N / cb] − 1) × cb + N % cb) × block_size`.
- **Write** block N: a cluster with no slot gets `slots_used + 1`; a block that is set in the committed bitmap has its preimage journaled first, read from the slot it will be replayed into (a committed cluster's slot never moves). The blocks of a slot that were never written keep their bitmap bit clear and still read from the base.

The header records `block_size`, so a delta is self-describing: reopen validates the size it was written with. `block_size` is a multiple of 4 in `[512, STORAGE_MAX_BLOCK_SIZE]` (1024). The image layer stores one sector per block, its tags first: 512 covers a disk without tags (Mac SCSI HD, CD, MFM floppy); 524 a 400K/800K GCR floppy (12 tag bytes + 512 data); 532 the Lisa ProFile's block (20 tag bytes + 512 data).

The current bitmap and table track what has been written; the committed copies are a snapshot at the last successful checkpoint. Both are kept in memory and flushed to the delta at checkpoint time, after the data they point at.

**Byte order.** Every multi-byte field is little-endian: the header (written field by field), the journal's LBAs, and the cluster tables (arrays of `uint32_t` stored in place, which `storage.c` asserts at build time is little-endian on the host — every target is). A bitmap is a byte stream with no byte order: block N is bit `N & 7` (least significant first) of byte `N >> 3`.

**Version 1** (still opened, never created) is a 24-byte header (magic, version 1, `block_count`, `block_size`, reserved), the two bitmaps, and a block area with block N at `24 + 2·bm + N × block_size`.

## 4. Journal Format

The journal is an append-only file of preimage entries:

```
[uint32_t LBA, little-endian][block_size bytes block data]   # 4 + block_size bytes per entry
```

The entry stride follows the instance's `block_size` (516 bytes for a 512-byte
disk, 536 for a 532-byte ProFile); the header's `block_size` lets a reopen
recompute it.

Before overwriting a committed block in the delta, the storage engine appends the old data to the journal and flushes it, so the preimage is out of the journal's stdio buffer before the overwrite can leave the delta's (write-ahead). This enables crash recovery: if the browser closes between checkpoints, the journal can be replayed to restore the delta to its last committed state. A block is journaled once per commit: an in-memory bitmap (one bit per block) records which blocks already have a preimage, so the check on each write is O(1), and a commit clears it with the journal.

## 5. API Summary

```c
int storage_new(const storage_config_t*, storage_t**);
int storage_delete(storage_t*);
int storage_read_block(storage_t*, uint64_t byte_offset, void* out_block);  // block_size bytes
int storage_write_block(storage_t*, uint64_t byte_offset, const void* in_block);
int storage_tick(storage_t*);          // no-op
int storage_checkpoint(storage_t*, checkpoint_t*);
int storage_restore_from_checkpoint(storage_t*, checkpoint_t*);
int storage_apply_rollback(storage_t*);
int storage_clear_rollback(storage_t*);
int storage_save_state(storage_t*, void* ctx, storage_write_callback_t cb);
int storage_load_state(storage_t*, void* ctx, storage_read_callback_t cb);
```

`storage_config_t` fields:

| Field | Meaning |
| ----- | ------- |
| `base` | The original image as a read-only byte source (`source.h`), or NULL for a blank disk. A DiskCopy header, an NDIF chunk map or an archive member is a source of its own, so no offset is needed. |
| `delta_path` | Path to delta file (created if missing). |
| `journal_path` | Path to preimage journal (created if missing). |
| `block_count` | Number of logical blocks. |
| `block_size` | Bytes per block: a multiple of 4 in `[512, STORAGE_MAX_BLOCK_SIZE]` (512 default, 532 for a ProFile). |
| `lazy` | Create the delta and journal on the first write instead of at `storage_new`, when they do not exist yet. A read-only image's scratch pair is lazy, so a probe or a mount never puts a file on disk. |

`storage_checkpoint` needs a checkpoint stream (NULL is an error); a commit without one is `storage_clear_rollback`.

## 6. Reads & Writes

**Read:** Validate alignment, compute the LBA. If the bitmap bit is set, the block is a queued write the disk thread has not written yet (§12) or one block (`block_size` bytes) of the delta's data area, read with `pread`. Otherwise, read it from the base (through the image cache, §12). If no base exists, or the block lies past the end of a base shorter than the geometry, return zeros. A block that is there and cannot be read — from the delta or the base — is an error (`STATUS_E_IO`, buffer zeroed), never silent zeros.

**Write:**
1. If the block is committed (bit set in committed bitmap) and not yet journaled, read the old data from the delta and append it to the journal (flushed).
2. Write one block (`block_size` bytes) into the delta's data area with `pwrite`.
3. Set the bitmap bit (in memory only — flushed at the next commit, which waits until every block write is on disk, so the on-disk bitmap never names a block that is not).

With the disk thread running, steps 1 and 2 are the thread's: the write is queued in memory and the guest goes on (§12). Without it they run here, on the emulator thread. Common case (no preimage needed): one write.

The delta's stream is unbuffered: block reads and writes are `pread` / `pwrite` on its descriptor, which two threads can use at once, and the stream's own calls (the header, the bitmaps, a rollback) go straight to the file, so it never holds a stale copy of a block.

## 7. Checkpoint Integration

Every storage snapshot in a checkpoint starts with a 24-byte little-endian header, written field by field: `version` (u32), `has_data` (u8, 1 for consolidated), 3 reserved bytes, `block_count` (u64), `block_size` (u32), 4 reserved bytes. The quick payload's `cluster_blocks` (u32) and slot count (u64) are little-endian too.

**Quick checkpoints:** `storage_checkpoint()` writes the current bitmap to the checkpoint stream (in-memory, fast), then the delta's layout: `cluster_blocks` (0 for a v1 delta), the slots in use, and the cluster table. Then `storage_clear_rollback()` copies the current bitmap and table to committed, records the slot high-water mark, flushes the metadata to the delta, and truncates the journal. If no blocks were modified since the last checkpoint, the flush is skipped entirely (zero OPFS I/O).

**Consolidated checkpoints:** `storage_save_state()` streams every block (from delta where bitmap is set, from base otherwise) into the checkpoint. The stream reads as `storage_read_block` does: a block past the end of a short base streams as zeros, and a block the base holds and cannot read fails the stream with `STATUS_E_IO` — an export or a consolidated checkpoint never embeds zeros in its place. `image_checkpoint` then marks the checkpoint failed, so its `.tmp` is never renamed over a good one.

A restore that has no disk to load a snapshot into skips it. It checks the snapshot's geometry first, as `storage_new` would: a block size outside `[512, STORAGE_MAX_BLOCK_SIZE]` or a block count past `UINT32_MAX` is refused (`STATUS_E_INVAL`), so a crafted checkpoint cannot overrun the skip's stack buffer.

**Restore from quick checkpoint:** Roll back first (journal replay, post-commit slots truncated away), then read the bitmap and layout from the checkpoint stream, check the layout matches the delta's, set them as current and committed, truncate the journal. The rollback comes first because the emulator may have kept running after the checkpoint was saved: the blocks it overwrote since are restored from their preimages and the slots it allocated are cut away, which leaves the delta's data exactly as it was at the commit the checkpoint made. The checkpoint's bitmap and table then name that data.

**Restore from consolidated checkpoint:** `storage_load_state()` reads every block from the stream and writes into the delta only those that differ from the base (zeros where there is no base), setting their bitmap bits and clearing the others, then commits. It used to write every block, so restoring a Save State cost the whole disk's size in storage, and a second restore of a large machine ran out of the browser's quota. The stream yields a block at a time, but the delta is written a run at a time (blocks whose delta positions are contiguous, up to the 4 MB streaming chunk): a seek and write per block was a filesystem call per 512 bytes, which under WasmFS/OPFS made opening a Save State with a hard disk take minutes. The base it compares against is read the same way, a 4 MB run at a time: a read per block was 20,480 calls to the browser's storage thread for a 10 MB disk, and loading a saved checkpoint took half a minute.

## 8. Crash Recovery (Rollback)

If the browser closes between checkpoints, the delta may contain uncommitted modifications. The journal captures preimages of committed blocks that were overwritten.

`storage_apply_rollback()`:
1. Read each journal entry (LBA + `block_size`-byte preimage).
2. Write the preimage back to the delta where the block lives (its cluster's slot, which a committed cluster never changes).
3. Set current bitmap and table = committed; slots in use = `slots_committed`.
4. Truncate the delta to the end of the committed slots: the slots allocated since hold only blocks the committed bitmap does not name, so they go wholesale, with no journal needed for them.
5. Flush the metadata; truncate the journal.

This restores the delta to its last committed state. The operation is idempotent.

**When to call:** If no checkpoint will be loaded (fresh boot with existing delta), call `storage_apply_rollback()` before normal operation. If a quick checkpoint will be loaded, there is no need: `storage_restore_from_checkpoint()` rolls back itself before applying the checkpoint's bitmap.

## 9. Recovery

On startup, `storage_new()` opens the existing delta file (if present), reads the header, bitmaps and tables, and scans the journal to build the in-memory index. A v2 delta reopens at its last commit: anything past `slots_committed` is truncated away, as a rollback would, and a current table that names an uncommitted slot falls back to the committed one. No directory scanning or file enumeration is needed. If the delta doesn't exist, it is created with empty bitmaps.

## 10. Unit Tests

Unit tests live in `tests/unit/suites/storage/test.c` and exercise:
- Invalid argument handling
- Basic read/write with base image verification
- State save/load round-trip
- Delta persistence across close/reopen
- Rollback (preimage journal replay); one preimage per block per commit
- Delta v2: the last block of a 2 GiB disk costs the metadata and one slot; rollback truncates the slots allocated since the commit; a reopen without one lands at the commit; a v1 delta still opens, reads, and rolls back
- The same tests again with the disk thread running (§12), and write-behind's own: reads of queued writes, a commit that reopens with every write, a rollback after writes written behind, more writes than the queue holds, and sequential read-ahead

`tests/unit/suites/hfsplus` covers `hfs_foreach_extent` and the layout index (`fs_layout.h`).

## 11. Resource forks as VFS paths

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
- **HFS-backed only.** UFS partitions, host paths, and ISO 9660 images
  have no resource forks; `<path>/rsrc/...` cleanly returns ENOENT on
  those.
- **Real HFS filenames named `rsrc` or `finf`.** Disambiguated by a
  retry path in `image_vfs.c`: the synthetic interpretation is tried
  first; on miss the full literal component list is retried.

For binary data over the headless TCP shell or JS bridge, prefer
`files.cp <path> <dst>` over `files.cat <path>` — the latter streams
non-printable bytes into the response stream, which is fine for small
text resources but unsafe for arbitrary code/PICT/SND bytes.

The parser lives in `src/core/storage/resource_fork.{c,h}` and exposes
a small C API (`rfork_parse`, `rfork_num_types`, `rfork_id_at`,
`rfork_lookup`, …) that downstream consumers (e.g. the `re`
orchestrator under `src/core/re/`) call directly without routing
through the VFS. Parsed maps are cached LRU-style under `image_vfs.c`
keyed on `(mount, hfs_cnid)` with capacity 8; the cache is invalidated
when the parent mount is destroyed.

## 12. The disk thread: read-ahead and write-behind

A guest disk read completes inside the guest instruction that issues it, in zero guest time, so whatever host work it needs is done on the emulator thread while the guest's timeline waits. In the browser every read of a base image is a round trip to WasmFS's one OPFS proxy thread (about 1.4 ms), and a Power Macintosh 8500 booting System 7.6 made 3,577 of them, almost all single sectors: the speed governor read the stalls as an overloaded host and slowed the guest to 0.38–0.63× during the boot. Two things take that work off the emulator thread without moving the guest's timeline — what a read returns never depends on them:

- **The image cache.** The base the image layer gives the engine is read through the image cache ([source.md](source.md) §3.7): a raw image in 64 KB pieces, a compressed one in its own chunks, decoded once. That alone takes the boot's 3,577 host reads to 280. The engine itself holds no cache; it leaves a cached base unlocked (§6), so the guest's hits never wait behind the thread below.
- **The disk thread** ([disk_io.h](../../../../src/core/storage/disk_io.h)), started at boot beside the I/O worker and not started with `--io=sync`; without it nothing below runs and the engine works as described in §6. A storage registers with it on its first read or write.

- *Read-ahead.* Each guest read is noted to the thread through a queue the emulator thread never waits on (a note is dropped when it is full; predictions are advisory). The thread reads what the guest is likely to read next, through the same image cache: it is the speculative thread, so what it reads is held as *speculative* chunks — a quarter of the budget of their own, evicting only each other, so a prediction never pushes out a chunk a read has used — until a read uses one. A guest read that misses fetches for itself, or waits for the fetch of that unit already in flight (the cache coalesces). Up to four adjacent 64 KB pieces of a raw image are read in one host read; a compressed chunk is decoded on the thread.
- *What it predicts* (`files.cache.readahead`): `files`, the default, uses an index of the disk's HFS / HFS+ volumes ([fs_layout.h](../../../../src/core/storage/fs_layout.h)), built on the thread from the disk as the guest sees it: the rest of the fork being read (up to 1 MB), and on the first read of a file the head of its other fork and of the next four files of its folder, in catalog order — the order the system opens a folder's extensions and control panels at start-up. Building the index reads the partition map, the catalog and the extents file, which is the metadata read-ahead. A write into the catalog or the extents file marks the index stale; it is rebuilt once they have been quiet for two seconds, at most every five (a stale index only mispredicts). A build reads the whole catalog, so it runs without the storage's lock: a rollback, a restore or a load makes it give up (and it tries again once things are quiet), deleting the disk cancels it, and it writes every disk's queued writes as it goes. Without an index — another file system, a raw partition, a disk with 532-byte blocks — the next 256 KB after two reads in a row (`sequential`). `off` reads nothing ahead.
- *Write-behind.* A guest write is copied into a per-disk queue in memory and the guest goes on; reads of the block see the queued copy. The thread is then the only writer of the delta and the journal: it takes the run at the head of the queue — blocks queued in a row whose places in the delta follow each other, up to 256 KB — journals the committed preimages among them, and writes the run in one host write. In the browser each write is a round trip to the file system's thread, so a block at a time was what made a large copy slow (below). A block written again before the thread gets to it is written once, with its newest data. The queue holds up to 8 MB per disk; past that a write waits for room.
- *Barriers.* A commit (`storage_clear_rollback`, a checkpoint) waits until the thread has written everything queued, then flushes the bitmaps and cuts the journal as in §7: the bitmaps on disk never name a block that is not there, and the journal is not cut while a block it protects is still being written. A consolidated checkpoint, an export view and `storage_save_state` wait the same way. A rollback, a restore and `storage_load_state` also keep the thread off the storage while they rewrite the delta and its tables (`storage_dio_lock`), and drop anything still queued: those writes were uncommitted. The thread never holds its registry's lock while it waits for a storage's: deleting a storage waits for whatever the thread is doing on it, then forgets it. A write the thread could not make (a full disk) fails every later write and the next commit, and the queued copy keeps serving reads.

Counters (`files.cache`): `disk_reads` (units of images read through the image cache), `disk_fetches` (of those, ones the reader fetched itself), `disk_waits` (ones it waited for, being read ahead), `readahead_chunks`, `readahead_used`, `readahead_wasted`, `readahead_notes`, `readahead_dropped`, `indexes`, `writes_queued`, `writes_written`, `writes_waited`, `writes_drained`.

Measured (native, 4 G scheduler slots of the 8500 boot; 8.2 G of the beige G3's Mac OS 9.2.1 boot, an HFS+ disk): chunk reads the guest had to wait for.

| | 8500, System 7.6 | G3, Mac OS 9.2.1 |
|---|---:|---:|
| no cache (every sector a host read) | 3,577 reads | |
| image cache only (`readahead = off`) | 280 | 1,054 |
| `sequential` | 144 | 524 |
| `files` | 24–32 fetched + 4–12 waited | 134–180 fetched + 1–29 waited |

The screens at the end were identical in every mode, and natively the boot took the same time within noise (1–2 %). From a UDIF copy of the 8500's disk the image cache holds the same 18.4 MB a raw image does with read-ahead off (a compressed chunk once, not decoded and again in pieces), and `files` read-ahead leaves 38 fetched + 7 waited.

In the browser (`perf-boot-governor`, the 8500 boot under the default pacing with the translation tier; seconds until the guest had retired 2 G and 4 G instructions, median of three runs from the raw image, two from a UDIF copy of it):

| | before the image cache | cache only (`readahead = off`) | cache and read-ahead (`files`) |
|---|---:|---:|---:|
| raw image, 2 G / 4 G | 43.2 / 82.4 | 35.0 / 69.8 | 34.3 / 69.0 |
| UDIF copy, 2 G / 4 G | 37.2 / 71.5 | 38.6 / 74.0 | 36.6 / 71.1 |

The cache is what the raw image needed: every sector read had been a round trip to the OPFS thread, and a compressed image already went through a cache of decoded chunks. Read-ahead cuts the chunks the guest waits for from about 280 to 80–100 in the browser too, but on this boot that is within the noise: what is left of the governor's slow-downs is not the disk. Decoding is cheap at this scale — about 0.4 ms per 64 KB chunk of zlib in wasm, 2.5 ms of xz.

Where the disk is the work, the difference is large. In the browser (`perf-disk-copy`: the 8500, booted from an xz UDIF copy of its disk, duplicates its System Folder in the Finder — 37 MB in 326 files, every block read from the image and written to the delta; seconds from Cmd-D to the last write, three runs each):

| | runs | median |
|---|---|---:|
| before | 80.2, 84.9, 80.7 | 80.7 |
| image cache and write-behind (`readahead = off`) | 11.6, 12.7, 15.0 | 12.7 |
| and read-ahead (`files`) | 11.9, 11.9, 11.1 | 11.9 |

Almost all of it is the writes. Before, the delta was written a block at a time, each a round trip to the OPFS thread on the emulator thread: 76,000 of them. Write-behind takes them off the emulator thread and writes runs of up to 256 KB; with block-at-a-time write-behind the copy still took 43 s. Read-ahead cuts the chunks the guest waits for from 621 to about 115 but saves under a second here. Natively the same copy takes 17.7 s before and 16.0 s with everything (two runs each).
