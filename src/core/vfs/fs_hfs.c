// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// fs_hfs.c
// Read-only HFS / HFS+ catalog walker.  Loads the catalog file into memory
// on open, scans every leaf node to collect catalog records in a flat
// array, and answers directory enumeration / path lookup / fork reads
// against that snapshot.  After the walk the records are ordered by parent
// folder (the catalog's own key order) and indexed by parent CNID, so a
// lookup or a directory listing finds its folder's records by binary
// search and then scans only that folder's entries.
//
// HFS and HFS+ share the snapshot machinery (the flat cat_rec_t / xt_rec
// arrays, lookup, readdir, and the extent-walking fork reader); only the
// on-disk parse differs.  hfs_open_source sniffs the signature at volume+1024 and
// dispatches to open_classic (MDB-based, MacRoman names, 16-bit allocation
// blocks) or open_plus (Volume-Header-based, UTF-16 names, 32-bit
// allocation blocks, 8 inline fork extents).  See Apple TN1150 for the
// HFS Plus on-disk format.

#include "fs_hfs.h"

#include "common.h"
#include "log.h"
#include "mac_disk_layout.h"
#include "macroman.h"
#include "namespace.h"
#include "source.h"
#include "vbuf.h"

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

LOG_USE_CLASS(image);

// ---- Big-endian helpers ----------------------------------------------------

// MacRoman -> UTF-8 transcoder lives in macroman.{c,h} so future
// consumers can share the table without depending on fs_hfs.c.

// ---- HFS on-disk offsets --------------------------------------------------

#define HFS_MDB_OFF_IN_VOL MAC_VOLUME_HEADER_OFF

// Master Directory Block field offsets (bytes, from MDB start).  The
// signature and allocation-geometry fields (MDB_OFF_SIG .. MDB_OFF_AL_BL_ST)
// are in mac_disk_layout.h, shared with the volume classifier.
#define MDB_OFF_VN         36 // pstring up to 28 bytes
#define MDB_OFF_XT_FL_SIZE 130 // extents overflow file size (u32)
#define MDB_OFF_XT_EXT_REC 134 // 3 x (startABlk:2, numABlks:2) for the EO file
#define MDB_OFF_CT_FL_SIZE 146
#define MDB_OFF_CT_EXT_REC 150 // 3 x (startABlk:2, numABlks:2)

// Classic-HFS "embedded HFS+" wrapper fields (TN1150 "HFS Wrapper").  When a
// classic MDB carries drEmbedSigWord == "H+", the real volume is an HFS Plus
// volume embedded inside the wrapper's allocation space at drEmbedExtent.
#define MDB_OFF_EMBED_SIG   0x7C // uint16 drEmbedSigWord
#define MDB_OFF_EMBED_START 0x7E // uint16 drEmbedExtent.startBlock (wrapper ablocks)
#define MDB_OFF_EMBED_COUNT 0x80 // uint16 drEmbedExtent.blockCount (wrapper ablocks)

// ---- HFS Plus on-disk offsets (TN1150) ------------------------------------

#define HFSP_VH_OFF_IN_VOL MAC_VOLUME_HEADER_OFF // Volume Header sits 1024 bytes into the volume

// HFS Plus Volume Header field offsets (bytes, from header start).  The
// signature and size fields (VH_OFF_SIG, VH_OFF_BLOCK_SIZE,
// VH_OFF_TOTAL_BLKS) are in mac_disk_layout.h.
#define VH_OFF_CAT_FORK 0x110 // HFSPlusForkData catalogFile
#define VH_OFF_EXT_FORK 0xC0 // HFSPlusForkData extentsFile

// HFSPlusForkData (80 bytes): logicalSize(8) clumpSize(4) totalBlocks(4)
// then 8 x HFSPlusExtentDescriptor (startBlock:4, blockCount:4).
#define FORKDATA_OFF_LGLEN  0x00 // uint64
#define FORKDATA_OFF_EXTENT 0x10 // 8 x (startBlock:4, blockCount:4)

// HFS Plus catalog key: keyLength(2) parentID(4) nodeName{length:2, UTF16[]}.
#define HFSP_KEY_OFF_PARENT  0x02
#define HFSP_KEY_OFF_NAMELEN 0x06
#define HFSP_KEY_OFF_NAME    0x08

// HFS Plus catalog record types (int16 at record-data offset 0).
#define HFSP_REC_FOLDER        0x0001
#define HFSP_REC_FILE          0x0002
#define HFSP_REC_FOLDER_THREAD 0x0003
#define HFSP_REC_FILE_THREAD   0x0004

// HFSPlusCatalogFolder field offsets (record data, after recordType).
#define HFSP_FOLDER_OFF_VALENCE 0x04
#define HFSP_FOLDER_OFF_ID      0x08
#define HFSP_OFF_MOD_DATE       0x10 // contentModDate, folder and file alike
// HFSPlusCatalogFile field offsets.
#define HFSP_FILE_OFF_ID       0x08
#define HFSP_FILE_OFF_USERINFO 0x30 // FInfo(16) + FXInfo(16) = 32 contiguous bytes
#define HFSP_FILE_OFF_DATAFORK 0x58 // HFSPlusForkData (80)
#define HFSP_FILE_OFF_RSRCFORK 0xA8 // HFSPlusForkData (80)
#define HFSP_FILE_REC_MIN      0xF8 // 248 bytes: a complete file record
// HFSPlusCatalogThread: recordType(2) reserved(2) parentID(4) nodeName{...}.
#define HFSP_THREAD_OFF_NAMELEN 0x08

// Well-known HFS Plus CNIDs (TN1150).
#define HFSP_ROOT_PARENT_ID  1 // parent of the root folder
#define HFSP_ROOT_FOLDER_ID  2 // the root folder itself (kHFSRootFolderID)
#define HFSP_EXTENTS_FILE_ID 3 // kHFSExtentsFileID
#define HFSP_CATALOG_FILE_ID 4 // kHFSCatalogFileID

// B-tree node descriptor (14 bytes).
#define NODE_OFF_F_LINK  0
#define NODE_OFF_B_LINK  4
#define NODE_OFF_KIND    8
#define NODE_OFF_HEIGHT  9
#define NODE_OFF_NRECS   10
#define NODE_KIND_LEAF   0xFF // stored as signed int8 = -1
#define NODE_KIND_INDEX  0
#define NODE_KIND_HEADER 1
#define NODE_KIND_MAP    2

// Header record offsets (within node 0's first record).
#define HDR_OFF_DEPTH      0
#define HDR_OFF_ROOT       2
#define HDR_OFF_NRECS      6
#define HDR_OFF_FIRST_LEAF 10
#define HDR_OFF_LAST_LEAF  14
#define HDR_OFF_NODE_SIZE  18

// Catalog record types.
#define CAT_REC_FOLDER        1
#define CAT_REC_FILE          2
#define CAT_REC_FOLDER_THREAD 3
#define CAT_REC_FILE_THREAD   4

// Catalog folder/file record field offsets (record-data, after cdrType byte).
// Folder (kHFSFolderRecord):
#define FOLDER_OFF_VALENCE 4 // after cdrType(1)+reserved(1)+flags(2)
#define FOLDER_OFF_DIRID   6
#define FOLDER_OFF_MDDAT   14
// File (kHFSFileRecord):
#define FILE_OFF_FINFO      4
#define FILE_OFF_FILEID     20
#define FILE_OFF_DATA_LGLEN 26
#define FILE_OFF_RSRC_LGLEN 36
#define FILE_OFF_MDDAT      48
#define FILE_OFF_FXINFO     56
#define FILE_OFF_DATA_EXT   74
#define FILE_OFF_RSRC_EXT   86

