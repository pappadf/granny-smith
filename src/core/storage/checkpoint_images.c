// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// checkpoint_images.c
// Image-list checkpoint serialisation — see checkpoint_images.h.

#include "checkpoint_images.h"
#include "out.h"

#include "checkpoint.h"
#include "checkpoint_machine.h"
#include "image.h"
#include "image_capture.h"
#include "image_kind.h"
#include "image_wrap.h"
#include "media_ejected.h"
#include "source.h"
#include "status.h"
#include "storage.h"
#include "storage_util.h"
#include "system.h" // config_max_images -- the real bound on the restored list

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Save the image list.  The "images" part holds the list:
//   uint32_t count
//   for each image i (image_checkpoint_header):
//     uint32_t name_len, name_bytes...
//     uint8_t  flags (IMAGE_CKPT_WRITABLE | IMAGE_CKPT_WRAPPED)
//     uint8_t  kind (image_kind_t: what the drive presents it as)
//     uint64_t raw_size (the storage's, without any wrapper prefix)
//     uint32_t instance_len, instance_bytes...
//     uint32_t key_len, key_bytes... (the base's source key, source.h)
// and each image's storage (its blocks, tags in-band) is a part of its own,
// "images.<i>".  The list is what a restore probes before it touches
// anything (mac_checkpoint_probe_images).  A NULL slot is skipped -- and
// left out of the count, so the count always says how many entries follow.
// Save the ejected media (media_ejected.h), when there are any: the part
// "ejected" holds their list in the image list's format, and each one's
// storage is a part of its own, "ejected.<i>".  Each delta is reopened at
// its current state, saved as an attached image's is (a quick save commits
// it) and closed cleanly again.
static void save_ejected(config_t *cfg, checkpoint_t *cp) {
    int n = ejected_count(cfg);
    if (n == 0)
        return;
    image_t **imgs = calloc((size_t)n, sizeof *imgs);
    if (!imgs) {
        checkpoint_set_error(cp);
        return;
    }
    uint32_t count = (uint32_t)n;
    for (int i = 0; i < n; ++i) {
        imgs[i] = ejected_open(cfg, i);
        if (!imgs[i]) {
            out_printf("Error: the ejected disk %s (%s) will not reopen to be saved\n", ejected_at(cfg, i)->name,
                       ejected_at(cfg, i)->instance);
            checkpoint_set_error(cp);
        }
    }
    if (!checkpoint_has_error(cp)) {
        checkpoint_part_begin(cp, "ejected");
        system_write_checkpoint_data(cp, &count, sizeof(count));
        for (int i = 0; i < n; ++i)
            image_checkpoint_header(imgs[i], cp);
        for (int i = 0; i < n; ++i) {
            char part[32];
            snprintf(part, sizeof part, "ejected.%d", i);
            checkpoint_part_begin(cp, part);
            image_checkpoint_storage(imgs[i], cp);
        }
    }
    for (int i = 0; i < n; ++i)
        image_close_clean(imgs[i]);
    free(imgs);
}

void mac_checkpoint_save_images(config_t *cfg, checkpoint_t *cp) {
    uint32_t count = 0;
    int n = config_get_n_images(cfg);
    for (int i = 0; i < n; ++i)
        count += config_get_image(cfg, i) != NULL;
    system_write_checkpoint_data(cp, &count, sizeof(count));
    // Each image's position in this list is what a drive's reference names
    // (checkpoint_write_image_ref); the restore rebuilds the list in this
    // order, so the positions resolve there.
    uint32_t index = 0;
    for (int i = 0; i < n; ++i) {
        image_t *img = config_get_image(cfg, i);
        if (img) {
            image_set_checkpoint_index(img, index++);
            image_checkpoint_header(img, cp);
        }
    }
    index = 0;
    for (int i = 0; i < n; ++i) {
        image_t *img = config_get_image(cfg, i);
        if (!img)
            continue;
        char part[32];
        snprintf(part, sizeof part, "images.%u", index++);
        checkpoint_part_begin(cp, part);
        image_checkpoint_storage(img, cp);
    }
    save_ejected(cfg, cp);
}

// Whether the base image at `path` is there to open: through the same path
// opener the image itself is opened with, so a disk inside an archive
// (/opfs/upload/disks.zip/System.dsk) is found.  access() asks the host,
// which has no such file, and the restore then tried to create one inside
// the archive and printed a false "cannot recreate the missing base" over a
// restore that went on to succeed (S1018-32).
static bool base_present(const char *path) {
    int err = 0;
    source_t *s = source_open_path(path, GS_FORK_DATA, &err);
    if (!s)
        return false;
    source_release(s);
    return true;
}

