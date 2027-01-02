// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// image.h
// Public interface for disk image management.

#ifndef IMAGE_H
#define IMAGE_H

// === Includes ===
#include "checkpoint.h"
#include "common.h"
#include "image_kind.h"
#include "storage.h"
#include "value.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// === Forward Declarations ===
struct config;
typedef struct config config_t;

// === Type Definitions ===
// A disk image: opaque outside the storage module (image_internal.h)
struct image;
typedef struct image image_t;

// === Accessors ===
// The kind the device that opened it presents it as (image_open_kind);
// IMAGE_KIND_NONE for an image no device holds
image_kind_t image_get_kind(const image_t *image);
// The floppy layout its size implies (IMAGE_LAYOUT_NONE: not floppy-sized)
image_layout_t image_layout(const image_t *image);
// The format a drive last laid down on the medium, in the drive's own terms
// (a floppy_format_t), or -1 when none has been since the image was made:
// its size-implied layout stands.  The size cannot say it -- an 800K-sized
// disk may carry 720K of MFM -- so the image keeps it and its parameters
// record it (image_medium_t.laid_format): it survives an eject, a re-insert
// of the ejected disk and a checkpoint, and every controller reads it.
int image_laid_format(const image_t *image);
void image_set_laid_format(image_t *image, int format);
// True when the caller opened the image for writing
bool image_is_writable(const image_t *image);
// Logical size in bytes (a synthesised wrapper prefix included)
uint64_t image_get_raw_size(const image_t *image);
// Bytes of the synthesised wrapper prefix at the start of a wrapped bare
// volume (partition map and driver; rebuilt on every open, so writes into
// it are refused), 0 for any other image
uint64_t image_wrap_prefix_bytes(const image_t *image);
// Wrapper layers peeled to reach the disk: "raw", "dc42", "bin+ndif", ...
const char *image_get_format(const image_t *image);
// Key of the source the image's path opened (source.h), or NULL
const char *image_get_source_key(const image_t *image);
// The delta and journal files of a writable image, or NULL
const char *image_get_delta_path(const image_t *image);
const char *image_get_journal_path(const image_t *image);
// The backing storage engine instance
storage_t *image_get_storage(const image_t *image);
// disk_read_data / disk_write_data calls since open (media.h)
uint64_t image_get_reads(const image_t *image);
uint64_t image_get_writes(const image_t *image);
// Reads the backing store could not serve (each a guest read error)
uint64_t image_get_read_errors(const image_t *image);
// Tag bytes stored beside each 512-byte sector: 12 (GCR floppy), 20 (ProFile) or 0
uint32_t image_get_tag_bytes(const image_t *image);
// True when sector `block` is in the image's delta (written since its base,
// as far as the storage's modification bitmap knows; storage.h)
bool image_block_in_delta(image_t *image, uint64_t block);

// === Lifecycle (Constructor / Destructor / Checkpoint) ===
//
// The module keeps no state of its own to set up or tear down: each image
// is opened and closed by its owner.

// Open a base image read-only.  Delta and journal are placed in a process-local
// scratch directory and removed when the image is closed.
//
// Every opener takes a path the VFS resolves: a host file, or a file inside
// an image or archive (outer.img/partition1/inner.img, disks.zip/a.dsk).
// Wrapper formats are peeled through the format registry -- UDIF, NDIF,
// QCOW2, MOOF, DiskCopy 4.2, MacBinary, BinHex, gzip, in any nesting -- and the
// storage engine reads the innermost source directly: nothing is decoded to a
// file (a MOOF is decoded to its sectors in memory).
image_t *image_open_readonly(const char *base_path);

// Why this thread's last image open failed when the file is a container
// image (UDIF, NDIF, QCOW2) that cannot be read -- "a QCOW2 image that
// cannot be read in place (it uses ...)" -- or "" (it opened, or was no
// such container).  Valid until the thread's next open.
const char *image_open_error(void);

