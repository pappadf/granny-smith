# Byte sources, the chunk cache and the format registry

Owning files: `src/core/storage/source.{h,c}`, `src/core/storage/source_cache.c`
(the chunk cache, the image cache and the scratch root), `src/core/storage/format_registry.{h,c}`,
`src/core/storage/image_chunkmap.{h,c}` (the chunk-map engine), the container
formats that register in the table (`image_udif`, `image_ndif`, `image_qcow2`,
`image_moof`, `image_dc42`), and the type's definition in
`src/peeler/include/peeler.h`.

## 1. Responsibilities & design

Everything the emulator reads that is not guest RAM — a disk image on the
host, the payload of a DiskCopy 4.2 file, the decoded disk inside an NDIF or
UDIF image, a file on an HFS volume, a member of a zip — is a **byte source**:
`read(offset, len)` plus a size, a stable identity (the *key*) and a cost
*tier*. Formats are adapters between sources and *namespaces*
([../vfs/namespace.md](../vfs/namespace.md)), and nesting is alternating the
two:

```
host file roms.zip                              source (random)
  └─ zip namespace                              list members
       └─ open("System 7.sit")                  source (random: stored, or stream: deflated)
            └─ sit namespace                    list entries
                 └─ open("Disk Tools.img")      source (earned: decoded as far as read)
                      └─ DC42 view              source
                           └─ disk namespace    partition1
                                └─ open("System") source
```

The storage engine ([storage.md](storage.md)) reads its *base* through a
source, so any read-only source is a writable disk: the delta takes the
writes, whatever the base is.

Peeler (`src/peeler/`) is the lowest layer and must build on its own, so it
defines the type (`peel_source_t`); the core adopts it unchanged
(`typedef peel_source_t source_t`). An archive member peeler opens is
therefore a source the storage engine can mount with no adapter.

## 2. Key types & files

| Type / function | File | Purpose |
|---|---|---|
| `source_t`, `source_ops_t` | `source.h` (= `peel_source_t`) | read / size / key / tier / close; reference counted |
| `source_tier_t` | `source.h` | `RANDOM`, `INDEXED`, `EARNED`, `STREAM`, `WHOLE` |
| `source_host` | `source.c` | a host file, `pread`, thread-safe; opened through `open_regular_file` (`storage_util.c`), the one host opener the host VFS backend and `read_file` share: regular files only, non-blocking open so a FIFO is refused rather than waited on |
| `source_view`, `source_memory` | `source.c` | offset window; bytes in memory |
| `source_open_path` | `source.c` | open a path's data / resource fork / Finder info through the installed opener |
| `source_cached` | `source_cache.c` | the image cache: a disk image's bytes in its natural units, thread-safe |
| `source_chunk` | `source.h` (the optional `chunk` op) | a source's natural unit: a compressed run, or all zeros |
| `source_locked` | `source_cache.c` | serialise reads of a source that is not thread-safe |
| `source_scratch_sink` | `source_cache.c` | where peeler's compressed forks decode to |
| `chunk_cache_t` | `source_cache.c` | LRU of decoded chunks with coalescing, memory only |
| `image_scratch_dir` | `source_cache.c` | the scratch root (`GS_STORAGE_CACHE`) |
| `format_t`, `format_unwrap` | `format_registry.c` | the one table of formats; each container's row is its own module's (`udif_format`, `ndif_format`, `qcow2_format`, `moof_format`, `dc42_format`, `lisaem_format`) | <!-- lint-allow: LisaEm -->
| `cm_new`, `cm_add`, `cm_publish` | `image_chunkmap.c` | the chunk-map engine the three chunked formats share |
| `ndif_source_open`, `udif_source_open`, `qcow2_source_open` | `image_ndif.c`, `image_udif.c`, `image_qcow2.c` | NDIF / UDIF / QCOW2 as chunk-mapped sources |
| `udif_iter_t` | `image_udif.c` | the one walk of a UDIF block map, each chunk placed and bounds-checked (opener, verify, info) |
| `dc42_parse_header`, `dc42_write` | `image_dc42.c` | DiskCopy 4.2 (and the LisaEm ProFile variant): header, row, identity, export writer | <!-- lint-allow: LisaEm -->
| `moof_source_open` | `image_moof.c` | a MOOF's GCR tracks decoded to a DiskCopy 4.2 image in memory |

