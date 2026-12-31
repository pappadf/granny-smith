# Target Filesystem Access (APM, HFS, UFS, MFS, ISO 9660)

Granny Smith can read the **contents of a guest disk image** — its partition
map and the files inside its HFS or UFS volumes — without booting the guest or
SCSI-attaching the disk. This is a host-side, **read-only** facility built on
plain block reads against an `image_t`; it never runs guest driver code, parses
no guest page tables, and touches no live machine state.

It exists so tooling and the shell can answer questions like "what partitions
does this image have?" and "give me the bytes of `/etc/motd` (or a resource
fork) out of this volume" cheaply and deterministically.

```
shell / web terminal     files.partmap | files.identify | files.ls | files.list | files.cat | files.cp
        │                  web Filesystem tree → files.list (image descent)
        ▼
  VFS resolver  ───────  path normalise + descent + auto-mount cache   (src/core/vfs/vfs.c)
        │
   ┌────┴───────┐
 host backend   image backend  ── one mount per image; routes per-partition
 (host_vfs.c)   (image_vfs.c)
                    │
        ┌───────────┼───────────────┐
   APM parser    HFS walker      UFS walker
 (image_apm.c)   (fs_hfs.c)      (fs_ufs.c)
        └───────────┬───────────────┘
              byte sources (source.h) ── an image (image_source), a file
                                         inside another volume, an archive member
```

Everything under the source line is byte-offset parsing; the filesystem
walkers never see anything but bytes from their source.

---

## 1. Responsibilities & design

The **VFS layer** (`src/core/vfs/vfs.h`) gives the shell's filesystem commands a
small backend interface instead of calling libc directly. Two backends ship:

- **host** (`host_vfs.c`) — ordinary POSIX paths (the browser's OPFS, or the
  native filesystem in headless builds). Stateless; its `ctx` is always `NULL`.
- **image** (`image_vfs.c`) — paths that descend *into* a disk image. Its `ctx`
  is an `image_mount_t*` from the auto-mount cache.

A path resolver (`vfs_resolve` / `vfs_resolve_descend`) routes between them
transparently, so a single path can cross the host→image boundary:

```
ls /opfs/disks/aux.img/partition4/etc/motd
       └──── host path ────┘└── in-image tail ──┘
```

The backend vtable (`vfs_backend_t`) is the whole contract:

```c
typedef struct vfs_backend {
    const char *scheme;                 // "host" or "image"
    uint32_t flags;                     // VFS_BE_* capabilities
    int  (*stat)(void *ctx, const char *path, vfs_stat_t *out);
    int  (*lstat)(void *ctx, const char *path, vfs_stat_t *out); // optional
    int  (*opendir)(void *ctx, const char *path, vfs_dir_t **out);
    int  (*readdir)(vfs_dir_t *d, vfs_dirent_t *out);   // 0=eof,1=entry,<0 err
    void (*closedir)(vfs_dir_t *d);
    int  (*open)(void *ctx, const char *path, vfs_file_t **out);
    int  (*read)(vfs_file_t *f, uint64_t off, void *buf, size_t n, size_t *nread);
    void (*close)(vfs_file_t *f);
    // Writers: NULL on a read-only backend (VFS_BE_RDONLY), which vfs.c
    // refuses with -EROFS; only the host backend mutates.
    int  (*mkdir)(void *ctx, const char *path);
    int  (*unlink)(void *ctx, const char *path);
    int  (*rename)(void *ctx, const char *src, const char *dst, unsigned flags);
} vfs_backend_t;
```

`vfs_stat`/`vfs_opendir`/`vfs_open`/`vfs_mkdir`/`vfs_rename` are the
convenience wrappers that combine resolution with a backend call and are the
primary entry points for shell commands.

---

## 2. Key types & files