// The same over forks already open (the VFS exporting a file it holds), the
// disk as it is: a damaged one is not repaired (image_recover.h).
// `name` is what image_get_filename reports.
typedef struct peel_source source_t; // source.h's byte source, without peeler.h
image_t *image_open_readonly_source(const char *name, source_t *data, source_t *rsrc);

// The decoded bytes of the image at `path`, for a conversion that reads it
// once from start to end.  A UDIF -- bare or inside any wrapper (gzip,
// MacBinary, ...) -- is read with chunks bounded only by
// NDIF_MAX_CHUNK_BYTES, not by the in-place bound (so an image with chunks
// too large to read in place gets re-chunked), through the image cache;
// anything else through the image layer, *img the image opened for it (the
// caller closes it after the source).  NULL with the reason in `err`.
source_t *image_open_decoded(const char *path, image_t **img, char *err, size_t cap);

// Why `path` would not open, as a sentence into `err`: "'<path>' is <the
// reason image_open_error gives>", or "cannot open '<path>' as a disk
// image" when it gives none.
void image_open_error_text(char *err, size_t cap, const char *path);

// Create a new writable image instance.  The image subsystem mints an opaque
// 16-hex-char id internally and creates two files at <delta_dir>/<id>.delta
// and <delta_dir>/<id>.journal.  If `delta_dir` is NULL, the scratch root is
// used (image_scratch_dir: GS_STORAGE_CACHE when set, the integration
// runner's per-test sidecar routing) -- never the directory of `base_path`;
// an instance created there is removed by image_close.
image_t *image_create(const char *base_path, const char *delta_dir);

// Reopen an existing writable image instance.  `instance_path` is the stem
// (no extension) returned by image_path() when the instance was created.
// Fails if the delta+journal files are missing.
image_t *image_open(const char *base_path, const char *instance_path);

// Returns the instance path stem for a writable image, suitable for
// persisting in checkpoints and feeding back into image_open().
// Returns NULL for read-only images.
const char *image_path(const image_t *image);

// Close a disk image and release resources
void image_close(image_t *image);

// Close a writable image so that a later open of its instance as
// IMAGE_MEDIUM_RESUME (storage_config_t.resume) continues from its current
// state (an ejected disk keeps its writes): the state is recorded, nothing
// is committed.
void image_close_clean(image_t *image);

// True when the image's delta holds at least one block.
bool image_has_blocks(const image_t *image);

// True while an image opened writable (image_create / image_open) from
// `canonical_path` is still open.  The image VFS mounts files read-only, and
// guest writes to a writable image land in its delta, so the VFS asks this
// before serving a file and refuses with -EBUSY rather than serve the stale
// base.  The key is the path the caller named, canonicalised with realpath()
// (or taken as given when that fails), not a decoded scratch copy.
bool image_path_is_open_writable(const char *path);

// True when `path` (a file or a directory) is, or holds, the delta or the
// journal of an image opened writable: the files whose loss loses the
// guest's writes.  (The base is held open, so moving or removing it does
// not take it from the image.)  What
// files.rm and files.mv refuse to remove or move away under a device.
bool image_path_holds_open_files(const char *path);

// True while a writable image's source key is `key` or contains it (a key
// naming something inside that image: "<key>/partition1/...", "<key>#dc42").
// The VFS asks this of every mount, whatever path reached it.
bool image_key_is_open_writable(const char *key);

// Emulator thread: a read-only view of the open-writable image whose source
// key is exactly `key` -- its disk as the guest has it now, base and delta
// (storage_read_view_begin), the bytes a mount of the file would read, tags
// and any wrapper prefix left out.  The same view (retained) while the disk
// is unchanged, a new one once it changed; each has a key of its own
// ("live:<n>:<key>"), never one inside `key`, so a cache keyed on one view
// never serves another and the view is not itself "open writable".  The
// guest may be mid-update: a reader must expect an inconsistent volume.
// NULL with *err (may be NULL) -ENOENT when no such image is open, -EIO when
// the view cannot be taken.
source_t *image_live_source(const char *key, int *err);

