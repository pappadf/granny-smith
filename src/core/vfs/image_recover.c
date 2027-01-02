// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// image_recover.c
// Recovery of damaged Macintosh disk images.  See image_recover.h.

#include "image_recover.h"

#include "common.h"
#include "fs_hfs.h"
#include "image_apm.h"
#include "image_volume.h"
#include "mac_disk_layout.h"
#include "resource_fork.h"

#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BLK 512u

// How far into an image a volume without a usable map is looked for: past
// the longest partition map, the drivers and patches mastering tools put in front of it.
#define SCAN_BYTES (1024u * 1024u)

// Volumes a scan tells apart; an image with more is left to the first ones.
#define SCAN_MAX 8

// Blocks at a volume's end searched for its alternate MDB (its place is the
// second-last block; a file may carry some padding after it).
#define ALT_SEARCH_BLOCKS 64u

// How far from an image's end the spare header of a volume whose beginning is
// gone is looked for: past the free space a partitioned disk ends with.
#define TAIL_BYTES (2u * 1024u * 1024u)

// A floppy image longer than its volume by no more than this has a trailer,
// not a larger disk's space.
#define FLOPPY_TRAILER_MAX (64u * 1024u)

// The most a partitioned disk cut short is lengthened by.
#define EXTEND_MAX (1024ull * 1024u * 1024u)

// The disk under repair.
typedef struct {
    source_t *disk; // as repaired so far (a reference)
    bool changed;
    char *note;
    size_t note_cap;
} recover_t;

// Where a volume lies.
typedef struct {
    uint64_t off, size; // bytes
} extent_t;

