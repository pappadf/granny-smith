// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// format_registry.h
// The one table of formats a byte source can be in.  It replaces three
// probe orders -- the image opener's, the VFS mount probe's and SCSI media
// validation's -- and peeler's own.
//
// Two kinds of format:
//   - a wrapper turns a source into another source (plus, for the two-fork
//     ones, a resource fork): UDIF, NDIF, QCOW2, MOOF, DiskCopy 4.2, and
//     peeler's BinHex, MacBinary and gzip.  Wrappers are tried first and unwrapped in a loop,
//     so foo.img.bin, foo.img.hqx and foo.dmg all come out as the disk;
//   - a namespace format opens a source as a tree (namespace.h): a
//     partitioned or bare disk, and peeler's archives.  These register at
//     startup from the layer that implements them (the VFS), so this
//     module, the storage engine and their unit tests need none of it.
//
// Detection reads a bounded probe: 64 KiB of head and of tail
// (PEEL_DETECT_BUDGET), plus the resource fork when one exists.

#ifndef GS_FORMAT_REGISTRY_H
#define GS_FORMAT_REGISTRY_H

#include "source.h"

#include <stdbool.h>
#include <stddef.h>

struct ns;

// What detection sees.
typedef struct {
    peel_probe_t p; // head and tail of the data fork, and its size
    source_t *data; // the data fork (for a detector that must read more)
    source_t *rsrc; // the resource fork, or NULL
    size_t udif_max_chunk; // a UDIF's chunk bound for unwrap (format_unwrap_opts_t); 0 = the in-place one
} format_probe_t;

typedef enum { GS_FMT_WRAPPER, GS_FMT_NAMESPACE } format_kind_t;

// What a format means to the layers above it (format_t.flags).
enum {
    GS_FMT_KEEPS_DC42_IDENTITY = 1u << 0, // its container carries a DiskCopy 4.2 header and tag section
    GS_FMT_IS_CAPTURE = 1u << 1, // its input is a bit-level floppy capture (image_moof.h)
    GS_FMT_PEELER = 1u << 2, // one of peeler's one-file wrappers (BinHex, MacBinary, gzip)
    GS_FMT_FAILURE_IS_FATAL = 1u << 3, // detected but not opened: the file is no disk (never read raw)
};

typedef struct format {
    const char *name; // "udif", "ndif", "dc42", "hqx", "bin", "gz", "disk", "sit", ...
    format_kind_t kind;
    const char *doc; // one line, for listings
    bool (*detect)(const format_probe_t *p);
    // Wrapper: the payload's forks (new references; *rsrc may be NULL).
    int (*unwrap)(const format_probe_t *p, source_t **data, source_t **rsrc);
    // Namespace: the tree.  NULL when the source is not usable after all.
    struct ns *(*open_namespace)(source_t *data, source_t *rsrc);
    unsigned flags; // GS_FMT_KEEPS_DC42_IDENTITY, ...
    const char *label; // the format's name in messages ("UDIF")
    // Wrapper: the reason, for a message, that a file it detected would not
    // open with `rc` (unwrap's error), or NULL for strerror's.
    const char *(*why)(int rc);
} format_t;

// Register a namespace format (appended; detection order is registration
// order).  Idempotent per name.
void format_register(const format_t *f);

// Fill a probe of `data` (+ `rsrc`, not retained).  0 or a negative errno.
int format_probe_init(format_probe_t *p, source_t *data, source_t *rsrc);
void format_probe_free(format_probe_t *p);

// The first format of `kind` whose detector accepts the probe, or NULL.
const format_t *format_detect(const format_probe_t *p, format_kind_t kind);

// Room for a recovery's note.
#define FORMAT_NOTE_MAX 1024

// The result of unwrapping every wrapper layer.
typedef struct {
    source_t *data; // innermost data fork (a reference)
    source_t *rsrc; // its resource fork, or NULL (a reference)
    char chain[96]; // the wrappers peeled, outermost first: "bin+ndif"; "" for none
    // A DiskCopy 4.2 layer's container (a reference), for its tag section,
    // or NULL when there was none.
    source_t *dc42;
    // A MOOF layer's input -- the bit-level capture itself (a reference) --
    // for the image to keep beside its sector view (image_moof.h), or
    // NULL when there was none.
    source_t *capture;
    // The last peeler wrapper's container and format (a reference), so a
    // payload that is no namespace can be shown as that one-file wrapper.
    source_t *peeler_outer;
    const char *peeler_format;
    // The innermost wrapper peeled, or NULL for none.
    const format_t *last;
    // A wrapper that detected but would not open (a codec we lack, a UDIF
    // chunk too large to read in place), ending the loop, and its error, or
    // NULL / 0.  The payload is then not the disk.
    const format_t *failed;
    int failed_rc;
    // What the recovery of a damaged disk found and did, in plain words for
    // the user (image_recover.h); "" for a sound disk.
    char note[FORMAT_NOTE_MAX];
} format_unwrapped_t;

// How format_unwrap_opts peels.
typedef struct {
    // A UDIF's chunk bound: 0 holds a foreign image to the in-place bound
    // (udif_source_open); a conversion, which passes every chunk once, gives
    // NDIF_MAX_CHUNK_BYTES so an image with larger chunks gets re-chunked.
    size_t udif_max_chunk;
    // Leave the payload as it is: its sectors carry tags in-band (a
    // ProFile's 532-byte blocks), so its bytes are not a disk's data.
    bool no_recovery;
} format_unwrap_opts_t;

// Peel wrapper layers off (`data`, `rsrc`) until none detects.  Always
// succeeds for readable input (zero layers is a result); a wrapper that
// detects but fails to open ends the loop there.  Release with
// format_unwrapped_free.  A disk that comes out damaged is repaired last
// (format_set_recovery), adding "repaired" to the chain.
int format_unwrap(source_t *data, source_t *rsrc, format_unwrapped_t *out);
// The same, peeled as `opts` says (NULL: the defaults).
int format_unwrap_opts(source_t *data, source_t *rsrc, const format_unwrap_opts_t *opts, format_unwrapped_t *out);
void format_unwrapped_free(format_unwrapped_t *u);

// Open (`data`, `rsrc`) as a namespace: unwrap, detect a namespace format,
// open it; failing that, a peeler wrapper that was peeled is itself the
// namespace (its one file).  NULL with *err (-ENOTDIR: not a tree).
// *format (may be NULL) gets the namespace format's name.
struct ns *format_open_namespace(source_t *data, source_t *rsrc, const char **format, int *err);

// True when format_open_namespace would succeed on the format test alone
// (no namespace is opened): the VFS listing's "expandable" flag.
bool format_is_namespace(source_t *data, source_t *rsrc);

// The namespace format the registry recognises (`data` already unwrapped),
// or NULL: what files.identify reports.
const format_t *format_contents(source_t *data, source_t *rsrc);

// Opener the registry uses to show a peeler wrapper as a one-file
// namespace; installed by the VFS with its archive namespace.
void format_set_wrapper_namespace(struct ns *(*open)(source_t *src, const char *format));

// The recovery of damaged disks (image_recover), which reads volumes:
// installed by the VFS with its filesystems.  None installed: none done.
void format_set_recovery(source_t *(*recover)(source_t *disk, char *note, size_t note_cap));

#endif // GS_FORMAT_REGISTRY_H