## 3. Behaviour/algorithms

### 3.1 Identity

A key names the bytes a source serves, so caches and the writable-image
check can compare sources that were reached by different routes.

- A host file: its `realpath` plus size and mtime (`/m/disk.img@1474560:1727712000`).
  A changed file is a different key, so nothing cached from the old one is served.
  In the browser, WasmFS gives a file in OPFS the time it was loaded as its
  mtime, so across a reload only the path and size are identity:
  `source_key_same_source` compares keys that way there and exactly natively.
- A view: its parent's key and the range, or a key the adapter chooses
  (a DiskCopy payload is `<key>#dc42`, a LisaEm ProFile image's 532-byte <!-- lint-allow: LisaEm -->
  view `<key>#lisaem`, a decoded NDIF `<key>#ndif`, a decoded MOOF <!-- lint-allow: LisaEm -->
  `<key>#moof`).
- A member of a namespace: the parent's key and the member path
  (`<key>/partition1/Disk.img`, `<key>/System 7.sit/rsrc`).

`image_key_is_open_writable(key)` answers *true* for a key equal to, or
inside, the key of an image attached writable, which is what keeps the VFS
from serving a stale base while the guest writes to its delta: it mounts
the image's live view instead (`image_live_source`), whose key,
`live:<n>:<key>`, is deliberately not inside the image's, and new for
every view, so no cache keyed on one serves another's bytes.

### 3.2 Tiers

The tier is advisory but honest; callers make policy from it. A view has its
parent's tier. A stored archive member is `RANDOM`; an NDIF/UDIF chunk map
and a BGZF gzip are `INDEXED`; a deflated zip member, a plain gzip, a
compressed StuffIt or Compact Pro fork and a BinHex fork are `EARNED` --
decoded a buffer at a time as reads reach them, into a sink that keeps what
was decoded -- and `RANDOM` once the sink holds all of it. A decode-through
wrapper is
`EARNED`. A listing (`vfs_listing_expandable`) probes what is cheap to read
now (`INDEXED` or better) as it is and leaves a member that only a decode
could answer for unknown; `vfs_is_expandable` (`files.expandable`, what
opening such a member asks) decodes a compressed member of at most 64 MB to
probe it (one pass into the sink serves both its head and its tail), so a
disk inside a `.sit.hqx` or a deflated zip member is offered like a stored
one; a larger member is not decoded and is not expandable.  A verdict is
cached by the source's key, so a later listing answers it at once.

### 3.3 Path opening

The storage engine and the ROM loader open what the user named through
`source_open_path(path, fork)`. The VFS installs itself as the opener at
start-up, so a path may continue through an image or an archive
(`outer.img/partition1/inner.img`, `roms.zip/Plus.rom`). With no opener
installed — a unit test — a path is a host file, and its resource fork and
Finder info come from an AppleDouble companion (`._NAME`, or the legacy
`%NAME`) or a raw `NAME.rsrc`.

### 3.4 The format registry

