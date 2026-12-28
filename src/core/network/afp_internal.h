// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// afp_internal.h
// What the AFP server's translation units share: appletalk_server.c (the
// command handlers and dispatch), afp_volume.c (the volume table and server
// identity), afp_params.c (the parameter-area codec) and afp_enum.c
// (FPEnumerate).  Not for use outside them.
//
// The server was one 4,000-line file holding five concerns;
// the split follows the section banners it already had.

#ifndef AFP_INTERNAL_H
#define AFP_INTERNAL_H

#include "afp_catalog.h"
#include "afp_desktop.h"
#include "afp_fork.h"
#include "afp_limits.h"
#include "afp_meta.h"
#include "afp_wire.h"
#include "appletalk.h"
#include "common.h"

#include <dirent.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <sys/stat.h>
#include <time.h>

// The name limits, three different things kept apart:
//  - AFP_MAC_NAME_MAX (31): a Mac name as clients see it, HFS's Str31 -- the
//    length every name the server sends is held to (afp_params.c says how a
//    longer host name is shortened);
//  - AFP_MAX_NAME (255): the most a Pascal-string name on the wire can hold,
//    and so what a parsed client name or a host name's MacRoman form is
//    sized for (host buffers allow 3 UTF-8 bytes per character);
//  - AFP_MAX_REL_PATH: a share-relative host path, the catalog's ceiling.
// A volume name is shorter still: AFP_VOL_NAME_MAX (27), the HFS volume-name
// limit, enforced once when the volume is added so it is listed and opened
// under the same name.
#define AFP_MAC_NAME_MAX 31
#define AFP_VOL_NAME_MAX 27
#define AFP_MAX_NAME     255
#define AFP_MAX_REL_PATH AFP_CAT_MAX_PATH
#define AFP_LOG_HEX_MAX  64

// Volume table size.  One entry per share; the object model exposes the live
// ones as `appletalk.afp.volumes`.
#define AFP_MAX_VOLUMES ATALK_AFP_MAX_VOLUMES

// The least reply buffer the dispatcher accepts: one ATP response packet,
// which ASP always offers.  Every fixed-size reply fits in it.
#define AFP_MIN_REPLY 578

// Upper bound on concurrent ASP sessions, mirroring the stack's own table.
#define AFP_MAX_SESSIONS ATALK_ASP_MAX_SESSIONS

// NBP entity strings for the AFP server.
#define AFP_ENTITY_OBJECT "Shared Folders"
#define AFP_ENTITY_TYPE   "AFPServer"

// Wire fields are 32-bit and classic clients cap a volume at 2 GB, so every
// size we report is clamped here.
#define AFP_VOL_SIZE_CEILING   AFP_FORK_MAX_LENGTH // 2 GB - 1 KB, kept 512-byte aligned
#define AFP_VOL_FALLBACK_TOTAL (1024u * 1024u * 1024u)
#define AFP_VOL_FALLBACK_FREE  (512u * 1024u * 1024u)

// An AFP 2.0 session (System 6) is held below 1 GB: its client fakes an HFS
// VCB of at most 65535 allocation blocks, so a larger volume gets 32 KB
// blocks, and System 6's Finder reports any file on a volume with 32 KB
// blocks as about 2 GB on disk.  65535 blocks of 16 KB is the most that
// keeps 16 KB blocks (exactly 1 GB already makes the client's block count
// wrap to 0).
#define AFP_VOL_SIZE_CEILING_20 (65535u * 16384u)

// A host volume's free and total bytes fitted under `ceiling`: a larger host
// scales down whole, keeping its used fraction (afp_params.c).
void afp_volume_space_fit(uint64_t free_bytes, uint64_t total_bytes, uint64_t ceiling, uint32_t *out_free,
                          uint32_t *out_total);

// The sessions holding one handle -- a volume, or its desktop database.
typedef struct {
    uint16_t ids[AFP_MAX_SESSIONS];
    uint32_t n;
} afp_session_set_t;