// ---- Internal types -------------------------------------------------------

// One flattened catalog record.  We keep only what callers need; of the
// dates only the modification date is kept, and attribute flags are dropped.  The name is stored already
// transcoded to UTF-8 (from MacRoman for HFS, UTF-16 for HFS+) so the
// shared lookup/enumerate code is encoding-agnostic.
typedef struct cat_rec {
    uint32_t parent_cnid;
    char name[256]; // UTF-8, NUL-terminated (long HFS+ names truncated)
    uint8_t record_type; // CAT_REC_FOLDER / CAT_REC_FILE (threads filtered out)
    uint32_t cnid;
    uint32_t valence; // folder only
    hfs_fork_t data_fork; // file only
    hfs_fork_t rsrc_fork; // file only
    uint8_t finder_info[32];
    uint32_t mod_date; // Mac seconds since 1904
    uint32_t seq; // position in the leaf walk (keeps the parent sort stable)
    // Classic HFS only: the on-disk MacRoman name folded to upper case the
    // way the File Manager compares names (macroman_fold).
    uint8_t mac_key_len;
    uint8_t mac_key[31];
} cat_rec_t;

// One leaf record from the Extents Overflow file.  Each one supplies an
// additional 3 extents for some (fork, file) past its inline extents.
// HFS specifies that the EO file is keyed by (forkType, fileNumber,
// startBlock) where startBlock is the *logical* block number within the
// fork where this set of extents begins.  Multiple EO records per fork
// chain together: their startBlock values cover [startBlock, startBlock
// + sum(num_ablocks across the 3 extents)).
typedef struct hfs_xt_rec {
    uint8_t fork_type; // 0x00 = data fork, 0xFF = resource fork
    uint32_t file_id; // CNID of the owning file
    uint32_t start_block; // logical allocation-block index within the fork
    struct {
        uint32_t start_ablock; // allocation block on volume
        uint32_t num_ablocks;
    } extents[HFS_FORK_EXTENTS]; // 3 used by HFS, up to 8 by HFS+
} hfs_xt_rec_t;

struct hfs_volume {
    source_t *src; // the whole disk (retained)
    uint64_t partition_off; // byte offset of the partition inside the image
    uint64_t partition_size; // partition length in bytes
    uint32_t alloc_block_size;
    uint64_t alloc_block0_byte_off; // partition_off + drAlBlSt * 512
    char volume_name[256]; // UTF-8; sized to hold a full HFS+ name
    bool classic; // classic HFS (MacRoman names) rather than HFS+
    cat_rec_t *records; // ordered by parent CNID, catalog order within one
    size_t n_records;
    // One entry per folder that has children: its records are
    // records[first .. first + count).  Sorted by parent CNID.
    struct hfs_dir_slice {
        uint32_t parent_cnid;
        uint32_t first;
        uint32_t count;
    } *dirs;
    size_t n_dirs;
    // Extents Overflow snapshot.  Loaded eagerly at open time from the EO
    // file's own inline extents (drXTExtRec in the MDB, or the Volume
    // Header's extentsFile fork): the EO file never has overflow extents
    // of its own.  It is small in practice (usually < 8 KB), so walking it
    // linearly per lookup is fine.
    hfs_xt_rec_t *xt_records;
    size_t n_xt_records;
    size_t malformed_records; // B-tree leaf records dropped as malformed, all trees
};

struct hfs_dir_iter {
    const hfs_volume_t *vol;
    size_t cursor; // next record of the folder's slice
    size_t end; // one past the slice's last record
};

// ---- Helpers --------------------------------------------------------------

// Populate a fork descriptor from a file record's length + extents field.
// `file_id` and `fork_type` are the inputs to the Extents Overflow file
// lookup that hfs_read_fork performs when a request spills past the
// inline extents.
static void parse_fork(const uint8_t *rec_data, size_t logical_off, size_t ext_off, uint32_t file_id, uint8_t fork_type,
                       hfs_fork_t *out) {
    memset(out, 0, sizeof(*out));
    out->logical_size = RD_BE32(rec_data + logical_off);
    out->file_id = file_id;
    out->fork_type = fork_type;
    for (int i = 0; i < HFS_INLINE_EXTENTS; i++) {
        out->extents[i].start_ablock = RD_BE16(rec_data + ext_off + i * 4);
        out->extents[i].num_ablocks = RD_BE16(rec_data + ext_off + i * 4 + 2);
    }
}

// Read raw bytes from the image relative to the partition start.
static int read_partition(hfs_volume_t *vol, uint64_t off, void *buf, size_t n) {
    return source_read_partition(vol->src, vol->partition_off, vol->partition_size, off, buf, n);
}

// ---- B-tree scan ----------------------------------------------------------

// What a leaf-record parser tells the walker.  A negated errno aborts the walk.
enum {
    HFS_REC_OK = 0, // used, or deliberately passed over (a thread record)
    HFS_REC_MALFORMED = 1, // dropped: counted and logged
};

// Parses one leaf record of `rec_size` bytes (key and data) into `ctx`.
typedef int (*hfs_leaf_rec_fn)(void *ctx, const uint8_t *rec, size_t rec_size);

// Walk a B-tree's leaf chain from `first_leaf`, handing every record to
// `fn`.  This owns what the four trees (HFS and HFS+ catalog and extents
// overflow) share: the forward-link cycle bound, the leaf-kind check and
// the record-offset table at the end of each node.  A record whose offsets
// are out of the node, or that `fn` calls malformed, is skipped, counted in
// vol->malformed_records and logged once per tree as "`tree`: N malformed
// record(s) skipped; `lost`".  Returns 0, -EINVAL when a node's offset
// table does not fit, or fn's negated errno.
static int hfs_btree_walk_leaves(hfs_volume_t *vol, const uint8_t *buf, size_t size, size_t node_size,
                                 uint32_t first_leaf, hfs_leaf_rec_fn fn, void *ctx, const char *tree,
                                 const char *lost) {
    uint32_t node_idx = first_leaf;
    // Hard upper bound on chain length: at most one visit per node in the
    // file.  Anything past that means a forward-link cycle.
    size_t max_nodes = node_size ? (size / node_size) + 1 : 0;
    size_t visited = 0;
    size_t skipped = 0;
    int rc = 0;

    while (rc == 0 && node_idx != 0 && visited++ < max_nodes) {
        uint64_t off = (uint64_t)node_idx * node_size;
        if (off + node_size > size)
            break;
        const uint8_t *node = buf + off;
        if (node[NODE_OFF_KIND] != NODE_KIND_LEAF)
            break;
        uint16_t nrecs = RD_BE16(node + NODE_OFF_NRECS);
        // Record offset table lives at the end of the node: 2 bytes per pointer,
        // nrecs+1 entries (last one is the free-space sentinel).
        if (node_size < 14 + (size_t)(nrecs + 1) * 2) {
            rc = -EINVAL;
            break;
        }
        for (uint16_t i = 0; i < nrecs && rc == 0; i++) {
            uint16_t rec_off = RD_BE16(node + node_size - (i + 1) * 2);
            uint16_t next = RD_BE16(node + node_size - (i + 2) * 2);
            if (rec_off < 14 || next > node_size || next <= rec_off) {
                skipped++;
                continue;
            }
            rc = fn(ctx, node + rec_off, (size_t)(next - rec_off));
            if (rc == HFS_REC_MALFORMED) {
                skipped++;
                rc = 0;
            }
        }
        node_idx = RD_BE32(node + NODE_OFF_F_LINK);
    }
    vol->malformed_records += skipped;
    if (skipped)
        LOG(1, "%s: %zu malformed record(s) skipped; %s", tree, skipped, lost);
    return rc;
}