One table replaces the image opener's, the VFS mount probe's and SCSI media
validation's probe orders. Wrappers (source → source) are built in and tried
first, in a loop, so any nesting unwraps: UDIF (by its trailer), NDIF (by the
resource fork's `bcem` map), QCOW2 (by its `QFI\xfb` header), MOOF (by its
`MOOF FF 0A 0D 0A` magic; its tracks decode to a DiskCopy 4.2 image, which
the next round peels: `moof+dc42`), DiskCopy 4.2 (by its header; a LisaEm ProFile image <!-- lint-allow: LisaEm -->
— 20 tag bytes per block — is its own row, `lisaem`, tried first: it <!-- lint-allow: LisaEm -->
re-orders the blocks and folds the tags back in), and peeler's
BinHex, MacBinary and gzip. Namespace formats (a disk, an archive) register
at start-up from the VFS. Detection reads a bounded probe: 64 KiB of head,
64 KiB of tail and, for NDIF, the resource fork. A row carries what the
layers above need to know of its format as flags and fields, never as a
name to compare: whether its container keeps a DiskCopy identity, whether
its input is a capture, whether a detected file that will not open is no
disk at all, its label and the reason a failure gives (`format_t.why`).

`format_open_namespace` unwraps, detects a namespace format and opens it;
when the payload of a peeler wrapper is no tree (an application in a `.bin`),
the wrapper itself is shown as a one-file namespace.

### 3.5 NDIF, UDIF and QCOW2

All three formats describe the decoded disk as runs of sectors: zero-fill, a raw
copy of a data-fork range, or a compressed range (ADC; zlib for UDIF). The
chunk-mapped source validates every run when it opens (inside the image,
inside the data fork, a codec we implement, under 64 MiB), then serves a
read run by run: zeros, a direct read, or a decode of the whole run. It
holds nothing itself; it reports its runs as its units (the `chunk` op), and
the image cache over it (§3.7) holds a compressed run whole and a zero run
not at all, so a run is decoded once. Nothing is written to a scratch file
and the decoded disk never exists whole. The engine (`image_chunkmap.c`)
is format-blind: each format builds its map in its own module and decodes
its own compressed runs (`cm_decode_fn`). The UDIF per-table CRC-32 is not checked (it covers a whole
table, and tables are decoded piecemeal); zlib chunks carry their own
integrity through the deflate stream's structure. A QCOW2 map is built from
its cluster tables: one run per allocated or compressed cluster, adjacent raw
clusters merged, nothing for an unallocated or zero cluster (a gap reads as
zeros) — see [image.md](image.md).

### 3.6 The chunk cache

A bounded LRU of variable-sized chunks keyed by (source key, chunk index),
in memory only. When two threads ask for the same absent chunk — the guest
reading a disk while the I/O worker exports it — one fetches and the other
waits for it. An evicted chunk is dropped and fetched again when next read.
Its one product instance is the image cache's store (§3.7), whose budget is
a setting at run time (`files.cache.image_mb`; §4): a smaller budget evicts
at once.

### 3.7 The image cache

A disk image's decoded bytes are read through one cache, whoever reads them:
`source_cached` wraps the end of the chain — the image opener over the
storage engine's base (after any DiskCopy, padding or tag view), the VFS's
disk namespace, the converter — and holds the bytes in the image chunk
cache (`chunk_cache_images()`, memory only, `files.cache.image_mb`, 128 MiB
by default). Its entries are the source's natural units, which views,
padding and the locked wrapper pass up from below (`source_chunk`): a UDIF,
NDIF or QCOW2 compressed run whole, decoded once; a raw run, or a source with
no units of its own (a raw image), in 64 KiB pieces (`SOURCE_CACHE_CHUNK`);
a zero run or a gap served as zeros and never held. So a sector read costs
one host read or one decode per unit, and a compressed image is held once,
not once decoded and again in pieces.

- It is thread-safe whatever it wraps: hits take only the cache's lock, and
  its own reads of the source are serialised.
- A read of a megabyte or more (a copy, an export, a consolidated
  checkpoint) takes its plain bytes straight from the source, adjacent plain
  units in one read, so a bulk read does not push out what is read often.
  Its compressed units still go through the cache: a 1 MiB UDIF chunk read
  in 1 MiB steps that straddle it is decoded once, not once per step.
- A unit that will not read whole (a bad sector in it, a file cut short) is
  not held, and the piece asked for is read alone, so only what is
  unreadable fails.