| Path | Role |
|------|------|
| `src/core/vfs/vfs.{c,h}` | VFS backend interface, path resolver, convenience wrappers, cwd |
| `src/core/vfs/host_vfs.c` | Host (POSIX/OPFS) backend |
| `src/core/vfs/image_vfs.{c,h}` | Auto-mount cache + image backend; in-image path parsing; partition routing |
| `src/core/vfs/vfs_class.{c,h}` | The `files` node: its member table and `files_init`, `files.ls` / `list` / `cat` / `mkdir`, `identify`, copies, the transfer window, `files.mounts` |
| `src/core/storage/image_apm.{c,h}` | Pure APM parser |
| `src/core/storage/image_volume.{c,h}` | `volume_sniff`: the one APM / HFS / HFS+ / HFSX / MFS / UFS / ISO 9660 classifier (registry detector, VFS open, `files.identify`, wrapper sniff, UDIF table name) |
| `src/core/storage/mac_disk_layout.h` | DDM, APM entry and volume-header field offsets and every volume signature, shared by the parser, the wrapper, the classifier and the readers |
| `src/core/vfs/fs_hfs.{c,h}` | HFS catalog + Extents Overflow walker, fork reader; its `fs_ops_t` |
| `src/core/vfs/fs_ufs.{c,h}` | UFS-1 superblock + inode walker, file reader; its `fs_ops_t` |
| `src/core/vfs/fs_mfs.{c,h}` | MFS directory + allocation-map reader, fork reader; its `fs_ops_t` |
| `src/core/vfs/fs_iso9660.{c,h}` | ISO 9660 descriptor + directory reader (Joliet, Rock Ridge), file reader; its `fs_ops_t` |
| `src/core/macroman.{c,h}` | MacRoman → UTF-8 transcoder (shared) |
| `src/core/storage/storage_class.{c,h}` | The image tools under `files`: `create`, `partmap`, the UDIF writer, `convert`, `verify`, `files.cache` |
| `src/core/shell/cmd_cp.c` | `cp` (VFS-backed, supports image→host) |
| `src/core/storage/image.{c,h}` | Underlying disk image; `image_source()`, the byte source the walkers read an image through |

See also: `docs/internals/core/storage/image.md` (image container & delta storage), `docs/internals/core/peripherals/scsi.md`
(attaching images to the guest), and `docs/internals/core/lua/lua.md` (the terminal and the script language over the object model).

## 3. Behaviour

### 3.1 Partition tables — Apple Partition Map (APM)