// A growing array of catalog records.
typedef struct {
    cat_rec_t *v;
    size_t n, cap;
} cat_vec_t;

// A growing array of extents-overflow records.
typedef struct {
    hfs_xt_rec_t *v;
    size_t n, cap;
} xt_vec_t;

// Append one zeroed element of `size` bytes to the array *v (n used, cap
// allocated); NULL when out of memory.
static void *vec_push(void **v, size_t *n, size_t *cap, size_t size, size_t min_cap) {
    uint8_t *nv = gs_grow(*v, cap, *n + 1, size, min_cap);
    if (!nv)
        return NULL;
    *v = nv;
    void *r = nv + (*n)++ * size;
    memset(r, 0, size);
    return r;
}

static cat_rec_t *cat_push(cat_vec_t *a) {
    return vec_push((void **)&a->v, &a->n, &a->cap, sizeof(*a->v), 64);
}

static hfs_xt_rec_t *xt_push(xt_vec_t *a) {
    return vec_push((void **)&a->v, &a->n, &a->cap, sizeof(*a->v), 32);
}

// The catalog walk's state: the records, and (HFS+) the volume name the
// root folder's thread (or, failing that, its folder record) supplies.
typedef struct {
    cat_vec_t recs;
    char *vol_name;
    size_t vol_name_cap;
} hfs_cat_ctx_t;

// Parse one HFS catalog leaf record into the cat_vec_t `ctx`.  Folder and
// file records are kept; thread records are passed over.
static int hfs_cat_leaf_rec(void *ctx, const uint8_t *rec, size_t rec_size) {
    cat_vec_t *recs = &((hfs_cat_ctx_t *)ctx)->recs;
    // Key: keyLen(1) + reserved(1) + parID(4) + nameLen(1) + name[]
    if (rec_size < 7) {
        return HFS_REC_MALFORMED;
    }
    uint8_t key_len = rec[0];
    if (key_len < 1 + 4 || key_len > 37) {
        return HFS_REC_MALFORMED;
    }
    uint32_t parent_cnid = RD_BE32(rec + 2);
    uint8_t name_len = rec[6];
    // The name must lie inside both the key and the record.  The key
    // length alone bounds neither, and the name is read -- and shown to
    // the user -- before anything else checks it.
    if (name_len > 31 || (size_t)name_len + 6 > key_len || (size_t)name_len + 7 > rec_size) {
        return HFS_REC_MALFORMED;
    }
    // Key storage (including keyLen byte) padded up to even length.
    size_t key_bytes = 1 + key_len;
    if (key_bytes & 1)
        key_bytes++;
    if (key_bytes >= rec_size) {
        return HFS_REC_MALFORMED;
    }
    const uint8_t *rec_data = rec + key_bytes;
    size_t data_size = rec_size - key_bytes;
    if (data_size < 2) {
        return HFS_REC_MALFORMED;
    }

    uint8_t type = rec_data[0];
    if (type != CAT_REC_FOLDER && type != CAT_REC_FILE)
        return HFS_REC_OK; // filter out thread records

    cat_rec_t *r = cat_push(recs);
    if (!r)
        return -ENOMEM;
    r->parent_cnid = parent_cnid;
    // Transcode the MacRoman on-disk name to UTF-8 once, at parse time, and
    // keep its folded form for lookups.
    macroman_to_utf8(rec + 7, name_len, r->name, sizeof(r->name));
    r->mac_key_len = name_len;
    for (uint8_t k = 0; k < name_len; k++)
        r->mac_key[k] = macroman_fold(rec[7 + k]);
    r->record_type = type;

    if (type == CAT_REC_FOLDER && data_size >= 10) {
        r->valence = RD_BE16(rec_data + FOLDER_OFF_VALENCE);
        r->cnid = RD_BE32(rec_data + FOLDER_OFF_DIRID);
        if (data_size >= FOLDER_OFF_MDDAT + 4)
            r->mod_date = RD_BE32(rec_data + FOLDER_OFF_MDDAT);
    } else if (type == CAT_REC_FILE && data_size >= 98) {
        r->cnid = RD_BE32(rec_data + FILE_OFF_FILEID);
        r->mod_date = RD_BE32(rec_data + FILE_OFF_MDDAT);
        // 0x00 = data fork, 0xFF = resource fork (HFS convention,
        // matches the EO-file key's forkType byte).
        parse_fork(rec_data, FILE_OFF_DATA_LGLEN, FILE_OFF_DATA_EXT, r->cnid, 0x00, &r->data_fork);
        parse_fork(rec_data, FILE_OFF_RSRC_LGLEN, FILE_OFF_RSRC_EXT, r->cnid, 0xFF, &r->rsrc_fork);
        // FInfo (16 bytes) + FXInfo (16 bytes) form a contiguous 32-byte
        // Finder info block in the on-disk record.
        memcpy(r->finder_info, rec_data + FILE_OFF_FINFO, 16);
        memcpy(r->finder_info + 16, rec_data + FILE_OFF_FXINFO, 16);
    } else {
        recs->n--; // malformed; drop it
        return HFS_REC_MALFORMED;
    }
    return HFS_REC_OK;
}

// ---- Extents Overflow file --------------------------------------------------
//
// The EO file is loaded into memory at open time from its own inline
// extents (it never has overflow extents of its own).  Its leaf chain
// becomes a flat list of (forkType, fileID, startBlock, extents) records
// that hfs_read_fork consults when a request runs past a fork's inline
// extents -- the classic HFS catalog's own further extents among them.

// Parse one EO leaf record into the xt_vec_t `ctx`.  Each record
// in the EO B-tree has:
//   key: keyLen(1) + forkType(1) + reserved(1?) + fileNumber(4) + startBlock(2)
//   data: 3 × (startBlock(2) + numBlocks(2))
// Inside Macintosh: Files §2-72 documents keyLen = 7 (the byte after it
// is the forkType; reserved byte may or may not be present — in HFS the
// "reserved" byte is the high byte of the keyLen field, so keyLen of 7
// implies a 7-byte key body of forkType(1) + fileNumber(4) + startBlock(2)).
static int hfs_xt_leaf_rec(void *ctx, const uint8_t *rec, size_t rec_size) {
    xt_vec_t *recs = ctx;
    // keyLen(1) + a 7-byte key (forkType, fileNumber, startBlock), then
    // three extents (12 bytes).  Checked before any field is read.
    const size_t key_bytes = 1 + 7;
    if (rec_size < key_bytes + 12 || rec[0] != 7)
        return HFS_REC_MALFORMED;
    const uint8_t *rec_data = rec + key_bytes;
    hfs_xt_rec_t *r = xt_push(recs);
    if (!r)
        return -ENOMEM;
    r->fork_type = rec[1];
    r->file_id = RD_BE32(rec + 2);
    r->start_block = RD_BE16(rec + 6);
    for (int e = 0; e < HFS_INLINE_EXTENTS; e++) {
        r->extents[e].start_ablock = RD_BE16(rec_data + e * 4);
        r->extents[e].num_ablocks = RD_BE16(rec_data + e * 4 + 2);
    }
    return HFS_REC_OK;
}