// One shared directory, published as an AFP volume.  The share table and the
// server's volume table used to be separate mirrors of each other; they are
// one structure now, so a volume's identity, its catalog and its desktop
// database have a single home.
typedef struct {
    bool in_use;
    uint16_t vol_id; // stable, monotonically assigned
    char name[ATALK_NBP_TEXT_CAP]; // UTF-8; at most 32 MacRoman characters
    char root[PATH_MAX];
    afp_catalog_t *catalog;
    afp_desktop_t *desktop;
    uint32_t backup_date; // AFP time, persisted in .gs-afp/volume
    // Set once, when the volume record is first written, and kept there: a
    // Mac knows a volume by name and creation date, so it must not move
    // (the root folder's ctime changed with every file added to it).
    uint32_t create_date;
    uint32_t mutations; // bumped by every catalog-visible change (enum snapshots)
    // Sessions that have this volume open (FPOpenVol), and its desktop
    // database (FPOpenDT).  A volume ID or DTRefNum is served only to a
    // session in the set: it is that session's handle, not a global name.
    afp_session_set_t open_by;
    afp_session_set_t dt_open_by;
    // A read-only volume refuses every change (VolLocked) and says so in its
    // attributes; a remote one is a cache of a remote tree, filled in as the
    // client walks it (afp_remote.c).  NULL for a host folder.
    bool read_only;
    struct afp_remote_vol *remote;
} vol_t;

// What every handler knows about the session it is answering for: its
// identity, to attribute forks and enumeration snapshots to it, the server it
// is with, and its connection's fork table and enumeration snapshots.
struct afp_fork_table;
typedef struct afp_enum_table afp_enum_table_t;
typedef struct {
    uint16_t session_id;
    afp_server_t *srv;
    struct afp_fork_table *forks;
    afp_enum_table_t *enums;
} afp_ctx_t;

// One command as its handler sees it: the session, the request (in[0] is the
// byte after the opcode, a pad or a flag byte), and the reply buffer -- never
// less than AFP_MIN_REPLY, so a handler checks the room only for what can be
// longer.  `out_len` starts at 0; a handler that replies with data sets it.
typedef struct {
    afp_ctx_t *ctx;
    const uint8_t *in;
    int in_len;
    uint8_t *out;
    int out_max;
    int out_len;
} afp_req_t;

// --- The server and its volume table (afp_volume.c) ----------------------------

#define AFP_ERR_TALLY_COUNT 48

// The file server's part of the network: its shares, its identity and its
// counters.  atalk_server_init makes it when the network comes up, the
// network owns it (atalk_network_t), and a command reaches it through its
// context (afp_ctx_t.srv).  No machine's lifecycle touches it.
struct afp_server {
    uint8_t socket; // its ASP server socket, which NBP advertises
    int asp_service; // its ASP service (0: the AFP sockets 8 and 54)
    vol_t vols[AFP_MAX_VOLUMES];
    uint32_t next_vol_id; // atalk_id_alloc cursor
    char object[ATALK_NBP_TEXT_CAP]; // the NBP object name (appletalk.afp.name), UTF-8
    char message[AFP_META_COMMENT_MAX + 1]; // appletalk.afp.message
    bool enabled; // serving and advertised
    atalk_nbp_entry_t *nbp_entry;
    atalk_afp_stats_t stats; // appletalk.afp.stats
    uint64_t err_tally[AFP_ERR_TALLY_COUNT]; // per error code, by (0 - code - 5000)
    uint64_t ok_tally[256]; // successes per opcode, so a test can ask whether one call worked
};

// The network can carry several file servers, each its own Chooser entry
// with its own volumes ("Shared Folders" is the first, made with the
// network, and the one the atalk_afp_* accessors describe).  Each ASP
// callback is handed its server (the service's context) and passes it on.
// Volume IDs are unique across every server, so the fork table, keyed by
// volume ID, needs no server.
#define AFP_MAX_SERVERS 4
extern afp_server_t *g_afp_servers[AFP_MAX_SERVERS];
// Add or remove a share of server `srv` (atalk_afp_volume_add/remove for the
// first server).
int afp_server_volume_add(afp_server_t *srv, const char *name, const char *path, char *err, size_t err_len);
int afp_server_volume_remove(afp_server_t *srv, const char *name, char *err, size_t err_len);