// Add a sentence to the note.
static void say(recover_t *r, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void say(recover_t *r, const char *fmt, ...) {
    size_t n = strlen(r->note);
    if (n + 2 >= r->note_cap)
        return;
    if (n)
        r->note[n++] = ' ';
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(r->note + n, r->note_cap - n, fmt, ap);
    va_end(ap);
}

// Continue with `next` (a new reference; NULL: out of memory, no change).
static bool advance(recover_t *r, source_t *next) {
    if (!next)
        return false;
    source_release(r->disk);
    r->disk = next;
    r->changed = true;
    return true;
}

static bool read_at(source_t *s, uint64_t off, void *buf, size_t len) {
    uint64_t size = source_size(s);
    return off <= size && len <= size - off && source_read_exact(s, off, buf, len) == 0;
}

// === Evidence ===============================================================

// True when the 512 bytes at `m`, signature aside, are an HFS Master
// Directory Block of a volume that fits `avail` bytes: every field that
// lays the volume out agrees with the others.  A trimmed volume may claim up
// to twice what is there.
static bool mdb_plausible(const uint8_t *m, uint64_t avail) {
    uint32_t nblks = RD_BE16(m + MDB_OFF_NM_AL_BLKS), al = RD_BE32(m + MDB_OFF_AL_BLK_SIZ);
    uint32_t first = RD_BE16(m + MDB_OFF_AL_BL_ST), bitmap = RD_BE16(m + MDB_OFF_VBM_ST);
    if (nblks == 0 || al == 0 || al % BLK || al > 0x1000000u)
        return false;
    // The bitmap (a bit per allocation block) lies between the MDB and the first allocation block.
    if (bitmap < 3 || first < bitmap + (nblks + 4095) / 4096)
        return false;
    if (m[MDB_OFF_VN] == 0 || m[MDB_OFF_VN] > 27)
        return false;
    // The catalog file starts inside the volume.
    uint32_t ct = RD_BE32(m + MDB_OFF_CT_FL_SIZE);
    uint32_t ct_start = RD_BE16(m + MDB_OFF_CT_EXT_REC), ct_len = RD_BE16(m + MDB_OFF_CT_EXT_REC + 2);
    if (ct == 0 || ct % BLK || ct_len == 0 || ct_start + ct_len > nblks)
        return false;
    uint64_t claim = ((uint64_t)first + (uint64_t)nblks * (al / BLK) + 2) * BLK;
    return claim / 2 <= avail;
}

// True when the catalog the MDB `m` describes is where it says: a B-tree
// header node of 512-byte nodes, in the volume at `off`.
static bool catalog_there(source_t *s, uint64_t off, const uint8_t *m) {
    uint8_t node[BLK];
    uint64_t at = off + (uint64_t)RD_BE16(m + MDB_OFF_AL_BL_ST) * BLK +
                  (uint64_t)RD_BE16(m + MDB_OFF_CT_EXT_REC) * RD_BE32(m + MDB_OFF_AL_BLK_SIZ);
    // Node descriptor: ndType 1 (header) at 8; header record at 14: bthNodeSize at +18.
    return read_at(s, at, node, sizeof node) && node[8] == 1 && RD_BE16(node + 14 + 18) == BLK;
}

// The volume at `off`, `avail` bytes or less, is HFS by signature, layout and catalog.
static bool volume_there(source_t *s, uint64_t off, uint64_t avail, uint8_t m[BLK]) {
    return avail > MAC_VOLUME_HEADER_OFF + BLK && read_at(s, off + MAC_VOLUME_HEADER_OFF, m, BLK) &&
           RD_BE16(m + MDB_OFF_SIG) == HFS_SIG_BD && mdb_plausible(m, avail) && catalog_there(s, off, m);
}

// The strongest evidence, asked before anything is changed on a volume's
// word: its catalog reads as one, and lists something in the root folder.  A disk image
// whose data is packed, and whose block map is lost, shows a sound header
// over a catalog of noise.
static bool volume_opens(source_t *s, uint64_t off, uint64_t avail) {
    hfs_volume_t *vol = hfs_open_source(s, off, avail);
    hfs_dirent_t root;
    bool ok = vol && hfs_malformed_records(vol) == 0 && hfs_lookup(vol, NULL, 0, &root) == 0 && root.valence > 0;
    hfs_close(vol);
    return ok;
}

// Whether a classified header is one this layer leaves alone.
static bool header_sound(source_t *s, uint64_t off) {
    uint8_t sig[2];
    if (!read_at(s, off + MAC_VOLUME_HEADER_OFF, sig, 2))
        return false;
    uint16_t w = RD_BE16(sig);
    return w == HFS_SIG_BD || w == HFS_SIG_HP || w == HFS_SIG_HX || w == MFS_SIG;
}

// The System file a folder holds (type 'zsys', or 'ZSYS' before System 7,
// with a resource fork), and whether a Finder is beside it.
static bool folder_system(hfs_volume_t *vol, uint32_t cnid, hfs_dirent_t *sys, bool *finder) {
    bool found = false;
    *finder = false;
    hfs_dir_iter_t *it = hfs_opendir_cnid(vol, cnid);
    hfs_dirent_t e;
    while (it && hfs_readdir_next(it, &e) > 0) {
        if (e.is_dir)
            continue;
        bool system = memcmp(e.finder_info, "zsys", 4) == 0 || memcmp(e.finder_info, "ZSYS", 4) == 0;
        if (system && e.rsrc_fork.logical_size > 0) {
            *sys = e;
            found = true;
        } else if (memcmp(e.finder_info, "FNDR", 4) == 0) {
            *finder = true;
        }
    }
    hfs_closedir_iter(it);
    return found;
}

// The one folder at the volume's top level that holds a System and a Finder.
// Returns how many there are; the only one's CNID, name and System file in *out.
static int only_system_folder(hfs_volume_t *vol, uint32_t *cnid, char name[256], hfs_dirent_t *sys) {
    int n = 0;
    hfs_dir_iter_t *it = hfs_opendir_cnid(vol, HFS_ROOT_ID);
    hfs_dirent_t e, s;
    bool finder;
    while (it && hfs_readdir_next(it, &e) > 0) {
        if (!e.is_dir || !folder_system(vol, e.cnid, &s, &finder) || !finder)
            continue;
        if (n++ == 0) {
            *cnid = e.cnid;
            *sys = s;
            snprintf(name, 256, "%s", e.name);
        }
    }
    hfs_closedir_iter(it);
    return n;
}

// === A volume's own damage ==================================================

// Pascal volume name of an MDB as printable ASCII (the note's only use of it).
static void mdb_name(const uint8_t *m, char out[28]) {
    int n = m[MDB_OFF_VN] <= 27 ? m[MDB_OFF_VN] : 27;
    for (int i = 0; i < n; i++) {
        uint8_t c = m[MDB_OFF_VN + 1 + i];
        out[i] = c >= 0x20 && c < 0x7F ? (char)c : '?';
    }
    out[n] = '\0';
}

// The end of the last allocation block in use, in bytes from the start of the
// volume (its bitmap has a bit per block, the first block's the top one); 0
// when the bitmap cannot be read.
static uint64_t used_end(source_t *s, uint64_t off, const uint8_t *m) {
    uint32_t nblks = RD_BE16(m + MDB_OFF_NM_AL_BLKS);
    uint8_t bits[8192];
    if (!read_at(s, off + (uint64_t)RD_BE16(m + MDB_OFF_VBM_ST) * BLK, bits, (nblks + 7) / 8))
        return 0;
    while (nblks && !(bits[(nblks - 1) / 8] & (0x80u >> (nblks - 1) % 8)))
        nblks--;
    return (uint64_t)RD_BE16(m + MDB_OFF_AL_BL_ST) * BLK + (uint64_t)nblks * RD_BE32(m + MDB_OFF_AL_BLK_SIZ);
}

// Say so when the file ends inside the volume at `off` and files are in the
// missing part.  A volume trimmed of its free tail has lost nothing.
static void tell_cut_short(recover_t *r, uint64_t off, const uint8_t *m) {
    uint64_t size = source_size(r->disk), end = off + volume_hfs_blocks(m) * BLK;
    if (end <= size || off + used_end(r->disk, off, m) <= size)
        return;
    char name[28];
    mdb_name(m, name);
    say(r,
        "The image is cut short by %llu bytes, and files of “%s” were in the missing part, which reads as empty: get a "
        "complete copy of the image if you can.",
        (unsigned long long)(end - size), name);
}

// Say so when the volume, sound by its header, has a catalog (the list of its
// files) that does not read: it neither starts a Macintosh nor opens on one.
static void tell_unreadable(recover_t *r, extent_t v) {
    uint8_t m[BLK];
    if (!read_at(r->disk, v.off + MAC_VOLUME_HEADER_OFF, m, sizeof m) || RD_BE16(m + MDB_OFF_SIG) != HFS_SIG_BD ||
        RD_BE16(m + MDB_OFF_EMBED_SIG) == HFS_SIG_HP || !mdb_plausible(m, v.size))
        return;
    hfs_volume_t *vol = hfs_open_source(r->disk, v.off, v.size);
    // Its root folder gives up an entry, whatever count the folder claims
    hfs_dir_iter_t *it = vol ? hfs_opendir_cnid(vol, HFS_ROOT_ID) : NULL;
    hfs_dirent_t e;
    bool lists = it && hfs_readdir_next(it, &e) > 0;
    hfs_closedir_iter(it);
    hfs_close(vol);
    // An empty volume lists nothing, and its header says so.
    if (lists || (vol && !RD_BE16(m + MDB_OFF_NM_FLS) && !RD_BE16(m + MDB_OFF_NM_RT_DIRS)))
        return;
    char name[28];
    mdb_name(m, name);
    say(r,
        "“%s” is damaged: the list of its files cannot be read, so it cannot start the Macintosh. Disk First Aid, run "
        "from another startup disk, may repair it.",
        name);
}

// Say so when an image that holds no volume ends with the spare header of a
// larger one: its beginning is gone.
static void tell_headless(recover_t *r) {
    uint64_t size = source_size(r->disk) / BLK * BLK;
    size_t len = size < TAIL_BYTES ? (size_t)size : TAIL_BYTES;
    uint8_t *tail = malloc(len ? len : 1);
    bool ok = tail && read_at(r->disk, size - len, tail, len);
    for (size_t at = ok ? len : 0; at >= BLK; at -= BLK) {
        const uint8_t *m = tail + at - BLK;
        uint64_t b = (size - len + at) / BLK - 1;
        if (RD_BE16(m + MDB_OFF_SIG) != HFS_SIG_BD || !mdb_plausible(m, size) || volume_hfs_blocks(m) <= b + 2)
            continue;
        char name[28];
        mdb_name(m, name);
        say(r,
            "The image has only the end of the disk “%s”: its beginning is missing, so it cannot be used. Get a "
            "complete copy of it.",
            name);
        break;
    }
    free(tail);
}

// An HFS Plus volume that names a System Folder and stands alone, without the
// HFS wrapper a ROM starts from.
static void tell_plain_plus(recover_t *r) {
    uint8_t h[BLK];
    if (!read_at(r->disk, MAC_VOLUME_HEADER_OFF, h, sizeof h) || !RD_BE32(h + VH_OFF_FNDR_INFO))
        return;
    hfs_volume_t *vol = hfs_open_source(r->disk, 0, source_size(r->disk));
    if (vol)
        say(r,
            "“%s” holds a system on a plain HFS Plus volume, which cannot start the Macintosh: its ROM reads HFS only. "
            "Attach it beside another startup disk to use its files.",
            hfs_volume_name(vol));
    hfs_close(vol);
}

// Replace the first `len` bytes of the volume's header, if the volume then reads.
static bool patch_header(recover_t *r, extent_t v, const uint8_t *bytes, size_t len) {
    source_t *next = source_patch(r->disk, v.off + MAC_VOLUME_HEADER_OFF, bytes, len);
    if (next && !volume_opens(next, v.off, v.size)) {
        source_release(next);
        next = NULL;
    }
    return advance(r, next);
}

// Put back a damaged MDB: its signature when the rest of it is sound, else
// the alternate MDB's copy.  True when the volume has a sound one afterwards.
static bool repair_mdb(recover_t *r, extent_t v) {
    uint8_t m[BLK];
    if (v.size < 4 * BLK || !read_at(r->disk, v.off + MAC_VOLUME_HEADER_OFF, m, sizeof m))
        return false;
    uint16_t sig = RD_BE16(m + MDB_OFF_SIG);
    if (sig == HFS_SIG_HP || sig == HFS_SIG_HX || sig == MFS_SIG)
        return false; // another file system's header: not this one's to judge
    if (sig == HFS_SIG_BD && mdb_plausible(m, v.size))
        return true;
    if (mdb_plausible(m, v.size) && catalog_there(r->disk, v.off, m)) {
        static const uint8_t bd[2] = {'B', 'D'};
        if (!patch_header(r, v, bd, sizeof bd))
            return false;
        say(r, "The volume header's signature was missing and has been put back.");
        return true;
    }
    uint64_t blocks = v.size / BLK;
    uint64_t stop = blocks > ALT_SEARCH_BLOCKS + 3 ? blocks - ALT_SEARCH_BLOCKS : 3;
    for (uint64_t b = blocks; b-- > stop;) {
        // The alternate sits in the second-last block of the volume it describes.
        if (!read_at(r->disk, v.off + b * BLK, m, sizeof m) || RD_BE16(m) != HFS_SIG_BD ||
            volume_hfs_blocks(m) != b + 2 || !mdb_plausible(m, v.size) || !catalog_there(r->disk, v.off, m))
            continue;
        // The alternate is written when the catalog or extents file grows,
        // so its counts may be old.  A volume not marked cleanly unmounted
        // has them checked and rebuilt by the File Manager as it mounts.
        WR_BE16(m + MDB_OFF_ATRB, RD_BE16(m + MDB_OFF_ATRB) & ~MDB_ATRB_UNMOUNTED);
        if (!patch_header(r, v, m, sizeof m))
            return false;
        say(r, "The volume header was damaged; the volume's own spare copy of it is used instead.");
        return true;
    }
    return false;
}

// Boot blocks that lost nothing but their signature: the entry's BRA, a
// version, and the System file's name are there.
static bool boot_header_intact(const uint8_t *bb) {
    const uint8_t *name = bb + BB_OFF_SYS_NAME;
    if (bb[BB_OFF_ENTRY] != 0x60 || RD_BE16(bb + BB_OFF_VERSION) == 0 || name[0] == 0 || name[0] > 15)
        return false;
    for (int i = 1; i <= name[0]; i++)
        if (name[i] < 0x20)
            return false;
    return true;
}

// The boot blocks the System file carries: its 'boot' resource 1, the copy
// the system itself writes to a disk it makes a startup disk (Inside
// Macintosh V, "Resource Types").
static bool boot_blocks_from_system(hfs_volume_t *vol, const hfs_dirent_t *sys, uint8_t bb[BOOT_BLOCKS_LEN]) {
    uint64_t len = sys->rsrc_fork.logical_size;
    if (len > RFORK_MAX_FORK_LEN)
        return false;
    uint8_t *fork = malloc((size_t)len);
    size_t got = 0;
    bool ok = false;
    rfork_t *rf = NULL;
    if (fork && hfs_read_fork(vol, &sys->rsrc_fork, 0, fork, (size_t)len, &got) == 0 && got == len)
        rf = rfork_parse(fork, (size_t)len, NULL);
    const uint8_t *res = NULL;
    size_t n = 0;
    if (rf && rfork_lookup(rf, (const uint8_t *)"boot", 1, &res, &n, NULL, NULL) == 0 && n == BOOT_BLOCKS_LEN &&
        RD_BE16(res + BB_OFF_ID) == BB_SIG_LK) {
        memcpy(bb, res, BOOT_BLOCKS_LEN);
        ok = true;
    }
    rfork_free(rf);
    free(fork);
    return ok;
}

// What stands between a volume that holds a system and starting from it:
// its boot blocks, and the folder it names as its System Folder.  A volume
// without a system is left as it is, with nothing said.
static void repair_startup(recover_t *r, extent_t v) {
    uint8_t m[BLK], bb[BOOT_BLOCKS_LEN];
    tell_unreadable(r, v);
    if (!volume_there(r->disk, v.off, v.size, m) || !read_at(r->disk, v.off, bb, sizeof bb))
        return;
    bool signature = RD_BE16(bb + BB_OFF_ID) == BB_SIG_LK;
    uint32_t blessed = RD_BE32(m + MDB_OFF_FNDR_INFO);
    if (signature && blessed)
        return; // sound; nothing more is read
    // An HFS Plus volume in its HFS wrapper: the system is in the inner
    // volume, named by its header; the ROM starts from the wrapper.
    bool plus = RD_BE16(m + MDB_OFF_EMBED_SIG) == HFS_SIG_HP;
    if (plus) {
        uint8_t h[BLK];
        uint64_t in = v.off + (uint64_t)RD_BE16(m + MDB_OFF_AL_BL_ST) * BLK +
                      (uint64_t)RD_BE16(m + MDB_OFF_EMBED_ST) * RD_BE32(m + MDB_OFF_AL_BLK_SIZ);
        if (!blessed || !read_at(r->disk, in + MAC_VOLUME_HEADER_OFF, h, sizeof h))
            return;
        blessed = RD_BE32(h + VH_OFF_FNDR_INFO);
    }
    hfs_volume_t *vol = hfs_open_source(r->disk, v.off, v.size);
    if (!vol)
        return;
    const char *vname = hfs_volume_name(vol);
    hfs_dirent_t sys;
    char folder[256] = "";
    bool finder, bless = false;
    if (!blessed || !folder_system(vol, blessed, &sys, &finder)) {
        uint32_t cnid = 0;
        int n = plus ? 0 : only_system_folder(vol, &cnid, folder, &sys);
        if (n > 1)
            say(r,
                "“%s” holds %d System Folders and does not say which one to start from, so it cannot start the "
                "Macintosh. Start from another disk, open the System Folder to use, close it again and choose "
                "Restart, which writes the choice to the disk; then export that disk to keep it.",
                vname, n);
        if (n != 1) {
            hfs_close(vol);
            return;
        }
        blessed = cnid;
        bless = true;
    }
    bool boot = signature;
    if (!signature && boot_header_intact(bb)) {
        static const uint8_t lk[2] = {'L', 'K'};
        boot = advance(r, source_patch(r->disk, v.off + BB_OFF_ID, lk, sizeof lk));
        if (boot)
            say(r,
                "“%s” holds a system, but the startup signature was missing from its boot blocks; it has been put "
                "back.",
                vname);
    } else if (!signature) {
        boot = boot_blocks_from_system(vol, &sys, bb) && advance(r, source_patch(r->disk, v.off, bb, sizeof bb));
        if (boot)
            say(r,
                "“%s” holds a system, but its boot blocks were missing; the copy in its System file is used instead.",
                vname);
        else
            say(r,
                "“%s” holds a system, but it cannot start the Macintosh: its boot blocks are missing, and its System "
                "file has no usable copy of them. Attach it beside another startup disk to use its files.",
                vname);
    }
    if (boot && bless) {
        uint8_t id[4];
        WR_BE32(id, blessed);
        if (advance(r, source_patch(r->disk, v.off + MAC_VOLUME_HEADER_OFF + MDB_OFF_FNDR_INFO, id, sizeof id)))
            say(r, "“%s” did not say which folder is its System Folder; the only one it has, “%s”, is used.", vname,
                folder);
    }
    hfs_close(vol);
}

// === The disk's structure ===================================================

// True when the volume at `off` names a System Folder that holds a System.
static bool holds_system(source_t *s, uint64_t off, uint64_t avail, const uint8_t *m) {
    hfs_volume_t *vol = hfs_open_source(s, off, avail);
    hfs_dirent_t sys;
    char name[256];
    uint32_t cnid;
    bool finder;
    bool yes = vol && (folder_system(vol, RD_BE32(m + MDB_OFF_FNDR_INFO), &sys, &finder) ||
                       only_system_folder(vol, &cnid, name, &sys) == 1);
    hfs_close(vol);
    return yes;
}

// Find an HFS volume by its MDB in the first SCAN_BYTES, wherever it lies,
// and go on with that volume alone.  Among several, the first that holds a
// system, else the first.
static bool find_volume(recover_t *r) {
    uint64_t size = source_size(r->disk);
    size_t len = size < SCAN_BYTES ? (size_t)size : SCAN_BYTES;
    uint8_t *head = malloc(len ? len : 1);
    if (!head || !read_at(r->disk, 0, head, len)) {
        free(head);
        return false;
    }
    uint64_t found = 0;
    char name[28] = "";
    uint64_t claim = 0;
    int n = 0;
    for (size_t at = MAC_VOLUME_HEADER_OFF; at + BLK <= len && n < SCAN_MAX; at++) {
        const uint8_t *p = memchr(head + at, 'B', len - BLK - at + 1);
        if (!p)
            break;
        at = (size_t)(p - head);
        uint64_t off = at - MAC_VOLUME_HEADER_OFF, avail = size - off;
        if (p[1] != 'D' || !mdb_plausible(p, avail) || !catalog_there(r->disk, off, p))
            continue;
        if (!volume_opens(r->disk, off, avail))
            continue;
        bool sys = holds_system(r->disk, off, avail, p);
        if (n++ == 0 || sys) {
            found = off;
            claim = volume_hfs_blocks(p) * BLK;
            mdb_name(p, name);
        }
        if (sys)
            break;
        // Past the volume's structures: its files may hold images of their own.
        at += BLK;
    }
    free(head);
    if (!n || found == 0)
        return false;
    uint64_t avail = size - found;
    if (!advance(r, source_view(r->disk, found, claim < avail ? claim : avail, NULL)))
        return false;
    say(r,
        "The disk's partition map or header is missing or damaged; the volume “%s” was found %llu bytes into the image "
        "and is used on its own.",
        name, (unsigned long long)found);
    return true;
}

// Give the image whole sectors: a file cut inside its last one is filled up.
// Only on the word of a volume in it that reads (the one at `off`): an odd
// size is also what a packed image without its block map has.
static void fill_sector(recover_t *r, uint64_t off) {
    uint64_t size = source_size(r->disk), whole = (size + BLK - 1) / BLK * BLK;
    if (whole == size || !volume_opens(r->disk, off, size - off))
        return;
    uint8_t m[BLK];
    bool inside = read_at(r->disk, off + MAC_VOLUME_HEADER_OFF, m, sizeof m) &&
                  off + volume_hfs_blocks(m) * BLK > whole; // more is missing than the sector's rest
    if (advance(r, source_pad(r->disk, whole, 0, NULL, 0)) && !inside)
        say(r, "The image ends in the middle of a sector; the missing %llu bytes read as empty.",
            (unsigned long long)(whole - size));
}

// Give the image of a bare floppy volume the floppy's size.
static void fit_floppy(recover_t *r) {
    uint64_t size = source_size(r->disk);
    uint8_t m[BLK];
    if (!volume_there(r->disk, 0, size, m))
        return;
    uint64_t want = volume_hfs_blocks(m) * BLK;
    bool floppy = want == 400 * 1024 || want == 800 * 1024 || want == 720 * 1024 || want == 1440 * 1024;
    if (!floppy || want == size || (size > want && size - want > FLOPPY_TRAILER_MAX) || !volume_opens(r->disk, 0, size))
        return;
    if (want < size) {
        if (advance(r, source_view(r->disk, 0, want, NULL)))
            say(r, "The image has %llu extra bytes after the end of the floppy disk; they are ignored.",
                (unsigned long long)(size - want));
        return;
    }
    bool alt = want - 2 * BLK >= size; // the alternate MDB, when it was cut off
    if (advance(r, source_pad(r->disk, want, want - 2 * BLK, alt ? m : NULL, alt ? BLK : 0)))
        say(r, "The image is cut short by %llu bytes; the missing part reads as empty.",
            (unsigned long long)(want - size));
}

// Give a partitioned disk cut short inside the volume `v` its full length:
// `v` as its map entry has it, `end` where the map's last HFS partition ends.
static void extend_disk(recover_t *r, extent_t v, uint64_t end) {
    uint64_t size = source_size(r->disk);
    uint8_t m[BLK];
    if (v.off >= size || !volume_there(r->disk, v.off, v.size, m) || !volume_opens(r->disk, v.off, size - v.off))
        return;
    uint64_t vol_end = v.off + volume_hfs_blocks(m) * BLK;
    if (vol_end <= size || vol_end > end || end - size > EXTEND_MAX)
        return;
    tell_cut_short(r, v.off, m);
    // The volume's alternate MDB, when it was cut off with the rest.
    uint64_t at = vol_end - 2 * BLK;
    bool alt = at >= size;
    advance(r, source_pad(r->disk, end, alt ? at : 0, alt ? m : NULL, alt ? BLK : 0));
}

// The rest of a bare volume's repairs, its header being sound.
static void repair_bare(recover_t *r) {
    fit_floppy(r);
    // The image layer opens a trimmed bare volume at its full size (image_wrap_extended_blocks).
    // However much is gone, the header, catalog and listing in what is left are evidence enough.
    uint8_t m[BLK];
    if (volume_there(r->disk, 0, UINT64_MAX, m) && volume_opens(r->disk, 0, source_size(r->disk)))
        tell_cut_short(r, 0, m);
    fill_sector(r, 0);
    repair_startup(r, (extent_t){0, source_size(r->disk)});
}

// A partitioned disk: repair each Apple_HFS partition's volume, or find the
// volume when the map leads to none.
static void recover_partitioned(recover_t *r) {
    apm_table_t *t = image_apm_parse_source(r->disk, NULL);
    if (!t)
        return;
    uint64_t size = source_size(r->disk);
    bool claims = false, sound = false, foreign = false;
    extent_t v[SCAN_MAX], whole[SCAN_MAX]; // in the file, and as the map has it
    uint64_t end = 0; // of the last HFS partition
    int n = 0;
    for (uint32_t i = 0; i < t->n_partitions; i++) {
        const apm_partition_t *p = &t->partitions[i];
        // A/UX reads the map itself, and its discs start from a floppy.
        foreign = foreign || p->fs_kind == APM_FS_UFS;
        if (p->fs_kind != APM_FS_HFS)
            continue;
        claims = true;
        extent_t e = {(uint64_t)p->start_block * BLK, (uint64_t)p->size_blocks * BLK};
        if (e.off + e.size > end)
            end = e.off + e.size;
        if (e.off >= size)
            continue;
        extent_t full = e;
        if (e.size > size - e.off)
            e.size = size - e.off;
        if (n < SCAN_MAX) {
            whole[n] = full;
            v[n++] = e;
        }
        sound = sound || header_sound(r->disk, e.off);
    }
    // A map cut short may have lost its Apple_HFS entry.
    claims = claims || t->n_partitions < t->map_block_count;
    image_apm_free(t);
    if (foreign)
        return;
    for (int i = 0; i < n; i++)
        if (end > size)
            extend_disk(r, whole[i], end);
    for (int i = 0; i < n; i++)
        if (repair_mdb(r, v[i]) || header_sound(r->disk, v[i].off)) {
            sound = true;
            fill_sector(r, v[i].off);
            repair_startup(r, v[i]);
        }
    if (claims && !sound && find_volume(r))
        repair_bare(r);
}

source_t *image_recover(source_t *disk, char *note, size_t note_cap) {
    recover_t r = {.disk = source_retain(disk), .note = note, .note_cap = note_cap};
    note[0] = '\0';
    uint64_t size = source_size(disk);
    uint8_t *head = malloc(VOLUME_SNIFF_HEAD);
    size_t len = size < VOLUME_SNIFF_HEAD ? (size_t)size : VOLUME_SNIFF_HEAD;
    if (head && size > MAC_VOLUME_HEADER_OFF + BLK && read_at(disk, 0, head, len)) {
        volume_kind_t kind = volume_sniff(head, len, size).kind;
        bool pc = RD_BE16(head + BLK - 2) == 0x55AA; // a PC's boot record: not a Macintosh disk
        if (kind == VOL_APM) {
            recover_partitioned(&r);
        } else {
            uint8_t m[BLK];
            bool damaged = kind == VOL_HFS && !volume_there(disk, 0, size, m);
            // Without any evidence of an HFS volume the file is what it is.
            if ((kind == VOL_NONE && !pc) || damaged)
                (void)(repair_mdb(&r, (extent_t){0, size}) || find_volume(&r));
            if (kind == VOL_HFS || r.changed)
                repair_bare(&r);
            else if (kind == VOL_HFSPLUS || kind == VOL_HFSX)
                tell_plain_plus(&r);
            else if (kind == VOL_NONE && !pc)
                tell_headless(&r);
        }
    }
    free(head);
    if (r.changed) {
        if (note[0])
            say(&r, "The image file itself is not changed.");
        return r.disk;
    }
    source_release(r.disk);
    return NULL;
}