**Source:** `src/core/storage/image_apm.{c,h}`, a parser over a byte source
(an open image's is `image_source(img)`), so unit tests link it with the
source layer alone.

APM media uses **512-byte logical blocks** (`APM_BLOCK_SIZE`). The on-disk
layout the parser understands:

| Block | Contents |
|-------|----------|
| 0     | Driver Descriptor Map (DDM). May declare a non-512 block size; we do not honour that — every APM medium we care about uses 512. Not parsed beyond being skipped. |
| 1..N  | Partition map entries, one per 512-byte block. Entry 1 (block 1) carries `pmMapBlkCnt`, the count of entries. |

Each entry is parsed big-endian (`be16`/`be32` done by hand, no host
`htonl` dependency) at these offsets:

| Offset | Field | Meaning |
|--------|-------|---------|
| `0x00` | `pmSig` | signature `"PM"` (`0x504D`) |
| `0x04` | `pmMapBlkCnt` | number of partition-map blocks (entry 1 only is read for the count) |
| `0x08` | `pmPyPartStart` | partition start, in 512-byte blocks |
| `0x0C` | `pmPartBlkCnt` | partition size, in 512-byte blocks |
| `0x10` | `pmPartName` | 32-byte name |
| `0x30` | `pmParType` | 32-byte type string |
| `0x58` | `pmPartStatus` | status flags |

**Filesystem classification** (`image_apm_classify_type`) maps the type string
to an `apm_fs_kind`, case-insensitively:

| `pmParType` | `apm_fs_kind` |
|-------------|---------------|
| `Apple_HFS`, `Apple_HFSX` | `APM_FS_HFS` |
| `Apple_UNIX_SVR2` | `APM_FS_UFS` (A/UX) |
| `Apple_partition_map` | `APM_FS_PARTITION_MAP` |
| `Apple_Driver*` | `APM_FS_DRIVER` |
| `Apple_Free` | `APM_FS_FREE` |
| `Apple_Patches` | `APM_FS_PATCHES` |
| (anything else) | `APM_FS_UNKNOWN` |

(`APM_FS_MFS` and `APM_FS_ISO9660` also exist, for a bare volume of that
kind; no partition map entry classifies as either.)

**Safety / robustness:**

- `image_apm_probe_magic(block1)` (defined in `image_volume.c`) is the cheap sniff used before committing to a
  full parse: signature `"PM"` plus a plausible `pmMapBlkCnt` in `1..256`.
- The map length is capped at `APM_MAX_PARTITIONS = 256` to protect against a
  corrupt `pmMapBlkCnt` driving a huge allocation. Real Apple media never
  exceeds ~64 entries.
- A per-entry signature mismatch or buffer exhaustion stops the walk and returns
  the **partial** table rather than rejecting the whole map.
- `image_apm_parse_source` reads up to **257 blocks (~128 KB)** in a single
  read, capped to the source size so small fixtures still work.
  Over `image_source(img)`, an image whose geometry is not 512-byte blocks
  (a Lisa ProFile's 532) has no map: `image_read_bytes` refuses the read.

**Key types** (`image_apm.h`):

```c
typedef struct apm_partition {
    uint32_t index;          // 1-based, matches Apple convention
    uint64_t start_block;    // pmPyPartStart (512-byte blocks)
    uint64_t size_blocks;    // pmPartBlkCnt
    char     name[33];       // pmPartName, NUL-terminated
    char     type[33];       // pmParType, NUL-terminated
    uint32_t status;         // pmPartStatus
    uint32_t boot_size;      // pmBootSize: bytes of boot code (0: none)
    char     processor[17];  // pmProcessor ("68000", "powerpc")
    enum apm_fs_kind fs_kind;
} apm_partition_t;

typedef struct apm_table {
    uint32_t map_block_count;       // pmMapBlkCnt from entry 1
    uint32_t n_partitions;
    apm_partition_t *partitions;    // heap array, owned by caller
} apm_table_t;
```

Images **without** an APM (a bare 400K/800K/1.4M HFS floppy, or a raw HD volume)
are handled by the mount layer, which synthesises a single `partition1` covering
the whole image (see §3.4).

---

### 3.2 HFS reader

**Source:** `src/core/vfs/fs_hfs.{c,h}`. Read-only catalog walker plus an
Extents Overflow walker.

#### 3.2.1 Opening a volume

`hfs_open_source(source_t *src, uint64_t partition_byte_offset, uint64_t partition_byte_size)`
(an image's disk comes through `image_source(img)`):

- `partition_byte_offset` is `0` for a bare floppy, or `start_block * 512` for an
  APM partition. `partition_byte_size` caps every read.
- Reads the **Master Directory Block (MDB)** at byte offset **1024** within the
  partition; signature must be `"BD"` (`0x4244`) at MDB offset 0.

Geometry pulled from the MDB:

| MDB offset | Field | Use |
|------------|-------|-----|
| `0`   | `drSigWord` | `"BD"` signature |
| `18`  | `drNmAlBlks` | number of allocation blocks |
| `20`  | `drAlBlkSiz` | allocation block size (bytes) |
| `28`  | `drAlBlSt` | first allocation block, in 512-byte units → `alloc_block0_byte_off = partition_off + drAlBlSt*512` |
| `36`  | `drVN` | volume name (Pascal string, ≤ 28 bytes) |
| `130` | `drXTFlSize` | Extents Overflow file size |
| `134` | `drXTExtRec` | EO file's 3 inline extents |
| `146` | `drCTFlSize` | Catalog file size |
| `150` | `drCTExtRec` | Catalog file's 3 inline extents |

#### 3.2.2 Catalog: loaded into RAM, B-tree leaf scan

On open, the **Extents Overflow file** is loaded first (from its own inline
extents, `drXTExtRec`), then the **catalog file** is read fully into memory
through the fork reader — its three inline extents (`drCTExtRec`) and any
further extents the overflow file holds for file 4 — and the B-tree **leaf
chain** is walked (`fLink`-linked, node kind `0xFF`); every folder/file record
is flattened into `vol->records[]`. The records are ordered by parent CNID
(the catalog's own key order: a well-formed catalog needs no sort) and
indexed per parent, so a lookup or a listing finds its folder's records by
binary search and scans only those. The root directory is `HFS_ROOT_ID = 2`. File records yield: CNID, valence (folders), the data and
resource fork descriptors, and the 32-byte Finder info (16 `FInfo` + 16
`FXInfo`).

All four B-trees (HFS and HFS+ catalog and Extents Overflow) go through one
walker, `hfs_btree_walk_leaves()`: it owns the forward-link cycle bound, the
leaf-kind check and the record-offset table, and hands each record to the
tree's parser. A record that is out of its node or that the parser rejects is
dropped, counted (`hfs_malformed_records()`), and logged once per tree — e.g.
"HFS+ catalog: 1 malformed record(s) skipped; the files they describe will not
be found".

#### 3.2.3 Forks and the Extents Overflow file

A `hfs_fork_t` carries the logical size, the inline extents (3 used by HFS,
8 by HFS+), and the `(file_id, fork_type)` key needed to chase overflow
extents:

```c
typedef struct hfs_fork {
    uint64_t logical_size;
    uint32_t file_id;     // CNID of the owning file (0 for ad-hoc forks)
    uint8_t  fork_type;   // 0x00 = data fork, 0xFF = resource fork
    struct { uint32_t start_ablock; uint32_t num_ablocks; } extents[HFS_FORK_EXTENTS]; // 8
} hfs_fork_t;
```

`hfs_read_fork` reads a fork at any logical offset:

1. **Inline extents** — the extents from the catalog record are applied
   first (`fork_read_extent` reads the overlapping slice of each and advances
   the walk past it).
2. **Extents Overflow (EO) file** — if the request spills past the inline
   coverage, the reader chases EO records. At open time the EO file is
   loaded from `drXTFlSize`/`drXTExtRec` and its leaf chain is parsed into a flat
   sorted list `vol->xt_records[]`. Each EO leaf record is keyed by a 7-byte key
   `forkType(1) + fileNumber(4) + startBlock(2)` and supplies 3 more extents.
   `find_xt_record(fork_type, file_id, need_block)` returns the highest-
   `start_block` record at or before the current logical block; records chain
   together until the request is satisfied. A record that lies wholly before
   the requested offset still advances the walk (in blocks, nothing copied),
   so a read that starts deep in a fragmented fork lands in the right record.
   The walk stops when a record advances nothing (a malformed chain), and
   visits at most as many records as the EO file holds.
3. **Tail** — anything still uncovered (a fork whose extents are missing, or a
   corrupt volume) zero-fills to honour the `logical_size` contract.

> Consulting the Extents Overflow file means **fragmented forks now read in
> full**. Previously the reader used only the 3 inline extents and silently
> zero-filled the remainder, which corrupted any structure living deep in a fork
> — most visibly a resource fork's map area at the high end of the data. That
> limitation is gone.

#### 3.2.4 Filenames: MacRoman → UTF-8 and the `/`↔`:` swap

- Catalog names are transcoded from **MacRoman to UTF-8** via
  `macroman_to_utf8()` in `src/core/macroman.{c,h}` (a standalone
  translation unit so a future resource-fork parser or HFS+ walker can share the
  128-entry table without depending on `fs_hfs.c`).
- HFS uses `:` as its on-disk path separator and allows `/` **freely inside
  filenames**; the VFS uses `/` as the separator. To make slashed names
  addressable, the reader swaps the two characters on the boundary:
  - **Outbound** (`fill_dirent`): `/` bytes in an HFS name surface through the
    VFS as `:` — so a file named `MacTest cx/ci` on disk lists as
    `MacTest cx:ci`.
  - **Inbound** (`macroman.c`): name comparison takes `/` and `:` as the same
    character, so a path component containing `:` matches the on-disk name
    containing `/`. Classic HFS and MFS compare as the File Manager does
    (`macroman_name_key` / `macroman_name_eq`): both names in MacRoman, folded
    by `macroman_fold` — a–z and the 13 accented letters that have a capital
    (`café` finds `CAFÉ`, `œuvres` finds `Œuvres`; `crème` and `CRÈME` stay
    distinct, as on the volume). HFS+ (Unicode names) keeps `mac_name_eq`,
    which folds ASCII and the Latin-1 small letters. MFS shows names the same
    way (`mac_name_to_vfs`).

  There is no aliasing risk: `:` cannot legally appear in an on-disk HFS name, so
  the mapping is one-way unambiguous, and names without `/` are unaffected.

#### 3.2.5 HFS API (`fs_hfs.h`)

```c
hfs_volume_t *hfs_open_source(source_t *src, uint64_t part_off, uint64_t part_size);
void          hfs_close(hfs_volume_t *vol);
const char   *hfs_volume_name(const hfs_volume_t *vol);

int hfs_lookup(hfs_volume_t *vol, const char *const *components, size_t nc,
               hfs_dirent_t *out);   // nc==0 → root; 0 hit, -ENOENT miss

hfs_dir_iter_t *hfs_opendir_cnid(hfs_volume_t *vol, uint32_t parent_cnid);
int             hfs_readdir_next(hfs_dir_iter_t *it, hfs_dirent_t *out); // 1/0/<0
void            hfs_closedir_iter(hfs_dir_iter_t *it);

int hfs_read_fork(hfs_volume_t *vol, const hfs_fork_t *fork,
                  uint64_t off, void *buf, size_t n, size_t *nread);
```

#### 3.2.6 HFS scope & limitations

- Covers 400K/800K/1.4M floppies with no partition map, HFS and HFS+
  partitions inside an APM image, bare HFS+/HFSX volumes, and HFS+ embedded
  in a classic HFS wrapper (`drEmbedSigWord`).
- Data fork, resource fork, and the 32-byte Finder info are all readable.
- HFS and HFS+ share one handle: `hfs_open_source` sniffs the signature at volume
  offset 1024 (`BD`, `H+`, `HX`) and routes to the classic or the Plus parser
  (8 inline extents, UTF-16 names).
- The walker reads through a byte source, so a volume
  may be a partition of a host image, a file inside another volume, or an
  archive member ([../vfs/namespace.md](namespace.md)).
- The catalog follows its overflow extents like any fork. The EO file is
  loaded from its own inline extents only: it never has overflow extents of
  its own.

---

### 3.3 UFS, MFS and ISO 9660 readers

#### 3.3.1 UFS (A/UX)

**Source:** `src/core/vfs/fs_ufs.{c,h}`. Read-only UFS-1 walker targeting
A/UX 3.0.x.

- `ufs_open_source(src, partition_byte_offset, partition_byte_size)` reads the **BSD FFS
  superblock at offset 8192** (`UFS_SBOFF`) and validates `FS_MAGIC`
  (`0x011954`), big-endian only: A/UX writes big-endian on 68k, and
  `ufs_probe_source` (the cheap pre-check, reading only the 4-byte magic) accepts
  exactly what `ufs_open_source` can open.
- Targets the `Apple_UNIX_SVR2` APM entries a period A/UX install writes.
- **Inode layout is 4.3BSD-Tahoe**: the 32-bit `di_size` lives at inode offset
  **12** (not 8) — Tahoe used `quad_t val[0]` for `di_rdev` and `val[1]` for
  size, and A/UX inherited that. Files > 4 GiB are unsupported.
- Block addressing follows **direct (12) + single-indirect + double-indirect**
  pointers. Triple-indirect is unimplemented (no current fixture needs it).
- Root inode is `UFS_ROOT_ID = 2`. Inodes are read **on demand** (no full
  in-RAM snapshot, unlike HFS) — suited to large volumes with sparse access.
- Names are 8-bit clean and passed through unchanged. Symbolic links are
  *reported* (`is_symlink`) but **not followed** — callers see the link itself.

#### 3.3.2 UFS API (`fs_ufs.h`)

```c
bool          ufs_probe_source(source_t *src, uint64_t part_off, uint64_t part_size);
ufs_volume_t *ufs_open_source (source_t *src, uint64_t part_off, uint64_t part_size);
void          ufs_close(ufs_volume_t *vol);

int ufs_lookup(ufs_volume_t *vol, const char *const *components, size_t nc,
               ufs_dirent_t *out);   // nc==0 → root; -ENOTDIR on non-dir mid-path

ufs_dir_iter_t *ufs_opendir_ino(ufs_volume_t *vol, uint32_t ino);
int             ufs_readdir_next(ufs_dir_iter_t *it, ufs_dirent_t *out); // skips "." ".."
void            ufs_closedir_iter(ufs_dir_iter_t *it);

int ufs_read_file(ufs_volume_t *vol, uint32_t ino,
                  uint64_t off, void *buf, size_t n, size_t *nread);
```

#### 3.3.3 MFS (64K ROM floppies)

**Source:** `src/core/storage/image_mfs.{c,h}`. The Macintosh File System of
System 1 to 3 (400K floppies), per Inside Macintosh II: the master directory
block at block 2 (`drSigWord` `0xD2D7`), the allocation block map packed
12 bits an entry after it, and one flat file directory. MFS has no folders --
the Finder kept those in its Desktop file -- so a bare MFS volume is a
synthetic `partition1` whose root holds every file. Both forks and the 16
bytes of Finder info (`flUsrWds`) are served; names are MacRoman shown as
UTF-8 with `/` as `:` and matched as on HFS (`mac_name_to_vfs`, `mac_name_eq`). The directory and the map are read at
open; a fork read walks its allocation chain and refuses a block met twice,
so a corrupt map with a cycle in it is an error, never the same bytes again.

#### 3.3.4 ISO 9660

**Source:** `src/core/storage/image_iso9660.{c,h}`. CD-ROM images that are
not HFS: the primary volume descriptor at sector 16 (`CD001`), directory
records in both byte orders that never cross a sector. Names come from the
best description on the disc -- Joliet (UCS-2, preferred), Rock Ridge `NM`
entries, else the ISO name less its `;1`; a `/` in a Joliet or Rock Ridge
name shows as `:`. A Joliet name can hold any character, so it is matched
as an HFS name is (`mac_name_eq`: `été.txt` finds `ÉTÉ.txt`); plain ISO and
Rock Ridge names are matched case-blind over ASCII only. Apple's extensions to ISO 9660
are read too: the associated file (a directory-record flag) is its file's
resource fork, and the `AA` system use entry -- or the original, length-less
`BA` form, and after a CD-XA record on an XA disc -- is its type, creator and
Finder flags, so `…/finf` reads and a copy out writes an AppleDouble sidecar.
Only the bundle and system flag bits are kept (the others meant something
else before System 7; Apple's own CD-ROM driver also filtered them), and the
record's existence bit reads as invisible.

A bare ISO 9660 disc is a synthetic `partition1`, like any bare volume. A
*hybrid* -- an APM or bare HFS disc that also carries an ISO volume
descriptor at sector 16 -- lists its partitions as usual plus one more root
entry, `iso9660`, the ISO side of the same bytes (`disc.iso/partition2/…` for
HFS, `disc.iso/iso9660/…` for ISO). The ISO side is not a `partitionN`
because it is not a map entry. Multi-extent and interleaved files are
skipped (not listed, logged at level 1) rather than misread, and the rest of
their directory still lists, and a Rock Ridge name continued into a `CE`
area falls back to the ISO name.

---

### 3.4 The glue — descent resolver + auto-mount cache

**Source:** `src/core/vfs/vfs.c` (resolver) and `src/core/vfs/image_vfs.{c,h}`
(auto-mount cache + image backend).

#### 3.4.1 Path descent

`walk_for_descent` (in `vfs.c`) normalises the input path (resolving `.`/`..`
against the shell cwd), then walks it left-to-right. The **first intermediate
segment that `stat`s as a regular file** is probed as an image; on success the
remaining path routes into the image backend. The byte length of the image-file
prefix becomes the split point, and the tail (`/partitionN/...`) is what the
image backend consumes.

Two resolver variants:

- `vfs_resolve` — strict. A path that *terminates* exactly at an image file is
  treated as the raw file (so `cat foo.img` dumps the raw blob).
- `vfs_resolve_descend` — used by `ls`/`cd`: a bare image path descends into the
  image's **partition-list root**, so `ls foo.img` lists `partition1…N` instead
  of erroring.

#### 3.4.2 In-image path grammar

`parse_image_path` (in `image_vfs.c`) splits the tail; `ns_disk.c` interprets
it for a disk image, driving each partition's filesystem through the
`fs_ops_t` its reader exports (`hfs_fs_ops`, `ufs_fs_ops`, `mfs_fs_ops`,
`iso_fs_ops`; declared in `namespace.h`), so the namespace never branches on
the filesystem:

```
/                              → mount root (lists partitionN)
/partitionN                    → partition root (a directory)
/partitionN/dir/file           → file/dir inside the volume
/partitionN/.../file/rsrc      → HFS resource fork of that file
/partitionN/.../file/finf      → 32-byte Finder-info blob of that file
```

- The first component must be `partitionN` (1-based, digits only), or
  `iso9660` on a hybrid disc. These root names are matched without regard to
  case (`Partition1`, `ISO9660`), like HFS names; the listing spells them in
  lower case.
- The other names the VFS synthesises — `rsrc`, `finf`, `_raw` — are matched
  case-sensitively.
- A `rsrc` / `finf` component names a fork only when the components before it
  name an existing **file**. Otherwise (a folder called `rsrc`, a name at the
  mount root) it is an ordinary name and the path resolves literally, so a
  real file or folder named `rsrc` still resolves. UFS partitions have no
  forks.
- A path may have at most `VFS_MAX_COMPONENTS` (128) components, the same cap
  the resolver applies; a deeper one is refused with `-ENAMETOOLONG`.

#### 3.4.3 Auto-mount cache

`image_vfs_acquire_mount` opens an image on first descent and caches it:

- The table holds up to **`IMAGE_VFS_MAX_MOUNTS` (16)** mounts — a build may
  override it with `-DIMAGE_VFS_MAX_MOUNTS=<n>`. When it is full, the least
  recently used idle mount (no open handle) is evicted; with every slot busy
  a new mount fails with `-ENOSPC`.
- Mounts are keyed by their source's key (`source.h`), which carries the
  file's size and mtime. A host file's mount is recorded under its canonical
  path (`realpath`; a path realpath reports missing is not mounted, and one
  it cannot resolve for another reason — a filesystem backend that cannot
  answer it — is mounted under the path as given). When the
  file changes, the next descent makes a new mount; the old one is dropped at
  once if idle, else marked **stale** (`files.mounts[n].stale`): its open
  handles keep working, nothing new reaches it, and the last handle to close
  drops it.
- On open it probes **APM first, then a bare HFS/HFS+, UFS, MFS or ISO 9660
  volume** by `volume_sniff_source` (`image_volume.c`), the classifier the
  format registry's disk detector and `files.identify` use too, so a disk the
  registry claims is one this open accepts (a UFS magic counts big-endian
  only, as `ufs_open_source` reads it). A bare
  volume gets a synthetic `partition1` covering the whole image, so the rest
  of the code treats it uniformly. If nothing matches → `-ENOTDIR` ("not a
  recognised image").
- Per-partition filesystem state is opened **lazily** on first access, at
  `start_block * APM_BLOCK_SIZE`. A filesystem that fails to open is tried
  again on the next access rather than remembered as broken.
- **Read-only**: the image backend is flagged `VFS_BE_RDONLY`; `vfs.c` refuses
  `mkdir`/`unlink`/`rename` on it with `-EROFS`.
- **Writable attach**: while the emulator holds the same file open writable
  — an attached hard disk or floppy — the guest's writes land in a delta a
  mount of the file cannot see. image_vfs asks `image_key_is_open_writable()`
  at each call: such a file is mounted instead over the disk's **live view**
  (`image_live_source`, a read view of the storage: its bitmap and cluster
  table copied, its own handle on the delta, taken on the emulator thread),
  read-only like every mount, and taken afresh whenever the guest has written
  since (`storage_changes`), so a listing shows what the guest wrote. The
  guest may be mid-update, so the volume can read inconsistent; the parsers
  fail such reads rather than trust them. Off the emulator thread (an I/O
  job) the live mount an earlier call there made serves, else `-EBUSY`.
  A mount of the file made before the attach answers `-EBUSY` to the handles
  still open on it. Read-only attaches (CD-ROM) do not conflict.
- A reference count tracks live dir/file handles so a mount is not torn down
  underneath them.

Partition enumeration at the mount root lists **all** partitions — including
ones that can't be descended into (`map`, `driver`, `free`, `patches`). Those
stat as empty read-only directories; `opendir` on them returns `-ENOTDIR`. Use
`files.partmap` for the full typed layout.

---

### 3.5 Capability matrix

| Area | Supported | Not supported |
|------|-----------|---------------|
| Partition map | APM (512-byte blocks, big-endian); synthetic single-partition for bare/raw HFS | GPT; DDM-declared non-512 block sizes |
| HFS | MDB + catalog B-tree (its overflow extents followed); 3 inline extents **plus Extents Overflow file** (fragmented forks read fully, at any offset); data/resource forks; Finder info; MacRoman→UTF-8; `/`↔`:` name addressing | — |
| UFS | UFS-1 / 4.3BSD-Tahoe, big-endian; direct + single + double indirect; root traversal; symlink reporting | triple-indirect; files > 4 GiB; symlink following |
| MFS | bare 400K-era volumes; flat directory; both forks; Finder info; cycle-safe allocation chains | Finder folder structure (it lived in the Desktop file) |
| ISO 9660 | primary descriptor; Joliet and Rock Ridge (`NM`) names; Apple associated files as resource forks; Apple `AA` / `BA` Finder info; bare discs; both sides of an APM or HFS hybrid (`iso9660` beside `partitionN`) | multi-extent and interleaved files; Rock Ridge `CE` continuation; ProDOS (`AA` id 1) file types |
| Mutability | read-only everywhere (`-EROFS`) | any write path into an image |
| Concurrency | a file the guest has attached writable is browsed read-only through the disk's live view (what the guest wrote) | a consistent snapshot of a volume the guest is changing |
| GUI | terminal commands (`files.*`); **read-only image descent in the Filesystem tree** (expand image → partitions → HFS/UFS contents); **Download** or **drag out** a file/folder from an image (copied via `files.cp`) | writing into an image from the tree (read-only) |

---

### 3.6 Resource forks as VFS paths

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
  associated file, archive members, and host files with an AppleDouble
  companion (`._NAME`, as `cp` out of an image writes one) serve `rsrc`;
  UFS partitions have no resource forks, and `<path>/rsrc/...` cleanly
  returns ENOENT there.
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

### 4.1 Shell / object-model commands

Partition inspection (`files.partmap` in `src/core/storage/storage_class.c`; the
rest in `src/core/vfs/vfs_class.c`):

| Command | Effect |
|---------|--------|
| `files.partmap <path>` | Parse and print the partition map as a text table. |
| `files.identify <path>` | What the file is, without descending, by the classifier the VFS mounts with (`volume_sniff`): its partition map (`map`), whether it is an ISO 9660 + APM or bare HFS-family hybrid (`hybrid`), its Mac OS volumes as the attached disk numbers them (`volumes`), which kinds of drive take it (`fits`), and more (see `image_kind.md` §4). |
| `files.mounts[n]` | The currently-cached auto-mounts, indexed by a never-reused mount serial: `path`, `format`, `partitions`, `refcount`, `busy`, `stale`. |
| `files.mounts.find <path>` | The serial `n` of the mount caching `path`, or -1. |
| `files.mounts[n].unmount` | Force-close a cached auto-mount. |

Content access (`src/core/vfs/vfs_class.c`, `src/core/shell/cmd_cp.c`):

| Command | Effect |
|---------|--------|
| `files.ls [path]` | List a directory (names to stdout) — descends into images, partitions, and HFS/UFS directories. Defaults to the cwd. |
| `files.list [path]` | Like `files.ls`, but returns a list `[{name, kind, size, rsrc_size, mtime, expandable}]` (`expandable` nil for a compressed archive member, which `files.expandable` decides) instead of printing (`size`: a Mac file's data fork, `rsrc_size`: its resource fork, 0 where there is none; a host file's is the one in its `._NAME` companion; `mtime`: Unix seconds, 0 when unknown; HFS/MFS dates are converted from the 1904 epoch). Same descent rules. This is what the web Filesystem tree calls to expand a disk image. |
| `files.cat <path>` | Dump a file's bytes — data fork, or `…/rsrc` resource fork, or `…/finf` Finder info. |
| `files.mkdir <path>` | Create a directory — **host paths only** (an image path is an error, `EROFS`). An existing directory is success. |
| `cp <src> <dst>` | Copy a file/tree, including *out of* an image into OPFS. |

Example session:

```
> files.partmap /opfs/disks/aux.img
format: APM (512B blocks, 81920 total)
  #  Name              Type             Start   Size  FS
  1  Apple            Apple_partition_map   1     63  map
  2  Macintosh        Apple_Driver43       64     32  drvr
  3  MacOS            Apple_HFS            96  20480  HFS
  4  Root             Apple_UNIX_SVR2   20576  61344  UFS

> files.ls /opfs/disks/aux.img/partition4/etc
motd
passwd
...

> files.cat /opfs/disks/aux.img/partition4/etc/motd
Welcome to A/UX

> files.cat "/opfs/disks/sys7.img/partition3/System Folder/Finder/rsrc"   # resource fork
```

A file whose on-disk HFS name contains `/` is addressed by substituting `:`:

```
> files.ls /opfs/disks/MacTest.image/partition1
MacTest cx:ci
> files.cat "/opfs/disks/MacTest.image/partition1/MacTest cx:ci"
```

### 4.2 From the browser

The web frontend runs these through the **Terminal console**
(`app/web2/src/state/console.svelte.ts`) via
`gsEvalLine`, and programmatically via `gsEval` (`app/web2/src/bus/emulator.ts`).

> **The Filesystem panel descends into disk images.** The Filesystem tree
> (`app/web2/src/components/panel-views/filesystem/FilesystemView.svelte`)
> browses OPFS through `opfs.ts`, and a row whose name is a disk image
> (`.img` / `.dsk` / `.dc42` / `.iso` / `.toast` / `.cdr` / `.hda` / `.image`)
> is **expandable**: expanding it lists the image's partitions, and each
> partition expands into its HFS/UFS contents. The tree routes those listings
> through `files.list` (`app/web2/src/bus/vfs.ts`) instead of OPFS; the
> classification helpers live in `app/web2/src/lib/diskImage.ts`. Everything
> inside an image is **read-only** — the tree omits rename/delete/unpack from
> the context menu and refuses drops *onto* an image (the image backend is
> `-EROFS`). Two ways to get data *out* of an image, both via the VFS-backed
> `files.cp` (recursive for folders):
>
> - **Download** a file — copies its data fork to a scratch OPFS path, hands
>   the bytes to the browser, then deletes the scratch file.
> - **Drag** a file or folder onto an OPFS folder — copies it there (a normal
>   OPFS-to-OPFS drag still *moves*; an image source can't be moved, so it
>   copies). The drag's drop-effect shows "copy" vs "move" accordingly.
>
> A file with a resource fork expands to its `/rsrc` directory (§3.6), unless
> it is itself an image or archive, which expands to its contents.

---

## 5. Checkpointing

Nothing. The readers are host-side and read-only, and touch no machine
state; the auto-mount cache (§3.4.3) is process state.

## 6. Testing

- **Unit** — `tests/unit/suites/vfs/` exercises the APM parser
  (`image_apm_parse_buffer`, `image_apm_probe_magic`,
  `image_apm_classify_type`) with synthetic byte buffers, plus the path
  resolver. Run `make -C tests/unit run`.
- **Unit** — `tests/unit/suites/mfs/` and `iso9660/` build volumes in the
  test (out-of-order allocation chains, a cyclic map, Joliet, Rock Ridge,
  associated files, corrupt records) and also run on wasm32.
- **Integration** — `tests/integration/image-hfs-traverse`,
  `image-ufs-traverse`, `image-mfs` (System 2.0.1's floppy) and
  `image-iso9660` (a disc built at setup) drive fixtures end-to-end. Run
  `make integration-test-image-hfs-traverse` etc., or the full
  `make integration-test`.

---

## 7. Known debts

- The readers are read-only by design; what each covers, and what it does
  not, is the capability matrix (§3.5) and the HFS scope (§3.2.6).

## 8. See also

- [namespace.md](namespace.md): the VFS namespace the readers mount into.
- [image.md](../storage/image.md): the image layer whose blocks they read.
- [bare-volume-wrapper.md](../storage/bare-volume-wrapper.md): the APM the wrapper synthesises.