// Walk an extents-overflow leaf chain (HFS or HFS+, as `fn` parses it)
// into vol->xt_records.
static int collect_xt(hfs_volume_t *vol, const uint8_t *xt_buf, size_t xt_size, size_t node_size, uint32_t first_leaf,
                      hfs_leaf_rec_fn fn, const char *tree) {
    xt_vec_t recs = {0};
    int rc = hfs_btree_walk_leaves(vol, xt_buf, xt_size, node_size, first_leaf, fn, &recs, tree,
                                   "the fork extents they hold will not be read");
    if (rc < 0) {
        free(recs.v);
        return rc;
    }
    vol->xt_records = recs.v;
    vol->n_xt_records = recs.n;
    return 0;
}

// Find the EO record that covers the requested logical-block offset for
// a (forkType, fileID).  Multiple EO records can chain together; the
// matching one is the highest-start_block record with start_block <=
// `need_block`.  Returns NULL when no overflow extent covers the
// request (the caller falls through to zero-padding).
static const hfs_xt_rec_t *find_xt_record(const hfs_volume_t *vol, uint8_t fork_type, uint32_t file_id,
                                          uint32_t need_block) {
    const hfs_xt_rec_t *best = NULL;
    for (size_t i = 0; i < vol->n_xt_records; i++) {
        const hfs_xt_rec_t *r = &vol->xt_records[i];
        if (r->fork_type != fork_type || r->file_id != file_id)
            continue;
        if (r->start_block > need_block)
            continue;
        if (!best || r->start_block > best->start_block)
            best = r;
    }
    return best;
}

// Read a whole special-file fork (catalog / extents) into a freshly
// allocated buffer via the shared extent reader, following overflow
// extents already loaded.  What no extent covers reads as zeros.  `cap`
// bounds the allocation against a corrupt logicalSize.  Returns 0 on
// success; caller frees *out_buf.
static int read_fork_to_buffer(hfs_volume_t *vol, const hfs_fork_t *fork, uint64_t cap, uint8_t **out_buf,
                               size_t *out_size) {
    uint64_t sz = fork->logical_size;
    if (sz == 0 || sz > cap)
        return -EINVAL;
    uint8_t *buf = malloc((size_t)sz);
    if (!buf)
        return -ENOMEM;
    size_t got = 0;
    int rc = hfs_read_fork(vol, fork, 0, buf, (size_t)sz, &got);
    if (rc < 0) {
        free(buf);
        return rc;
    }
    *out_buf = buf;
    *out_size = (size_t)sz;
    return 0;
}

// Order by parent CNID, then by position in the leaf walk.
static int cmp_parent_seq(const void *a, const void *b) {
    const cat_rec_t *x = a, *y = b;
    if (x->parent_cnid != y->parent_cnid)
        return x->parent_cnid < y->parent_cnid ? -1 : 1;
    return x->seq < y->seq ? -1 : (x->seq > y->seq);
}

// Order the records by parent CNID and build the per-folder index.  A
// well-formed catalog is keyed by (parentID, name), so its leaf walk is
// already in parent order and the sort is skipped; a damaged one is sorted,
// keeping catalog order within each folder.
static int index_by_parent(hfs_volume_t *vol) {
    cat_rec_t *r = vol->records;
    size_t n = vol->n_records;
    bool sorted = true;
    size_t n_dirs = n ? 1 : 0;
    for (size_t i = 1; i < n; i++) {
        if (r[i].parent_cnid < r[i - 1].parent_cnid)
            sorted = false;
        if (r[i].parent_cnid != r[i - 1].parent_cnid)
            n_dirs++;
    }
    if (!sorted) {
        for (size_t i = 0; i < n; i++)
            r[i].seq = (uint32_t)i;
        qsort(r, n, sizeof(*r), cmp_parent_seq);
        n_dirs = n ? 1 : 0;
        for (size_t i = 1; i < n; i++)
            if (r[i].parent_cnid != r[i - 1].parent_cnid)
                n_dirs++;
    }
    if (n_dirs == 0)
        return 0;
    vol->dirs = calloc(n_dirs, sizeof(*vol->dirs));
    if (!vol->dirs)
        return -ENOMEM;
    size_t d = 0;
    for (size_t i = 0; i < n; i++) {
        if (i == 0 || r[i].parent_cnid != r[i - 1].parent_cnid)
            vol->dirs[d++] = (struct hfs_dir_slice){.parent_cnid = r[i].parent_cnid, .first = (uint32_t)i};
        vol->dirs[d - 1].count++;
    }
    vol->n_dirs = n_dirs;
    return 0;
}

// The folder `parent_cnid`'s records (binary search of the index); NULL
// when it has none.
static const struct hfs_dir_slice *find_slice(const hfs_volume_t *vol, uint32_t parent_cnid) {
    size_t lo = 0, hi = vol->n_dirs;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        uint32_t p = vol->dirs[mid].parent_cnid;
        if (p == parent_cnid)
            return &vol->dirs[mid];
        if (p < parent_cnid)
            lo = mid + 1;
        else
            hi = mid;
    }
    return NULL;
}

// The record array cut down to what it holds: it grew by doubling, and it
// lives as long as the volume.
static cat_rec_t *shrink_records(cat_rec_t *recs, size_t n, size_t cap) {
    if (n == 0 || n == cap)
        return recs;
    cat_rec_t *fit = realloc(recs, n * sizeof(*recs));
    return fit ? fit : recs;
}

// Walk a catalog leaf chain (HFS or HFS+, as `fn` parses it) into
// vol->records (and, HFS+, vol->volume_name), then index it by parent.
static int collect_catalog(hfs_volume_t *vol, const uint8_t *cat_buf, size_t cat_size, size_t node_size,
                           uint32_t first_leaf, hfs_leaf_rec_fn fn, const char *tree) {
    hfs_cat_ctx_t c = {.vol_name = vol->volume_name, .vol_name_cap = sizeof(vol->volume_name)};
    int rc = hfs_btree_walk_leaves(vol, cat_buf, cat_size, node_size, first_leaf, fn, &c, tree,
                                   "the files they describe will not be found");
    if (rc < 0) {
        free(c.recs.v);
        return rc;
    }
    vol->records = shrink_records(c.recs.v, c.recs.n, c.recs.cap);
    vol->n_records = c.recs.n;
    return index_by_parent(vol);
}

// ---- Comparison / lookup --------------------------------------------------

// Populate a VFS-facing dirent from an internal record.
static void fill_dirent(const cat_rec_t *r, hfs_dirent_t *out) {
    memset(out, 0, sizeof(*out));
    snprintf(out->name, sizeof(out->name), "%s", r->name);
    // HFS↔Unix path-separator swap: HFS allows '/' in filenames and
    // uses ':' as the on-disk separator.  Our VFS uses '/' as the
    // path separator, so we expose any '/' bytes in HFS names as ':'
    // instead — symmetric with the comparison fold in mac_name_eq().
    // Callers that need the literal on-disk name can pull it from the
    // raw record; this is the VFS-facing view.
    for (char *p = out->name; *p; p++) {
        if (*p == '/')
            *p = ':';
    }
    out->is_dir = (r->record_type == CAT_REC_FOLDER);
    out->cnid = r->cnid;
    out->valence = r->valence;
    out->data_fork = r->data_fork;
    out->rsrc_fork = r->rsrc_fork;
    memcpy(out->finder_info, r->finder_info, 32);
    out->mod_date = r->mod_date;
}

// ---- Classic HFS open -----------------------------------------------------