void session_set_add(afp_session_set_t *set, uint16_t session);
void session_set_remove(afp_session_set_t *set, uint16_t session);
bool session_set_has(const afp_session_set_t *set, uint16_t session);
vol_t *afp_session_vol(const afp_ctx_t *ctx, uint16_t vol_id);
void vol_record_store(const vol_t *v);
vol_t *find_vol_by_name(afp_server_t *srv, const char *name);
vol_t *find_vol_by_id(afp_server_t *srv, uint16_t id);
void afp_count_result(afp_server_t *srv, uint8_t opcode, uint32_t result);
uint64_t afp_ok_count(uint8_t opcode);

// The server at `index` (0..AFP_MAX_SERVERS-1), or NULL.
afp_server_t *afp_server_at(int index);
// The volume with ID `id` on any server, and its server.
vol_t *afp_vol_by_id_any(uint16_t id, afp_server_t **out_srv);

// --- Remote volumes (afp_remote.c; afp_remote.h has the model) -----------------

// Each returns true when the volume has what the command needs -- always, on a
// volume that is not remote -- and false when it is on its way or failed: the
// command then stops, and the dispatcher defers it or fails it.  `rel` is
// volume-relative, as afp_walk_path builds it.
//   need_dir: the folder at `rel` is listed (or, a container, unpacked);
//   need_file: the file at `rel` has its data.
bool afp_remote_need_dir(vol_t *vol, const char *rel);
bool afp_remote_need_file(vol_t *vol, const char *rel);
// True for a remote folder (or container) not yet listed (or unpacked).
bool afp_remote_dir_unlisted(vol_t *vol, const char *rel);
// A placeholder's stat: the listed size and date in place of the empty file's.
void afp_remote_stat_fix(vol_t *vol, const char *rel, struct stat *st);
// A new remote volume's state, for `uri`.
struct afp_remote_vol *afp_remote_vol_new(const char *uri);

// Move every entry of directory `from` into the existing directory `to`
// (appletalk_server.c), entry by entry where a directory will not rename.
int afp_move_entries(const char *from, const char *to);

// --- Paths and parameter blocks (afp_params.c) ---------------------------------

// A share-relative path as a host path: afp_host_join under the volume root.
bool afp_host_path(const vol_t *vol, const char *rel, char *out, size_t out_len);
bool afp_stat_path(vol_t *vol, const char *rel, struct stat *st);
// The parameters of one file or directory at `pbase`, as the bitmap selects
// them: the fixed fields, then the names -- `rel`'s last element, or the
// volume's name for its root -- padded to an even offset.  The one writer for
// every reply that carries them.  Returns the end offset, or a negative errno if it does not
// fit in `out_max`.
int afp_emit_params(bool is_dir, vol_t *vol, const char *rel, const struct stat *st, uint16_t bm, uint8_t *out,
                    int pbase, int out_max);
// One result record of FPEnumerate or FPCatSearch at `w`: StructLength(1),
// FileDir flag(1), then afp_emit_params.  Returns the offset after it, or a negative errno
// if it does not fit -- in `out_max`, or in StructLength's one byte.
int afp_emit_record(bool is_dir, vol_t *vol, const char *rel, const struct stat *st, uint16_t bm, uint8_t *out, int w,
                    int out_max);
