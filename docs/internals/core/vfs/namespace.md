# Namespaces: disks, filesystems and archives as trees

Owning files: `src/core/vfs/namespace.h`, `src/core/vfs/namespace.c` (the
namespace lifecycle and the registration of the namespace formats),
`src/core/vfs/ns_disk.c`, `src/core/vfs/ns_archive.c`,
`src/core/vfs/image_vfs.c` (the path glue), `src/core/vfs/vfs.c` (the
resolver), `src/core/vfs/host_vfs.c` (the host filesystem backend) and
`src/core/vfs/vfs_class.c` (the directory-level `files` methods).

## 1. Responsibilities & design

A namespace lists paths and opens their forks as byte sources
([../storage/source.md](../storage/source.md)). A disk image, a filesystem
volume and an archive are each a namespace over a source, and a file a
namespace opens is a source another namespace can be opened on. That is all
nesting is:

```
ls roms.zip/System 7.sit/Disk Tools.img/partition1/System Folder
```

walks four namespaces, each opened on a source the previous one handed out.

The user-visible path grammar:

- A path continues through any file the format registry recognises as a
  namespace. `cat foo.img` still dumps raw bytes (`vfs_resolve`); `ls foo.img`
  descends (`vfs_resolve_descend`). The same rule holds for `foo.zip`.
- Inside a disk image: `partitionN/…`, with a synthetic `partition1` for a
  bare volume.  The disk's listing names only the partitions whose file
  system opens (`ns_disk.c`, `disk_list`): the map, drivers, free space and
  anything else we do not read (A/UX swap, a Linux volume) are left out --
  in the Terminal's `files.ls` as in the Filesystem tab, the one listing
  both use -- though `partitionN` keeps the map's number and a path to a
  hidden one still answers (listing it fails `-ENOTDIR`).  `files.partmap`
  and `files.identify` report the whole map.
- Inside an archive: the member tree directly.
- Any file with a resource fork or Finder info has the synthetic leaves
  `…/file/rsrc` (a directory of resource types, with `_raw` for the whole
  fork) and `…/file/finf` (32 bytes of Finder info) — HFS files and two-fork
  archive members alike.
- Wrapper formats with exactly one file (MacBinary, BinHex, DiskCopy 4.2,
  gzip) are transparent: `foo.img.bin/partition1` works, and `foo.img.bin`
  lists partitions.
- HFS names containing `/` are spelled with `:`.
- Names are UTF-8. Peeler hands out member names as the archive stores
  them (it stays encoding-agnostic); `ns_archive.c` converts them. The Mac
  formats (StuffIt, Compact Pro, BinHex, MacBinary —
  `ns_archive_names_are_macroman`) store MacRoman, so each name goes through
  `mac_name_to_vfs` and is matched as an HFS name is (`mac_name_eq`:
  `café` finds `CAFÉ`). Zip names (UTF-8, or CP437 without the UTF-8 flag),
  tar names and gzip's `FNAME` are shown as stored and matched exactly.
  `files.archive.import`'s `member` argument is matched against the same
  converted names.

## 2. Key types & files

| Type / function | File | Purpose |
|---|---|---|
| `ns_ops_t` | `namespace.h` | `list`, `stat`, `open(path, fork)`, `close` |
| `ns_dirent_t` | `namespace.h` | name, kind, fork sizes, mtime (Unix seconds), Mac type/creator/flags, tier |
| `ns_open_disk` | `ns_disk.c` | APM or bare volume → `partitionN` → HFS/HFS+/UFS/MFS/ISO 9660 |
| `ns_open_archive` | `ns_archive.c` | any peeler format → its member tree |
| registration | `namespace.c` | hooks `ns_open_disk` and `ns_open_archive` into the format registry |
| `image_mount_t` | `image_vfs.c` | a mounted namespace, keyed by its source's key |

## 3. Behaviour/algorithms

### 3.1 Resolution

`vfs.c` walks a path left to right. On the host, the first regular file with
more path after it is opened as a source and handed to the format registry;
if it is a namespace, it is mounted and the rest of the path is resolved
inside it. Inside a namespace the same rule repeats: the first *file* with
more path after it (and whose next component is not `rsrc` or `finf`) is
opened as a source — a view of the parent, or a decode-through fork — and
mounted in turn. Nothing is copied to a scratch file on the way.

### 3.2 Mounts

A mount holds a namespace and the source it was opened on. The mount table
is keyed by the source's key, so the same file reached twice shares one
mount. A mount refuses service (`-EBUSY`) while an image whose key contains
its own is attached writable (`image_key_is_open_writable`): the guest's
writes go to that image's delta, which a mount of the file cannot see. The
attached image itself is mounted over its live view instead
(`image_live_source`: base and delta as the guest has them, taken afresh
on the emulator thread once the guest has written), still read-only.

### 3.3 The synthetic resource tree

`image_vfs.c` adds `rsrc` and `finf` to any namespace whose `stat` reports a
resource fork or Finder info. Parsed resource maps are cached (eight
entries, LRU, pinned while a handle borrows them), keyed by mount and path.

### 3.4 Opening files as sources

`vfs_open_source(path, fork)` resolves a path and returns the fork as a
source: a host file, a namespace member, its resource fork, or its Finder
info. It is installed as the storage engine's path opener
(`source_set_path_opener`), which is how a floppy, a SCSI disk or a CD
image can be a file inside another image or an archive.

## 4. Object-model / shell surface

`files.list` entries (`{name, kind, size, expandable}`) carry `expandable: true` for a file the registry
recognises as a namespace, `false` for one it does not, and `nil` for a
compressed archive member that only a decode could answer for: a listing
does not pay for that decode, and `files.expandable(path)` decides it when
the user opens the entry.  The web UI routes on that flag rather than on the
file's extension, offering an unknown entry and asking when it is opened. `files.mounts[n]` lists live mounts with their format.

## 5. Checkpointing

Mounts are not checkpointed; they are rebuilt on demand.

## 6. Testing

- Unit: `image_vfs`, `vfs`.
- Integration: `image-hfs-traverse`, `image-partmap`, `vfs-rsrc`,
  `image-attach-busy`, `image-attach-browse` (an attached disk browsed as
  the guest wrote it), `image-export-raw`, `image-iso9660`,
  `archive-confined`, `archive-mac-names` (MacRoman member names as UTF-8).

## 7. Known debts

- Zip, tar and gzip names are matched case-sensitively, HFS and Mac-archive
  names as the Finder does; each adapter matches its own way. A zip name
  stored in CP437 (no UTF-8 flag) with high-bit bytes is shown as those
  bytes, not converted.

## 8. See also

[../storage/source.md](../storage/source.md),
[../storage/image.md](../storage/image.md),
[target-filesystems.md](target-filesystems.md).