// Open a classic HFS volume.  `mdb` is the already-read 512-byte Master
// Directory Block (signature "BD" verified by the caller); re-using it
// avoids a second read.
// Validate a B-tree node size read from a header record: a power of two in
// [512, max] and no larger than the file we loaded.  Classic HFS allows up
// to 8192 (HFS_NODE_MAX), HFS+ up to 32768 (HFSP_NODE_MAX); every B-tree of
// both goes through here.
#define HFS_NODE_MAX  8192
#define HFSP_NODE_MAX 32768
static bool node_size_ok(size_t node_size, size_t max, size_t file_size) {
    return node_size >= 512 && node_size <= max && (node_size & (node_size - 1)) == 0 && node_size <= file_size;
}

static hfs_volume_t *open_classic(source_t *src, uint64_t partition_byte_offset, uint64_t partition_byte_size,
                                  const uint8_t *mdb) {
    hfs_volume_t *vol = calloc(1, sizeof(*vol));
    if (!vol)
        return NULL;
    vol->classic = true;
    vol->src = source_retain(src);
    vol->partition_off = partition_byte_offset;
    vol->partition_size = partition_byte_size;
    vol->alloc_block_size = RD_BE32(mdb + MDB_OFF_AL_BLK_SIZ);
    uint32_t al_bl_st = RD_BE16(mdb + MDB_OFF_AL_BL_ST);
    vol->alloc_block0_byte_off = (uint64_t)al_bl_st * 512;
    if (vol->alloc_block_size == 0 || vol->alloc_block_size % 512 != 0) {
        hfs_close(vol);
        return NULL;
    }

    // Volume name pstring at MDB + 36.
    uint8_t vn_len = mdb[MDB_OFF_VN];
    if (vn_len > 27)
        vn_len = 27;
    macroman_to_utf8(mdb + MDB_OFF_VN + 1, vn_len, vol->volume_name, sizeof(vol->volume_name));

    // 1) Extents Overflow file first (drXTFlSize / drXTExtRec): it holds
    // the further extents of any fork past its 3 inline ones -- the
    // catalog's own included -- so the catalog read below can follow them.
    // An empty or unreadable EO file is not an error; many small volumes
    // have nothing in it.
    hfs_fork_t xt_fork;
    parse_fork(mdb, MDB_OFF_XT_FL_SIZE, MDB_OFF_XT_EXT_REC, HFSP_EXTENTS_FILE_ID, 0x00, &xt_fork);
    uint8_t *xt = NULL;
    size_t xt_size = 0;
    if (xt_fork.logical_size > 0 && read_fork_to_buffer(vol, &xt_fork, 8u * 1024 * 1024, &xt, &xt_size) == 0 &&
        xt_size >= 14 + HDR_OFF_NODE_SIZE + 2) {
        size_t xt_node_size = RD_BE16(xt + 14 + HDR_OFF_NODE_SIZE);
        if (node_size_ok(xt_node_size, HFS_NODE_MAX, xt_size))
            (void)collect_xt(vol, xt, xt_size, xt_node_size, RD_BE32(xt + 14 + HDR_OFF_FIRST_LEAF), hfs_xt_leaf_rec,
                             "HFS extents overflow"); // non-fatal
    }
    free(xt);

    // 2) Catalog file (drCTFlSize / drCTExtRec, then file 4's overflow
    // extents).  Its first extent must lie inside the partition: a catalog
    // with nothing readable is not a volume.  64 MiB caps a corrupt size;
    // realistic catalogs are < 8 MiB.
    hfs_fork_t cat_fork;
    parse_fork(mdb, MDB_OFF_CT_FL_SIZE, MDB_OFF_CT_EXT_REC, HFSP_CATALOG_FILE_ID, 0x00, &cat_fork);
    uint64_t first_ext =
        vol->alloc_block0_byte_off + (uint64_t)cat_fork.extents[0].start_ablock * vol->alloc_block_size;
    uint64_t first_len = cat_fork.logical_size < vol->alloc_block_size ? cat_fork.logical_size : vol->alloc_block_size;
    uint8_t *cat = NULL;
    size_t cat_size = 0;
    if (cat_fork.extents[0].num_ablocks == 0 || !source_range_fits(first_ext, first_len, vol->partition_size) ||
        read_fork_to_buffer(vol, &cat_fork, 64u * 1024 * 1024, &cat, &cat_size) < 0) {
        hfs_close(vol);
        return NULL;
    }

    // Parse B-tree header node (node 0).  Standard HFS node size is 512.
    if (cat_size < 14 + 106) {
        free(cat);
        hfs_close(vol);
        return NULL;
    }
    // The header record starts right after the 14-byte node descriptor.
    size_t node_size = RD_BE16(cat + 14 + HDR_OFF_NODE_SIZE);
    if (node_size == 0)
        node_size = 512;
    // A catalog shorter than one node would send the leaf walker past EOF.
    if (!node_size_ok(node_size, HFS_NODE_MAX, cat_size)) {
        free(cat);
        hfs_close(vol);
        return NULL;
    }
    uint32_t first_leaf = RD_BE32(cat + 14 + HDR_OFF_FIRST_LEAF);

    int rc = collect_catalog(vol, cat, cat_size, node_size, first_leaf, hfs_cat_leaf_rec, "HFS catalog");
    free(cat);
    if (rc < 0) {
        hfs_close(vol);
        return NULL;
    }
    return vol;
}

// ---- HFS Plus open --------------------------------------------------------
//
// HFS+ shares the snapshot consumers (lookup / readdir / hfs_read_fork) but
// has its own on-disk parse: a Volume Header instead of an MDB, UTF-16
// names, 32-bit allocation blocks based at the volume start, and 8 inline
// fork extents.  We assemble the same cat_rec_t / hfs_xt_rec_t arrays so
// everything downstream is identical.  See Apple TN1150.

// Populate a fork descriptor from an 80-byte HFSPlusForkData (8 extents).
static void parse_hfsplus_fork(const uint8_t *fd, uint32_t file_id, uint8_t fork_type, hfs_fork_t *out) {
    out->logical_size = RD_BE64(fd + FORKDATA_OFF_LGLEN);
    out->file_id = file_id;
    out->fork_type = fork_type;
    for (int i = 0; i < HFS_FORK_EXTENTS; i++) {
        out->extents[i].start_ablock = RD_BE32(fd + FORKDATA_OFF_EXTENT + i * 8);
        out->extents[i].num_ablocks = RD_BE32(fd + FORKDATA_OFF_EXTENT + i * 8 + 4);
    }
}

// Parse one HFS+ extents-overflow leaf record.  Key is a fixed 10-byte
// HFSPlusExtentKey; data is 8 extent descriptors (64 bytes).
static int hfsp_xt_leaf_rec(void *ctx, const uint8_t *rec, size_t rec_size) {
    xt_vec_t *recs = ctx;
    if (rec_size < 2)
        return HFS_REC_MALFORMED;
    uint16_t key_len = RD_BE16(rec); // big (uint16) keys
    if (key_len != 10)
        return HFS_REC_MALFORMED;
    size_t key_area = 2 + 10;
    if (key_area + 64 > rec_size)
        return HFS_REC_MALFORMED; // need 8 extents of data
    const uint8_t *recdata = rec + key_area;
    hfs_xt_rec_t *r = xt_push(recs);
    if (!r)
        return -ENOMEM;
    r->fork_type = rec[2]; // forkType (rec[3] is pad)
    r->file_id = RD_BE32(rec + 4);
    r->start_block = RD_BE32(rec + 8);
    for (int e = 0; e < HFS_FORK_EXTENTS; e++) {
        r->extents[e].start_ablock = RD_BE32(recdata + e * 8);
        r->extents[e].num_ablocks = RD_BE32(recdata + e * 8 + 4);
    }
    return HFS_REC_OK;
}