// A partition the bare-volume wrapper presents.
typedef struct image_wrap_part {
    uint32_t start, blocks; // an HFS partition of the storage, in 512-byte blocks
} image_wrap_part_t;

// The most HFS partitions the wrapper presents: the drives GSDisk makes.
#define IMAGE_WRAP_MAX_PARTS 4u

// The bare-volume wrapper's parameters (image_wrap.h): what the attach
// found by sniffing the disk, kept with the image so a checkpoint records
// them and a restore wraps the disk again without looking at it.
typedef struct image_wrap_params {
    uint8_t kind; // IMAGE_WRAP_NONE, _BARE, _DRIVERLESS or _WHOLE (image_wrap.h)
    bool cd; // for a CD-ROM drive: 2048-byte blocks and the CD-ROM driver
    bool has_entry; // hfs_entry holds the volume's own map entry
    uint64_t base; // where the volume starts in the storage, in bytes
    uint64_t volume_blocks; // the volume's 512-byte blocks
    uint8_t hfs_entry[512]; // the volume's own 'PM' entry (its boot fields)
    // _WHOLE: the HFS partitions of the disk behind the prefix (base 0,
    // volume_blocks the whole disk).
    uint8_t n_parts;
    image_wrap_part_t parts[IMAGE_WRAP_MAX_PARTS];
} image_wrap_params_t;

// A medium's parameters: what a checkpoint's description records of an
// image, and what a disk ejected with its writes is kept as
// (media.h).  Enough to build the image again: its source (the
// base's source key, and the path it was opened from as a hint; no key for
// a medium with no base), whether its delta holds the whole disk (so it
// opens without its base, though the key still names the source it
// continues), the kind its drive presents it as, whether it is
// writable, its geometry (so it can be built with no base at all), the
// wrapper's parameters, its delta instance and that delta's commit
// generation (storage.h), and the fingerprint of a bit-level capture (0 for
// none).  The strings are owned (image_medium_clear frees them).
typedef struct image_medium {
    char *name; // the path it was opened from, a hint (NULL for a blank)
    char *key; // the base's source key (source.h); NULL: no base
    // The delta holds every block: the disk opens from its delta alone, never
    // from its base (a consolidated restore rebuilt it without the file, or
    // it is an ejected floppy).
    // `key` still names the source it continues, so an insert of that file
    // continues it.
    bool whole;
    // A fingerprint of the file as it was inserted or attached (0: none
    // taken); for anything larger than a floppy, of samples of it.  The key is a path, a size and, natively, a time:
    // another disk stored under the same name can have the same one.
    uint64_t base_crc;
    uint8_t kind; // image_kind_t
    bool writable;
    uint64_t sectors; // the storage's 512-byte sectors (a wrapper's prefix not counted)
    uint32_t tag_bytes; // tag bytes stored beside each sector (image_get_tag_bytes)
    bool units_in_file; // the base holds whole blocks, tags in-band (a ProFile)
    image_wrap_params_t wrap;
    char *instance; // the delta+journal stem (NULL: none, a read-only base)
    uint64_t generation; // the delta's commit generation when recorded
    uint32_t capture_crc;
    int laid_format; // the format a drive last laid down (image_laid_format), -1: none
} image_medium_t;

// The parameters of an open image (strings copied).  False out of memory.
bool image_medium_of(const image_t *image, image_medium_t *out);
void image_medium_clear(image_medium_t *m);

// The parameters as a description holds them (a VK_MAP: source, key, kind,
// writable, sectors, tag_bytes, units_in_file, wrap, instance, generation,
// capture_crc), and back.  image_medium_from_value is false (*m empty) for a
// value that is not one: a field missing or out of range.
value_t image_medium_value(const image_medium_t *m);
bool image_medium_from_value(const value_t *v, image_medium_t *m);