int afp_read_pstring(const uint8_t *in, int in_len, int pos, char *dst, size_t dst_len);
const afp_cat_entry_t *afp_entry_for(vol_t *vol, const char *rel_path);
bool afp_build_child_path(const char *parent, const char *child, char *out, size_t out_len);
int afp_write_vol_param_block(vol_t *v, uint16_t *bitmap_ptr, uint8_t *out, int out_max, bool afp21);
void afp_vol_touch(vol_t *vol);
uint32_t afp_unix_time_to_afp(time_t t);
uint32_t afp_parent_cnid(vol_t *vol, const char *rel_path);
int afp_param_field_width(bool is_dir, int bit);
// A pathname off the wire (Inside AppleTalk 13-10): the Pascal string's bytes,
// CNode names separated by NULs.
typedef struct {
    int len;
    uint8_t bytes[255];
} afp_path_t;
// Read PathType + pathname at `pos`: the position after it, or a negative errno (ParamErr)
// for a path type other than 1 or 2 or a length past the request.
int afp_read_path(const uint8_t *in, int in_len, int pos, afp_path_t *out);
// Resolve `path` below `base_rel` into a volume-relative host path.  An element
// that names nothing exactly is the one entry whose name folds equal.
bool afp_walk_path(vol_t *vol, const char *base_rel, const afp_path_t *path, char *out, size_t out_len);
// A host name as a client sees it: MacRoman, and at most 31 characters -- a
// longer one is shortened to its first bytes and "#<CNID in hex>".
int afp_client_name(const char *host_name, uint32_t cnid, uint8_t *out, size_t cap);
// A new name (FPRename, FPMoveAndRename, FPCopyFile): exactly one element, as
// its host name.
bool afp_parse_leaf(const afp_path_t *path, char *out, size_t cap);
// Case (Inside AppleTalk App. D, Table D-2, macroman_fold): the comparisons
// fold both sides, host names through their Mac form.
int afp_fold_cmp(const uint8_t *a, size_t alen, const uint8_t *b, size_t blen);
int afp_name_fold_cmp(const char *host_a, const char *host_b);
bool afp_name_fold_contains(const char *host_haystack, const char *host_needle);
// True when `name` cannot be created in `dir_rel`: it exists, or a sibling's
// name folds onto it -- other than `self_rel` (the object being renamed or
// moved, or NULL), which may change the case of its own name.
bool afp_name_taken(vol_t *vol, const char *dir_rel, const char *name, const char *self_rel);
// True if the server shows the host name `host_name` to clients: not one of
// its own, and representable as a Mac name.
bool afp_name_visible(const char *host_name);
// The next entry of `dir` a client may see: not "." or "..", and
// afp_name_visible.  NULL at the end.  The one filter FPEnumerate, the
// offspring count and FPCatSearch's adoption walk list a folder through.
struct dirent *afp_readdir_visible(DIR *dir);
// A host name, or a host string, as the Mac bytes that go on the wire (at most
// `cap`); the length.  Names go through the name codec; text only through
// MacRoman.  Either falls back to the raw bytes if it cannot convert.
int afp_mac_name(const char *host_name, uint8_t *out, size_t cap);
int afp_mac_text(const char *text, uint8_t *out, size_t cap);
const char *afp_last_component(const char *rel_path);
int afp_fixed_param_len(bool is_dir, uint16_t bm);
void afp_extract_parent(const char *rel_path, char *parent, size_t parent_len);
bool afp_dir_rel_path(vol_t *vol, uint32_t dir_id, char *out, size_t cap);
uint16_t afp_count_offspring(const char *full_path);
uint16_t afp_attributes_of(const char *host_path, const struct stat *st, const afp_meta_t *meta);

// --- FPEnumerate and its snapshots (afp_enum.c) --------------------------------

uint32_t afp_cmd_enumerate(afp_req_t *r);
// Drop the FPEnumerate snapshots a session holds on a volume; ENUM_ANY for
// either matches every one.  A volume's go when it is withdrawn -- or a later
// volume given its ID would serve its listing.
#define ENUM_ANY UINT32_MAX
// In table `t`, or in every connection's when it is NULL
void enum_snapshots_drop(afp_enum_table_t *t, uint32_t session_id, uint32_t vol_id);

// The FPEnumerate snapshots of one connection's sessions (part of its
// afp_link_t).  FPEnumerate serves the plugged-in connection's table; with
// none plugged in there are no snapshots.
afp_enum_table_t *enum_table_new(void);
void enum_table_free(afp_enum_table_t *table);

// --- Handlers and dispatch (appletalk_server.c) --------------------------------

uint32_t afp_resolve_target(const afp_ctx_t *ctx, uint16_t vol_id, uint32_t dir_id, const afp_path_t *path,
                            vol_t **out_vol, char *out_rel, size_t rel_cap);
// The same for a request laid out Volume ID (offset 1), Directory ID (3),
// Pathname (`path_at`): ParamErr for a bad pathname.  `*next`, if given, is the
// offset after the pathname.
uint32_t afp_decode_target(const afp_req_t *r, int path_at, vol_t **out_vol, char *out_rel, size_t rel_cap, int *next);
void afp_log_hex(const char *label, const uint8_t *buf, int len);

#endif // AFP_INTERNAL_H