// Parse one HFS+ catalog leaf record, appending folder/file records.
// Thread records are passed over, except the root folder's thread (and the
// root folder record itself), from which we recover the volume name.
static int hfsp_cat_leaf_rec(void *ctx, const uint8_t *rec, size_t rec_size) {
    hfs_cat_ctx_t *c = ctx;
    if (rec_size < 2)
        return HFS_REC_MALFORMED;
    // HFSPlusCatalogKey: keyLength(2) parentID(4) nodeName{len:2, UTF16}.
    uint16_t key_len = RD_BE16(rec);
    size_t key_area = 2 + (size_t)key_len;
    if (key_len < 6 || key_area > rec_size)
        return HFS_REC_MALFORMED;
    uint32_t parent_cnid = RD_BE32(rec + HFSP_KEY_OFF_PARENT);
    uint16_t name_units = RD_BE16(rec + HFSP_KEY_OFF_NAMELEN);
    if (name_units > 255 || HFSP_KEY_OFF_NAME + (size_t)name_units * 2 > key_area)
        return HFS_REC_MALFORMED;
    const uint8_t *namep = rec + HFSP_KEY_OFF_NAME;
    const uint8_t *recdata = rec + key_area;
    size_t data_size = rec_size - key_area;
    if (data_size < 2)
        return HFS_REC_MALFORMED;
    int16_t type = (int16_t)RD_BE16(recdata);

    // The root folder's thread record holds the volume name.
    if (type == HFSP_REC_FOLDER_THREAD && parent_cnid == HFSP_ROOT_FOLDER_ID) {
        uint16_t vn_units = (data_size >= HFSP_THREAD_OFF_NAMELEN + 2) ? RD_BE16(recdata + HFSP_THREAD_OFF_NAMELEN) : 0;
        if (vn_units > 0 && (size_t)HFSP_THREAD_OFF_NAMELEN + 2 + (size_t)vn_units * 2 <= data_size)
            utf16be_to_utf8(recdata + HFSP_THREAD_OFF_NAMELEN + 2, vn_units, c->vol_name, c->vol_name_cap);
        return HFS_REC_OK;
    }
    if (type != HFSP_REC_FOLDER && type != HFSP_REC_FILE)
        return HFS_REC_OK; // skip threads / unknown record types
    if (type == HFSP_REC_FOLDER && data_size < HFSP_FOLDER_OFF_ID + 4)
        return HFS_REC_MALFORMED;
    if (type == HFSP_REC_FILE && data_size < HFSP_FILE_REC_MIN)
        return HFS_REC_MALFORMED;

    cat_rec_t *r = cat_push(&c->recs);
    if (!r)
        return -ENOMEM;
    r->parent_cnid = parent_cnid;
    utf16be_to_utf8(namep, name_units, r->name, sizeof(r->name));

    if (type == HFSP_REC_FOLDER) {
        r->record_type = CAT_REC_FOLDER;
        r->valence = RD_BE32(recdata + HFSP_FOLDER_OFF_VALENCE);
        r->cnid = RD_BE32(recdata + HFSP_FOLDER_OFF_ID);
        if (data_size >= HFSP_OFF_MOD_DATE + 4)
            r->mod_date = RD_BE32(recdata + HFSP_OFF_MOD_DATE);
        // The root folder record (folderID==2) names the volume; use it
        // as a fallback if the thread record didn't already set the name.
        if (r->cnid == HFSP_ROOT_FOLDER_ID && c->vol_name[0] == '\0')
            snprintf(c->vol_name, c->vol_name_cap, "%s", r->name);
    } else { // HFSP_REC_FILE
        r->record_type = CAT_REC_FILE;
        r->cnid = RD_BE32(recdata + HFSP_FILE_OFF_ID);
        r->mod_date = RD_BE32(recdata + HFSP_OFF_MOD_DATE);
        parse_hfsplus_fork(recdata + HFSP_FILE_OFF_DATAFORK, r->cnid, 0x00, &r->data_fork);
        parse_hfsplus_fork(recdata + HFSP_FILE_OFF_RSRCFORK, r->cnid, 0xFF, &r->rsrc_fork);
        // FInfo (16) + FXInfo (16) are contiguous in the record.
        memcpy(r->finder_info, recdata + HFSP_FILE_OFF_USERINFO, 32);
    }
    return HFS_REC_OK;
}

// Open an HFS+ / HFSX volume whose Volume Header sits at offset 1024 from
// `partition_byte_offset`.  Returns NULL on any error.
static hfs_volume_t *open_plus(source_t *src, uint64_t partition_byte_offset, uint64_t partition_byte_size) {
    if (partition_byte_size < HFSP_VH_OFF_IN_VOL + 512)
        return NULL;

    uint8_t vh[512];
    if (source_read_exact(src, partition_byte_offset + HFSP_VH_OFF_IN_VOL, vh, sizeof(vh)) != 0)
        return NULL;
    uint16_t sig = RD_BE16(vh + VH_OFF_SIG);
    if (sig != HFS_SIG_HP && sig != HFS_SIG_HX)
        return NULL;
    uint32_t block_size = RD_BE32(vh + VH_OFF_BLOCK_SIZE);
    if (block_size == 0 || block_size % 512 != 0 || block_size > (1u << 20))
        return NULL;

    hfs_volume_t *vol = calloc(1, sizeof(*vol));
    if (!vol)
        return NULL;
    vol->src = source_retain(src);
    vol->partition_off = partition_byte_offset;
    vol->partition_size = partition_byte_size;
    vol->alloc_block_size = block_size;
    vol->alloc_block0_byte_off = 0; // HFS+ allocation block 0 is the volume start

    // 1) Extents-overflow file first, so the catalog read can follow
    // overflow extents.  The extents file is never fragmented past its own
    // 8 inline extents, so reading it with no overflow table (the table we
    // are about to build) is safe and well-defined.
    hfs_fork_t ext_fork;
    parse_hfsplus_fork(vh + VH_OFF_EXT_FORK, HFSP_EXTENTS_FILE_ID, 0x00, &ext_fork);
    if (ext_fork.logical_size > 0) {
        uint8_t *xt = NULL;
        size_t xt_size = 0;
        if (read_fork_to_buffer(vol, &ext_fork, 32u * 1024 * 1024, &xt, &xt_size) == 0) {
            if (xt_size >= 14 + HDR_OFF_NODE_SIZE + 2) {
                size_t xt_node = RD_BE16(xt + 14 + HDR_OFF_NODE_SIZE);
                uint32_t xt_first = RD_BE32(xt + 14 + HDR_OFF_FIRST_LEAF);
                // An empty extents tree (firstLeafNode == 0) is normal.
                if (xt_first != 0 && node_size_ok(xt_node, HFSP_NODE_MAX, xt_size))
                    (void)collect_xt(vol, xt, xt_size, xt_node, xt_first, hfsp_xt_leaf_rec,
                                     "HFS+ extents overflow"); // non-fatal
            }
            free(xt);
        }
    }

    // 2) Catalog file (now able to follow overflow extents).
    hfs_fork_t cat_fork;
    parse_hfsplus_fork(vh + VH_OFF_CAT_FORK, HFSP_CATALOG_FILE_ID, 0x00, &cat_fork);
    uint8_t *cat = NULL;
    size_t cat_size = 0;
    if (read_fork_to_buffer(vol, &cat_fork, 128u * 1024 * 1024, &cat, &cat_size) < 0) {
        hfs_close(vol);
        return NULL;
    }
    if (cat_size < 14 + HDR_OFF_NODE_SIZE + 2) {
        free(cat);
        hfs_close(vol);
        return NULL;
    }
    size_t node_size = RD_BE16(cat + 14 + HDR_OFF_NODE_SIZE);
    uint32_t first_leaf = RD_BE32(cat + 14 + HDR_OFF_FIRST_LEAF);
    if (!node_size_ok(node_size, HFSP_NODE_MAX, cat_size)) {
        free(cat);
        hfs_close(vol);
        return NULL;
    }
    int rc = collect_catalog(vol, cat, cat_size, node_size, first_leaf, hfsp_cat_leaf_rec, "HFS+ catalog");
    free(cat);
    if (rc < 0) {
        hfs_close(vol);
        return NULL;
    }

    if (vol->volume_name[0] == '\0')
        snprintf(vol->volume_name, sizeof(vol->volume_name), "HFS+");
    return vol;
}