// How image_medium_open builds an image from its parameters.
typedef enum image_medium_how {
    // A quick checkpoint's restore: the base the key names and the same
    // delta, rolled back to the recorded commit generation, which it must
    // still keep; a medium with no base is a blank over the same delta.
    IMAGE_MEDIUM_AT_COMMIT,
    // A disk ejected with its writes, continued where it was ejected
    // (image_close_clean).
    IMAGE_MEDIUM_RESUME,
    // A consolidated checkpoint's restore: a fresh delta in `delta_dir` over
    // the base when it is still the same source, else over no base at all --
    // a blank of the recorded geometry; the caller fills it.  A read-only
    // medium so built keeps its delta (it is the disk) and is never written
    // by the guest.  *from_base (may be NULL) says which.
    IMAGE_MEDIUM_FRESH,
} image_medium_how_t;

// Build the image `m` describes, wrapped again from its wrapper's parameters
// when it was wrapped.  NULL (the reason in `err`, may be NULL) when it
// cannot be.
image_t *image_medium_open(const image_medium_t *m, image_medium_how_t how, const char *delta_dir, bool *from_base,
                           char *err, size_t err_cap);

// Write an image's parameters to a checkpoint, then its storage (blocks, tags
// in-band); mac_checkpoint_restore_one_image reads it back.
void image_checkpoint(const image_t *image, checkpoint_t *checkpoint);

// The two halves of image_checkpoint, for a writer that keeps them apart (a
// machine's description lists every medium's parameters, probed before a
// restore, and each writable image's storage is its bay's image object's
// block): the parameters (image_medium_value, as one JSON blob) and the
// storage.
void image_checkpoint_header(const image_t *image, checkpoint_t *checkpoint);
void image_checkpoint_storage(const image_t *image, checkpoint_t *checkpoint);

// === Operations ===

// The data plane: whole 512-byte sectors' data at `offset` (whole blocks of
// disk_block_size on an image without tags).  A tagged image's sectors keep
// their tags on a write.
size_t disk_read_data(image_t *disk, uint64_t offset, uint8_t *buf, size_t size);

// A sector's tag (the 12 bytes beside a GCR sector, a ProFile block's 20):
// in-band, in the sector's block, so it lands in the delta with the data.
// Returns the bytes copied, at most the image's tag size (0 for an image
// without tags, a sector out of range, or a write to a write-protected
// image).  The floppy controllers read and write them with each sector (the
// Lisa boot ROM validates the boot block's FILEID = $AAAA).
size_t disk_read_tag(image_t *disk, size_t sector, uint8_t *buf, size_t size);
size_t disk_write_tag(image_t *disk, size_t sector, const uint8_t *buf, size_t size);

// Whole blocks as stored, tag first ([tag][512 data]): `count` blocks of
// disk_block_size from block `first`.  What a ProFile moves (its 532-byte
// wire block is its stored one).  Bytes moved, 0 on failure.
size_t disk_read_units(image_t *disk, uint64_t first, uint8_t *buf, size_t count);
size_t disk_write_units(image_t *disk, uint64_t first, const uint8_t *buf, size_t count);

// Label the disk for a DiskCopy 4.2 export: the name and format byte its
// header gets.  A machine whose disks differ from the Mac's defaults (the
// Lisa: "-not a Macintosh disk-", $02) sets them on insert; a DiskCopy
// source already carries its own, which this leaves alone.
void image_set_diskcopy_identity(image_t *image, const char *name, uint8_t format_byte);

size_t disk_write_data(image_t *disk, uint64_t offset, uint8_t *buf, size_t size);

// The disk's data bytes (sectors x 512; a tagged image's tags not counted).
// 0 for a NULL image -- no opened image is empty (the openers refuse a
// zero-length one), so 0 always means "no image".
uint64_t disk_size(image_t *disk);