- Wrapping a cached source returns it. A cache over a key no other one holds
  starts cold: a host file's key (path, size, mtime to the second) cannot
  tell a file rewritten in the same second at the same size from the old.

### 3.8 Sinks

Peeler never allocates scratch space for a compressed fork itself: it fills
the sink the caller supplies. The core's sink keeps a fork of up to 8 MiB in
memory and a larger one in an unlinked-on-close file under
`image_scratch_dir()`.

### 3.9 "Not yet"

A source whose bytes are not all at hand -- a remote file still downloading
-- answers a read with `GS_EAGAIN` and implements the optional `poll` op,
which waits until a read may make progress. `source_poll` asks the
nearest source in the parent chain that has one (a view of a remote file
polls the file; the locked wrapper forwards to what it wraps), and answers
0 at once for sources that never say "not yet". `source_read_exact`
waits `GS_EAGAIN` out with it, so every reader built on it -- the storage
engine, the chunk cache, peeler's decoders -- works over such a source
unchanged; a source that keeps refusing without progress is given up on
rather than spun on.

### 3.10 Threads

A host source may be read from any thread, and so may a cached one (§3.7).
Other sources are not thread-safe: the storage engine wraps a base that is
not cached in `source_locked`, as the registry does for every peeler
payload, since an export streams the base on the I/O worker while the guest
reads it. A cached base gets no lock over it, which would make the guest's
hits wait behind the export's reads.

## 4. Object-model / shell surface

- `files.cache` — the image cache:
  `image_mb` (read-write), `image_budget_mb`, `image_memory_bytes`,
  `image_hits`, `image_misses`, `image_evictions` (units read from it; read
  or decoded from the image; dropped for room), and `image_direct_bytes`
  (bytes bulk reads took past it).
- `<bay>.image.encoding` reports each image's wrapper chain (`raw`,
  `dc42`, `bin+ndif`, …); the VFS listing's `expandable` flag comes from
  `format_is_namespace`.

## 5. Checkpointing

An image persists the path its caller named (not a decoded copy's), and a
restore opens that path again through the resolver, so an image inside an
archive or another image restores the same way. It persists its source's key
too. A quick checkpoint holds only the image's delta, so its disk is the base
plus that delta: the restore compares the reopened base's key with the saved
one (`source_key_same_source`) and refuses a base that is no longer the same
bytes, naming both keys. A consolidated checkpoint carries every block, so
its base is not compared.

## 6. Testing

- Unit: `peeler` (the source type, archives, resumable decoders), `source`
  (views, chunk-cache coalescing, eviction and run-time
  budgets, the detection budget, `GS_EAGAIN` and poll, key comparison),
  `udif` (and the image cache over a UDIF of every chunk type: a run held
  whole and decoded once, a zero run not held, a chunk larger than a bulk
  read decoded once), `ndif`, `storage` (the base as a source).
- Integration: `image-udif` (with `files.cache`), `image-export-raw`,
  `image-hfs-traverse`, `vfs-rsrc`, `archive-fork-unpack`,
  `checkpoint-base-identity` (a replaced base is refused), and three rows
  whose consumers open nested sources: `image-nested-boot` (a Plus boots a
  floppy image held as a file in an HFS image), `image-ndif-in-hfs` (an NDIF
  inside an HFS image attached as a CD-ROM) and `rom-from-archive` (a ROM
  read out of a zip member).  `tests/integration/lib/make-hfs-volume.py`
  builds their HFS volumes, NDIF files included, from the specs.
- e2e: `checkpoint-resume.spec.ts` resumes a machine with a floppy attached
  across a reload (the OPFS time stamp case).

## 7. Known debts

- A source's key is not length-bounded (a 128-byte bound was considered);
  deep nesting makes long keys.
- The UDIF per-table checksum is not verified (§3.5).

## 8. See also

[../vfs/namespace.md](../vfs/namespace.md), [storage.md](storage.md),
[image.md](image.md), [../../../guide/peeler.md](../../../guide/peeler.md).