// ---- Public API -----------------------------------------------------------

hfs_volume_t *hfs_open_source(source_t *src, uint64_t partition_byte_offset, uint64_t partition_byte_size) {
    if (!src || partition_byte_size < HFS_MDB_OFF_IN_VOL + 512)
        return NULL;

    // Read the 512-byte block at volume+1024: a classic HFS MDB or an HFS+
    // Volume Header.  The signature word decides which parser to run.
    uint8_t hdr[512];
    if (source_read_exact(src, partition_byte_offset + HFS_MDB_OFF_IN_VOL, hdr, sizeof(hdr)) != 0)
        return NULL;
    uint16_t sig = RD_BE16(hdr + MDB_OFF_SIG);

    if (sig == HFS_SIG_HP || sig == HFS_SIG_HX)
        return open_plus(src, partition_byte_offset, partition_byte_size);

    if (sig == HFS_SIG_BD) {
        // Classic HFS — unless it's a thin wrapper around an embedded HFS+
        // volume (drEmbedSigWord == "H+"), in which case redirect there.
        if (RD_BE16(hdr + MDB_OFF_EMBED_SIG) == HFS_SIG_HP) {
            uint32_t al_blk_siz = RD_BE32(hdr + MDB_OFF_AL_BLK_SIZ);
            uint32_t al_bl_st = RD_BE16(hdr + MDB_OFF_AL_BL_ST);
            uint32_t emb_start = RD_BE16(hdr + MDB_OFF_EMBED_START);
            uint32_t emb_count = RD_BE16(hdr + MDB_OFF_EMBED_COUNT);
            if (al_blk_siz == 0 || al_blk_siz % 512 != 0)
                return NULL;
            // Embedded-volume location, per TN1150 "HFS Wrapper".
            uint64_t emb_off = (uint64_t)al_bl_st * 512 + (uint64_t)emb_start * al_blk_siz;
            uint64_t emb_size = (uint64_t)emb_count * al_blk_siz;
            if (emb_off + HFSP_VH_OFF_IN_VOL + 512 > partition_byte_size)
                return NULL;
            if (emb_size == 0 || emb_off + emb_size > partition_byte_size)
                emb_size = partition_byte_size - emb_off; // tolerate a bad blockCount
            return open_plus(src, partition_byte_offset + emb_off, emb_size);
        }
        return open_classic(src, partition_byte_offset, partition_byte_size, hdr);
    }

    return NULL;
}

void hfs_close(hfs_volume_t *vol) {
    if (!vol)
        return;
    free(vol->records);
    free(vol->dirs);
    free(vol->xt_records);
    source_release(vol->src);
    free(vol);
}

const char *hfs_volume_name(const hfs_volume_t *vol) {
    return vol ? vol->volume_name : "";
}

size_t hfs_malformed_records(const hfs_volume_t *vol) {
    return vol ? vol->malformed_records : 0;
}

// Find a record with the given parent CNID and UTF-8 name, scanning only
// that folder's records.  Classic HFS compares as the File Manager does:
// both names in MacRoman, upper-cased by macroman_fold, so "crème" and
// "CRÈME" stay distinct while "café" finds "CAFÉ"; a name MacRoman cannot
// hold matches nothing.  HFS+ keeps the VFS-wide mac_name_eq.
static const cat_rec_t *find_child(const hfs_volume_t *vol, uint32_t parent_cnid, const char *name) {
    const struct hfs_dir_slice *d = find_slice(vol, parent_cnid);
    if (!d)
        return NULL;
    const cat_rec_t *r = vol->records + d->first;
    const cat_rec_t *end = r + d->count;
    if (vol->classic) {
        uint8_t key[255];
        int len = macroman_name_key(name, key, sizeof(key));
        if (len < 0 || len > 31)
            return NULL;
        for (; r < end; r++)
            if (r->mac_key_len == len && memcmp(r->mac_key, key, (size_t)len) == 0)
                return r;
        return NULL;
    }
    for (; r < end; r++)
        if (mac_name_eq(r->name, name))
            return r;
    return NULL;
}

int hfs_lookup(hfs_volume_t *vol, const char *const *components, size_t nc, hfs_dirent_t *out) {
    if (!vol || !out)
        return -EINVAL;
    if (nc == 0) {
        // Synthetic root folder entry — no real catalog record exists for
        // CNID 2 as a child, but callers may still ask for its metadata.
        memset(out, 0, sizeof(*out));
        snprintf(out->name, sizeof(out->name), "%s", vol->volume_name);
        out->is_dir = true;
        out->cnid = HFS_ROOT_ID;
        const struct hfs_dir_slice *root = find_slice(vol, HFS_ROOT_ID);
        out->valence = root ? root->count : 0;
        return 0;
    }
    uint32_t parent = HFS_ROOT_ID;
    const cat_rec_t *r = NULL;
    for (size_t i = 0; i < nc; i++) {
        r = find_child(vol, parent, components[i]);
        if (!r)
            return -ENOENT;
        // Descend only if this isn't the last component.
        if (i + 1 < nc) {
            if (r->record_type != CAT_REC_FOLDER)
                return -ENOTDIR;
            parent = r->cnid;
        }
    }
    fill_dirent(r, out);
    return 0;
}

hfs_dir_iter_t *hfs_opendir_cnid(hfs_volume_t *vol, uint32_t parent_cnid) {
    if (!vol)
        return NULL;
    hfs_dir_iter_t *iter = calloc(1, sizeof(*iter));
    if (!iter)
        return NULL;
    iter->vol = vol;
    const struct hfs_dir_slice *d = find_slice(vol, parent_cnid);
    if (d) {
        iter->cursor = d->first;
        iter->end = (size_t)d->first + d->count;
    }
    return iter;
}

int hfs_readdir_next(hfs_dir_iter_t *iter, hfs_dirent_t *out) {
    if (!iter || !out)
        return -EINVAL;
    if (iter->cursor >= iter->end)
        return 0;
    fill_dirent(&iter->vol->records[iter->cursor++], out);
    return 1;
}

void hfs_closedir_iter(hfs_dir_iter_t *iter) {
    free(iter);
}

// One fork read in progress: the request, how much of it is filled, and
// how far along the fork the extent walk is.
typedef struct {
    hfs_volume_t *vol;
    uint64_t off; // fork offset the request starts at
    size_t n; // bytes requested (clamped to the fork)
    uint8_t *dst;
    size_t done; // bytes filled so far
    uint64_t cursor; // fork byte offset where the next extent starts
    uint64_t blocks; // fork allocation blocks walked so far
} fork_read_t;