// One image's metadata, as image_checkpoint_header wrote it.
typedef struct {
    char *name;
    uint8_t flags;
    uint8_t kind;
    uint64_t raw_size;
    char *instance_path;
    char *saved_key;
    uint32_t capture_crc; // the bit-level capture's fingerprint, 0 for none
} image_entry_t;

// Free an entry's strings
static void entry_free(image_entry_t *e) {
    free(e->name);
    free(e->instance_path);
    free(e->saved_key);
    memset(e, 0, sizeof *e);
}

// Read one entry's metadata.  Bounded and terminated by the reader rather
// than by the writer's promise: `name` goes on to base_present(),
// image_open_kind() and out_printf("%s"), so a file that omits the NUL used
// to read off the end of the allocation, and an unbounded length drove the
// malloc.
static void entry_read(checkpoint_t *cp, image_entry_t *e) {
    memset(e, 0, sizeof *e);
    e->name = checkpoint_read_string(cp, CHECKPOINT_MAX_PATH, "image path");
    system_read_checkpoint_data(cp, &e->flags, sizeof(e->flags));
    system_read_checkpoint_data(cp, &e->kind, sizeof(e->kind));
    if (e->kind >= IMAGE_KIND_COUNT) {
        out_printf("Error: image kind %u in the checkpoint is not one this build knows\n", (unsigned)e->kind);
        checkpoint_set_error(cp);
        e->kind = IMAGE_KIND_NONE;
    }
    system_read_checkpoint_data(cp, &e->raw_size, sizeof(e->raw_size));
    e->instance_path = checkpoint_read_string(cp, CHECKPOINT_MAX_PATH, "image instance path");
    e->saved_key = checkpoint_read_string(cp, CHECKPOINT_MAX_PATH, "image source key");
    system_read_checkpoint_data(cp, &e->capture_crc, sizeof(e->capture_crc));
}

// Open the image an entry names, as the kind it was saved as, and restore
// its storage from what `cp` reads next.  NULL (the checkpoint flagged) when
// it cannot be.  Consumes the storage blob even on failure.
static image_t *entry_open(checkpoint_t *cp, const image_entry_t *e) {
    const char *name = e->name;
    uint8_t flags = e->flags;
    bool writable = (flags & IMAGE_CKPT_WRITABLE) != 0;
    uint8_t kind = e->kind;
    uint64_t raw_size = e->raw_size;
    const char *instance_path = e->instance_path;
    const char *saved_key = e->saved_key;
    image_t *img = NULL;
    if (name) {
        // Consolidated checkpoints carry the raw image bytes inline; quick
        // checkpoints reference the on-disk file and just need it reopened.  The
        // base is reopened as the kind it was saved as, so a ProFile restores
        // at its 532-byte block and a CD read-only.
        bool consolidated = checkpoint_get_kind(cp) == CHECKPOINT_KIND_CONSOLIDATED;
        if (raw_size > 0 && consolidated && !base_present(name)) {
            // A consolidated checkpoint carries every block inline and the
            // restore below writes them all into a fresh delta, so the base
            // file's CONTENT is never read through — it only has to exist so
            // the opener can probe the geometry.  Materialise it only when
            // nothing is there: this used to run unconditionally, and
            // because it opens with "wb" it truncated the image at its
            // ORIGINAL path (the "checkpoint.load destroyed my disk image"
            // footgun — a suite that checkpointed with shared test media
            // attached silently zeroed that media on load, while the guest
            // kept working off the restored delta).  An existing file is now
            // left completely alone, whatever its size: a DiskCopy base is
            // legitimately 84 bytes larger than its logical raw_size, and a
            // genuinely mismatched geometry is still caught loudly by
            // storage_restore_from_checkpoint's own check.
            // A .dmg is recreated as UDIF (a few KB of zero run), not as a
            // raw file of the full size under that name.
            // raw_size is the disk's data bytes; a ProFile's file holds its
            // tags in-band too (image_kind_file_bytes).
            uint64_t file_bytes = image_kind_file_bytes((image_kind_t)kind, raw_size);
            int rc = path_has_ext(name, ".dmg") ? image_create_empty_udif(name, file_bytes)
                                                : image_create_empty(name, file_bytes);
            // The open below then fails and flags the checkpoint; this says why.
            if (rc != 0)
                out_printf("Error: cannot recreate the missing base %s while restoring checkpoint\n", name);
        }
        image_open_opts_t o = {.kind = (image_kind_t)kind, .writable = writable};
        if (writable && !consolidated && instance_path && instance_path[0])
            o.instance = instance_path; // the same delta files
        else if (writable)
            o.delta_dir = checkpoint_machine_dir(); // a fresh instance
        img = image_open_kind(name, &o, NULL, 0);
        if (!img) {
            out_printf("Error: image_open failed for %s while restoring checkpoint\n", name);
            checkpoint_set_error(cp);
        } else if (!consolidated && saved_key && saved_key[0] && image_get_source_key(img) &&
                   !source_key_same_source(saved_key, image_get_source_key(img))) {
            // A quick checkpoint's disk is the base plus the saved delta: on
            // other base bytes the delta would apply to the wrong disk.  (A
            // consolidated one carries every block, so its base is not read.)
            out_printf("Error: %s is not the image the checkpoint was saved with (it was %s, it is now %s)\n", name,
                       saved_key, image_get_source_key(img));
            checkpoint_set_error(cp);
        }
    } else if (raw_size > 0 && !checkpoint_has_error(cp)) {
        // A blank image (no base file: a blank ProFile).  A quick checkpoint
        // reopens its delta; a consolidated one refills a fresh blank one.
        // This entry used to be dropped, so the disk vanished on restore.
        bool quick = checkpoint_get_kind(cp) != CHECKPOINT_KIND_CONSOLIDATED;
        if (kind != IMAGE_KIND_NONE && raw_size % 512 == 0)
            img = image_create_blank_kind((image_kind_t)kind, raw_size / 512,
                                          quick && instance_path && instance_path[0] ? instance_path : NULL);
        if (!img) {
            out_printf("Error: cannot recreate a blank %s image while restoring checkpoint\n",
                       image_kind_name((image_kind_t)kind));
            checkpoint_set_error(cp);
        }
    }
    // A NULL storage consumes and discards the blob (an entry with no image),
    // keeping the stream in step.  Once the checkpoint is flagged, though, the
    // restore is over -- the caller stops at the first damaged entry -- and
    // reading on would only repeat the failure under another name.
    if (!checkpoint_has_error(cp) && storage_restore_from_checkpoint(image_get_storage(img), cp) != STATUS_OK) {
        out_printf("Error: storage_restore_from_checkpoint failed for %s\n", name ? name : "<unnamed>");
        checkpoint_set_error(cp);
    }
    // A volume that was attached through the wrapper is re-wrapped, so the
    // SCSI device that re-binds to it by name sees the same disk.  After the
    // blocks are restored, not before: the wrapper is built from what the
    // disk holds, and a consolidated checkpoint whose image file was gone
    // restores onto a zero-filled placeholder, where the sniff found no
    // volume, left the disk unwrapped, and handed the guest every block
    // shifted by the wrapper ("The System file on this startup disk may be
    // damaged").  A volume that was wrapped and cannot be again fails the
    // restore rather than coming back at the wrong offsets.
    if (img && (flags & IMAGE_CKPT_WRAPPED) && !checkpoint_has_error(cp) && image_wrap_volume(img) <= IMAGE_WRAP_NONE) {
        out_printf("Error: cannot re-wrap volume %s while restoring checkpoint\n", name);
        checkpoint_set_error(cp);
    }
    return img;
}