// What opening or attaching the image had to repair, or why the system it
// holds cannot start, in plain words for the user; "" for a sound image.
const char *image_get_notice(const image_t *image);
// Add a sentence to it.
void image_add_notice(image_t *image, const char *text);

// Bytes per stored block: 512 plus the tags each sector carries (524 for a
// GCR floppy, 532 for a ProFile).  disk_read_units moves whole ones.
uint32_t disk_block_size(image_t *disk);

// Read n bytes at byte offset `off` of the image, bouncing through a block
// buffer where the range is not block-aligned.  0, -EIO on a short read, or
// -EINVAL for an image whose blocks are not 512 bytes (a Lisa ProFile).
int image_read_bytes(image_t *img, uint64_t off, void *buf, size_t n);

// An open image as a byte source (reads go through disk_read_data, so they
// see the delta and any wrapper prefix).  Does not own `img`: the caller
// keeps it open for as long as the source lives.
source_t *image_source(image_t *img);

// Returns the full path+name the image was opened by
const char *image_get_filename(const image_t *image);

// Write a blank image of `size` zero bytes as UDIF (udif_writer.h): one zero
// run, a couple of KB whatever the size.  0, or a negative errno on failure (including an
// existing file).
int image_create_empty_udif(const char *filename, uint64_t size);

// A new all-zero file of `bytes` bytes at `filename` (parent directories
// made), created exclusively: 0, IMAGE_CREATE_EXISTS when the file is there
// already (it is never overwritten), -1 on any other error.  files.create
// (image_create_file_kind) is its caller.
#define IMAGE_CREATE_EXISTS (-2)
int image_create_zeros(const char *filename, uint64_t bytes);

// Export the full disk content (base + delta) of an open image to a new file.
// The destination's name picks the format: .dmg is UDIF; .dc42 and
// .diskcopy are DiskCopy 4.2 with the sector tags (floppies only), as is
// .image for a floppy -- the classic Mac name for a DiskCopy file; .moof
// is an Applesauce MOOF bitstream image (400K/800K floppies only); any
// other name is the flat raw image.  Whatever the format, the destination
// is created exclusively (an existing file is never overwritten) and an
// unreadable base block fails the export.  Returns 0 on success, -1 on
// failure.
int image_export_to(image_t *image, const char *dest_path);

// The file name for an export of `image` that says what the export writes:
// its source file's own, unless that names a wrapper the export does not
// write (BinHex, gzip), a format this medium cannot have, or one that would
// lose the tags a DiskCopy floppy carries.  "" without an image.
void image_export_name(const image_t *image, char *out, size_t cap);

// image_export_to with a codec for a .dmg destination: "zlib" (UDZO, the
// default; NULL or "" mean it too) or "xz" (ULMO, 14-16% smaller, slower to
// read; udif_writer.h).  A codec other than zlib for any other destination
// fails the export.
int image_export_to_codec(image_t *image, const char *dest_path, const char *codec);

// The same export in three steps, so the write can run off the emulator
// thread (an I/O job, io_leaf.h): begin on the emulator thread (refuses an
// existing destination; snapshots the disk, which the guest may go
// on writing: storage.h), run on any thread (0, -errno, -ECANCELED; a partial
// file is removed on failure), end on the emulator thread.
typedef struct image_export image_export_t;
image_export_t *image_export_begin(image_t *image, const char *dest_path, char *err, size_t err_cap);
// Between begin and run: the codec of a .dmg export (as image_export_to_codec
// takes it).  0, or -1 with the reason in `err`.
// Between begin and run: the hook the stream reports its progress to and
// that may stop it (common.h; an I/O job's is io_leaf_report_progress).  None by
// default: the export runs to the end unreported.
void image_export_set_progress(image_export_t *e, progress_fn progress, void *ctx);
int image_export_set_codec(image_export_t *e, const char *codec, char *err, size_t err_cap);
int image_export_run(image_export_t *e, char *err, size_t err_cap);
void image_export_end(image_export_t *e);

#endif // IMAGE_H