// Walk one extent of `count` allocation blocks starting at volume block
// `start`: copy the part of it the request still needs, then advance past
// it.  An extent outside the partition is a hole, zero-filled like any
// range no extent covers -- not a reason to fail the whole fork.  Returns
// 0, or a negated errno when the read fails.
static int fork_read_extent(fork_read_t *fr, uint32_t start, uint32_t count) {
    hfs_volume_t *vol = fr->vol;
    uint64_t ext_bytes = (uint64_t)count * vol->alloc_block_size;
    if (ext_bytes == 0)
        return 0;
    uint64_t ext_end = fr->cursor + ext_bytes;
    uint64_t want = fr->off + fr->done;
    if (fr->done < fr->n && want < ext_end) {
        uint64_t rel = (want > fr->cursor) ? (want - fr->cursor) : 0;
        uint64_t take = ext_bytes - rel;
        if (take > fr->n - fr->done)
            take = fr->n - fr->done;
        uint64_t at = vol->alloc_block0_byte_off + (uint64_t)start * vol->alloc_block_size + rel;
        if (source_range_fits(at, take, vol->partition_size)) {
            int rc = read_partition(vol, at, fr->dst + fr->done, (size_t)take);
            if (rc < 0)
                return rc;
        } else {
            memset(fr->dst + fr->done, 0, (size_t)take);
        }
        fr->done += (size_t)take;
    }
    fr->cursor = ext_end;
    fr->blocks += count;
    return 0;
}

int hfs_read_fork(hfs_volume_t *vol, const hfs_fork_t *fork, uint64_t off, void *buf, size_t n, size_t *nread) {
    if (!vol || !fork || !buf)
        return -EINVAL;
    if (nread)
        *nread = 0;
    if (off >= fork->logical_size) {
        // Reads past EOF return zero bytes, not an error.
        return 0;
    }
    // Clamp to logical size.
    uint64_t remaining = fork->logical_size - off;
    if (n > remaining)
        n = (size_t)remaining;

    fork_read_t fr = {.vol = vol, .off = off, .n = n, .dst = buf};

    // 1) Inline extents from the catalog record (3 for HFS, up to 8 for
    // HFS+; unused trailing slots have num_ablocks==0 and are skipped).
    for (int i = 0; i < HFS_FORK_EXTENTS && fr.done < n; i++) {
        int rc = fork_read_extent(&fr, fork->extents[i].start_ablock, fork->extents[i].num_ablocks);
        if (rc < 0)
            return rc;
    }

    // 2) Extents Overflow file — repeatedly look up the EO record for
    // (fork_type, file_id) that covers the fork block the walk has reached,
    // and walk its extents.  A record that lies wholly before the
    // requested offset still advances the walk (by blocks, with nothing
    // copied), so progress is measured in blocks.  Stop when no record
    // covers the walk's position or one advances nothing (a malformed
    // chain); each record is walked at most once on a well-formed volume,
    // which bounds the loop.
    for (size_t guard = 0; fr.done < n && fork->file_id != 0 && guard <= vol->n_xt_records; guard++) {
        if (fr.blocks > UINT32_MAX)
            break;
        const hfs_xt_rec_t *xt = find_xt_record(vol, fork->fork_type, fork->file_id, (uint32_t)fr.blocks);
        if (!xt)
            break;
        uint64_t blocks_before = fr.blocks;
        // The record covers fork blocks [start_block, start_block + sum of
        // its extents).  Skip the part of it the walk has already passed.
        uint64_t rec_block = xt->start_block;
        for (int i = 0; i < HFS_FORK_EXTENTS && fr.done < n; i++) {
            uint32_t ext_count = xt->extents[i].num_ablocks;
            if (ext_count == 0)
                continue;
            if (rec_block + ext_count <= fr.blocks) {
                rec_block += ext_count;
                continue;
            }
            uint32_t skip = (fr.blocks > rec_block) ? (uint32_t)(fr.blocks - rec_block) : 0;
            int rc = fork_read_extent(&fr, xt->extents[i].start_ablock + skip, ext_count - skip);
            if (rc < 0)
                return rc;
            rec_block += ext_count;
        }
        if (fr.blocks == blocks_before)
            break;
    }

    // Whatever isn't covered by inline + overflow extents (a fork whose
    // extents are missing, or a corrupt volume) zero-pads to satisfy the
    // logical_size contract.
    if (fr.done < n) {
        LOG(2, "fork %u/%02x: bytes %llu..%llu are in no extent; read as zeros", (unsigned)fork->file_id,
            (unsigned)fork->fork_type, (unsigned long long)(off + fr.done), (unsigned long long)(off + n));
        memset(fr.dst + fr.done, 0, n - fr.done);
    }
    if (nread)
        *nread = n;
    return 0;
}

// ============================================================================
// The disk namespace's view (fs_ops_t, namespace.h)
// ============================================================================

static void hfs_entry(const hfs_dirent_t *d, fs_entry_t *out) {
    memset(out, 0, sizeof(*out));
    snprintf(out->name, sizeof(out->name), "%s", d->name);
    out->is_dir = d->is_dir;
    out->size = d->is_dir ? 0 : d->data_fork.logical_size;
    out->rsrc_size = d->is_dir ? 0 : d->rsrc_fork.logical_size;
    out->mtime = fs_unix_time(d->mod_date);
    out->id = d->cnid;
    out->data_fork = d->data_fork;
    out->rsrc_fork = d->rsrc_fork;
    if (!d->is_dir) {
        memcpy(out->finder_info, d->finder_info, GS_FINDER_INFO_SIZE);
        out->has_finder_info = true;
    }
}
static void *hfs_ops_open(source_t *src, uint64_t off, uint64_t size) {
    return hfs_open_source(src, off, size);
}
static void hfs_ops_close(void *vol) {
    hfs_close(vol);
}
static int hfs_ops_lookup(void *vol, const char *const *comp, size_t nc, fs_entry_t *out) {
    hfs_dirent_t d = {0};
    int rc = hfs_lookup(vol, comp, nc, &d);
    if (rc == 0)
        hfs_entry(&d, out);
    return rc;
}
static void *hfs_ops_opendir(void *vol, uint64_t dir_id) {
    return hfs_opendir_cnid(vol, (uint32_t)dir_id);
}
static int hfs_ops_readdir(void *iter, fs_entry_t *out) {
    hfs_dirent_t d = {0};
    int rc = hfs_readdir_next(iter, &d);
    if (rc > 0)
        hfs_entry(&d, out);
    return rc;
}
static void hfs_ops_closedir(void *iter) {
    hfs_closedir_iter(iter);
}
static int hfs_ops_read(void *vol, const fs_entry_t *file, source_fork_t fork, uint64_t off, void *buf, size_t n,
                        size_t *nread) {
    return hfs_read_fork(vol, fork == GS_FORK_RSRC ? &file->rsrc_fork : &file->data_fork, off, buf, n, nread);
}

// HFS and HFS+ as the disk namespace sees them
const fs_ops_t hfs_fs_ops = {"HFS",
                             true,
                             HFS_ROOT_ID,
                             hfs_ops_open,
                             hfs_ops_close,
                             hfs_ops_lookup,
                             hfs_ops_opendir,
                             hfs_ops_readdir,
                             hfs_ops_closedir,
                             hfs_ops_read};