// Restore ONE image from a single stream: its metadata, then its storage.
image_t *mac_checkpoint_restore_one_image(checkpoint_t *cp) {
    image_entry_t e;
    entry_read(cp, &e);
    image_t *img = entry_open(cp, &e);
    entry_free(&e);
    return img;
}

// The most ejected media a checkpoint may list: a bound on a count read
// from the file.
#define EJECTED_MAX 1024

// Restore the ejected media a checkpoint lists (save_ejected).  Each entry
// is opened as an attached image is -- a quick checkpoint's delta reopened
// and rolled back to the checkpoint's commit, a consolidated one's built
// afresh from the base and the saved blocks -- then closed cleanly and
// listed on the machine, so an insert continues it.
static void restore_ejected(config_t *cfg, checkpoint_t *cp) {
    if (checkpoint_has_error(cp) || !checkpoint_part_peek(cp, "ejected"))
        return;
    checkpoint_part_open(cp, "ejected");
    uint32_t count = 0;
    if (!checkpoint_read_count(cp, &count, EJECTED_MAX, "ejected media"))
        return;
    image_entry_t *entries = count ? calloc(count, sizeof *entries) : NULL;
    if (count && !entries) {
        checkpoint_set_error(cp);
        return;
    }
    for (uint32_t i = 0; i < count && !checkpoint_has_error(cp); ++i)
        entry_read(cp, &entries[i]);
    checkpoint_part_end(cp);
    for (uint32_t i = 0; i < count && !checkpoint_has_error(cp); ++i) {
        char part[32];
        snprintf(part, sizeof part, "ejected.%u", i);
        checkpoint_part_open(cp, part);
        image_t *img = entry_open(cp, &entries[i]);
        checkpoint_part_end(cp);
        if (!img)
            continue;
        if (!checkpoint_has_error(cp) &&
            !ejected_add(cfg, entries[i].name, image_get_source_key(img), image_get_kind(img), image_path(img)))
            checkpoint_set_error(cp);
        image_close_clean(img);
    }
    for (uint32_t i = 0; i < count; ++i)
        entry_free(&entries[i]);
    free(entries);
}

void mac_checkpoint_restore_images(config_t *cfg, checkpoint_t *cp) {
    // The count comes off disk and used to be the loop bound directly: a
    // corrupt 0xFFFFFFFF ran four billion iterations, each one re-entering the
    // restore, calling storage_restore_from_checkpoint and logging a line --
    // an effective hang plus a log flood rather than an error.
    uint32_t count = 0;
    if (!checkpoint_read_count(cp, &count, (uint32_t)config_max_images(), "images"))
        return;
    image_entry_t *entries = count ? calloc(count, sizeof *entries) : NULL;
    if (count && !entries) {
        checkpoint_set_error(cp);
        return;
    }
    for (uint32_t i = 0; i < count && !checkpoint_has_error(cp); ++i)
        entry_read(cp, &entries[i]);
    // The list is read; each image's storage is a part of its own
    checkpoint_part_end(cp);
    for (uint32_t i = 0; i < count; ++i) {
        // Stop at the first damaged entry rather than grinding through the
        // remainder against an already-failed stream.
        if (checkpoint_has_error(cp))
            break;
        char part[32];
        snprintf(part, sizeof part, "images.%u", i);
        checkpoint_part_open(cp, part);
        image_t *img = entry_open(cp, &entries[i]);
        checkpoint_part_end(cp);
        if (img)
            config_add_image(cfg, img);
    }
    for (uint32_t i = 0; i < count; ++i)
        entry_free(&entries[i]);
    free(entries);
    restore_ejected(cfg, cp);
}

// Whether a file exists at "<stem><suffix>"
static bool file_exists(const char *stem, const char *suffix) {
    char path[CHECKPOINT_MAX_PATH + 16];
    snprintf(path, sizeof path, "%s%s", stem, suffix);
    FILE *f = fopen(path, "rb");
    if (f)
        fclose(f);
    return f != NULL;
}

// Probe one list of images: the part `name`, at most `max` entries.
static bool probe_list(checkpoint_t *cp, const char *name, uint32_t max) {
    if (!checkpoint_part_peek(cp, name))
        return !checkpoint_has_error(cp); // a machine without media
    bool quick = checkpoint_get_kind(cp) != CHECKPOINT_KIND_CONSOLIDATED;
    uint32_t count = 0;
    if (!checkpoint_read_count(cp, &count, max, name))
        return false;
    for (uint32_t i = 0; i < count && !checkpoint_has_error(cp); ++i) {
        image_entry_t e;
        entry_read(cp, &e);
        bool writable = (e.flags & IMAGE_CKPT_WRITABLE) != 0;
        bool reuses_delta = quick && writable && e.instance_path && e.instance_path[0];
        if (!checkpoint_has_error(cp) && e.name && quick) {
            // A quick checkpoint's disk is the base plus the saved delta: the
            // base must be there and be the same bytes.  Opened read-only,
            // which touches no delta.
            image_t *img = image_open_kind(e.name, &(image_open_opts_t){.kind = (image_kind_t)e.kind}, NULL, 0);
            if (!img) {
                out_printf("Error: the checkpoint's image %s is gone\n", e.name);
                checkpoint_set_error(cp);
            } else if (e.saved_key && e.saved_key[0] && image_get_source_key(img) &&
                       !source_key_same_source(e.saved_key, image_get_source_key(img))) {
                out_printf("Error: %s is not the image the checkpoint was saved with (it was %s, it is now %s)\n",
                           e.name, e.saved_key, image_get_source_key(img));
                checkpoint_set_error(cp);
            } else if (e.capture_crc != image_capture_crc(image_capture(img))) {
                out_printf("Error: %s: the disk's bit-level capture is not the one the checkpoint was saved with "
                           "(CRC %08X, now %08X)\n",
                           e.name, e.capture_crc, image_capture_crc(image_capture(img)));
                checkpoint_set_error(cp);
            }
            image_close(img);
        }
        if (!checkpoint_has_error(cp) && reuses_delta &&
            (!file_exists(e.instance_path, ".delta") || !file_exists(e.instance_path, ".journal"))) {
            out_printf("Error: the changes the checkpoint made to %s (%s.delta) are gone\n",
                       e.name ? e.name : "a blank disk", e.instance_path);
            checkpoint_set_error(cp);
        }
        entry_free(&e);
    }
    checkpoint_part_end(cp);
    return !checkpoint_has_error(cp);
}

bool mac_checkpoint_probe_images(checkpoint_t *cp) {
    // The attached media, then the ejected ones (save_ejected)
    return probe_list(cp, "images", (uint32_t)config_max_images()) && probe_list(cp, "ejected", EJECTED_MAX);
}
