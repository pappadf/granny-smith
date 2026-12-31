// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// Wire-level unit tests for the AFP server (src/core/network/appletalk_server.c)
// and the three persistence modules it sits on: the CNID catalog
// (afp_catalog.c), the desktop database (afp_desktop.c) and the AppleDouble
// metadata codec (afp_meta.c), plus the shared fork/deny/lock store
// (afp_fork.c).
//
// Every case drives afp_handle_command() against a share rooted in a temp
// directory — no guest, no transport, milliseconds per case — so the
// combinatorial surface the guest-level suites cannot reach (bitmap
// permutations, deny matrices, lock overlap tables, log replay after a
// simulated crash) lives here.  Request and reply layouts are transcribed
// from docs/reference/protocols/afp.md §4 and, for the AFP 2.1 calls,
// from Apple's AppleTalk Filing Protocol v2.1/2.2 specification.

#include "afp_catalog.h"
#include "afp_desktop.h"
#include "afp_fork.h"
#include "afp_internal.h"
#include "afp_meta.h"
#include "afp_server.h"
#include "appletalk.h"
#include "appletalk_asp.h"
#include "codec.h"
#include "test_assert.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

// The server and the one connection's AFP part the whole run serves, and the
// session context the remote server's callbacks are handed (its connection's
// AFP part is stub_afp_link)
static afp_server_t *g_srv;
static afp_link_t *g_link;
extern afp_link_t *stub_afp_link;
static const asp_call_t g_call;

int stub_attention_count(void);

// AFP opcodes and result codes used by the tests (the server's private
// headers are not exported; these mirror afp.md §2.1/§2.2).
#define OP_BYTE_RANGE_LOCK 0x01
#define OP_CLOSE_VOL       0x02
#define OP_CLOSE_FORK      0x04
#define OP_COPY_FILE       0x05
#define OP_CREATE_DIR      0x06
#define OP_CREATE_FILE     0x07
#define OP_DELETE          0x08
#define OP_ENUMERATE       0x09
#define OP_FLUSH_FORK      0x0B
#define OP_GET_FORK_PARMS  0x0E
#define OP_GET_SRVR_PARMS  0x10
#define OP_GET_VOL_PARMS   0x11
#define OP_GET_SRVR_INFO   0x0F
#define OP_LOGIN           0x12
#define OP_LOGOUT          0x14
#define OP_MOVE_AND_RENAME 0x17
#define OP_OPEN_VOL        0x18
#define OP_OPEN_DIR        0x19
#define OP_OPEN_FORK       0x1A
#define OP_READ            0x1B
#define OP_RENAME          0x1C
#define OP_SET_FORK_PARMS  0x1F
#define OP_SET_VOL_PARMS   0x20
#define OP_WRITE           0x21
#define OP_GET_USER_INFO   0x25
#define OP_GET_FD_PARMS    0x22
#define OP_SET_FD_PARMS    0x23
#define OP_GET_SRVR_MSG    0x26
#define OP_CREATE_ID       0x27
#define OP_DELETE_ID       0x28
#define OP_RESOLVE_ID      0x29
#define OP_EXCHANGE_FILES  0x2A
#define OP_CAT_SEARCH      0x2B
#define OP_OPEN_DT         0x30
#define OP_CLOSE_DT        0x31
#define OP_GET_ICON        0x33
#define OP_GET_ICON_INFO   0x34
#define OP_ADD_APPL        0x35
#define OP_RMV_APPL        0x36
#define OP_GET_APPL        0x37
#define OP_ADD_COMMENT     0x38
#define OP_RMV_COMMENT     0x39
#define OP_GET_COMMENT     0x3A
#define OP_ADD_ICON        0xC0

#define ERR_OK              0x00000000u
#define ERR_MISC            0xFFFFEC6Au
#define ERR_ACCESS_DENIED   0xFFFFEC78u
#define ERR_SESS_CLOSED     0xFFFFEC62u
#define ERR_USER_NOT_AUTH   0xFFFFEC61u
#define ERR_BITMAP          0xFFFFEC74u
#define ERR_DENY_CONFLICT   0xFFFFEC72u
#define ERR_DIR_NOT_EMPTY   0xFFFFEC71u
#define ERR_DISK_FULL       0xFFFFEC70u
#define ERR_EOF             0xFFFFEC6Fu
#define ERR_FILE_BUSY       0xFFFFEC6Eu
#define ERR_ITEM_NOT_FOUND  0xFFFFEC6Cu
#define ERR_LOCK            0xFFFFEC6Bu
#define ERR_NOT_SUPPORTED   0xFFFFEC60u
#define ERR_OBJECT_EXISTS   0xFFFFEC67u
#define ERR_OBJECT_NOT_FND  0xFFFFEC66u
#define ERR_PARAM           0xFFFFEC65u
#define ERR_RANGE_OVERLAP   0xFFFFEC63u
#define ERR_RANGE_NOT_LOCK  0xFFFFEC64u
#define ERR_OBJECT_TYPE     0xFFFFEC5Fu
#define ERR_OBJECT_LOCKED   0xFFFFEC58u
#define ERR_ID_NOT_FOUND    0xFFFFEC56u
#define ERR_ID_EXISTS       0xFFFFEC55u
#define ERR_CATALOG_CHANGED 0xFFFFEC53u
#define ERR_SAME_OBJECT     0xFFFFEC52u
#define ERR_BAD_ID          0xFFFFEC51u

#define CNID_ROOT 2u

#define SESSION 0x0021

// --- request/reply plumbing -------------------------------------------------

static uint8_t g_req[4096];
static int g_req_len;
static uint8_t g_reply[8192];
static int g_reply_len;

static void req_reset(void) {
    g_req_len = 0;
    memset(g_req, 0, sizeof(g_req));
}
static void put8(uint8_t v) {
    g_req[g_req_len++] = v;
}
static void put16(uint16_t v) {
    g_req[g_req_len++] = (uint8_t)(v >> 8);
    g_req[g_req_len++] = (uint8_t)v;
}
static void put32(uint32_t v) {
    put16((uint16_t)(v >> 16));
    put16((uint16_t)v);
}
static void put_pstr(const char *s) {
    size_t n = s ? strlen(s) : 0;
    put8((uint8_t)n);
    for (size_t i = 0; i < n; i++)
        put8((uint8_t)s[i]);
}
// A pathname argument is a PathType byte followed by the Pascal string.  An
// AFP pathname separates its elements with NUL bytes (Inside AppleTalk 13-10);
// tests write them as ':', the way a Mac client's own paths do, and this turns
// them into NULs as the client's AppleShare driver would.
static void put_path(const char *s) {
    put8(2); // 2 = long names
    size_t n = s ? strlen(s) : 0;
    put8((uint8_t)n);
    for (size_t i = 0; i < n; i++)
        put8(s[i] == ':' ? 0 : (uint8_t)s[i]);
}
// The pad some fields must follow to start on an even offset of the command
// block, which begins one byte before g_req, with the opcode.
static void put_even_pad(void) {
    if (g_req_len % 2 == 0)
        put8(0);
}
static void put_bytes(const void *p, size_t n) {
    memcpy(g_req + g_req_len, p, n);
    g_req_len += (int)n;
}

static uint16_t rd16(const uint8_t *p) {
    return (uint16_t)((p[0] << 8) | p[1]);
}
static uint32_t rd32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

// Dispatch the assembled request; the reply lands in g_reply/g_reply_len.
static uint32_t call(uint8_t opcode) {
    g_reply_len = 0;
    memset(g_reply, 0, sizeof(g_reply));
    return afp_handle_command(g_srv, g_link, NULL, SESSION, opcode, g_req, g_req_len, g_reply, (int)sizeof(g_reply),
                              &g_reply_len);
}

// The same, for another session.
static uint32_t call_as(uint16_t session, uint8_t opcode) {
    g_reply_len = 0;
    memset(g_reply, 0, sizeof(g_reply));
    return afp_handle_command(g_srv, g_link, NULL, session, opcode, g_req, g_req_len, g_reply, (int)sizeof(g_reply),
                              &g_reply_len);
}

// --- share fixture ----------------------------------------------------------

static char g_root[256];
static uint16_t g_vol_id;

// Recursively remove a directory tree (the fixture's teardown).
static void rm_rf(const char *path) {
    DIR *d = opendir(path);
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
                continue;
            char child[512];
            snprintf(child, sizeof(child), "%s/%s", path, e->d_name);
            rm_rf(child);
        }
        closedir(d);
        rmdir(path);
        return;
    }
    unlink(path);
}

static void write_file(const char *rel, const char *contents) {
    char path[512];
    snprintf(path, sizeof(path), "%s/%s", g_root, rel);
    FILE *f = fopen(path, "wb");
    ASSERT_TRUE(f != NULL);
    if (contents && *contents)
        fwrite(contents, 1, strlen(contents), f);
    fclose(f);
}

static void host_path(const char *rel, char *out, size_t cap) {
    snprintf(out, cap, "%s/%s", g_root, rel);
}

// Log SESSION in at `version` (FPLogin with no user authentication).
static void login_as(const char *version) {
    req_reset();
    put_pstr(version);
    put_pstr("No User Authent");
    ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_LOGIN));
}

// FPOpenVol "TestVol" for `session`: a volume ID is served only to a session
// that opened the volume.
static uint16_t open_named_vol_as(uint16_t session, const char *name) {
    req_reset();
    put8(0);
    put16(0x0020); // Volume ID
    put_pstr(name);
    ASSERT_EQ_INT((int)ERR_OK, (int)call_as(session, OP_OPEN_VOL));
    return rd16(g_reply + 2);
}
static void open_vol_as(uint16_t session) {
    ASSERT_EQ_INT(g_vol_id, open_named_vol_as(session, "TestVol"));
}

// Open a fresh share with a unique root, open a session as ASP would, log in
// at 2.1 so the 2.1 calls are allowed, and open the volume.  Every test
// starts from this state.
static void fixture_up(const char *tag) {
    snprintf(g_root, sizeof(g_root), "/tmp/gs-afp-test-%d-%s", (int)getpid(), tag);
    rm_rf(g_root);
    ASSERT_EQ_INT(0, mkdir(g_root, 0755));
    char err[192];
    ASSERT_TRUE(atalk_afp_volume_add("TestVol", g_root, err, sizeof(err)) >= 0);
    int slot = atalk_afp_volume_find("TestVol");
    ASSERT_TRUE(slot >= 0);
    g_vol_id = (uint16_t)atalk_afp_volume_vol_id(slot);
    ASSERT_TRUE(afp_session_opened(g_srv, g_link, SESSION));
    login_as("AFPVersion 2.1");
    open_vol_as(SESSION);
}

static void fixture_down(void) {
    afp_session_closed(g_link, SESSION);
    char err[192];
    atalk_afp_volume_remove("TestVol", err, sizeof(err));
    rm_rf(g_root);
}

// --- small request builders -------------------------------------------------

// Pad(1) VolumeID(2) DirectoryID(4) PathType(1) Pathname
static void req_vol_dir_path(uint16_t vol, uint32_t dir, const char *path) {
    req_reset();
    put8(0);
    put16(vol);
    put32(dir);
    put_path(path);
}

static uint32_t create_file(const char *name) {
    req_reset();
    put8(0); // soft create
    put16(g_vol_id);
    put32(CNID_ROOT);
    put_path(name);
    return call(OP_CREATE_FILE);
}

static uint32_t create_dir(const char *name, uint32_t *out_cnid) {
    req_vol_dir_path(g_vol_id, CNID_ROOT, name);
    uint32_t rc = call(OP_CREATE_DIR);
    if (rc == ERR_OK && out_cnid)
        *out_cnid = rd32(g_reply);
    return rc;
}

// FPGetFileDirParms with one file bitmap; returns the reply's parameter area
// start (6) so callers can read fields out of it.
static uint32_t get_fd_parms(const char *path, uint16_t file_bm, uint16_t dir_bm) {
    req_reset();
    put8(0);
    put16(g_vol_id);
    put32(CNID_ROOT);
    put16(file_bm);
    put16(dir_bm);
    put_path(path);
    return call(OP_GET_FD_PARMS);
}

// FPOpenFork; returns the result and hands back the fork refnum.
static uint32_t open_fork(const char *path, bool resource, uint16_t access, uint16_t *out_ref) {
    req_reset();
    put8(resource ? 0x80 : 0x00);
    put16(g_vol_id);
    put32(CNID_ROOT);
    put16(0); // no parameters wanted
    put16(access);
    put_path(path);
    uint32_t rc = call(OP_OPEN_FORK);
    if (out_ref)
        *out_ref = (g_reply_len >= 4) ? rd16(g_reply + 2) : 0;
    return rc;
}

static uint32_t close_fork(uint16_t ref) {
    req_reset();
    put8(0);
    put16(ref);
    return call(OP_CLOSE_FORK);
}

// ============================================================================
// WP-1 — honest volume parameters
// ============================================================================

TEST(vol_parms_report_real_sizes_and_dates) {
    fixture_up("volparms");

    // FPGetVolParms: Pad(1) VolumeID(2) Bitmap(2).  Ask for attributes,
    // signature, the three dates, the ID, both size fields and the name.
    req_reset();
    put8(0);
    put16(g_vol_id);
    put16(0x01FF);
    ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_GET_VOL_PARMS));

    ASSERT_EQ_INT(0x01FF, rd16(g_reply));
    const uint8_t *p = g_reply + 2;
    uint16_t attrs = rd16(p);
    p += 2;
    // Both AFP 2.1 capability bits are set because both code paths exist.
    ASSERT_TRUE(attrs & (1u << 2)); // SupportsFileIDs
    ASSERT_TRUE(attrs & (1u << 3)); // SupportsCatSearch
    ASSERT_EQ_INT(0x0002, (int)rd16(p)); // signature: fixed directory ID
    p += 2;
    uint32_t cdate = rd32(p);
    p += 4;
    uint32_t mdate = rd32(p);
    p += 4;
    uint32_t bdate = rd32(p);
    p += 4;
    ASSERT_EQ_INT((int)g_vol_id, (int)rd16(p));
    p += 2;
    uint32_t free_bytes = rd32(p);
    p += 4;
    uint32_t total_bytes = rd32(p);
    p += 4;

    // Dates are AFP timestamps -- signed seconds from 1 Jan 2000 -- not raw
    // Unix seconds: a date this year is within a day of now - 946684800.
    int64_t now_afp = (int64_t)time(NULL) - 946684800;
    ASSERT_TRUE(llabs((int64_t)(int32_t)cdate - now_afp) < 86400); // the volume was first seen now
    ASSERT_TRUE((int32_t)mdate > 0 && (int64_t)(int32_t)mdate <= now_afp + 86400);
    ASSERT_EQ_INT((int)0x80000000u, (int)bdate); // never backed up

    // Sizes come from the host filesystem and are clamped to the 2 GB ceiling
    // a 32-bit classic client can hold — never the old fixed 12/16 MB.
    ASSERT_TRUE(total_bytes > 16u * 1024u * 1024u);
    ASSERT_TRUE(total_bytes <= 0x7FFFFC00u);
    ASSERT_TRUE(free_bytes <= total_bytes);

    // The volume name is packed after the fixed fields, addressed by offset.
    uint16_t name_off = rd16(g_reply + 2 + 26);
    const uint8_t *nm = g_reply + 2 + name_off;
    ASSERT_EQ_INT(7, (int)nm[0]);
    ASSERT_EQ_INT(0, memcmp(nm + 1, "TestVol", 7));

    fixture_down();
}

// FPGetVolParms for Bytes Free and Bytes Total only.
static void get_vol_space(uint32_t *out_free, uint32_t *out_total) {
    req_reset();
    put8(0);
    put16(g_vol_id);
    put16(0x00C0);
    ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_GET_VOL_PARMS));
    *out_free = rd32(g_reply + 2);
    *out_total = rd32(g_reply + 6);
}

TEST(vol_parms_hold_an_afp20_session_below_1_gb) {
    fixture_up("volspace20");

    // System 6's client gives a volume larger than 65535 x 16 KB 32 KB
    // allocation blocks, and its Finder then calls every file about 2 GB on
    // disk; so an AFP 2.0 session is held to 65535 x 16 KB.
    uint32_t free21, total21, free20, total20;
    get_vol_space(&free21, &total21);
    login_as("AFPVersion 2.0");
    get_vol_space(&free20, &total20);
    ASSERT_TRUE(total20 <= 65535u * 16384u);
    ASSERT_TRUE(free20 <= total20);
    ASSERT_TRUE(total20 <= total21);
    // Below the ceiling both sessions see the same host figures.
    if (total21 <= 65535u * 16384u)
        ASSERT_EQ_INT((int)total21, (int)total20);
    else
        ASSERT_EQ_INT((int)(65535u * 16384u), (int)total20);

    login_as("AFPVersion 2.1");
    fixture_down();
}

// A host larger than the ceiling with more free space than the ceiling keeps
// its used fraction (clamping free and total both to it would read as "0K
// in disk").
TEST(vol_space_keeps_the_used_fraction_above_the_ceiling) {
    uint32_t free_b, total_b;
    const uint64_t ceiling = 65535u * 16384u;
    // 4 GB host, half free: half of the ceiling is used
    afp_volume_space_fit(2ull << 30, 4ull << 30, ceiling, &free_b, &total_b);
    ASSERT_EQ_INT((int)ceiling, (int)total_b);
    ASSERT_TRUE(free_b < total_b);
    ASSERT_TRUE(free_b >= ceiling / 2 - 512 && free_b <= ceiling / 2);
    ASSERT_EQ_INT(0, (int)(free_b % 512));
    // 2 TB host, a quarter free: the 64-bit product does not overflow
    afp_volume_space_fit(512ull << 30, 2048ull << 30, ceiling, &free_b, &total_b);
    ASSERT_TRUE(free_b >= ceiling / 4 - 512 && free_b <= ceiling / 4);
    // Below the ceiling the host's figures stand
    afp_volume_space_fit(100u << 20, 300u << 20, ceiling, &free_b, &total_b);
    ASSERT_EQ_INT((int)(100u << 20), (int)free_b);
    ASSERT_EQ_INT((int)(300u << 20), (int)total_b);
    // More free than total (a host quirk) is held to the total
    afp_volume_space_fit(400u << 20, 300u << 20, ceiling, &free_b, &total_b);
    ASSERT_EQ_INT((int)(300u << 20), (int)free_b);
}

TEST(set_vol_parms_persists_the_backup_date) {
    fixture_up("setvol");

    // FPSetVolParms: Pad(1) VolumeID(2) Bitmap(2) BackupDate(4).
    req_reset();
    put8(0);
    put16(g_vol_id);
    put16(0x0010);
    put32(0xC0000000u);
    ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_SET_VOL_PARMS));

    req_reset();
    put8(0);
    put16(g_vol_id);
    put16(0x0010);
    ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_GET_VOL_PARMS));
    ASSERT_EQ_INT((int)0xC0000000u, (int)rd32(g_reply + 2));

    // Anything other than the backup date is a bitmap error, not a silent
    // no-op the way the old stub behaved.
    req_reset();
    put8(0);
    put16(g_vol_id);
    put16(0x0004);
    put32(0);
    ASSERT_EQ_INT((int)ERR_BITMAP, (int)call(OP_SET_VOL_PARMS));

    fixture_down();
}

// ============================================================================
// WP-2 — full FPSet*Parms semantics
// ============================================================================

// The historical bug: Finder Info was located by a hand-rolled switch that
// only knew bits 0..4, so any higher bit preceding it mis-offset the field.
// Drive the whole permutation of preceding bits.
TEST(set_parms_finds_finder_info_behind_every_preceding_bit) {
    fixture_up("setparms");
    ASSERT_EQ_INT((int)ERR_OK, (int)create_file("Doc"));

    // Every settable bit that can precede Finder Info: Attributes (0),
    // Creation (2), Modification (3) and Backup (4) dates.  Bit 1 (Parent
    // Directory ID) is read-only and is covered by the bitmap-error test.
    static const uint16_t preceding[] = {0x0000, 0x0001, 0x0004, 0x0008, 0x0010, 0x0005, 0x0011, 0x001C, 0x001D};
    for (size_t i = 0; i < sizeof(preceding) / sizeof(preceding[0]); i++) {
        uint16_t bitmap = (uint16_t)(preceding[i] | 0x0020); // + Finder Info
        uint8_t finder[32];
        for (int b = 0; b < 32; b++)
            finder[b] = (uint8_t)(0x10 + i * 8 + b);

        req_reset();
        put8(0);
        put16(g_vol_id);
        put32(CNID_ROOT);
        put16(bitmap);
        put_path("Doc");
        if (bitmap & 0x0001)
            put16(0); // Attributes
        if (bitmap & 0x0004)
            put32(0xB0000000u); // Creation date
        if (bitmap & 0x0008)
            put32(0xB1000000u); // Modification date
        if (bitmap & 0x0010)
            put32(0xB2000000u); // Backup date
        put_bytes(finder, sizeof(finder));
        ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_SET_FD_PARMS));

        // Read it straight back through the Finder Info bit alone.
        ASSERT_EQ_INT((int)ERR_OK, (int)get_fd_parms("Doc", 0x0020, 0));
        ASSERT_EQ_INT(0, memcmp(g_reply + 6, finder, 32));
    }
    fixture_down();
}

TEST(set_parms_round_trips_dates_and_write_through_mtime) {
    fixture_up("dates");
    ASSERT_EQ_INT((int)ERR_OK, (int)create_file("Doc"));

    // Bits 2/3/4 = creation / modification / backup date.
    req_reset();
    put8(0);
    put16(g_vol_id);
    put32(CNID_ROOT);
    put16(0x001C);
    put_path("Doc");
    put32(0xB0000000u);
    put32(0xB1000000u);
    put32(0xB2000000u);
    ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_SET_FD_PARMS));

    ASSERT_EQ_INT((int)ERR_OK, (int)get_fd_parms("Doc", 0x001C, 0));
    ASSERT_EQ_INT((int)0xB0000000u, (int)rd32(g_reply + 6));
    ASSERT_EQ_INT((int)0xB1000000u, (int)rd32(g_reply + 10));
    ASSERT_EQ_INT((int)0xB2000000u, (int)rd32(g_reply + 14));

    // The modification date is written through to the host so the two agree.
    char path[512];
    host_path("Doc", path, sizeof(path));
    struct stat st;
    ASSERT_EQ_INT(0, stat(path, &st));
    ASSERT_EQ_INT((int)afp_meta_time_to_unix(0xB1000000u), (int)st.st_mtime);

    fixture_down();
}

TEST(locked_attribute_blocks_delete_and_rename) {
    fixture_up("locked");
    ASSERT_EQ_INT((int)ERR_OK, (int)create_file("Doc"));

    // Attributes bit 0, with the Set/Clear bit (15) set: raise DeleteInhibit
    // and RenameInhibit.
    req_reset();
    put8(0);
    put16(g_vol_id);
    put32(CNID_ROOT);
    put16(0x0001);
    put_path("Doc");
    put16(0x8000u | (1u << 7) | (1u << 8));
    ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_SET_FD_PARMS));

    ASSERT_EQ_INT((int)ERR_OK, (int)get_fd_parms("Doc", 0x0001, 0));
    uint16_t attrs = rd16(g_reply + 6);
    ASSERT_TRUE(attrs & (1u << 7));
    ASSERT_TRUE(attrs & (1u << 8));

    req_vol_dir_path(g_vol_id, CNID_ROOT, "Doc");
    ASSERT_EQ_INT((int)ERR_OBJECT_LOCKED, (int)call(OP_DELETE));

    req_reset();
    put8(0);
    put16(g_vol_id);
    put32(CNID_ROOT);
    put_path("Doc");
    put_path("Other");
    ASSERT_EQ_INT((int)ERR_OBJECT_LOCKED, (int)call(OP_RENAME));

    // Clearing the same bits (Set/Clear = 0) unlocks the file again.
    req_reset();
    put8(0);
    put16(g_vol_id);
    put32(CNID_ROOT);
    put16(0x0001);
    put_path("Doc");
    put16((1u << 7) | (1u << 8));
    ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_SET_FD_PARMS));
    req_vol_dir_path(g_vol_id, CNID_ROOT, "Doc");
    ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_DELETE));

    fixture_down();
}

TEST(write_inhibit_blocks_opening_a_fork_for_writing) {
    fixture_up("winhibit");
    ASSERT_EQ_INT((int)ERR_OK, (int)create_file("Doc"));
    req_reset();
    put8(0);
    put16(g_vol_id);
    put32(CNID_ROOT);
    put16(0x0001);
    put_path("Doc");
    put16(0x8000u | (1u << 5)); // WriteInhibit
    ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_SET_FD_PARMS));

    uint16_t ref = 0;
    ASSERT_EQ_INT((int)ERR_ACCESS_DENIED, (int)open_fork("Doc", false, 0x0003, &ref));
    // Reading is still allowed.
    ASSERT_EQ_INT((int)ERR_OK, (int)open_fork("Doc", false, 0x0001, &ref));
    close_fork(ref);
    fixture_down();
}

TEST(set_parms_rejects_read_only_bits) {
    fixture_up("setparmsbm");
    ASSERT_EQ_INT((int)ERR_OK, (int)create_file("Doc"));
    req_reset();
    put8(0);
    put16(g_vol_id);
    put32(CNID_ROOT);
    put16(0x0100); // File Number — not settable
    put_path("Doc");
    put32(0);
    ASSERT_EQ_INT((int)ERR_BITMAP, (int)call(OP_SET_FD_PARMS));
    fixture_down();
}

// The System 7 Finder creates a folder and at once writes the group and access
// rights it reads back (FPSetDirParms, bitmap 0x1800).  A file's bits 10-12
// are other parameters, none of them settable.
TEST(set_dir_parms_accepts_owner_group_and_rights) {
    fixture_up("setdirrights");
    req_reset();
    put8(0);
    put16(g_vol_id);
    put32(CNID_ROOT);
    put_path("Folder");
    ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_CREATE_DIR));
    ASSERT_EQ_INT((int)ERR_OK, (int)create_file("Doc"));
    for (int dir = 0; dir < 2; dir++) {
        req_reset();
        put8(0);
        put16(g_vol_id);
        put32(CNID_ROOT);
        put16(0x1C00);
        put_path(dir ? "Folder" : "Doc");
        put32(0); // owner
        put32(0); // group
        put32(0x07070707); // access rights
        ASSERT_EQ_INT(dir ? (int)ERR_OK : (int)ERR_BITMAP, (int)call(OP_SET_FD_PARMS));
    }
    fixture_down();
}

// ============================================================================
// WP-3 — persistent CNID catalog
// ============================================================================

// FileNumber for a path, straight out of the catalog (bit 8).
static uint32_t file_number(const char *path) {
    ASSERT_EQ_INT((int)ERR_OK, (int)get_fd_parms(path, 0x0100, 0x0100));
    return rd32(g_reply + 6);
}

TEST(cnid_survives_rename_move_and_is_never_reused) {
    fixture_up("cnid");
    ASSERT_EQ_INT((int)ERR_OK, (int)create_file("Doc"));
    uint32_t id = file_number("Doc");
    ASSERT_TRUE(id >= 17u); // HFS reserves everything below 16

    // Rename keeps the ID.
    req_reset();
    put8(0);
    put16(g_vol_id);
    put32(CNID_ROOT);
    put_path("Doc");
    put_path("Renamed");
    ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_RENAME));
    ASSERT_EQ_INT((int)id, (int)file_number("Renamed"));

    // So does a move into a new directory.
    uint32_t dir_id = 0;
    ASSERT_EQ_INT((int)ERR_OK, (int)create_dir("Folder", &dir_id));
    req_reset();
    put8(0);
    put16(g_vol_id);
    put32(CNID_ROOT); // source directory
    put32(dir_id); // destination directory
    put_path("Renamed");
    put_path(""); // destination path is the directory itself
    ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_MOVE_AND_RENAME));
    ASSERT_EQ_INT((int)ERR_OK, (int)get_fd_parms("Folder:Renamed", 0x0100, 0x0100));
    ASSERT_EQ_INT((int)id, (int)rd32(g_reply + 6));

    // A deleted CNID is never handed out again.
    req_vol_dir_path(g_vol_id, CNID_ROOT, "Folder:Renamed");
    ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_DELETE));
    ASSERT_EQ_INT((int)ERR_OK, (int)create_file("Fresh"));
    ASSERT_TRUE(file_number("Fresh") != id);

    fixture_down();
}

// A folder renames, and moves, where the filesystem renames files only:
// WasmFS's OPFS backend refuses a directory, and every folder rename on the
// Shared volume failed with "could not be renamed".  The folder is
// rebuilt entry by entry -- a nested folder, files and their sidecars --
// under its new name, keeping its CNID.
extern int stub_refuse_dir_rename;
static bool host_exists(const char *path);
TEST(folder_renames_where_directories_cannot_be_renamed) {
    fixture_up("dirmv");
    uint32_t dir_id = 0;
    ASSERT_EQ_INT((int)ERR_OK, (int)create_dir("Empty Folder", &dir_id));
    write_file("Empty Folder/a.txt", "A");
    write_file("Empty Folder/._a.txt", "sidecar");
    char p[512];
    host_path("Empty Folder/Inner", p, sizeof p);
    ASSERT_EQ_INT(0, mkdir(p, 0755));
    write_file("Empty Folder/Inner/b.txt", "B");

    stub_refuse_dir_rename = 1;
    req_reset();
    put8(0);
    put16(g_vol_id);
    put32(CNID_ROOT);
    put_path("Empty Folder");
    put_path("F");
    ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_RENAME));
    host_path("Empty Folder", p, sizeof p);
    ASSERT_TRUE(!host_exists(p));
    host_path("F/a.txt", p, sizeof p);
    ASSERT_TRUE(host_exists(p));
    host_path("F/._a.txt", p, sizeof p);
    ASSERT_TRUE(host_exists(p));
    host_path("F/Inner/b.txt", p, sizeof p);
    ASSERT_TRUE(host_exists(p));
    ASSERT_EQ_INT((int)ERR_OK, (int)get_fd_parms("F", 0x0100, 0x0100));
    ASSERT_EQ_INT((int)dir_id, (int)rd32(g_reply + 6));

    // And a move into another folder
    uint32_t dest = 0;
    ASSERT_EQ_INT((int)ERR_OK, (int)create_dir("Dest", &dest));
    req_reset();
    put8(0);
    put16(g_vol_id);
    put32(CNID_ROOT);
    put32(dest);
    put_path("F");
    put_path("");
    ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_MOVE_AND_RENAME));
    host_path("Dest/F/Inner/b.txt", p, sizeof p);
    ASSERT_TRUE(host_exists(p));
    host_path("F", p, sizeof p);
    ASSERT_TRUE(!host_exists(p));
    stub_refuse_dir_rename = 0;
    fixture_down();
}

TEST(cnids_persist_across_a_share_remove_and_readd) {
    fixture_up("cnidpersist");
    ASSERT_EQ_INT((int)ERR_OK, (int)create_file("Alpha"));
    ASSERT_EQ_INT((int)ERR_OK, (int)create_file("Beta"));
    uint32_t alpha = file_number("Alpha");
    uint32_t beta = file_number("Beta");
    ASSERT_TRUE(alpha != beta);

    // Removing and re-adding the share drops every scrap of in-memory server
    // state — the restart proxy available inside one process.
    char err[192];
    ASSERT_EQ_INT(0, atalk_afp_volume_remove("TestVol", err, sizeof(err)));
    ASSERT_TRUE(atalk_afp_volume_add("TestVol", g_root, err, sizeof(err)) >= 0);
    g_vol_id = (uint16_t)atalk_afp_volume_vol_id(atalk_afp_volume_find("TestVol"));
    open_vol_as(SESSION); // a re-added share is opened again, as a client would

    ASSERT_EQ_INT((int)alpha, (int)file_number("Alpha"));
    ASSERT_EQ_INT((int)beta, (int)file_number("Beta"));
    fixture_down();
}

TEST(catalog_survives_a_torn_tail_record) {
    fixture_up("torn");
    ASSERT_EQ_INT((int)ERR_OK, (int)create_file("Alpha"));
    uint32_t alpha = file_number("Alpha");
    ASSERT_EQ_INT((int)ERR_OK, (int)create_file("Beta"));

    char err[192];
    ASSERT_EQ_INT(0, atalk_afp_volume_remove("TestVol", err, sizeof(err)));

    // Simulate a crash mid-append: lop three bytes off the log's last record.
    char log[512];
    snprintf(log, sizeof(log), "%s/%s/catalog.gsc", g_root, AFP_CONTROL_DIR);
    struct stat st;
    ASSERT_EQ_INT(0, stat(log, &st));
    ASSERT_EQ_INT(0, truncate(log, st.st_size - 3));

    ASSERT_TRUE(atalk_afp_volume_add("TestVol", g_root, err, sizeof(err)) >= 0);
    g_vol_id = (uint16_t)atalk_afp_volume_vol_id(atalk_afp_volume_find("TestVol"));
    open_vol_as(SESSION); // a re-added share is opened again, as a client would

    // Everything before the torn record replayed; the truncated one did not,
    // so Beta is re-adopted with a fresh ID rather than the log being lost.
    ASSERT_EQ_INT((int)alpha, (int)file_number("Alpha"));
    ASSERT_TRUE(file_number("Beta") != 0);
    fixture_down();
}

TEST(out_of_band_files_are_adopted_on_first_touch) {
    fixture_up("adopt");
    // A file that appeared behind the server's back (the shell's `cp`, the
    // host, a page reload) gets a catalog entry the moment AFP touches it.
    write_file("Outside", "hello");
    int slot = atalk_afp_volume_find("TestVol");
    ASSERT_EQ_INT(1, (int)atalk_afp_volume_cnid_count(slot)); // just the root
    uint32_t id = file_number("Outside");
    ASSERT_TRUE(id >= 17u);
    ASSERT_EQ_INT(2, (int)atalk_afp_volume_cnid_count(slot));
    // A second touch reuses the entry rather than minting a new ID.
    ASSERT_EQ_INT((int)id, (int)file_number("Outside"));
    ASSERT_EQ_INT(2, (int)atalk_afp_volume_cnid_count(slot));
    fixture_down();
}

TEST(catalog_module_reconstructs_paths_and_sweeps_stale_entries) {
    fixture_up("catmodule");
    afp_catalog_t *cat = afp_catalog_open(g_root);
    ASSERT_TRUE(cat != NULL);

    const afp_cat_entry_t *dir = afp_catalog_add(cat, AFP_CNID_ROOT, "Folder", true);
    ASSERT_TRUE(dir != NULL);
    uint32_t dir_id = dir->cnid;
    const afp_cat_entry_t *file = afp_catalog_add(cat, dir_id, "Leaf", false);
    ASSERT_TRUE(file != NULL);
    uint32_t leaf_id = file->cnid;

    char path[AFP_CAT_MAX_PATH];
    ASSERT_TRUE(afp_catalog_path(cat, leaf_id, path, sizeof(path)));
    ASSERT_EQ_INT(0, strcmp(path, "Folder/Leaf"));

    // Renaming the parent re-derives every descendant path, IDs untouched.
    ASSERT_TRUE(afp_catalog_rename(cat, dir_id, "Moved"));
    ASSERT_TRUE(afp_catalog_path(cat, leaf_id, path, sizeof(path)));
    ASSERT_EQ_INT(0, strcmp(path, "Moved/Leaf"));

    // Deleting the directory tombstones the subtree.
    ASSERT_TRUE(afp_catalog_remove(cat, dir_id));
    ASSERT_TRUE(afp_catalog_find(cat, leaf_id) == NULL);
    // ...and a stale CNID no longer names a path (an APPL mapping keyed by
    // it would otherwise answer with whatever is re-created there).
    ASSERT_TRUE(!afp_catalog_path(cat, leaf_id, path, sizeof(path)));
    ASSERT_TRUE(!afp_catalog_path(cat, dir_id, path, sizeof(path)));

    // A sweep drops entries whose host path is gone and bumps the generation.
    const afp_cat_entry_t *ghost = afp_catalog_add(cat, AFP_CNID_ROOT, "Ghost", false);
    ASSERT_TRUE(ghost != NULL);
    uint32_t gen_before = afp_catalog_generation(cat);
    ASSERT_EQ_INT(1, (int)afp_catalog_sweep(cat));
    ASSERT_TRUE(afp_catalog_generation(cat) > gen_before);

    afp_catalog_close(cat);
    fixture_down();
}

// ============================================================================
// WP-4 — FPEnumerate: snapshot paging, no silent cap
// ============================================================================

// One FPEnumerate page; returns the result and the entry count served.
static uint32_t enumerate(uint16_t start, uint16_t req_count, uint16_t max_reply, uint16_t *out_actual) {
    req_reset();
    put8(0);
    put16(g_vol_id);
    put32(CNID_ROOT);
    put16(0x0140); // file bitmap: long name + file number
    put16(0x0140); // dir bitmap: long name + directory ID
    put16(req_count);
    put16(start);
    put16(max_reply);
    put_path("");
    uint32_t rc = call(OP_ENUMERATE);
    if (out_actual)
        *out_actual = (g_reply_len >= 6) ? rd16(g_reply + 4) : 0;
    return rc;
}

TEST(enumerate_lists_every_entry_of_a_large_directory) {
    fixture_up("enumbig");
    // 600 files: past the old fixed AFP_ENUM_MAX_ENTRIES cap of 512, which
    // silently truncated the listing.
    for (int i = 0; i < 600; i++) {
        char name[32];
        snprintf(name, sizeof(name), "F%03d", i);
        write_file(name, "x");
    }
    uint16_t seen = 0;
    uint16_t start = 1;
    for (int page = 0; page < 100 && seen < 600; page++) {
        uint16_t actual = 0;
        uint32_t rc = enumerate(start, 50, 4096, &actual);
        if (rc != ERR_OK)
            break;
        ASSERT_TRUE(actual > 0);
        seen = (uint16_t)(seen + actual);
        start = (uint16_t)(start + actual);
    }
    ASSERT_EQ_INT(600, (int)seen);
    fixture_down();
}

TEST(enumerate_pages_are_served_from_a_snapshot) {
    fixture_up("enumsnap");
    for (int i = 0; i < 20; i++) {
        char name[32];
        snprintf(name, sizeof(name), "F%02d", i);
        write_file(name, "x");
    }
    // First page takes the snapshot.
    uint16_t actual = 0;
    ASSERT_EQ_INT((int)ERR_OK, (int)enumerate(1, 5, 4096, &actual));
    ASSERT_EQ_INT(5, (int)actual);

    // A file appearing out of band between pages must not shift the indices
    // of the walk already in progress.
    write_file("AAA-inserted", "x");

    uint16_t total = 5;
    uint16_t start = 6;
    for (int page = 0; page < 20 && total < 20; page++) {
        uint16_t got = 0;
        if (enumerate(start, 5, 4096, &got) != ERR_OK)
            break;
        total = (uint16_t)(total + got);
        start = (uint16_t)(start + got);
    }
    ASSERT_EQ_INT(20, (int)total); // exactly the 20 captured, no duplicate, no skip

    // Restarting the walk picks up the new file.
    uint16_t restart = 0;
    ASSERT_EQ_INT((int)ERR_OK, (int)enumerate(1, 100, 8000, &restart));
    ASSERT_EQ_INT(21, (int)restart);
    fixture_down();
}

TEST(enumerate_hides_sidecars_and_the_control_directory) {
    fixture_up("enumhide");
    write_file("Doc", "data");
    write_file("._Doc", "sidecar");
    uint16_t actual = 0;
    ASSERT_EQ_INT((int)ERR_OK, (int)enumerate(1, 100, 4096, &actual));
    ASSERT_EQ_INT(1, (int)actual); // .gs-afp and ._Doc are both invisible
    fixture_down();
}

// Host dotfiles other than the server's own are ordinary files: listed,
// and a folder holding one is not empty (deleting it is refused, the dotfile
// kept).  Sidecars stay hidden.
TEST(enumerate_lists_host_dotfiles_but_not_sidecars) {
    fixture_up("enumdot");
    write_file("Doc", "data");
    write_file("._Doc", "sidecar");
    write_file(".DS_Store", "x");
    uint32_t dir_id = 0;
    ASSERT_EQ_INT((int)ERR_OK, (int)create_dir("Folder", &dir_id));
    write_file("Folder/.git", "x");
    uint16_t actual = 0;
    ASSERT_EQ_INT((int)ERR_OK, (int)enumerate(1, 100, 4096, &actual));
    ASSERT_EQ_INT(3, (int)actual); // Doc, .DS_Store and Folder
    req_vol_dir_path(g_vol_id, CNID_ROOT, "Folder");
    ASSERT_EQ_INT((int)ERR_DIR_NOT_EMPTY, (int)call(OP_DELETE));
    char kept[512];
    host_path("Folder/.git", kept, sizeof(kept));
    ASSERT_EQ_INT(0, access(kept, F_OK));
    fixture_down();
}

TEST(enumerate_rejects_an_empty_bitmap) {
    fixture_up("enumbm");
    write_file("Doc", "x");
    req_reset();
    put8(0);
    put16(g_vol_id);
    put32(CNID_ROOT);
    put16(0);
    put16(0);
    put16(10);
    put16(1);
    put16(4096);
    put_path("");
    ASSERT_EQ_INT((int)ERR_BITMAP, (int)call(OP_ENUMERATE));
    fixture_down();
}

// ============================================================================
// WP-5 — the AFP 2.1 command set
// ============================================================================

TEST(file_id_lifecycle) {
    fixture_up("fileids");
    ASSERT_EQ_INT((int)ERR_OK, (int)create_file("Doc"));

    // FPCreateID: Pad(1) VolumeID(2) DirectoryID(4) PathType(1) Pathname.
    req_vol_dir_path(g_vol_id, CNID_ROOT, "Doc");
    ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_CREATE_ID));
    uint32_t id = rd32(g_reply);
    ASSERT_EQ_INT((int)file_number("Doc"), (int)id); // the ID is the FileNumber

    // A second FPCreateID reports afpIDExists and still returns the ID.
    req_vol_dir_path(g_vol_id, CNID_ROOT, "Doc");
    ASSERT_EQ_INT((int)ERR_ID_EXISTS, (int)call(OP_CREATE_ID));
    ASSERT_EQ_INT((int)id, (int)rd32(g_reply));

    // FPResolveID: Pad(1) VolumeID(2) FileID(4) Bitmap(2) — ask for the name.
    req_reset();
    put8(0);
    put16(g_vol_id);
    put32(id);
    put16(0x0040); // long name
    ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_RESOLVE_ID));
    uint16_t name_off = rd16(g_reply + 2);
    const uint8_t *nm = g_reply + 2 + name_off;
    ASSERT_EQ_INT(3, (int)nm[0]);
    ASSERT_EQ_INT(0, memcmp(nm + 1, "Doc", 3));

    // Renaming the file does not disturb the ID — that is the whole point.
    req_reset();
    put8(0);
    put16(g_vol_id);
    put32(CNID_ROOT);
    put_path("Doc");
    put_path("Doc2");
    ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_RENAME));
    req_reset();
    put8(0);
    put16(g_vol_id);
    put32(id);
    put16(0x0040);
    ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_RESOLVE_ID));
    nm = g_reply + 2 + rd16(g_reply + 2);
    ASSERT_EQ_INT(4, (int)nm[0]);
    ASSERT_EQ_INT(0, memcmp(nm + 1, "Doc2", 4));

    // FPDeleteID invalidates the thread; resolving then fails.
    req_reset();
    put8(0);
    put16(g_vol_id);
    put32(id);
    ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_DELETE_ID));
    req_reset();
    put8(0);
    put16(g_vol_id);
    put32(id);
    put16(0x0040);
    ASSERT_EQ_INT((int)ERR_ID_NOT_FOUND, (int)call(OP_RESOLVE_ID)); // no thread left
    // And a second delete reports afpIDNotFound.
    req_reset();
    put8(0);
    put16(g_vol_id);
    put32(id);
    ASSERT_EQ_INT((int)ERR_ID_NOT_FOUND, (int)call(OP_DELETE_ID));

    fixture_down();
}

TEST(create_id_refuses_directories_and_missing_files) {
    fixture_up("fileiderr");
    uint32_t dir_id = 0;
    ASSERT_EQ_INT((int)ERR_OK, (int)create_dir("Folder", &dir_id));
    req_vol_dir_path(g_vol_id, CNID_ROOT, "Folder");
    ASSERT_EQ_INT((int)ERR_OBJECT_TYPE, (int)call(OP_CREATE_ID));
    req_vol_dir_path(g_vol_id, CNID_ROOT, "Nope");
    ASSERT_EQ_INT((int)ERR_OBJECT_NOT_FND, (int)call(OP_CREATE_ID));

    // FPResolveID: a directory's number is afpObjectTypeErr, and an ID with
    // no thread -- 0 here -- is afpIDNotFound, the code System 7.5's Find
    // File takes as "no ID recorded" (afpBadIDErr made it report its AFP
    // matches missing).
    req_reset();
    put8(0);
    put16(g_vol_id);
    put32(dir_id);
    put16(0x0040);
    ASSERT_EQ_INT((int)ERR_OBJECT_TYPE, (int)call(OP_RESOLVE_ID));
    req_reset();
    put8(0);
    put16(g_vol_id);
    put32(0);
    put16(0x0040);
    ASSERT_EQ_INT((int)ERR_ID_NOT_FOUND, (int)call(OP_RESOLVE_ID));
    fixture_down();
}

// AFP_21_22 Figure 1-17: exchanging Blue and Red swaps the filename, parent
// directory ID, file ID and creation date — the bytes stay where the fork
// reference expects them.
TEST(exchange_files_moves_contents_and_keeps_ids_with_names) {
    fixture_up("exchange");
    write_file("Blue", "blue-contents");
    write_file("Red", "red-contents");
    uint32_t blue_id = file_number("Blue");
    uint32_t red_id = file_number("Red");

    // Give each file a distinct creation date so the swap is observable.
    for (int i = 0; i < 2; i++) {
        req_reset();
        put8(0);
        put16(g_vol_id);
        put32(CNID_ROOT);
        put16(0x0004);
        put_path(i == 0 ? "Blue" : "Red");
        put32(i == 0 ? 0xB0000000u : 0xB5000000u);
        ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_SET_FD_PARMS));
    }

    // FPExchangeFiles: Pad(1) VolumeID(2) SrcDirID(4) DestDirID(4)
    // SrcPathType(1) SrcPath DestPathType(1) DestPath.
    req_reset();
    put8(0);
    put16(g_vol_id);
    put32(CNID_ROOT);
    put32(CNID_ROOT);
    put_path("Blue");
    put_path("Red");
    ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_EXCHANGE_FILES));

    // The contents changed places...
    char path[512];
    char buf[64];
    host_path("Blue", path, sizeof(path));
    FILE *f = fopen(path, "rb");
    ASSERT_TRUE(f != NULL);
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    buf[n] = '\0';
    fclose(f);
    ASSERT_EQ_INT(0, strcmp(buf, "red-contents"));

    // ...while the file IDs and creation dates stayed with the names.
    ASSERT_EQ_INT((int)blue_id, (int)file_number("Blue"));
    ASSERT_EQ_INT((int)red_id, (int)file_number("Red"));
    ASSERT_EQ_INT((int)ERR_OK, (int)get_fd_parms("Blue", 0x0004, 0));
    ASSERT_EQ_INT((int)0xB0000000u, (int)rd32(g_reply + 6));
    ASSERT_EQ_INT((int)ERR_OK, (int)get_fd_parms("Red", 0x0004, 0));
    ASSERT_EQ_INT((int)0xB5000000u, (int)rd32(g_reply + 6));

    // Exchanging a file with itself is afpSameObjectErr.
    req_reset();
    put8(0);
    put16(g_vol_id);
    put32(CNID_ROOT);
    put32(CNID_ROOT);
    put_path("Blue");
    put_path("Blue");
    ASSERT_EQ_INT((int)ERR_SAME_OBJECT, (int)call(OP_EXCHANGE_FILES));

    fixture_down();
}

TEST(exchange_files_keeps_an_open_fork_pointed_at_its_bytes) {
    fixture_up("exchangefork");
    write_file("Temp", "NEW");
    write_file("Doc", "OLD");

    uint16_t ref = 0;
    ASSERT_EQ_INT((int)ERR_OK, (int)open_fork("Temp", false, 0x0001, &ref));

    req_reset();
    put8(0);
    put16(g_vol_id);
    put32(CNID_ROOT);
    put32(CNID_ROOT);
    put_path("Temp");
    put_path("Doc");
    ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_EXCHANGE_FILES));

    // "Byte-range locks and deny modes still apply to the same file reference
    // number and data" — so the refnum still reads the bytes it opened, which
    // now live under the other name.
    req_reset();
    put8(0);
    put16(ref);
    put32(0);
    put32(3);
    put8(0);
    put8(0);
    ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_READ));
    ASSERT_EQ_INT(3, g_reply_len);
    ASSERT_EQ_INT(0, memcmp(g_reply, "NEW", 3));
    close_fork(ref);
    fixture_down();
}

// FPCatSearch: Pad(1) VolumeID(2) ReqMatches(4) Reserved(4) CatPosition(16)
// FileRsltBitmap(2) DirRsltBitmap(2) RequestBitmap(4) Spec1 Spec2.
// Each specification is Size(1) + filler(1) + parameters in bitmap order.
static void put_catsearch_header(uint32_t req_matches, const uint8_t catpos[16], uint16_t file_bm, uint16_t dir_bm,
                                 uint32_t request_bm) {
    req_reset();
    put8(0);
    put16(g_vol_id);
    put32(req_matches);
    put32(0);
    if (catpos)
        put_bytes(catpos, 16);
    else
        for (int i = 0; i < 16; i++)
            put8(0);
    put16(file_bm);
    put16(dir_bm);
    put32(request_bm);
}

TEST(cat_search_matches_on_name_and_resumes_from_cat_position) {
    fixture_up("catsearch");
    write_file("Report", "x");
    write_file("Report2", "x");
    write_file("Other", "x");
    // Adopt everything so the catalog has entries to walk.
    (void)file_number("Report");
    (void)file_number("Report2");
    (void)file_number("Other");

    // Search files by full long name (request bitmap bit 6, no partial flag).
    put_catsearch_header(10, NULL, 0x0040, 0x0000, 0x00000040u);
    // Specification1: size, filler, then the name-offset field, then the
    // Pascal string it points at.  The offset is measured from the first
    // parameter byte.
    int spec1 = g_req_len;
    put8(0); // size, patched below
    put8(0); // filler
    put16(2); // name offset: just past this 2-byte field
    put_pstr("Report");
    g_req[spec1] = (uint8_t)(g_req_len - spec1 - 2); // StructLength excludes itself and its filler
    // Specification2 carries a nil name field.
    int spec2 = g_req_len;
    put8(0);
    put8(0);
    put16(0);
    g_req[spec2] = (uint8_t)(g_req_len - spec2 - 2); // StructLength excludes itself and its filler

    uint32_t rc = call(OP_CAT_SEARCH);
    ASSERT_TRUE(rc == ERR_OK || rc == ERR_EOF); // afpEofError = walked the tree
    ASSERT_EQ_INT(1, (int)rd32(g_reply + 20)); // exactly "Report", not "Report2"

    // A stale CatPosition (wrong generation) is rejected so the client
    // restarts rather than silently resuming into a changed catalog.
    uint8_t catpos[16];
    memcpy(catpos, g_reply, 16);
    catpos[7] ^= 0xFF; // corrupt the recorded generation
    put_catsearch_header(10, catpos, 0x0040, 0x0000, 0x00000040u);
    spec1 = g_req_len;
    put8(0);
    put8(0);
    put16(2);
    put_pstr("Report");
    g_req[spec1] = (uint8_t)(g_req_len - spec1 - 2); // StructLength excludes itself and its filler
    spec2 = g_req_len;
    put8(0);
    put8(0);
    put16(0);
    g_req[spec2] = (uint8_t)(g_req_len - spec2 - 2); // StructLength excludes itself and its filler
    ASSERT_EQ_INT((int)ERR_CATALOG_CHANGED, (int)call(OP_CAT_SEARCH));

    fixture_down();
}

// A modification-date search across 1 Jan 2000: AFP dates are signed, so a
// 1995 file (negative) falls inside 1990..2005 and outside 2001..2030.
static uint32_t cat_search_modified(int64_t from_unix, int64_t to_unix) {
    put_catsearch_header(10, NULL, 0x0040, 0x0000, 0x00000008u);
    put8(4);
    put8(0);
    put32((uint32_t)(int32_t)(from_unix - 946684800));
    put8(4);
    put8(0);
    put32((uint32_t)(int32_t)(to_unix - 946684800));
    uint32_t rc = call(OP_CAT_SEARCH);
    ASSERT_TRUE(rc == ERR_OK || rc == ERR_EOF);
    return rd32(g_reply + 20);
}

TEST(cat_search_compares_dates_before_2000_as_signed) {
    fixture_up("catsearchdate");
    write_file("Old", "x");
    char path[512];
    host_path("Old", path, sizeof path);
    struct timeval tv[2] = {{.tv_sec = 800000000}, {.tv_sec = 800000000}}; // 1995
    ASSERT_EQ_INT(0, utimes(path, tv));
    ASSERT_EQ_INT(1, (int)cat_search_modified(631152000 /* 1990 */, 1104537600 /* 2005 */));
    ASSERT_EQ_INT(0, (int)cat_search_modified(978307200 /* 2001 */, 1893456000 /* 2030 */));
    fixture_down();
}

TEST(cat_search_partial_name_matches_several) {
    fixture_up("catsearchpart");
    write_file("Report", "x");
    write_file("Report2", "x");
    write_file("Other", "x");
    (void)file_number("Report");
    (void)file_number("Report2");
    (void)file_number("Other");

    // Bit 31 of RequestBitmap selects partial-name matching.
    put_catsearch_header(10, NULL, 0x0040, 0x0000, 0x80000040u);
    int spec1 = g_req_len;
    put8(0);
    put8(0);
    put16(2);
    put_pstr("Repo");
    g_req[spec1] = (uint8_t)(g_req_len - spec1 - 2); // StructLength excludes itself and its filler
    int spec2 = g_req_len;
    put8(0);
    put8(0);
    put16(0);
    g_req[spec2] = (uint8_t)(g_req_len - spec2 - 2); // StructLength excludes itself and its filler

    uint32_t rc = call(OP_CAT_SEARCH);
    ASSERT_TRUE(rc == ERR_OK || rc == ERR_EOF);
    ASSERT_EQ_INT(2, (int)rd32(g_reply + 20));
    fixture_down();
}

// A fresh FPCatSearch walks the share, not just the catalog: files nobody
// listed -- one in the root, one in a folder never opened -- are found.  The
// walk followed only adopted CNIDs, so System 7.5's Find File, searching a
// volume it had just mounted, found nothing.
TEST(cat_search_finds_files_never_listed) {
    fixture_up("catsearchunlisted");
    write_file("Report", "x");
    char dir[512];
    host_path("Folder", dir, sizeof(dir));
    ASSERT_EQ_INT(0, mkdir(dir, 0755));
    write_file("Folder/Report2", "x");
    write_file("Folder/Other", "x");

    put_catsearch_header(10, NULL, 0x0042, 0x0000, 0x80000040u);
    int spec1 = g_req_len;
    put8(0);
    put8(0);
    put16(2);
    put_pstr("Repo");
    g_req[spec1] = (uint8_t)(g_req_len - spec1 - 2); // StructLength excludes itself and its filler
    int spec2 = g_req_len;
    put8(0);
    put8(0);
    put16(0);
    g_req[spec2] = (uint8_t)(g_req_len - spec2 - 2); // StructLength excludes itself and its filler

    ASSERT_EQ_INT((int)ERR_EOF, (int)call(OP_CAT_SEARCH)); // one call walks the whole tree
    ASSERT_EQ_INT(2, (int)rd32(g_reply + 20));
    fixture_down();
}

TEST(cat_search_rejects_criteria_it_cannot_serve) {
    fixture_up("catsearchbm");
    // Bit 11 (Group ID) is not a searchable field here.
    put_catsearch_header(10, NULL, 0x0040, 0x0000, 0x00000800u);
    put8(0);
    put8(0);
    put8(0);
    put8(0);
    ASSERT_EQ_INT((int)ERR_BITMAP, (int)call(OP_CAT_SEARCH));
    // Bit 9 (data-fork length / offspring count) has a different width for
    // files and folders: a search of both kinds cannot use it.
    put_catsearch_header(10, NULL, 0x0040, 0x0040, 0x00000200u);
    for (int i = 0; i < 12; i++)
        put8(0);
    ASSERT_EQ_INT((int)ERR_BITMAP, (int)call(OP_CAT_SEARCH));
    fixture_down();
}

TEST(server_message_round_trips_and_raises_an_attention) {
    fixture_up("srvrmsg");
    int before = stub_attention_count();
    char err[192];
    ASSERT_EQ_INT(0, atalk_afp_set_message("Back at 5pm", err, sizeof(err)));
    ASSERT_TRUE(stub_attention_count() > before); // "server message available"

    // FPGetSrvrMsg: Pad(1) MsgType(2) MsgBitmap(2).
    req_reset();
    put8(0);
    put16(1); // 1 = server message
    put16(1); // bitmap: the message string
    ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_GET_SRVR_MSG));
    ASSERT_EQ_INT(1, (int)rd16(g_reply));
    ASSERT_EQ_INT(1, (int)rd16(g_reply + 2));
    ASSERT_EQ_INT(11, (int)g_reply[4]);
    ASSERT_EQ_INT(0, memcmp(g_reply + 5, "Back at 5pm", 11));

    // Unrecognised bitmap bits are an error, not silently ignored.
    req_reset();
    put8(0);
    put16(1);
    put16(0x0002);
    ASSERT_EQ_INT((int)ERR_BITMAP, (int)call(OP_GET_SRVR_MSG));

    ASSERT_EQ_INT(0, atalk_afp_set_message("", err, sizeof(err)));
    fixture_down();
}

TEST(afp_21_commands_are_refused_on_a_20_session) {
    fixture_up("gate21");
    login_as("AFPVersion 2.0");
    req_vol_dir_path(g_vol_id, CNID_ROOT, "Doc");
    ASSERT_EQ_INT((int)ERR_NOT_SUPPORTED, (int)call(OP_CREATE_ID));
    req_reset();
    put8(0);
    put16(1);
    put16(1);
    ASSERT_EQ_INT((int)ERR_NOT_SUPPORTED, (int)call(OP_GET_SRVR_MSG));
    login_as("AFPVersion 2.1");
    fixture_down();
}

TEST(login_negotiates_a_known_version_and_uam) {
    fixture_up("login");
    req_reset();
    put_pstr("AFPVersion 2.1");
    put_pstr("No User Authent");
    ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_LOGIN));

    req_reset();
    put_pstr("AFPVersion 3.1");
    put_pstr("No User Authent");
    ASSERT_EQ_INT((int)0xFFFFEC75u, (int)call(OP_LOGIN)); // BadVersNum

    req_reset();
    put_pstr("AFPVersion 2.1");
    put_pstr("Cleartxt Passwrd");
    ASSERT_EQ_INT((int)0xFFFFEC76u, (int)call(OP_LOGIN)); // BadUAM
    login_as("AFPVersion 2.1");
    fixture_down();
}

// ============================================================================
// WP-6 / WP-7 — deny modes, byte-range locks, shared fork backing
// ============================================================================

#define ACC_READ   0x0001
#define ACC_WRITE  0x0002
#define DENY_READ  0x0010
#define DENY_WRITE 0x0020

// Inside AppleTalk ch. 13 "Synchronization rules": a second open fails when
// the requested access intersects the cumulative deny mode, or the requested
// deny intersects the cumulative access mode.  Walk the whole 4x4 matrix of
// (access, deny) pairs against a first open, and check each expectation
// against that rule rather than against a hand-written table.
TEST(open_fork_deny_matrix) {
    fixture_up("denymatrix");
    write_file("Doc", "contents");

    static const uint16_t modes[] = {
        ACC_READ,
        ACC_WRITE,
        ACC_READ | ACC_WRITE,
        ACC_READ | DENY_READ,
        ACC_READ | DENY_WRITE,
        ACC_WRITE | DENY_WRITE,
        ACC_READ | ACC_WRITE | DENY_READ | DENY_WRITE,
        DENY_READ | DENY_WRITE,
    };
    const int n = (int)(sizeof(modes) / sizeof(modes[0]));

    for (int i = 0; i < n; i++) {
        for (int j = 0; j < n; j++) {
            uint16_t first = modes[i];
            uint16_t second = modes[j];
            uint16_t ref1 = 0, ref2 = 0;
            ASSERT_EQ_INT((int)ERR_OK, (int)open_fork("Doc", false, first, &ref1));

            uint16_t cam = (uint16_t)(first & (ACC_READ | ACC_WRITE));
            uint16_t cdm = (uint16_t)(first & (DENY_READ | DENY_WRITE));
            uint16_t denied_access =
                (uint16_t)(((cdm & DENY_READ) ? ACC_READ : 0) | ((cdm & DENY_WRITE) ? ACC_WRITE : 0));
            uint16_t want_deny_as_access =
                (uint16_t)(((second & DENY_READ) ? ACC_READ : 0) | ((second & DENY_WRITE) ? ACC_WRITE : 0));
            bool expect_conflict =
                ((second & (ACC_READ | ACC_WRITE)) & denied_access) != 0 || (want_deny_as_access & cam) != 0;

            uint32_t rc = open_fork("Doc", false, second, &ref2);
            if (expect_conflict) {
                ASSERT_EQ_INT((int)ERR_DENY_CONFLICT, (int)rc);
            } else {
                ASSERT_EQ_INT((int)ERR_OK, (int)rc);
                close_fork(ref2);
            }
            close_fork(ref1);
        }
    }
    fixture_down();
}

TEST(deny_conflict_still_returns_the_file_parameters) {
    fixture_up("denyparms");
    write_file("Doc", "contents");
    uint16_t ref1 = 0, ref2 = 0;
    ASSERT_EQ_INT((int)ERR_OK, (int)open_fork("Doc", false, ACC_WRITE | DENY_WRITE, &ref1));

    // Ask for the data-fork length alongside the conflicting open.
    req_reset();
    put8(0);
    put16(g_vol_id);
    put32(CNID_ROOT);
    put16(0x0200); // data fork length
    put16(ACC_WRITE);
    put_path("Doc");
    ASSERT_EQ_INT((int)ERR_DENY_CONFLICT, (int)call(OP_OPEN_FORK));
    ASSERT_EQ_INT(0, (int)rd16(g_reply + 2)); // OForkRefNum is 0 on conflict
    ASSERT_EQ_INT(8, (int)rd32(g_reply + 4)); // ...but the parameters are there
    (void)ref2;
    close_fork(ref1);
    fixture_down();
}

TEST(byte_range_locks_report_overlap_and_release_on_close) {
    fixture_up("locks");
    write_file("Doc", "0123456789abcdef");
    uint16_t a = 0, b = 0;
    ASSERT_EQ_INT((int)ERR_OK, (int)open_fork("Doc", false, ACC_READ | ACC_WRITE, &a));
    ASSERT_EQ_INT((int)ERR_OK, (int)open_fork("Doc", false, ACC_READ | ACC_WRITE, &b));

    // FPByteRangeLock: Flag(1) OForkRefNum(2) Offset(4) Length(4).
    req_reset();
    put8(0x00); // lock, start-relative
    put16(a);
    put32(0);
    put32(8);
    ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_BYTE_RANGE_LOCK));
    ASSERT_EQ_INT(0, (int)rd32(g_reply)); // reply carries the range start

    // The same fork overlapping its own lock is afpRangeOverlap...
    req_reset();
    put8(0x00);
    put16(a);
    put32(4);
    put32(8);
    ASSERT_EQ_INT((int)ERR_RANGE_OVERLAP, (int)call(OP_BYTE_RANGE_LOCK));

    // ...a different fork's is afpLockErr.
    req_reset();
    put8(0x00);
    put16(b);
    put32(4);
    put32(8);
    ASSERT_EQ_INT((int)ERR_LOCK, (int)call(OP_BYTE_RANGE_LOCK));

    // A read covered by a foreign lock is refused.
    req_reset();
    put8(0);
    put16(b);
    put32(0);
    put32(4);
    put8(0);
    put8(0);
    ASSERT_EQ_INT((int)ERR_LOCK, (int)call(OP_READ));

    // Beyond the locked range it succeeds.
    req_reset();
    put8(0);
    put16(b);
    put32(8);
    put32(4);
    put8(0);
    put8(0);
    ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_READ));

    // A start-relative negative offset starts before byte 0: afpParamErr,
    // not a lock near 4 GB.
    req_reset();
    put8(0x00);
    put16(b);
    put32(0xFFFFFFF0u);
    put32(4);
    ASSERT_EQ_INT((int)ERR_PARAM, (int)call(OP_BYTE_RANGE_LOCK));

    // So does an end-relative offset reaching back past the fork's start.
    req_reset();
    put8(0x80); // lock, end-relative
    put16(b);
    put32((uint32_t)-17); // the fork is 16 bytes
    put32(4);
    ASSERT_EQ_INT((int)ERR_PARAM, (int)call(OP_BYTE_RANGE_LOCK));

    // An end-relative offset inside the fork resolves to an absolute start.
    req_reset();
    put8(0x80);
    put16(b);
    put32((uint32_t)-4);
    put32(4);
    ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_BYTE_RANGE_LOCK));
    ASSERT_EQ_INT(12, (int)rd32(g_reply));

    // Unlocking a range that was never locked is afpRangeNotLocked.
    req_reset();
    put8(0x01); // unlock
    put16(b);
    put32(100);
    put32(4);
    ASSERT_EQ_INT((int)ERR_RANGE_NOT_LOCK, (int)call(OP_BYTE_RANGE_LOCK));

    // Closing the holder releases its locks.
    close_fork(a);
    req_reset();
    put8(0x00);
    put16(b);
    put32(0);
    put32(8);
    ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_BYTE_RANGE_LOCK));
    close_fork(b);
    fixture_down();
}

TEST(two_opens_of_one_fork_see_each_other_writes) {
    fixture_up("dualopen");
    write_file("Doc", "AAAAAAAA");
    uint16_t a = 0, b = 0;
    ASSERT_EQ_INT((int)ERR_OK, (int)open_fork("Doc", false, ACC_READ | ACC_WRITE, &a));
    ASSERT_EQ_INT((int)ERR_OK, (int)open_fork("Doc", false, ACC_READ | ACC_WRITE, &b));

    // FPWrite: Flag(1) OForkRefNum(2) Offset(4) ReqCount(4) + payload.
    req_reset();
    put8(0);
    put16(a);
    put32(0);
    put32(4);
    put_bytes("ZZZZ", 4);
    ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_WRITE));
    ASSERT_EQ_INT(4, (int)rd32(g_reply)); // LastWritten

    req_reset();
    put8(0);
    put16(b);
    put32(0);
    put32(4);
    put8(0);
    put8(0);
    ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_READ));
    ASSERT_EQ_INT(0, memcmp(g_reply, "ZZZZ", 4)); // no stale private copy

    close_fork(a);
    close_fork(b);
    fixture_down();
}

TEST(resource_fork_round_trips_through_the_sidecar) {
    fixture_up("rsrc");
    ASSERT_EQ_INT((int)ERR_OK, (int)create_file("App"));

    uint16_t ref = 0;
    ASSERT_EQ_INT((int)ERR_OK, (int)open_fork("App", true, ACC_READ | ACC_WRITE, &ref));
    static uint8_t payload[8192];
    for (size_t i = 0; i < sizeof(payload); i++)
        payload[i] = (uint8_t)(i * 31 + 7);
    // Write it in 512-byte chunks, the way a client streams a fork.
    for (size_t off = 0; off < sizeof(payload); off += 512) {
        req_reset();
        put8(0);
        put16(ref);
        put32((uint32_t)off);
        put32(512);
        put_bytes(payload + off, 512);
        ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_WRITE));
    }
    close_fork(ref); // persists into "._App"

    // The reported resource-fork length comes from the sidecar's entry table.
    ASSERT_EQ_INT((int)ERR_OK, (int)get_fd_parms("App", 0x0400, 0));
    ASSERT_EQ_INT((int)sizeof(payload), (int)rd32(g_reply + 6));

    // Re-open and compare byte for byte.
    ASSERT_EQ_INT((int)ERR_OK, (int)open_fork("App", true, ACC_READ, &ref));
    for (size_t off = 0; off < sizeof(payload); off += 512) {
        req_reset();
        put8(0);
        put16(ref);
        put32((uint32_t)off);
        put32(512);
        put8(0);
        put8(0);
        ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_READ));
        ASSERT_EQ_INT(512, g_reply_len);
        ASSERT_EQ_INT(0, memcmp(g_reply, payload + off, 512));
    }
    close_fork(ref);

    // The data fork is still a clean stream — an empty file, untouched.
    char path[512];
    struct stat st;
    host_path("App", path, sizeof(path));
    ASSERT_EQ_INT(0, stat(path, &st));
    ASSERT_EQ_INT(0, (int)st.st_size);
    fixture_down();
}

TEST(set_fork_parms_truncates_and_flush_persists) {
    fixture_up("trunc");
    write_file("Doc", "0123456789");
    uint16_t ref = 0;
    ASSERT_EQ_INT((int)ERR_OK, (int)open_fork("Doc", false, ACC_READ | ACC_WRITE, &ref));

    // FPSetForkParms: Pad(1) OForkRefNum(2) Bitmap(2) Length(4).
    req_reset();
    put8(0);
    put16(ref);
    put16(0x0200); // data fork length
    put32(4);
    ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_SET_FORK_PARMS));

    req_reset();
    put8(0);
    put16(ref);
    ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_FLUSH_FORK));
    close_fork(ref);

    char path[512];
    struct stat st;
    host_path("Doc", path, sizeof(path));
    ASSERT_EQ_INT(0, stat(path, &st));
    ASSERT_EQ_INT(4, (int)st.st_size);

    // An undefined bitmap bit is an error.
    ASSERT_EQ_INT((int)ERR_OK, (int)open_fork("Doc", false, ACC_READ | ACC_WRITE, &ref));
    req_reset();
    put8(0);
    put16(ref);
    put16(0x0001);
    put32(0);
    ASSERT_EQ_INT((int)ERR_BITMAP, (int)call(OP_SET_FORK_PARMS));
    // So is the other fork's length bit: a data fork's length is bit 9 only
    req_reset();
    put8(0);
    put16(ref);
    put16(0x0400); // resource fork length
    put32(0);
    ASSERT_EQ_INT((int)ERR_BITMAP, (int)call(OP_SET_FORK_PARMS));
    ASSERT_EQ_INT(0, stat(path, &st));
    ASSERT_EQ_INT(4, (int)st.st_size); // untouched
    close_fork(ref);
    fixture_down();
}

// FPWrite's reply is LastWritten precisely so a write may be partial: the
// transport can split a large write across ASP requests and the client
// resumes from where the server got to. Only a request carrying no payload at
// all is an error.
TEST(write_may_be_partial_and_reports_where_it_stopped) {
    fixture_up("partialwrite");
    write_file("Doc", "");
    uint16_t ref = 0;
    ASSERT_EQ_INT((int)ERR_OK, (int)open_fork("Doc", false, ACC_READ | ACC_WRITE, &ref));

    // ReqCount says 10, only 4 bytes arrived: write those and say so.
    req_reset();
    put8(0);
    put16(ref);
    put32(0);
    put32(10);
    put_bytes("ABCD", 4);
    ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_WRITE));
    ASSERT_EQ_INT(4, (int)rd32(g_reply));
    ASSERT_EQ_INT(4, (int)afp_fork_length(afp_fork_find(afp_link_forks(g_link), ref, SESSION)));

    // The client resumes from LastWritten.
    req_reset();
    put8(0);
    put16(ref);
    put32(4);
    put32(6);
    put_bytes("EFGHIJ", 6);
    ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_WRITE));
    ASSERT_EQ_INT(10, (int)rd32(g_reply));

    req_reset();
    put8(0);
    put16(ref);
    put32(0);
    put32(10);
    put8(0);
    put8(0);
    ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_READ));
    ASSERT_EQ_INT(0, memcmp(g_reply, "ABCDEFGHIJ", 10));

    // A non-zero ReqCount with an empty payload is a truncated request.
    req_reset();
    put8(0);
    put16(ref);
    put32(0);
    put32(4);
    ASSERT_EQ_INT((int)ERR_PARAM, (int)call(OP_WRITE));

    // A fork opened read-only refuses writes outright.
    uint16_t ro = 0;
    close_fork(ref);
    ASSERT_EQ_INT((int)ERR_OK, (int)open_fork("Doc", false, ACC_READ, &ro));
    req_reset();
    put8(0);
    put16(ro);
    put32(0);
    put32(2);
    put_bytes("XY", 2);
    ASSERT_EQ_INT((int)ERR_ACCESS_DENIED, (int)call(OP_WRITE));
    close_fork(ro);
    fixture_down();
}

TEST(read_past_end_of_fork_is_eof) {
    fixture_up("eof");
    write_file("Doc", "1234");
    uint16_t ref = 0;
    ASSERT_EQ_INT((int)ERR_OK, (int)open_fork("Doc", false, ACC_READ, &ref));
    req_reset();
    put8(0);
    put16(ref);
    put32(4);
    put32(10);
    put8(0);
    put8(0);
    ASSERT_EQ_INT((int)ERR_EOF, (int)call(OP_READ));
    // A short read that hits the end also reports EOF, with the bytes.
    req_reset();
    put8(0);
    put16(ref);
    put32(2);
    put32(10);
    put8(0);
    put8(0);
    ASSERT_EQ_INT((int)ERR_EOF, (int)call(OP_READ));
    ASSERT_EQ_INT(2, g_reply_len);
    // Reading nothing is not reading past the end, even from the end:
    // AppleShare passes on an application's zero-length FSRead, and Deja Vu
    // reads its file to the end and then 0 bytes more, and stopped with
    // "Error Code = -39" (eofErr) where a disk answers noErr.
    for (uint32_t at = 4; at <= 6; at += 2) {
        req_reset();
        put8(0);
        put16(ref);
        put32(at);
        put32(0);
        put8(0);
        put8(0);
        ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_READ));
        ASSERT_EQ_INT(0, g_reply_len);
    }
    close_fork(ref);
    fixture_down();
}

// ============================================================================
// WP-9 — persistent desktop database
// ============================================================================

// FPOpenDT: Pad(1) VolumeID(2) -> DTRefNum(2).
static uint16_t open_dt(void) {
    req_reset();
    put8(0);
    put16(g_vol_id);
    uint32_t rc = call(OP_OPEN_DT);
    ASSERT_EQ_INT((int)ERR_OK, (int)rc);
    return rd16(g_reply);
}

TEST(icons_survive_a_share_reopen) {
    fixture_up("icons");
    uint16_t dt = open_dt();

    uint8_t bitmap[256];
    for (size_t i = 0; i < sizeof(bitmap); i++)
        bitmap[i] = (uint8_t)(i ^ 0x5A);

    // FPAddIcon: Pad(1) DTRefNum(2) Creator(4) FileType(4) IconType(1)
    // Pad(1) IconTag(4) BitmapSize(2) + bitmap.
    req_reset();
    put8(0);
    put16(dt);
    put32(0x41505054u); // 'APPT'
    put32(0x4150504Cu); // 'APPL'
    put8(1); // kLargeIcon
    put8(0);
    put32(0xDEADBEEFu);
    put16((uint16_t)sizeof(bitmap));
    put_bytes(bitmap, sizeof(bitmap));
    ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_ADD_ICON));

    // Drop and rebuild the whole server-side view of the share.
    char err[192];
    ASSERT_EQ_INT(0, atalk_afp_volume_remove("TestVol", err, sizeof(err)));
    ASSERT_TRUE(atalk_afp_volume_add("TestVol", g_root, err, sizeof(err)) >= 0);
    g_vol_id = (uint16_t)atalk_afp_volume_vol_id(atalk_afp_volume_find("TestVol"));
    open_vol_as(SESSION); // a re-added share is opened again, as a client would
    dt = open_dt();

    // FPGetIcon: Pad(1) DTRefNum(2) Creator(4) FileType(4) IconType(1) Pad(1)
    // Length(2) -- Inside AppleTalk p. 13-92.
    req_reset();
    put8(0);
    put16(dt);
    put32(0x41505054u);
    put32(0x4150504Cu);
    put8(1);
    put8(0); // pad
    put16((uint16_t)sizeof(bitmap));
    ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_GET_ICON));
    ASSERT_EQ_INT((int)sizeof(bitmap), g_reply_len);
    ASSERT_EQ_INT(0, memcmp(g_reply, bitmap, sizeof(bitmap)));

    // FPGetIconInfo: Pad(1) DTRefNum(2) Creator(4) IconIndex(2).
    req_reset();
    put8(0);
    put16(dt);
    put32(0x41505054u);
    put16(1);
    ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_GET_ICON_INFO));
    ASSERT_EQ_INT((int)0xDEADBEEFu, (int)rd32(g_reply));
    ASSERT_EQ_INT((int)0x4150504Cu, (int)rd32(g_reply + 4));
    ASSERT_EQ_INT(1, (int)g_reply[8]);
    ASSERT_EQ_INT((int)sizeof(bitmap), (int)rd16(g_reply + 10));

    // A miss is afpItemNotFound, per the DTDBMgr.a contract — never fnfErr.
    req_reset();
    put8(0);
    put16(dt);
    put32(0x4E4F4E45u);
    put32(0x4150504Cu);
    put8(1);
    put8(0); // pad
    put16(256);
    ASSERT_EQ_INT((int)ERR_ITEM_NOT_FOUND, (int)call(OP_GET_ICON));
    req_reset();
    put8(0);
    put16(dt);
    put32(0x4E4F4E45u);
    put16(1);
    ASSERT_EQ_INT((int)ERR_ITEM_NOT_FOUND, (int)call(OP_GET_ICON_INFO));

    fixture_down();
}

TEST(appl_mapping_is_cnid_keyed_and_survives_a_rename) {
    fixture_up("appl");
    ASSERT_EQ_INT((int)ERR_OK, (int)create_file("TeachText"));
    uint16_t dt = open_dt();

    // FPAddAPPL: Pad(1) DTRefNum(2) DirectoryID(4) Creator(4) ApplTag(4)
    // PathType(1) Pathname.
    req_reset();
    put8(0);
    put16(dt);
    put32(CNID_ROOT);
    put32(0x74747874u); // 'ttxt'
    put32(0x00000042u);
    put_path("TeachText");
    ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_ADD_APPL));

    // FPGetAPPL: Pad(1) DTRefNum(2) Creator(4) Index(2) Bitmap(2).
    req_reset();
    put8(0);
    put16(dt);
    put32(0x74747874u);
    put16(1);
    put16(0x0040); // long name
    ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_GET_APPL));
    ASSERT_EQ_INT((int)0x00000042u, (int)rd32(g_reply + 2));

    // Renaming the application through AFP must not orphan the mapping (a
    // path-keyed store would lose it here).
    req_reset();
    put8(0);
    put16(g_vol_id);
    put32(CNID_ROOT);
    put_path("TeachText");
    put_path("SimpleText");
    ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_RENAME));

    req_reset();
    put8(0);
    put16(dt);
    put32(0x74747874u);
    put16(1);
    put16(0x0040);
    ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_GET_APPL));
    const uint8_t *nm = g_reply + 6 + rd16(g_reply + 6);
    ASSERT_EQ_INT(10, (int)nm[0]);
    ASSERT_EQ_INT(0, memcmp(nm + 1, "SimpleText", 10));

    // An unknown creator is afpItemNotFound.
    req_reset();
    put8(0);
    put16(dt);
    put32(0x4E4F4E45u);
    put16(1);
    put16(0);
    ASSERT_EQ_INT((int)ERR_ITEM_NOT_FOUND, (int)call(OP_GET_APPL));

    fixture_down();
}

TEST(comments_live_in_the_sidecar_and_follow_the_file) {
    fixture_up("comments");
    ASSERT_EQ_INT((int)ERR_OK, (int)create_file("Doc"));
    uint16_t dt = open_dt();

    // FPAddComment: Pad(1) DTRefNum(2) DirectoryID(4) PathType(1) Pathname
    // Pad(0-1) Comment (Pascal string, on an even offset: p. 13-52).
    req_reset();
    put8(0);
    put16(dt);
    put32(CNID_ROOT);
    put_path("Doc");
    put_even_pad();
    put_pstr("Written on the server");
    ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_ADD_COMMENT));

    // A rename carries the comment along, because it lives in "._Doc".
    req_reset();
    put8(0);
    put16(g_vol_id);
    put32(CNID_ROOT);
    put_path("Doc");
    put_path("Doc2");
    ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_RENAME));

    req_reset();
    put8(0);
    put16(dt);
    put32(CNID_ROOT);
    put_path("Doc2");
    ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_GET_COMMENT));
    ASSERT_EQ_INT(21, (int)g_reply[0]);
    ASSERT_EQ_INT(0, memcmp(g_reply + 1, "Written on the server", 21));

    // And it survives the server forgetting everything it held in memory.
    char err[192];
    ASSERT_EQ_INT(0, atalk_afp_volume_remove("TestVol", err, sizeof(err)));
    ASSERT_TRUE(atalk_afp_volume_add("TestVol", g_root, err, sizeof(err)) >= 0);
    g_vol_id = (uint16_t)atalk_afp_volume_vol_id(atalk_afp_volume_find("TestVol"));
    open_vol_as(SESSION); // a re-added share is opened again, as a client would
    dt = open_dt();
    req_reset();
    put8(0);
    put16(dt);
    put32(CNID_ROOT);
    put_path("Doc2");
    ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_GET_COMMENT));
    ASSERT_EQ_INT(21, (int)g_reply[0]);

    // Removing it, then reading, is afpItemNotFound.
    req_reset();
    put8(0);
    put16(dt);
    put32(CNID_ROOT);
    put_path("Doc2");
    ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_RMV_COMMENT));
    req_reset();
    put8(0);
    put16(dt);
    put32(CNID_ROOT);
    put_path("Doc2");
    ASSERT_EQ_INT((int)ERR_ITEM_NOT_FOUND, (int)call(OP_GET_COMMENT));

    fixture_down();
}

// ============================================================================
// WP-10 — error fidelity
// ============================================================================

// Read a host file under the share into `out` (NUL-terminated); its length,
// or -1 when it cannot be read.
static int read_host_file(const char *rel, char *out, size_t cap) {
    char path[512];
    host_path(rel, path, sizeof(path));
    FILE *f = fopen(path, "rb");
    if (!f)
        return -1;
    size_t n = fread(out, 1, cap - 1, f);
    fclose(f);
    out[n] = '\0';
    return (int)n;
}

// A hard create that cannot open the data file for writing fails with
// AccessDenied and leaves the file -- data and sidecar (resource fork,
// Finder Info) -- as it was.  A read-only host file is the usual case; as
// root, which writes through any mode bits, a FIFO (no reader: ENXIO)
// stands in for it.
TEST(hard_create_that_cannot_open_the_file_keeps_its_sidecar) {
    fixture_up("createro");
    char path[512], buf[64];
    host_path("Doc", path, sizeof(path));
    write_file("Doc", "data");
    ASSERT_EQ_INT(0, chmod(path, 0444));
    int probe = open(path, O_WRONLY);
    bool read_only = probe < 0;
    if (!read_only) {
        close(probe);
        unlink(path);
        if (mkfifo(path, 0644) != 0) {
            printf("  (skipped: neither a read-only file nor a FIFO can be made here)\n");
            fixture_down();
            return;
        }
    }
    write_file("._Doc", "sidecar");
    req_reset();
    put8(0x80); // hard create
    put16(g_vol_id);
    put32(CNID_ROOT);
    put_path("Doc");
    ASSERT_EQ_INT((int)ERR_ACCESS_DENIED, (int)call(OP_CREATE_FILE));
    ASSERT_EQ_INT(7, read_host_file("._Doc", buf, sizeof(buf)));
    ASSERT_TRUE(strcmp(buf, "sidecar") == 0);
    if (read_only) {
        ASSERT_EQ_INT(4, read_host_file("Doc", buf, sizeof(buf)));
        ASSERT_TRUE(strcmp(buf, "data") == 0);
        chmod(path, 0644);
    }
    fixture_down();
}

// A hard create that succeeds resets the file whole: data truncated, the old
// sidecar gone.  A soft create clears a sidecar a deletion left behind,
// rather than inheriting its fork.
TEST(create_resets_data_and_sidecar) {
    fixture_up("createreset");
    write_file("Doc", "data");
    write_file("._Doc", "sidecar");
    req_reset();
    put8(0x80);
    put16(g_vol_id);
    put32(CNID_ROOT);
    put_path("Doc");
    ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_CREATE_FILE));
    char buf[64];
    ASSERT_EQ_INT(0, read_host_file("Doc", buf, sizeof(buf)));
    ASSERT_EQ_INT((int)ERR_OK, (int)get_fd_parms("Doc", 0x0400, 0));
    ASSERT_EQ_INT(0, (int)rd32(g_reply + 6)); // no resource fork

    write_file("._Orphan", "stale");
    ASSERT_EQ_INT((int)ERR_OK, (int)create_file("Orphan"));
    ASSERT_EQ_INT((int)ERR_OK, (int)get_fd_parms("Orphan", 0x0400, 0));
    ASSERT_EQ_INT(0, (int)rd32(g_reply + 6));
    fixture_down();
}

TEST(golden_error_codes_per_command) {
    fixture_up("errors");

    // FPCreateFile on an existing file: soft create is afpObjectExists.
    ASSERT_EQ_INT((int)ERR_OK, (int)create_file("Doc"));
    ASSERT_EQ_INT((int)ERR_OBJECT_EXISTS, (int)create_file("Doc"));

    // Hard create (flag bit 7) overwrites instead.
    req_reset();
    put8(0x80);
    put16(g_vol_id);
    put32(CNID_ROOT);
    put_path("Doc");
    ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_CREATE_FILE));

    // ...unless a fork is open on it, which is afpFileBusy.
    uint16_t ref = 0;
    ASSERT_EQ_INT((int)ERR_OK, (int)open_fork("Doc", false, ACC_READ, &ref));
    req_reset();
    put8(0x80);
    put16(g_vol_id);
    put32(CNID_ROOT);
    put_path("Doc");
    ASSERT_EQ_INT((int)ERR_FILE_BUSY, (int)call(OP_CREATE_FILE));
    // FPDelete on an open file is afpFileBusy too.
    req_vol_dir_path(g_vol_id, CNID_ROOT, "Doc");
    ASSERT_EQ_INT((int)ERR_FILE_BUSY, (int)call(OP_DELETE));
    close_fork(ref);

    // FPCreateDir on an existing name.
    uint32_t dir_id = 0;
    ASSERT_EQ_INT((int)ERR_OK, (int)create_dir("Folder", &dir_id));
    ASSERT_EQ_INT((int)ERR_OBJECT_EXISTS, (int)create_dir("Folder", NULL));

    // FPDelete on a non-empty directory.
    req_reset();
    put8(0);
    put16(g_vol_id);
    put32(dir_id);
    put_path("Inner");
    ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_CREATE_FILE));
    req_vol_dir_path(g_vol_id, CNID_ROOT, "Folder");
    ASSERT_EQ_INT((int)ERR_DIR_NOT_EMPTY, (int)call(OP_DELETE));

    // FPGetFileDirParms on a missing object, and with an empty bitmap.
    ASSERT_EQ_INT((int)ERR_OBJECT_NOT_FND, (int)get_fd_parms("Nope", 0x0100, 0x0100));
    ASSERT_EQ_INT((int)ERR_BITMAP, (int)get_fd_parms("Doc", 0, 0));

    // An unknown volume identifier is afpParamErr.
    req_reset();
    put8(0);
    put16(0xBEEF);
    put32(CNID_ROOT);
    put16(0x0100);
    put16(0x0100);
    put_path("Doc");
    ASSERT_EQ_INT((int)ERR_PARAM, (int)call(OP_GET_FD_PARMS));

    // An unknown opcode is afpCallNotSupported.
    req_reset();
    put8(0);
    ASSERT_EQ_INT((int)ERR_NOT_SUPPORTED, (int)call(0x7F));

    // A client path may not name the server's control directory: the
    // pathname is rejected outright, which the spec calls afpParmErr
    // ("pathname is null or bad"), not merely "not found".
    ASSERT_EQ_INT((int)ERR_PARAM, (int)get_fd_parms(".gs-afp", 0x0100, 0x0100));
    ASSERT_EQ_INT((int)ERR_PARAM, (int)get_fd_parms(".gs-afp:catalog.gsc", 0x0100, 0x0100));

    // FPRename onto an existing name is afpObjectExists.
    req_reset();
    put8(0);
    put16(g_vol_id);
    put32(CNID_ROOT);
    put_path("Doc");
    put_path("Folder");
    ASSERT_EQ_INT((int)ERR_OBJECT_EXISTS, (int)call(OP_RENAME));

    fixture_down();
}

TEST(copy_file_copies_both_forks_and_refuses_an_existing_destination) {
    fixture_up("copy");
    write_file("Source", "data-fork");
    uint16_t ref = 0;
    ASSERT_EQ_INT((int)ERR_OK, (int)open_fork("Source", true, ACC_READ | ACC_WRITE, &ref));
    req_reset();
    put8(0);
    put16(ref);
    put32(0);
    put32(9);
    put_bytes("rsrc-fork", 9);
    ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_WRITE));
    close_fork(ref);

    // FPCopyFile: Pad(1) SrcVolID(2) SrcDirID(4) DstVolID(2) DstDirID(4)
    // SrcPathType(1) SrcPath DstPathType(1) DstPath NewType(1) NewName.
    // The two volume IDs are deliberately not adjacent — reading them as if
    // they were is what made the guest's Duplicate fail with afpDirNotFound.
    req_reset();
    put8(0);
    put16(g_vol_id);
    put32(CNID_ROOT);
    put16(g_vol_id);
    put32(CNID_ROOT);
    put_path("Source");
    put_path("");
    put_path("Copy");
    ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_COPY_FILE));

    ASSERT_EQ_INT((int)ERR_OK, (int)get_fd_parms("Copy", 0x0600, 0)); // data + rsrc lengths
    ASSERT_EQ_INT(9, (int)rd32(g_reply + 6));
    ASSERT_EQ_INT(9, (int)rd32(g_reply + 10));

    // A second copy onto the same destination is afpObjectExists.
    req_reset();
    put8(0);
    put16(g_vol_id);
    put32(CNID_ROOT);
    put16(g_vol_id);
    put32(CNID_ROOT);
    put_path("Source");
    put_path("");
    put_path("Copy");
    ASSERT_EQ_INT((int)ERR_OBJECT_EXISTS, (int)call(OP_COPY_FILE));

    fixture_down();
}

TEST(get_srvr_parms_lists_every_volume) {
    fixture_up("srvrparms");
    char err[192];
    char second[300];
    snprintf(second, sizeof(second), "%s-two", g_root);
    rm_rf(second);
    ASSERT_EQ_INT(0, mkdir(second, 0755));
    ASSERT_TRUE(atalk_afp_volume_add("Second", second, err, sizeof(err)) >= 0);

    req_reset();
    put8(0);
    ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_GET_SRVR_PARMS));
    // ServerTime(4) NumVols(1) then {VolFlags(1), Pascal name} per volume.
    // An AFP timestamp (2000 epoch), not Unix seconds
    ASSERT_TRUE(llabs((int64_t)(int32_t)rd32(g_reply) - ((int64_t)time(NULL) - 946684800)) < 86400);
    ASSERT_EQ_INT(2, (int)g_reply[4]);
    ASSERT_EQ_INT(0, (int)g_reply[5]); // no volume password, no config info
    ASSERT_EQ_INT(7, (int)g_reply[6]);
    ASSERT_EQ_INT(0, memcmp(g_reply + 7, "TestVol", 7));

    atalk_afp_volume_remove("Second", err, sizeof(err));
    rm_rf(second);
    fixture_down();
}

// ============================================================================
// Object-model surface
// ============================================================================

TEST(volume_add_reports_the_real_reason_it_failed) {
    fixture_up("errmsg");
    char err[192];
    ASSERT_TRUE(atalk_afp_volume_add("TestVol", g_root, err, sizeof(err)) < 0);
    ASSERT_TRUE(strstr(err, "already exists") != NULL);

    ASSERT_TRUE(atalk_afp_volume_add("Other", "/definitely/not/here", err, sizeof(err)) < 0);
    ASSERT_TRUE(strstr(err, "does not exist") != NULL);

    // 28 characters: one over the HFS volume-name limit (32 were accepted,
    // listed cut to 31, and then could not be opened by that name).
    ASSERT_TRUE(atalk_afp_volume_add("aaaaaaaaaabbbbbbbbbbcccccccc", g_root, err, sizeof(err)) < 0);
    ASSERT_TRUE(strstr(err, "max 27 chars") != NULL);
    ASSERT_TRUE(atalk_afp_volume_add("aaaaaaaaaabbbbbbbbbbccccccc", g_root, err, sizeof(err)) >= 0);
    ASSERT_EQ_INT(0, atalk_afp_volume_remove("aaaaaaaaaabbbbbbbbbbccccccc", err, sizeof(err)));

    char file[512];
    host_path("PlainFile", file, sizeof(file));
    write_file("PlainFile", "x");
    ASSERT_TRUE(atalk_afp_volume_add("NotADir", file, err, sizeof(err)) < 0);
    ASSERT_TRUE(strstr(err, "not a directory") != NULL);
    fixture_down();
}

TEST(stats_track_commands_bytes_and_error_codes) {
    fixture_up("stats");
    const atalk_afp_stats_t *st = atalk_afp_get_stats();
    uint64_t base_commands = st->commands_served;
    uint64_t base_errors = st->errors;

    write_file("Doc", "0123456789");
    uint16_t ref = 0;
    ASSERT_EQ_INT((int)ERR_OK, (int)open_fork("Doc", false, ACC_READ | ACC_WRITE, &ref));
    req_reset();
    put8(0);
    put16(ref);
    put32(0);
    put32(10);
    put8(0);
    put8(0);
    ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_READ));
    req_reset();
    put8(0);
    put16(ref);
    put32(0);
    put32(4);
    put_bytes("ABCD", 4);
    ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_WRITE));

    st = atalk_afp_get_stats();
    ASSERT_TRUE(st->commands_served >= base_commands + 3);
    ASSERT_TRUE(st->bytes_read >= 10);
    ASSERT_TRUE(st->bytes_written >= 4);
    ASSERT_EQ_INT(1, (int)st->open_forks);

    // An error is counted both in the total and per code.
    uint64_t before = atalk_afp_error_count(-5018); // afpObjectNotFound
    ASSERT_EQ_INT((int)ERR_OBJECT_NOT_FND, (int)get_fd_parms("Missing", 0x0100, 0x0100));
    st = atalk_afp_get_stats();
    ASSERT_TRUE(st->errors > base_errors);
    ASSERT_EQ_INT((int)(before + 1), (int)atalk_afp_error_count(-5018));

    close_fork(ref);
    fixture_down();
}

TEST(disabling_the_server_refuses_commands) {
    fixture_up("disabled");
    char err[192];
    ASSERT_EQ_INT(0, atalk_afp_set_enabled(false, err, sizeof(err)));
    ASSERT_EQ_INT(0, (int)atalk_afp_get_enabled());
    // afpServerGoingDown, so a client stops rather than retrying blindly.
    ASSERT_EQ_INT((int)0xFFFFEC5Du, (int)get_fd_parms("Doc", 0x0100, 0x0100));
    ASSERT_EQ_INT(0, atalk_afp_set_enabled(true, err, sizeof(err)));
    ASSERT_EQ_INT(1, (int)atalk_afp_get_enabled());
    fixture_down();
}

TEST(server_name_and_versions_are_readable_and_settable) {
    fixture_up("identity");
    char err[192];
    ASSERT_EQ_INT(0, strcmp(atalk_afp_get_name(), "Shared Folders"));
    ASSERT_EQ_INT(0, atalk_afp_set_name("Attic Mac", err, sizeof(err)));
    ASSERT_EQ_INT(0, strcmp(atalk_afp_get_name(), "Attic Mac"));
    ASSERT_TRUE(atalk_afp_set_name("aaaaaaaaaabbbbbbbbbbccccccccccddddd", err, sizeof(err)) < 0);
    ASSERT_EQ_INT(0, atalk_afp_set_name("Shared Folders", err, sizeof(err)));

    int count = 0;
    const char *const *versions = atalk_afp_versions(&count);
    ASSERT_EQ_INT(2, count);
    ASSERT_EQ_INT(0, strcmp(versions[0], "AFPVersion 2.0"));
    ASSERT_EQ_INT(0, strcmp(versions[1], "AFPVersion 2.1"));
    fixture_down();
}

// ============================================================================
// afp_meta — the AppleDouble metadata codec
// ============================================================================

TEST(meta_round_trips_every_entry_and_drops_an_empty_sidecar) {
    fixture_up("meta");
    char path[512];
    host_path("Doc", path, sizeof(path));
    write_file("Doc", "data");

    afp_meta_t m;
    memset(&m, 0, sizeof(m));
    m.has_dates = true;
    m.create_date = 0xB0000000u;
    m.modify_date = 0xB1000000u;
    m.backup_date = AFP_DATE_NEVER;
    m.access_date = 0xB3000000u;
    m.has_finder = true;
    for (int i = 0; i < AFP_META_FINDER_SIZE; i++)
        m.finder[i] = (uint8_t)(0xA0 + i);
    m.has_attrs = true;
    m.attrs = AFP_ATTR_INVISIBLE | AFP_ATTR_DELETEINHIBIT;
    m.has_comment = true;
    snprintf(m.comment, sizeof(m.comment), "hello");
    m.comment_len = 5;

    uint8_t rsrc[64];
    for (size_t i = 0; i < sizeof(rsrc); i++)
        rsrc[i] = (uint8_t)i;
    ASSERT_EQ_INT(0, afp_meta_store(path, &m, rsrc, sizeof(rsrc)));

    afp_meta_t back;
    ASSERT_TRUE(afp_meta_load(path, &back));
    ASSERT_TRUE(back.has_dates);
    ASSERT_EQ_INT((int)0xB0000000u, (int)back.create_date);
    ASSERT_EQ_INT((int)0xB1000000u, (int)back.modify_date);
    ASSERT_EQ_INT((int)AFP_DATE_NEVER, (int)back.backup_date);
    ASSERT_TRUE(back.has_finder);
    ASSERT_EQ_INT(0, memcmp(back.finder, m.finder, AFP_META_FINDER_SIZE));
    ASSERT_TRUE(back.has_attrs);
    ASSERT_EQ_INT(m.attrs, back.attrs);
    ASSERT_TRUE(back.has_comment);
    ASSERT_EQ_INT(5, (int)back.comment_len);
    ASSERT_EQ_INT(0, strcmp(back.comment, "hello"));
    ASSERT_EQ_INT((int)sizeof(rsrc), (int)afp_meta_rsrc_len(path));

    // Storing nothing removes the sidecar so a plain file stays a clean stream.
    afp_meta_t empty;
    memset(&empty, 0, sizeof(empty));
    ASSERT_EQ_INT(0, afp_meta_store(path, &empty, NULL, 0));
    char sc[512];
    ASSERT_TRUE(afp_meta_sidecar_path(path, sc, sizeof(sc)));
    ASSERT_TRUE(access(sc, F_OK) != 0);
    fixture_down();
}

TEST(meta_streams_a_fork_without_holding_it_in_memory) {
    fixture_up("metastream");
    char path[512];
    host_path("Big", path, sizeof(path));
    write_file("Big", "");

    // 4 MB — well past the old 32 MB whole-fork malloc's intent, and large
    // enough that a buffered implementation would be obvious.
    const size_t len = 4u * 1024u * 1024u;
    FILE *src = tmpfile();
    ASSERT_TRUE(src != NULL);
    uint8_t chunk[4096];
    for (size_t i = 0; i < sizeof(chunk); i++)
        chunk[i] = (uint8_t)(i * 13);
    for (size_t off = 0; off < len; off += sizeof(chunk))
        ASSERT_EQ_INT((int)sizeof(chunk), (int)fwrite(chunk, 1, sizeof(chunk), src));
    rewind(src);

    afp_meta_t m;
    memset(&m, 0, sizeof(m));
    ASSERT_EQ_INT(0, afp_meta_store_stream(path, &m, src, len));
    fclose(src);
    ASSERT_EQ_INT((int)len, (int)afp_meta_rsrc_len(path));

    FILE *dst = tmpfile();
    ASSERT_TRUE(dst != NULL);
    ASSERT_EQ_INT((int)len, (int)afp_meta_copy_rsrc(path, dst));
    rewind(dst);
    uint8_t got[4096];
    ASSERT_EQ_INT((int)sizeof(got), (int)fread(got, 1, sizeof(got), dst));
    ASSERT_EQ_INT(0, memcmp(got, chunk, sizeof(chunk)));
    fclose(dst);
    fixture_down();
}

TEST(meta_hides_the_names_that_back_server_state) {
    ASSERT_TRUE(afp_meta_is_hidden("._Doc"));
    ASSERT_TRUE(!afp_meta_is_hidden("Doc.rsrc")); // a ResEdit document is a file
    ASSERT_TRUE(afp_meta_is_hidden(".gs-afp"));
    ASSERT_TRUE(!afp_meta_is_hidden("Doc"));
    ASSERT_TRUE(!afp_meta_is_hidden(".hidden"));
}

TEST(meta_time_conversions_round_trip) {
    // The AFP epoch is 2000 (Inside AppleTalk 13-21), signed: a 2026 date is
    // positive, a 1995 one negative.
    uint32_t afp = afp_meta_time_from_unix(1776000000);
    ASSERT_EQ_INT(1776000000 - 946684800, (int)(int32_t)afp);
    ASSERT_EQ_INT(1776000000, (int)afp_meta_time_to_unix(afp));
    uint32_t old = afp_meta_time_from_unix(800000000); // 1995
    ASSERT_TRUE((int32_t)old < 0);
    ASSERT_EQ_INT(800000000, (int)afp_meta_time_to_unix(old));
    // The "never" sentinel maps to 0 so it can be handed to utimes().
    ASSERT_EQ_INT(0, (int)afp_meta_time_to_unix(AFP_DATE_NEVER));
}

// ============================================================================
// afp_desktop — the stores in isolation
// ============================================================================

TEST(desktop_store_reopens_and_prunes) {
    fixture_up("dtmodule");
    afp_desktop_t *dt = afp_desktop_open(g_root);
    ASSERT_TRUE(dt != NULL);
    uint8_t bits[32];
    memset(bits, 0xC3, sizeof(bits));
    ASSERT_EQ_INT(0, afp_desktop_put_icon(dt, 1, 2, 3, 0x99, bits, sizeof(bits)));
    ASSERT_EQ_INT(0, afp_desktop_put_appl(dt, 1, 100, 7));
    ASSERT_EQ_INT(0, afp_desktop_put_appl(dt, 1, 200, 8));
    afp_desktop_close(dt);

    dt = afp_desktop_open(g_root);
    ASSERT_TRUE(dt != NULL);
    const afp_icon_t *icon = afp_desktop_get_icon(dt, 1, 2, 3);
    ASSERT_TRUE(icon != NULL);
    ASSERT_EQ_INT((int)sizeof(bits), (int)icon->size);
    ASSERT_EQ_INT(0, memcmp(icon->bitmap, bits, sizeof(bits)));
    ASSERT_TRUE(afp_desktop_get_icon(dt, 9, 9, 9) == NULL);
    ASSERT_TRUE(afp_desktop_appl_at(dt, 1, 1) != NULL);
    ASSERT_TRUE(afp_desktop_appl_at(dt, 1, 2) != NULL);
    ASSERT_TRUE(afp_desktop_appl_at(dt, 1, 3) == NULL);

    // An oversize bitmap is rejected rather than silently truncated.
    static uint8_t huge[AFP_ICON_MAX_BYTES + 1];
    ASSERT_TRUE(afp_desktop_put_icon(dt, 1, 2, 4, 0, huge, sizeof(huge)) != 0);

    ASSERT_EQ_INT(1, afp_desktop_remove_appl(dt, 1, 100));
    ASSERT_EQ_INT(0, afp_desktop_remove_appl(dt, 1, 100));
    afp_desktop_close(dt);
    fixture_down();
}

// ============================================================================

// A fork refnum is never handed out while another fork holds it.  Refnums came
// from a counter that skipped only 0: after 65,535 opens a new fork got the
// refnum a still-open one held, and FPRead on it read the new file.  One
// allocator now serves every id the stack issues.
TEST(fork_refnums_are_never_reused_while_held) {
    fixture_up("refwrap");
    write_file("held.txt", "HELD");
    write_file("other.txt", "OTHER");
    uint16_t held = 0;
    ASSERT_EQ_INT((int)ERR_OK, (int)open_fork("held.txt", false, 0x0001, &held));
    for (long i = 0; i < 65536; i++) {
        uint16_t r = 0;
        ASSERT_EQ_INT((int)ERR_OK, (int)open_fork("other.txt", false, 0x0001, &r));
        ASSERT_TRUE(r != held && r != 0);
        close_fork(r);
    }
    req_reset();
    put8(0);
    put16(held);
    put32(0);
    put32(4);
    put8(0);
    put8(0);
    ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_READ));
    ASSERT_EQ_INT(4, g_reply_len);
    ASSERT_EQ_INT(0, memcmp(g_reply, "HELD", 4));
    close_fork(held);
    fixture_down();
}

// --- sessions and login ------------------------------------------------------------

static void req_delete(const char *name) {
    req_vol_dir_path(g_vol_id, CNID_ROOT, name);
}

// A command is served only to a session that is open and logged in -- not to
// one that never opened, or one that has logged out -- FPDelete included.
TEST(commands_need_an_open_logged_in_session) {
    fixture_up("gate");
    write_file("keep.txt", "K");
    char path[512];
    host_path("keep.txt", path, sizeof path);
    struct stat st;

    // A session that never opened.
    req_delete("keep.txt");
    ASSERT_EQ_INT((int)ERR_SESS_CLOSED, (int)call_as(0xBEEF, OP_DELETE));
    ASSERT_EQ_INT(0, stat(path, &st));

    // Open, not logged in: only FPLogin (and FPLoginCont) are served.
    uint16_t other = 0x0033;
    ASSERT_TRUE(afp_session_opened(g_srv, g_link, other));
    req_delete("keep.txt");
    ASSERT_EQ_INT((int)ERR_USER_NOT_AUTH, (int)call_as(other, OP_DELETE));
    ASSERT_EQ_INT(0, stat(path, &st));
    req_reset();
    put_pstr("AFPVersion 2.0");
    put_pstr("No User Authent");
    ASSERT_EQ_INT((int)ERR_OK, (int)call_as(other, OP_LOGIN));

    // Logged out: refused again.
    req_reset();
    ASSERT_EQ_INT((int)ERR_OK, (int)call_as(other, OP_LOGOUT));
    req_delete("keep.txt");
    ASSERT_EQ_INT((int)ERR_USER_NOT_AUTH, (int)call_as(other, OP_DELETE));
    ASSERT_EQ_INT(0, stat(path, &st));
    afp_session_closed(g_link, other);
    ASSERT_TRUE(afp_session_version(g_link, other) == NULL);
    fixture_down();
}

// FPGetSrvrInfo travels only on ASP GetStatus (afp.md §1.2); as a
// command it was the payload of a session-free second channel.
TEST(get_srvr_info_is_not_a_command) {
    fixture_up("srvrinfo");
    req_reset();
    ASSERT_EQ_INT((int)ERR_NOT_SUPPORTED, (int)call(OP_GET_SRVR_INFO));
    fixture_down();
}

// The service status block carries a volume icon and mask, whole, at the
// offset it names: System 7.0.1's client corrupts its heap without one.
TEST(the_status_block_has_a_volume_icon) {
    uint8_t *block = NULL;
    size_t len = 0;
    ASSERT_EQ_INT(0, atalk_build_status_block("Shared Folders", "Macintosh", &block, &len));
    size_t icon = (size_t)(block[6] << 8 | block[7]);
    ASSERT_TRUE(icon > 10 && icon + 256 == len);
    // It ends the block, after the user authentication methods
    size_t uams = (size_t)(block[4] << 8 | block[5]);
    ASSERT_EQ_INT((int)icon, (int)(uams + 2 + block[uams + 1]));
    // Nothing is drawn outside the mask
    bool drawn = false;
    for (size_t i = 0; i < 128; i++) {
        ASSERT_EQ_INT(0, block[icon + i] & ~block[icon + 128 + i]);
        drawn |= block[icon + i] != 0;
    }
    ASSERT_TRUE(drawn);
    free(block);
}

// A disabled server takes no new sessions (ASP answers ServerBusy).
TEST(a_disabled_server_takes_no_sessions) {
    char err[192];
    ASSERT_EQ_INT(0, atalk_afp_set_enabled(false, err, sizeof err));
    ASSERT_TRUE(!afp_session_opened(g_srv, g_link, 0x0044));
    ASSERT_EQ_INT(0, atalk_afp_set_enabled(true, err, sizeof err));
    ASSERT_TRUE(afp_session_opened(g_srv, g_link, 0x0044));
    afp_session_closed(g_link, 0x0044);
}

// --- names and paths at the wire ----------------------------------------------------

// A pathname with explicit PathType and bytes (NULs allowed).
static void put_raw_path(uint8_t type, const void *bytes, size_t len) {
    put8(type);
    put8((uint8_t)len);
    put_bytes(bytes, len);
}

// The long names FPEnumerate lists in the root, as Mac bytes.
// The root listing from index `start` on, as names.
static int enum_names_from(uint16_t start, char names[][96], int max) {
    uint16_t actual = 0;
    if (enumerate(start, 200, 8192, &actual) != ERR_OK)
        return 0;
    int pos = 6, n = 0;
    for (int i = 0; i < actual && n < max; i++) {
        int len = g_reply[pos];
        int params = pos + 2;
        int name = params + rd16(g_reply + params);
        int nl = g_reply[name];
        memcpy(names[n], g_reply + name + 1, (size_t)nl);
        names[n][nl] = '\0';
        n++;
        pos += len;
    }
    return n;
}
static int enum_root_names(char names[][96], int max) {
    return enum_names_from(1, names, max);
}

static bool listed(const char *mac_name) {
    char names[200][96];
    int n = enum_root_names(names, 200);
    for (int i = 0; i < n; i++)
        if (strcmp(names[i], mac_name) == 0)
            return true;
    return false;
}

static bool host_exists(const char *path) {
    struct stat st;
    return stat(path, &st) == 0;
}

// A new name is one element: it can hold '/', which is just a character in a
// Mac name (the host sees ':'), but it cannot be "..", ".", one of the
// server's own names, or two elements.  It went straight into a host path
// join, so "../../x" renamed, moved or copied a file out of the share -- and
// a directory moved that way got a CNID whose path was outside, so later calls
// by that CNID worked outside too.
TEST(new_names_cannot_leave_the_share) {
    fixture_up("leaf");
    char outside[300];
    snprintf(outside, sizeof outside, "%s-outside", g_root);
    rm_rf(outside);
    ASSERT_EQ_INT(0, mkdir(outside, 0755));
    const char *leaf = strrchr(outside, '/') + 1;
    char escape[160];
    snprintf(escape, sizeof escape, "../%s/escaped", leaf); // the Mac name "../<outside>/escaped"

    write_file("a.txt", "A");
    req_reset();
    put8(0);
    put16(g_vol_id);
    put32(CNID_ROOT);
    put_path("a.txt");
    put8(2);
    put_pstr(escape);
    ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_RENAME)); // a legal Mac name...
    char p[600];
    snprintf(p, sizeof p, "%s/escaped", outside);
    ASSERT_TRUE(!host_exists(p)); // ...that stays in the share
    snprintf(p, sizeof p, "%s/..:%s:escaped", g_root, leaf);
    ASSERT_TRUE(host_exists(p));

    write_file("b.txt", "B");
    const char *bad[] = {"..", ".", "._b", ".gs-afp"};
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        req_reset();
        put8(0);
        put16(g_vol_id);
        put32(CNID_ROOT);
        put_path("b.txt");
        put8(2);
        put_pstr(bad[i]);
        ASSERT_EQ_INT((int)ERR_PARAM, (int)call(OP_RENAME));
    }
    req_reset();
    put8(0);
    put16(g_vol_id);
    put32(CNID_ROOT);
    put_path("b.txt");
    put_raw_path(2, "x\0y", 3); // two elements
    ASSERT_EQ_INT((int)ERR_PARAM, (int)call(OP_RENAME));

    // FPMoveAndRename of a directory, then a file created under its CNID.
    uint32_t dd = 0;
    ASSERT_EQ_INT((int)ERR_OK, (int)create_dir("dd", &dd));
    char dd_escape[160];
    snprintf(dd_escape, sizeof dd_escape, "../%s/dd", leaf);
    req_reset();
    put8(0);
    put16(g_vol_id);
    put32(CNID_ROOT);
    put32(CNID_ROOT);
    put_path("dd");
    put_path("");
    put8(2);
    put_pstr(dd_escape);
    ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_MOVE_AND_RENAME));
    req_reset();
    put8(0);
    put16(g_vol_id);
    put32(dd);
    put_path("planted");
    ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_CREATE_FILE));
    snprintf(p, sizeof p, "%s/dd/planted", outside);
    ASSERT_TRUE(!host_exists(p));

    // FPCopyFile creates its destination: the arbitrary-path write.
    write_file("c.txt", "C");
    char cp_escape[160];
    snprintf(cp_escape, sizeof cp_escape, "../%s/copied", leaf);
    req_reset();
    put8(0);
    put16(g_vol_id);
    put32(CNID_ROOT);
    put16(g_vol_id);
    put32(CNID_ROOT);
    put_path("c.txt");
    put_path("");
    put8(2);
    put_pstr(cp_escape);
    ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_COPY_FILE));
    snprintf(p, sizeof p, "%s/copied", outside);
    ASSERT_TRUE(!host_exists(p));
    snprintf(p, sizeof p, "%s/._copied", outside);
    ASSERT_TRUE(!host_exists(p));

    rm_rf(outside);
    fixture_down();
}

// AFP pathnames separate elements with NULs (Inside AppleTalk 13-10): a NUL
// before the first name is ignored and each extra NUL climbs a level.  The
// server truncated a pathname at its first NUL -- "sub\0f.txt" answered for
// "sub" -- and split on ':', '/' and '\' instead.
TEST(pathnames_separate_elements_with_nuls) {
    fixture_up("nulpath");
    uint32_t sub = 0;
    ASSERT_EQ_INT((int)ERR_OK, (int)create_dir("sub", &sub));
    write_file("sub/f.txt", "F");
    write_file("x.txt", "X");
    ASSERT_EQ_INT((int)ERR_OK, (int)get_fd_parms("sub:f.txt", 0x0100, 0x0100));
    ASSERT_EQ_INT(0, g_reply[4] & 0x80); // the file, not "sub"
    ASSERT_EQ_INT((int)ERR_OK, (int)get_fd_parms(":sub:f.txt", 0x0100, 0x0100)); // leading NUL ignored
    ASSERT_EQ_INT(0, g_reply[4] & 0x80);
    ASSERT_EQ_INT((int)ERR_OK, (int)get_fd_parms("sub::x.txt", 0x0100, 0x0100)); // up one, to the root
    ASSERT_EQ_INT(0, g_reply[4] & 0x80);
    ASSERT_EQ_INT((int)ERR_PARAM, (int)get_fd_parms("::x.txt", 0x0100, 0x0100)); // above the root
    fixture_down();
}

// The path type is 1 or 2 in AFP 2.x, and a Pascal length that runs past the
// request is a bad parameter.  Every type was accepted, and a length
// past the request was clamped: an FPDelete that claimed 10 bytes but carried
// "abc" deleted "abc".
TEST(path_type_and_length_are_checked) {
    fixture_up("ptype");
    write_file("abc", "x");
    const uint8_t types[] = {0, 3, 0x55};
    for (size_t i = 0; i < sizeof types; i++) {
        req_reset();
        put8(0);
        put16(g_vol_id);
        put32(CNID_ROOT);
        put16(0x0100);
        put16(0x0100);
        put_raw_path(types[i], "abc", 3);
        ASSERT_EQ_INT((int)ERR_PARAM, (int)call(OP_GET_FD_PARMS));
    }
    req_reset();
    put8(0);
    put16(g_vol_id);
    put32(CNID_ROOT);
    put8(2);
    put8(10); // claims ten bytes...
    put_bytes("abc", 3); // ...carries three
    ASSERT_EQ_INT((int)ERR_PARAM, (int)call(OP_DELETE));
    char p[512];
    host_path("abc", p, sizeof p);
    ASSERT_TRUE(host_exists(p));
    fixture_down();
}

// Names are MacRoman on the wire and UTF-8 on the host, with a Mac '/' as a
// host ':' -- the convention fs_hfs.c uses.  As raw bytes, "Résumé" would be
// an invalid UTF-8 host name, "café.txt" would reach the Mac as mojibake,
// and "a/b" would be split into a path.
TEST(names_are_macroman_on_the_wire_and_utf8_on_the_host) {
    fixture_up("names");
    char p[512];
    // Mac -> host
    req_reset();
    put8(0);
    put16(g_vol_id);
    put32(CNID_ROOT);
    put_raw_path(2, "R\x8Esum\x8E", 6);
    ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_CREATE_FILE));
    host_path("R\xC3\xA9sum\xC3\xA9", p, sizeof p);
    ASSERT_TRUE(host_exists(p));
    ASSERT_EQ_INT((int)ERR_OK, (int)create_file("a/b"));
    host_path("a:b", p, sizeof p);
    ASSERT_TRUE(host_exists(p));
    ASSERT_EQ_INT((int)ERR_OK, (int)get_fd_parms("a/b", 0x0100, 0x0100)); // and it can be found again

    // host -> Mac
    write_file("caf\xC3\xA9.txt", "x"); // UTF-8, composed
    write_file("nfd"
               "e\xCC\x81",
               "x"); // e + COMBINING ACUTE, as macOS writes
    // Raw MacRoman, as the old server wrote it.  Only a native host can hold
    // such a name: emscripten's filesystems keep names as Unicode strings, so
    // in the browser the byte became U+FFFD when it was written -- which is
    // how, there, two Mac names differing in one accented letter came to share
    // one host file.
    write_file("legacy\x8E", "x");
    write_file("\xE6\x97\xA5\xE6\x9C\xAC", "x"); // no MacRoman for it
    ASSERT_TRUE(listed("caf\x8E.txt"));
    ASSERT_TRUE(listed("nfd\x8E"));
#ifndef __EMSCRIPTEN__
    ASSERT_TRUE(listed("legacy\x8E"));
#endif
    ASSERT_TRUE(listed("a/b"));
    ASSERT_TRUE(listed("R\x8Esum\x8E"));
    char names[200][96];
#ifndef __EMSCRIPTEN__
    ASSERT_EQ_INT(5, enum_root_names(names, 200)); // the unrepresentable one is not listed
#else
    ASSERT_EQ_INT(4, enum_root_names(names, 200)); // ...nor the mangled legacy one
#endif
    fixture_down();
}

// A share-relative path becomes a host path in one place, afp_host_join, and
// only when every element is a real name: a catalog entry named ".."
// -- the catalog takes any name, and replays one from its log -- names no
// host path, so the sweep drops it instead of keeping the share's parent.
TEST(host_paths_are_joined_from_real_names_only) {
    fixture_up("hostjoin");
    char out[64];
    ASSERT_TRUE(afp_host_join("/s", "", out, sizeof out) && strcmp(out, "/s") == 0);
    ASSERT_TRUE(afp_host_join("/s/", "a/b", out, sizeof out) && strcmp(out, "/s/a/b") == 0);
    ASSERT_TRUE(afp_host_join("/", "a", out, sizeof out) && strcmp(out, "/a") == 0);
    ASSERT_TRUE(afp_host_join("/s", "._a", out, sizeof out)); // the server's own names are names
    const char *bad[] = {"..", ".", "a/..", "../a", "a/./b", "/a", "a/", "a//b"};
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++)
        ASSERT_TRUE(!afp_host_join("/s", bad[i], out, sizeof out));
    ASSERT_TRUE(
        !afp_host_join("/s", "abcdefghijklmnopqrstuvwxyz0123456789abcdefghijklmnopqrstuvwxyz", out, sizeof out));

    afp_catalog_t *cat = afp_catalog_open(g_root);
    ASSERT_TRUE(cat != NULL);
    const afp_cat_entry_t *up = afp_catalog_add(cat, AFP_CNID_ROOT, "..", true);
    ASSERT_TRUE(up != NULL);
    uint32_t up_id = up->cnid;
    ASSERT_EQ_INT(1, (int)afp_catalog_sweep(cat));
    ASSERT_TRUE(afp_catalog_find(cat, up_id) == NULL);
    afp_catalog_close(cat);
    fixture_down();
}

// --- handles have owners ---------------------------------------------------------

// Open and log in a second session; with `open_vol`, open the volume too.
static void second_session_up(uint16_t session, bool open_vol) {
    ASSERT_TRUE(afp_session_opened(g_srv, g_link, session));
    req_reset();
    put_pstr("AFPVersion 2.1");
    put_pstr("No User Authent");
    ASSERT_EQ_INT((int)ERR_OK, (int)call_as(session, OP_LOGIN));
    if (open_vol)
        open_vol_as(session);
}

// A fork refnum is the opening session's handle.  Any session could read,
// write, truncate, lock or close any other session's fork by its refnum.
TEST(forks_belong_to_the_session_that_opened_them) {
    fixture_up("forkowner");
    write_file("held.txt", "HELD");
    uint16_t ref = 0;
    ASSERT_EQ_INT((int)ERR_OK, (int)open_fork("held.txt", false, 0x0003, &ref));
    uint16_t other = 0x0044;
    second_session_up(other, true);

    const uint8_t ops[] = {OP_READ,       OP_WRITE,      OP_GET_FORK_PARMS, OP_SET_FORK_PARMS,
                           OP_FLUSH_FORK, OP_CLOSE_FORK, OP_BYTE_RANGE_LOCK};
    for (size_t i = 0; i < sizeof ops; i++) {
        req_reset();
        put8(0);
        put16(ref);
        if (ops[i] == OP_READ || ops[i] == OP_BYTE_RANGE_LOCK) {
            put32(0);
            put32(4);
            put8(0);
            put8(0);
        } else if (ops[i] == OP_WRITE) {
            put32(0);
            put32(3);
            put_bytes("XYZ", 3);
        } else if (ops[i] == OP_GET_FORK_PARMS) {
            put16(0x0200);
        } else if (ops[i] == OP_SET_FORK_PARMS) {
            put16(0x0200);
            put32(0);
        }
        ASSERT_EQ_INT((int)ERR_PARAM, (int)call_as(other, ops[i]));
    }

    // The owner's fork is untouched: open, unlocked, and still "HELD".
    req_reset();
    put8(0);
    put16(ref);
    put32(0);
    put32(4);
    put8(0);
    put8(0);
    ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_READ));
    ASSERT_EQ_INT(4, g_reply_len);
    ASSERT_EQ_INT(0, memcmp(g_reply, "HELD", 4));
    req_reset();
    put8(0);
    put16(ref);
    put32(0);
    put32(4);
    ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_BYTE_RANGE_LOCK));
    ASSERT_EQ_INT((int)ERR_OK, (int)close_fork(ref));
    afp_session_closed(g_link, other);
    fixture_down();
}

// A volume ID is served to the sessions that opened the volume.  Any logged-in
// session could delete by a volume ID it never opened, and close another
// session's volume.
TEST(volume_ids_belong_to_the_sessions_that_opened_them) {
    fixture_up("volowner");
    write_file("keep.txt", "K");
    uint16_t other = 0x0045;
    second_session_up(other, false);

    req_reset();
    put8(0);
    put16(g_vol_id);
    put16(0x0020);
    ASSERT_EQ_INT((int)ERR_PARAM, (int)call_as(other, OP_GET_VOL_PARMS));
    req_delete("keep.txt");
    ASSERT_EQ_INT((int)ERR_PARAM, (int)call_as(other, OP_DELETE));
    char path[512];
    host_path("keep.txt", path, sizeof path);
    struct stat st;
    ASSERT_EQ_INT(0, stat(path, &st));
    req_reset();
    put8(0);
    put16(g_vol_id);
    ASSERT_EQ_INT((int)ERR_PARAM, (int)call_as(other, OP_CLOSE_VOL));
    ASSERT_EQ_INT(1, (int)atalk_afp_volume_sessions_using(atalk_afp_volume_find("TestVol")));

    // Opened, it is the other session's too; closed, it is gone for it alone.
    open_vol_as(other);
    ASSERT_EQ_INT(2, (int)atalk_afp_volume_sessions_using(atalk_afp_volume_find("TestVol")));
    req_reset();
    put8(0);
    put16(g_vol_id);
    ASSERT_EQ_INT((int)ERR_OK, (int)call_as(other, OP_CLOSE_VOL));
    ASSERT_EQ_INT((int)ERR_OK, (int)get_fd_parms("keep.txt", 0x0100, 0x0100));
    afp_session_closed(g_link, other);
    fixture_down();
}

// FPGetIconInfo for a creator with no icons: ItemNotFound on an open
// desktop database, ParamErr on a refnum the session does not hold.
static uint32_t icon_info_as(uint16_t session, uint16_t dt) {
    req_reset();
    put8(0);
    put16(dt);
    put32(0x4E4F4E45u);
    put16(1);
    return call_as(session, OP_GET_ICON_INFO);
}

// A DTRefNum is held per session.  It was one global value per volume: one
// session's FPCloseDT closed every session's, and a session that never
// opened the desktop database could use it.
TEST(desktop_refnums_belong_to_their_session) {
    fixture_up("dtowner");
    uint16_t dt = open_dt();
    ASSERT_TRUE(dt != 0);
    uint16_t other = 0x0046, third = 0x0047;
    second_session_up(other, true);
    second_session_up(third, true);

    req_reset();
    put8(0);
    put16(g_vol_id);
    ASSERT_EQ_INT((int)ERR_OK, (int)call_as(other, OP_OPEN_DT));
    ASSERT_EQ_INT(dt, rd16(g_reply)); // the volume's refnum
    req_reset();
    put8(0);
    put16(dt);
    ASSERT_EQ_INT((int)ERR_OK, (int)call_as(other, OP_CLOSE_DT));

    ASSERT_EQ_INT((int)ERR_ITEM_NOT_FOUND, (int)icon_info_as(SESSION, dt)); // still open here
    ASSERT_EQ_INT((int)ERR_PARAM, (int)icon_info_as(other, dt)); // closed there
    ASSERT_EQ_INT((int)ERR_PARAM, (int)icon_info_as(third, dt)); // never opened
    afp_session_closed(g_link, other);
    afp_session_closed(g_link, third);
    fixture_down();
}

// --- one writer for the parameter replies -------------------------------------

static uint32_t write_fork(uint16_t ref, const void *data, uint32_t n) {
    req_reset();
    put8(0);
    put16(ref);
    put32(0);
    put32(n);
    put_bytes(data, n);
    return call(OP_WRITE);
}

// An open fork's length is live in every reply that carries it.  Only
// FPGetForkParms reported it, and only for the fork it was asked about;
// FPGetFileDirParms, FPEnumerate and a second FPOpenFork read the host file
// and the sidecar, which catch up only on flush -- so they said 0.
TEST(open_forks_report_their_live_length_in_every_reply) {
    fixture_up("livelen");
    write_file("live.txt", "");
    uint16_t data_ref = 0, rsrc_ref = 0;
    ASSERT_EQ_INT((int)ERR_OK, (int)open_fork("live.txt", false, 0x0003, &data_ref));
    ASSERT_EQ_INT((int)ERR_OK, (int)open_fork("live.txt", true, 0x0003, &rsrc_ref));
    uint8_t bytes[100];
    memset(bytes, 0xA5, sizeof bytes);
    ASSERT_EQ_INT((int)ERR_OK, (int)write_fork(data_ref, bytes, 37));
    ASSERT_EQ_INT((int)ERR_OK, (int)write_fork(rsrc_ref, bytes, 100));
    const uint16_t lengths = (1u << 9) | (1u << 10); // DataForkLen, RsrcForkLen

    ASSERT_EQ_INT((int)ERR_OK, (int)get_fd_parms("live.txt", lengths, 0));
    ASSERT_EQ_INT(37, (int)rd32(g_reply + 6));
    ASSERT_EQ_INT(100, (int)rd32(g_reply + 10));

    req_reset();
    put8(0);
    put16(g_vol_id);
    put32(CNID_ROOT);
    put16(lengths);
    put16(0); // no directories
    put16(10);
    put16(1);
    put16(4096);
    put_path("");
    ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_ENUMERATE));
    ASSERT_EQ_INT(1, (int)rd16(g_reply + 4));
    ASSERT_EQ_INT(37, (int)rd32(g_reply + 8));
    ASSERT_EQ_INT(100, (int)rd32(g_reply + 12));

    req_reset();
    put8(0);
    put16(g_vol_id);
    put32(CNID_ROOT);
    put16(lengths);
    put16(0x0001); // read, deny nothing
    put_path("live.txt");
    ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_OPEN_FORK));
    uint16_t second = rd16(g_reply + 2);
    ASSERT_EQ_INT(37, (int)rd32(g_reply + 4));
    ASSERT_EQ_INT(100, (int)rd32(g_reply + 8));

    req_reset();
    put8(0);
    put16(data_ref);
    put16(lengths);
    ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_GET_FORK_PARMS));
    ASSERT_EQ_INT(37, (int)rd32(g_reply + 2));
    ASSERT_EQ_INT(100, (int)rd32(g_reply + 6)); // the other fork's, too

    close_fork(second);
    close_fork(rsrc_ref);
    close_fork(data_ref);
    ASSERT_EQ_INT((int)ERR_OK, (int)get_fd_parms("live.txt", lengths, 0)); // flushed on close
    ASSERT_EQ_INT(37, (int)rd32(g_reply + 6));
    ASSERT_EQ_INT(100, (int)rd32(g_reply + 10));
    fixture_down();
}

// A command refused for want of reply room does nothing.  FPOpenFork checked
// the room after opening the fork, and left it open; FPLogin after logging
// the session in.  The dispatcher now refuses a buffer below one ATP packet
// before any handler runs.
TEST(a_command_refused_for_reply_room_has_no_effect) {
    fixture_up("replyroom");
    write_file("f.txt", "F");
    req_reset();
    put8(0);
    put16(g_vol_id);
    put32(CNID_ROOT);
    put16(0);
    put16(0x0001);
    put_path("f.txt");
    int len = 0;
    ASSERT_EQ_INT((int)ERR_PARAM, (int)afp_handle_command(g_srv, g_link, NULL, SESSION, OP_OPEN_FORK, g_req, g_req_len,
                                                          g_reply, 2, &len));
    ASSERT_EQ_INT(0, (int)afp_fork_count_total());

    uint16_t other = 0x0048;
    ASSERT_TRUE(afp_session_opened(g_srv, g_link, other));
    req_reset();
    put_pstr("AFPVersion 2.1");
    put_pstr("No User Authent");
    ASSERT_EQ_INT((int)ERR_PARAM,
                  (int)afp_handle_command(g_srv, g_link, NULL, other, OP_LOGIN, g_req, g_req_len, g_reply, 1, &len));
    ASSERT_EQ_INT(0, (int)strlen(afp_session_version(g_link, other))); // not logged in
    afp_session_closed(g_link, other);
    fixture_down();
}

// An icon whose bitmap is shorter than its BitmapSize is refused, as a short
// FPWrite is.  It was stored cut to what arrived.
TEST(a_short_icon_bitmap_is_refused) {
    fixture_up("shorticon");
    uint16_t dt = open_dt();
    uint8_t bitmap[100];
    memset(bitmap, 0x3C, sizeof bitmap);
    req_reset();
    put8(0);
    put16(dt);
    put32(0x53484F52u); // 'SHOR'
    put32(0x4150504Cu);
    put8(1);
    put8(0);
    put32(0);
    put16(256); // claims 256 bytes
    put_bytes(bitmap, sizeof bitmap);
    ASSERT_EQ_INT((int)ERR_PARAM, (int)call(OP_ADD_ICON));
    req_reset();
    put8(0);
    put16(dt);
    put32(0x53484F52u);
    put16(1);
    ASSERT_EQ_INT((int)ERR_ITEM_NOT_FOUND, (int)call(OP_GET_ICON_INFO));
    fixture_down();
}

// --- every icon keeps its own bytes ----------------------------------------------

static void icon_fill(uint8_t *bits, size_t n, int i) {
    for (size_t k = 0; k < n; k++)
        bits[k] = (uint8_t)(i * 31 + k);
}

// Seventeen icons, each read back.  The table starts with room for 16; the
// 17th moved it, and every earlier icon's bitmap pointer went on pointing at
// the freed block (ASan: heap-use-after-free in the afp_asan build).
TEST(every_icon_reads_back_its_own_bitmap) {
    fixture_up("icons17");
    uint16_t dt = open_dt();
    uint8_t bits[256];
    for (int i = 0; i < 17; i++) {
        icon_fill(bits, sizeof bits, i);
        req_reset();
        put8(0);
        put16(dt);
        put32(0x49434F00u + (uint32_t)i); // one creator per icon
        put32(0x4150504Cu);
        put8(1);
        put8(0);
        put32((uint32_t)i);
        put16((uint16_t)sizeof bits);
        put_bytes(bits, sizeof bits);
        ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_ADD_ICON));
    }
    for (int i = 0; i < 17; i++) {
        icon_fill(bits, sizeof bits, i);
        req_reset();
        put8(0);
        put16(dt);
        put32(0x49434F00u + (uint32_t)i);
        put32(0x4150504Cu);
        put8(1);
        put8(0); // pad
        put16((uint16_t)sizeof bits);
        ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_GET_ICON));
        ASSERT_EQ_INT((int)sizeof bits, g_reply_len);
        ASSERT_EQ_INT(0, memcmp(g_reply, bits, sizeof bits));
    }
    fixture_down();
}

// The same through a reopen: replaying seventeen records grows the table
// with no guest action at all.
TEST(a_reopened_store_keeps_every_icon_bitmap) {
    fixture_up("icons17reopen");
    afp_desktop_t *dt = afp_desktop_open(g_root);
    ASSERT_TRUE(dt != NULL);
    uint8_t bits[64];
    for (int i = 0; i < 17; i++) {
        icon_fill(bits, sizeof bits, i);
        ASSERT_EQ_INT(0, afp_desktop_put_icon(dt, (uint32_t)i, 2, 1, 0, bits, sizeof bits));
    }
    afp_desktop_close(dt);
    dt = afp_desktop_open(g_root);
    ASSERT_TRUE(dt != NULL);
    for (int i = 0; i < 17; i++) {
        icon_fill(bits, sizeof bits, i);
        const afp_icon_t *icon = afp_desktop_get_icon(dt, (uint32_t)i, 2, 1);
        ASSERT_TRUE(icon != NULL);
        ASSERT_EQ_INT(0, memcmp(icon->bitmap, bits, sizeof bits));
        icon = afp_desktop_icon_at(dt, (uint32_t)i, 1);
        ASSERT_TRUE(icon != NULL);
        ASSERT_EQ_INT(0, memcmp(icon->bitmap, bits, sizeof bits));
    }
    afp_desktop_close(dt);
    fixture_down();
}

// --- a listing lives no longer than its volume ----------------------------------

// A host file beside the share, outside AFP (no mutation is counted).
static void write_host_file(const char *dir, const char *name) {
    char path[512];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    FILE *f = fopen(path, "wb");
    ASSERT_TRUE(f != NULL);
    fclose(f);
}

// A withdrawn volume's FPEnumerate snapshots go with it.  They stayed until
// the session closed, and a volume later given the same ID -- by a wrap of
// the ID counter (the suite builds with AFP_VOL_ID_MAX = 16) -- was listed
// with the removed share's names.
TEST(a_withdrawn_volume_takes_its_listings_with_it) {
    fixture_up("f09");
    write_file("SecretA1", "");
    write_file("SecretA2", "");
    write_file("SecretA3", "");
    uint16_t actual = 0;
    ASSERT_EQ_INT((int)ERR_OK, (int)enumerate(1, 1, 8192, &actual)); // page 1 takes the snapshot
    char err[192];
    ASSERT_EQ_INT(0, atalk_afp_volume_remove("TestVol", err, sizeof err));

    char other[300];
    snprintf(other, sizeof other, "%s-other", g_root);
    rm_rf(other);
    ASSERT_EQ_INT(0, mkdir(other, 0755));
    write_host_file(other, "B1");
    write_host_file(other, "B2");
    write_host_file(other, "B3");
    // Add the other share until the ID counter comes round to the withdrawn
    // volume's ID.
    int slot = -1;
    for (int i = 0; i < 32; i++) {
        slot = atalk_afp_volume_add("Other", other, err, sizeof err);
        ASSERT_TRUE(slot >= 0);
        if (atalk_afp_volume_vol_id(slot) == (unsigned)g_vol_id)
            break;
        ASSERT_EQ_INT(0, atalk_afp_volume_remove("Other", err, sizeof err));
        slot = -1;
    }
    ASSERT_TRUE(slot >= 0);
    ASSERT_EQ_INT(g_vol_id, open_named_vol_as(SESSION, "Other"));

    char names[8][96];
    ASSERT_EQ_INT(2, enum_names_from(2, names, 8));
    ASSERT_EQ_INT(0, strcmp(names[0], "B2"));
    ASSERT_EQ_INT(0, strcmp(names[1], "B3"));
    ASSERT_EQ_INT(0, atalk_afp_volume_remove("Other", err, sizeof err));
    rm_rf(other);
    fixture_down();
}

// FPCloseVol drops the session's snapshots on that volume only.  It dropped
// them on every volume, so a listing in progress elsewhere lost its
// snapshot and its next page came from a fresh listing.
TEST(closing_a_volume_keeps_the_sessions_listings_on_others) {
    fixture_up("closevol");
    write_file("a", "");
    write_file("b", "");
    write_file("c", "");
    char second[300];
    snprintf(second, sizeof second, "%s-second", g_root);
    rm_rf(second);
    ASSERT_EQ_INT(0, mkdir(second, 0755));
    char err[192];
    ASSERT_TRUE(atalk_afp_volume_add("Second", second, err, sizeof err) >= 0);
    uint16_t second_id = open_named_vol_as(SESSION, "Second");

    uint16_t actual = 0;
    ASSERT_EQ_INT((int)ERR_OK, (int)enumerate(1, 1, 8192, &actual)); // "a", and the snapshot
    write_file("aa", ""); // from the host: the snapshot stays valid
    req_reset();
    put8(0);
    put16(second_id);
    ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_CLOSE_VOL));

    char names[8][96];
    ASSERT_EQ_INT(2, enum_names_from(2, names, 8)); // "b", "c" -- not "aa", "b", "c"
    ASSERT_EQ_INT(0, strcmp(names[0], "b"));
    ASSERT_EQ_INT(0, atalk_afp_volume_remove("Second", err, sizeof err));
    rm_rf(second);
    fixture_down();
}

// FPGetUserInfo with both bitmap bits writes 10 bytes; it checked for 6.
// The dispatcher's floor refuses a short buffer before
// the handler runs, and the bytes past it are untouched.
TEST(get_user_info_never_writes_past_the_reply_buffer) {
    fixture_up("userinfo");
    uint8_t buf[16];
    memset(buf, 0xEE, sizeof buf);
    req_reset();
    put8(0x01); // ThisUser
    put32(0);
    put16(0x0003); // User ID and Primary Group ID: 2 + 4 + 4 bytes
    int len = 0;
    ASSERT_EQ_INT((int)ERR_PARAM, (int)afp_handle_command(g_srv, g_link, NULL, SESSION, OP_GET_USER_INFO, g_req,
                                                          g_req_len, buf, 6, &len));
    for (int i = 6; i < (int)sizeof buf; i++)
        ASSERT_EQ_INT(0xEE, buf[i]);
    ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_GET_USER_INFO)); // a real buffer
    ASSERT_EQ_INT(10, g_reply_len);
    fixture_down();
}

// --- no fork past the volume ceiling ---------------------------------------------

static uint32_t set_fork_length(uint16_t ref, uint16_t bitmap, uint32_t length) {
    req_reset();
    put8(0);
    put16(ref);
    put16(bitmap);
    put32(length);
    return call(OP_SET_FORK_PARMS);
}

static uint32_t write_fork_at(uint16_t ref, uint32_t offset, const void *data, uint32_t n) {
    req_reset();
    put8(0);
    put16(ref);
    put32(offset);
    put32(n);
    put_bytes(data, n);
    return call(OP_WRITE);
}

// A fork length, or a write ending, past the 2 GB - 1 KB ceiling every
// reported size is clamped to is DiskFull.  Both went to the host as asked:
// FPSetForkParms(0xFFFFFFFF) made a 4 GB sparse file, and 4 bytes written at
// 0xFFFFFFFE succeeded with LastWritten wrapped to 2.
TEST(a_fork_never_grows_past_the_volume_ceiling) {
    fixture_up("ceiling");
    write_file("big", "");
    uint16_t data_ref = 0, rsrc_ref = 0;
    ASSERT_EQ_INT((int)ERR_OK, (int)open_fork("big", false, 0x0003, &data_ref));
    ASSERT_EQ_INT((int)ERR_OK, (int)open_fork("big", true, 0x0003, &rsrc_ref));

    ASSERT_EQ_INT((int)ERR_DISK_FULL, (int)set_fork_length(data_ref, 0x0200, 0xFFFFFFFFu));
    ASSERT_EQ_INT((int)ERR_DISK_FULL, (int)set_fork_length(data_ref, 0x0200, 0x7FFFFC01u));
    ASSERT_EQ_INT((int)ERR_DISK_FULL, (int)set_fork_length(rsrc_ref, 0x0400, 0x80000000u));
    ASSERT_EQ_INT((int)ERR_DISK_FULL, (int)write_fork_at(data_ref, 0xFFFFFFFEu, "WRAP", 4));
    ASSERT_EQ_INT((int)ERR_DISK_FULL, (int)write_fork_at(data_ref, 0x7FFFFBFFu, "XY", 2)); // one past
    ASSERT_EQ_INT((int)ERR_DISK_FULL, (int)write_fork_at(rsrc_ref, 0x7FFFFFF0u, "R", 1));

    char path[512];
    host_path("big", path, sizeof path);
    struct stat st;
    ASSERT_EQ_INT(0, stat(path, &st));
    ASSERT_EQ_INT(0, (int)st.st_size); // nothing reached the host

    ASSERT_EQ_INT((int)ERR_OK, (int)set_fork_length(data_ref, 0x0200, 10));
    ASSERT_EQ_INT((int)ERR_OK, (int)write_fork_at(rsrc_ref, 0, "RSRC", 4));
    close_fork(rsrc_ref);
    close_fork(data_ref);
    ASSERT_EQ_INT(0, stat(path, &st));
    ASSERT_EQ_INT(10, (int)st.st_size);
    ASSERT_EQ_INT((int)ERR_OK, (int)get_fd_parms("big", 1u << 10, 0));
    ASSERT_EQ_INT(4, (int)rd32(g_reply + 6)); // the resource fork, as written
    fixture_down();
}

// --- the icon store is bounded ----------------------------------------------------

static uint32_t add_icon(uint16_t dt, uint32_t creator, uint8_t fill) {
    uint8_t bits[32];
    memset(bits, fill, sizeof bits);
    req_reset();
    put8(0);
    put16(dt);
    put32(creator);
    put32(0x4150504Cu);
    put8(1);
    put8(0);
    put32(0);
    put16((uint16_t)sizeof bits);
    put_bytes(bits, sizeof bits);
    return call(OP_ADD_ICON);
}

// A desktop database holds AFP_MAX_ICONS icons; a new key past it is MiscErr.
// There was no bound: a guest looping FPAddIcon with fresh creators grew the
// table and the log until the host ran out.  Replacing an icon still works.
TEST(the_icon_store_is_bounded) {
    fixture_up("iconcap");
    uint16_t dt = open_dt();
    for (uint32_t i = 0; i < AFP_MAX_ICONS; i++)
        ASSERT_EQ_INT((int)ERR_OK, (int)add_icon(dt, 0x10000000u + i, 1));
    ASSERT_EQ_INT((int)ERR_MISC, (int)add_icon(dt, 0x20000000u, 1));
    ASSERT_EQ_INT((int)ERR_OK, (int)add_icon(dt, 0x10000000u, 2)); // a replacement, not a new key
    fixture_down();
}

// --- listings are evicted oldest first, and never cut short -----------------------

// FPEnumerate `session` over the directory `dir` from `start`, `count` at a
// time; the names land in `names`.  Returns the result code.
static uint32_t enum_dir_as(uint16_t session, const char *dir, uint16_t start, uint16_t count, char names[][96],
                            int *n) {
    req_reset();
    put8(0);
    put16(g_vol_id);
    put32(CNID_ROOT);
    put16(0x0040); // long name
    put16(0x0040);
    put16(count);
    put16(start);
    put16(8192);
    put_path(dir);
    uint32_t rc = call_as(session, OP_ENUMERATE);
    *n = 0;
    if (rc != ERR_OK)
        return rc;
    int pos = 6;
    for (int i = 0; i < rd16(g_reply + 4); i++) {
        int params = pos + 2;
        int name = params + rd16(g_reply + params);
        memcpy(names[i], g_reply + name + 1, g_reply[name]);
        names[i][g_reply[name]] = '\0';
        pos += g_reply[pos];
        (*n)++;
    }
    return rc;
}

// One session fills every snapshot slot with a page from each of eight
// directories; a second starts two listings.  Slot 0 was evicted whoever held
// it, so the second session's own first listing went at once, and its next
// page, served from a fresh listing after a host insert, repeated an entry.
TEST(a_listing_in_progress_is_not_evicted_first) {
    fixture_up("f23");
    char dir[16], file[32];
    for (int d = 0; d < 10; d++) {
        snprintf(dir, sizeof dir, "D%d", d);
        char path[512];
        host_path(dir, path, sizeof path);
        ASSERT_EQ_INT(0, mkdir(path, 0755));
        for (int i = 0; i < 10; i++) {
            snprintf(file, sizeof file, "D%d/f%02d", d, i);
            write_file(file, "x");
        }
    }
    uint16_t other = 0x0049;
    second_session_up(other, true);
    char names[16][96];
    int n = 0;
    for (int d = 0; d < 8; d++) {
        snprintf(dir, sizeof dir, "D%d", d);
        ASSERT_EQ_INT((int)ERR_OK, (int)enum_dir_as(SESSION, dir, 1, 3, names, &n));
    }
    ASSERT_EQ_INT((int)ERR_OK, (int)enum_dir_as(other, "D8", 1, 3, names, &n)); // f00 f01 f02
    ASSERT_EQ_INT((int)ERR_OK, (int)enum_dir_as(other, "D9", 1, 3, names, &n));
    write_file("D8/a-inserted", "x"); // from the host: sorts first
    ASSERT_EQ_INT((int)ERR_OK, (int)enum_dir_as(other, "D8", 4, 3, names, &n));
    ASSERT_EQ_INT(3, n);
    ASSERT_EQ_INT(0, strcmp(names[0], "f03")); // not f02 again
    ASSERT_EQ_INT(0, strcmp(names[2], "f05"));
    afp_session_closed(g_link, other);
    fixture_down();
}

// --- FPGetIcon's Length is after a pad --------------------------------------------

// FPGetIcon returns at most Length bytes.  Length was read one byte early,
// from the pad: asking for 16 bytes of a 256-byte icon got all 256.
TEST(get_icon_returns_at_most_the_length_asked) {
    fixture_up("iconlen");
    uint16_t dt = open_dt();
    ASSERT_EQ_INT((int)ERR_OK, (int)add_icon(dt, 0x4C454E47u, 0x77)); // 'LENG', 32 bytes
    req_reset();
    put8(0);
    put16(dt);
    put32(0x4C454E47u);
    put32(0x4150504Cu);
    put8(1);
    put8(0); // pad
    put16(16);
    ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_GET_ICON));
    ASSERT_EQ_INT(16, g_reply_len);
    ASSERT_EQ_INT(0x77, g_reply[15]);
    fixture_down();
}

// --- small AFP corrections -----------------------------------------------------------

static uint32_t add_comment(uint16_t dt, const char *path, const char *comment) {
    req_reset();
    put8(0);
    put16(dt);
    put32(CNID_ROOT);
    put_path(path);
    put_even_pad();
    put_pstr(comment);
    return call(OP_ADD_COMMENT);
}

static uint32_t get_comment(uint16_t dt, const char *path) {
    req_reset();
    put8(0);
    put16(dt);
    put32(CNID_ROOT);
    put_path(path);
    return call(OP_GET_COMMENT);
}

// A comment follows its pathname on an even offset, after a pad when needed.
// The pad was read as the comment's length: an odd-length name lost its
// comment.  An even-length name, with no pad, must keep working.
TEST(comments_follow_the_pad_the_pathname_needs) {
    fixture_up("commentpad");
    ASSERT_EQ_INT((int)ERR_OK, (int)create_file("Odd"));
    ASSERT_EQ_INT((int)ERR_OK, (int)create_file("Even"));
    uint16_t dt = open_dt();
    ASSERT_EQ_INT((int)ERR_OK, (int)add_comment(dt, "Odd", "after a pad"));
    ASSERT_EQ_INT((int)ERR_OK, (int)add_comment(dt, "Even", "no pad"));
    ASSERT_EQ_INT((int)ERR_OK, (int)get_comment(dt, "Odd"));
    ASSERT_EQ_INT(11, (int)g_reply[0]);
    ASSERT_EQ_INT(0, memcmp(g_reply + 1, "after a pad", 11));
    ASSERT_EQ_INT((int)ERR_OK, (int)get_comment(dt, "Even"));
    ASSERT_EQ_INT(6, (int)g_reply[0]);
    ASSERT_EQ_INT(0, memcmp(g_reply + 1, "no pad", 6));
    fixture_down();
}

// FPCatSearch one match at a time finds every match.  The catalog position
// moved past an entry before the "enough matches" check, so each resume
// skipped one: 3 matches, 2 found.
TEST(cat_search_resumes_without_losing_a_match) {
    fixture_up("catsearchresume");
    const char *files[] = {"Match1", "Match2", "Match3", "Other"};
    for (int i = 0; i < 4; i++) {
        write_file(files[i], "x");
        (void)file_number(files[i]);
    }
    uint8_t catpos[16] = {0};
    int found = 0;
    for (int call_no = 0; call_no < 8; call_no++) {
        put_catsearch_header(1, catpos, 0x0040, 0x0000, 0x80000040u);
        int spec1 = g_req_len;
        put8(0);
        put8(0);
        put16(2);
        put_pstr("Match");
        g_req[spec1] = (uint8_t)(g_req_len - spec1 - 2); // StructLength excludes itself and its filler
        int spec2 = g_req_len;
        put8(0);
        put8(0);
        put16(0);
        g_req[spec2] = (uint8_t)(g_req_len - spec2 - 2); // StructLength excludes itself and its filler
        uint32_t rc = call(OP_CAT_SEARCH);
        ASSERT_TRUE(rc == ERR_OK || rc == ERR_EOF);
        found += (int)rd32(g_reply + 20);
        memcpy(catpos, g_reply, 16);
        if (rc == ERR_EOF)
            break;
    }
    ASSERT_EQ_INT(3, found);
    fixture_down();
}

// With a null file bitmap, StartIndex counts directories only.  It indexed
// the mixed listing, so a directories-only walk one at a time repeated one.
TEST(enumerate_start_index_counts_the_kinds_asked_for) {
    fixture_up("enumkind");
    const char *dirs[] = {"a", "c", "e"};
    for (int i = 0; i < 3; i++) {
        char path[512];
        host_path(dirs[i], path, sizeof path);
        ASSERT_EQ_INT(0, mkdir(path, 0755));
    }
    write_file("b", "");
    write_file("d", "");
    for (uint16_t start = 1; start <= 3; start++) {
        req_reset();
        put8(0);
        put16(g_vol_id);
        put32(CNID_ROOT);
        put16(0x0000); // no files
        put16(0x0040); // directories: long name
        put16(1);
        put16(start);
        put16(4096);
        put_path("");
        ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_ENUMERATE));
        int name = 6 + 2 + rd16(g_reply + 8);
        ASSERT_EQ_INT(1, (int)g_reply[name]);
        ASSERT_EQ_INT(dirs[start - 1][0], g_reply[name + 1]);
    }
    fixture_down();
}

// FPRemoveAPPL names the application by path; a path that names nothing is
// ObjectNotFound.  It removed every mapping for the creator instead.
TEST(remove_appl_of_a_missing_application_removes_nothing) {
    fixture_up("rmvappl");
    ASSERT_EQ_INT((int)ERR_OK, (int)create_file("TeachText"));
    uint16_t dt = open_dt();
    req_reset();
    put8(0);
    put16(dt);
    put32(CNID_ROOT);
    put32(0x74747874u); // 'ttxt'
    put32(0x00000042u);
    put_path("TeachText");
    ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_ADD_APPL));

    req_reset();
    put8(0);
    put16(dt);
    put32(CNID_ROOT);
    put32(0x74747874u);
    put_path("Nowhere");
    ASSERT_EQ_INT((int)ERR_OBJECT_NOT_FND, (int)call(OP_RMV_APPL));

    req_reset();
    put8(0);
    put16(dt);
    put32(0x74747874u);
    put16(1);
    put16(0);
    ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_GET_APPL)); // the mapping is still there

    req_reset();
    put8(0);
    put16(dt);
    put32(CNID_ROOT);
    put32(0x74747874u);
    put_path("TeachText");
    ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_RMV_APPL));
    fixture_down();
}

// FPOpenDir's shortest request -- an empty pathname, naming the directory ID
// itself -- is 9 bytes.  It needed 10.
TEST(open_dir_accepts_an_empty_pathname) {
    fixture_up("opendir9");
    req_reset();
    put8(0);
    put16(g_vol_id);
    put32(CNID_ROOT);
    put_path("");
    ASSERT_EQ_INT(9, g_req_len);
    ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_OPEN_DIR));
    ASSERT_EQ_INT((int)CNID_ROOT, (int)rd32(g_reply));
    fixture_down();
}

// --- one append log for the catalog and the desktop stores ------------------------

static void desktop_log_path(const char *leaf, char *out, size_t cap) {
    snprintf(out, cap, "%s/%s/%s", g_root, AFP_CONTROL_DIR, leaf);
}

static void append_bytes(const char *path, const void *bytes, size_t n) {
    FILE *f = fopen(path, "ab");
    ASSERT_TRUE(f != NULL);
    ASSERT_EQ_INT((int)n, (int)fwrite(bytes, 1, n, f));
    fclose(f);
}

// One well-formed record: op, length, payload, CRC-32 over the three.
static void append_record(const char *path, uint8_t op, const uint8_t *payload, uint16_t len) {
    uint8_t head[3] = {op, (uint8_t)(len >> 8), (uint8_t)len};
    uint32_t crc = codec_crc32(codec_crc32(0, head, 3), payload, len);
    uint8_t tail[4] = {(uint8_t)(crc >> 24), (uint8_t)(crc >> 16), (uint8_t)(crc >> 8), (uint8_t)crc};
    append_bytes(path, head, 3);
    append_bytes(path, payload, len);
    append_bytes(path, tail, 4);
}

// A record appended after a crash survives the next reload.  Replay stopped
// at the torn record but left it in the file, so every later append landed
// behind the garbage and was lost at the next load -- a CNID handed out after
// a crash came back as a different one.
TEST(the_catalog_keeps_what_is_written_after_a_torn_tail) {
    fixture_up("torn2");
    ASSERT_EQ_INT((int)ERR_OK, (int)create_file("Alpha"));
    char err[192];
    ASSERT_EQ_INT(0, atalk_afp_volume_remove("TestVol", err, sizeof(err)));
    char log[512];
    desktop_log_path("catalog.gsc", log, sizeof log);
    append_bytes(log, "\x01\x00\x40torn", 7); // a record cut short

    ASSERT_TRUE(atalk_afp_volume_add("TestVol", g_root, err, sizeof(err)) >= 0);
    g_vol_id = (uint16_t)atalk_afp_volume_vol_id(atalk_afp_volume_find("TestVol"));
    open_vol_as(SESSION);
    ASSERT_EQ_INT((int)ERR_OK, (int)create_file("Gamma")); // after the crash
    uint32_t gamma = file_number("Gamma");
    ASSERT_EQ_INT(0, atalk_afp_volume_remove("TestVol", err, sizeof(err)));

    ASSERT_TRUE(atalk_afp_volume_add("TestVol", g_root, err, sizeof(err)) >= 0);
    g_vol_id = (uint16_t)atalk_afp_volume_vol_id(atalk_afp_volume_find("TestVol"));
    open_vol_as(SESSION);
    ASSERT_EQ_INT((int)gamma, (int)file_number("Gamma"));
    fixture_down();
}

// The same for the icon store; and a record of an op the store does not know
// is skipped whole -- it was replayed as a PUT, creating an icon.
TEST(the_desktop_keeps_what_is_written_after_a_torn_tail) {
    fixture_up("torndt");
    uint8_t bits[32];
    memset(bits, 0x5A, sizeof bits);
    afp_desktop_t *dt = afp_desktop_open(g_root);
    ASSERT_EQ_INT(0, afp_desktop_put_icon(dt, 1, 2, 1, 0, bits, sizeof bits));
    afp_desktop_close(dt);
    char log[512];
    desktop_log_path("desktop.icons", log, sizeof log);
    uint8_t unknown[13 + 32] = {0, 0, 0, 7, 0, 0, 0, 2, 1}; // creator 7
    append_record(log, 0x7F, unknown, sizeof unknown);
    append_bytes(log, "\x01\x00", 2); // then a torn one

    dt = afp_desktop_open(g_root);
    ASSERT_TRUE(afp_desktop_get_icon(dt, 7, 2, 1) == NULL); // the unknown op made nothing
    ASSERT_TRUE(afp_desktop_get_icon(dt, 1, 2, 1) != NULL);
    ASSERT_EQ_INT(0, afp_desktop_put_icon(dt, 3, 2, 1, 0, bits, sizeof bits)); // after the crash
    afp_desktop_close(dt);

    dt = afp_desktop_open(g_root);
    const afp_icon_t *icon = afp_desktop_get_icon(dt, 3, 2, 1);
    ASSERT_TRUE(icon != NULL);
    ASSERT_EQ_INT(0, memcmp(icon->bitmap, bits, sizeof bits));
    afp_desktop_close(dt);
    fixture_down();
}

// Re-putting one icon is compacted as it goes: the log stays a few records
// long.  Compaction ran only at close, so a store that stayed open grew
// without bound.
TEST(a_rewritten_icon_does_not_grow_the_log) {
    fixture_up("iconrewrite");
    uint8_t bits[32];
    afp_desktop_t *dt = afp_desktop_open(g_root);
    for (int i = 0; i < 1000; i++) {
        memset(bits, (uint8_t)i, sizeof bits);
        ASSERT_EQ_INT(0, afp_desktop_put_icon(dt, 1, 2, 1, 0, bits, sizeof bits));
    }
    char log[512];
    desktop_log_path("desktop.icons", log, sizeof log);
    struct stat st;
    ASSERT_EQ_INT(0, stat(log, &st));
    ASSERT_TRUE(st.st_size < 20 * (3 + 13 + 32 + 4)); // 1000 records would be 52 KB
    afp_desktop_close(dt);
    dt = afp_desktop_open(g_root);
    ASSERT_EQ_INT((int)(uint8_t)999, afp_desktop_get_icon(dt, 1, 2, 1)->bitmap[0]); // the last one
    afp_desktop_close(dt);
    fixture_down();
}

// --- catalog lookups are indexed ------------------------------------------------

// The child index follows every rename, move and delete, keeps names that
// differ only in case apart (the host does), and a reopened catalog rebuilds
// it and walks CNIDs in order.
TEST(the_catalog_index_follows_every_change) {
    fixture_up("catindex");
    afp_catalog_t *cat = afp_catalog_open(g_root);
    const afp_cat_entry_t *d = afp_catalog_add(cat, AFP_CNID_ROOT, "Dir", true);
    uint32_t dir = d->cnid;
    uint32_t ids[300];
    char name[16];
    for (int i = 0; i < 300; i++) { // grows the index several times
        snprintf(name, sizeof name, "f%03d", i);
        ids[i] = afp_catalog_add(cat, dir, name, false)->cnid;
    }
    uint32_t upper = afp_catalog_add(cat, dir, "F000", false)->cnid;
    ASSERT_TRUE(upper != ids[0]);
    ASSERT_EQ_INT((int)ids[0], (int)afp_catalog_find_child(cat, dir, "f000")->cnid);
    ASSERT_EQ_INT((int)upper, (int)afp_catalog_find_child(cat, dir, "F000")->cnid);

    ASSERT_TRUE(afp_catalog_rename(cat, ids[1], "renamed"));
    ASSERT_TRUE(afp_catalog_find_child(cat, dir, "f001") == NULL);
    ASSERT_EQ_INT((int)ids[1], (int)afp_catalog_find_child(cat, dir, "renamed")->cnid);
    ASSERT_TRUE(afp_catalog_move(cat, ids[2], AFP_CNID_ROOT, "moved"));
    ASSERT_TRUE(afp_catalog_find_child(cat, dir, "f002") == NULL);
    ASSERT_EQ_INT((int)ids[2], (int)afp_catalog_find_child(cat, AFP_CNID_ROOT, "moved")->cnid);
    ASSERT_TRUE(afp_catalog_remove(cat, ids[3]));
    ASSERT_TRUE(afp_catalog_find_child(cat, dir, "f003") == NULL);
    afp_catalog_close(cat);

    cat = afp_catalog_open(g_root);
    ASSERT_EQ_INT((int)ids[1], (int)afp_catalog_find_child(cat, dir, "renamed")->cnid);
    ASSERT_EQ_INT((int)ids[2], (int)afp_catalog_find_child(cat, AFP_CNID_ROOT, "moved")->cnid);
    ASSERT_TRUE(afp_catalog_find_child(cat, dir, "f003") == NULL);
    ASSERT_EQ_INT((int)ids[299], (int)afp_catalog_find_child(cat, dir, "f299")->cnid);
    // CNIDs come back in order, the deleted one skipped.
    uint32_t prev = 0;
    int seen = 0;
    for (const afp_cat_entry_t *e = afp_catalog_next(cat, 0); e; e = afp_catalog_next(cat, prev)) {
        ASSERT_TRUE(e->cnid > prev);
        ASSERT_TRUE(e->cnid != ids[3]);
        prev = e->cnid;
        seen++;
    }
    ASSERT_EQ_INT(1 + 1 + 300 + 1 - 1, seen); // root, Dir, 300 files and F000, less the deleted one
    afp_catalog_close(cat);
    fixture_down();
}

// A listing holds at most 65,535 entries -- the reach of StartIndex.  A
// larger directory is MiscErr, not a listing cut short.
// A directory one entry past the listing limit is refused, and one exactly at
// it lists to its last entry.  The limit is 65535 in the product (StartIndex
// is 16 bits); this suite builds afp_enum.c with a small one (Makefile), so
// the test makes 1,024 files, not 65,536.
TEST(a_directory_too_large_to_page_is_refused_whole) {
    fixture_up("f23cap");
    char path[512];
    host_path("Big", path, sizeof path);
    ASSERT_EQ_INT(0, mkdir(path, 0755));
    const int cap = (int)AFP_MAX_ENUM_ENTRIES;
    char file[64];
    for (int i = 0; i <= cap; i++) {
        snprintf(file, sizeof file, "Big/%05d", i);
        write_file(file, "");
    }
    char names[16][96];
    int n = 0;
    ASSERT_EQ_INT((int)ERR_MISC, (int)enum_dir_as(SESSION, "Big", 1, 1, names, &n));
    snprintf(file, sizeof file, "Big/%05d", cap);
    host_path(file, path, sizeof path);
    ASSERT_EQ_INT(0, unlink(path));
    ASSERT_EQ_INT((int)ERR_OK, (int)enum_dir_as(SESSION, "Big", (uint16_t)cap, 1, names, &n));
    char last[8];
    snprintf(last, sizeof last, "%05d", cap - 1);
    ASSERT_EQ_INT(0, strcmp(names[0], last));
    fixture_down();
}

// --- stores are replaced whole ----------------------------------------------------

static ino_t inode_of(const char *path) {
    struct stat st;
    ASSERT_EQ_INT(0, stat(path, &st));
    return st.st_ino;
}

static void set_backup_date(uint32_t date) {
    req_reset();
    put8(0);
    put16(g_vol_id);
    put16(0x0010);
    put32(date);
    ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_SET_VOL_PARMS));
}

// A metadata update and a backup date are written to a new file renamed over
// the old -- a new inode each time -- so a crash mid-write leaves the old one
// (rewritten in place, a crash would lose the file's Finder Info, dates and
// comment, or the volume's backup date).
TEST(sidecars_and_the_volume_record_are_replaced_whole) {
    fixture_up("atomic");
    ASSERT_EQ_INT((int)ERR_OK, (int)create_file("Doc"));
    uint16_t dt = open_dt();
    ASSERT_EQ_INT((int)ERR_OK, (int)add_comment(dt, "Doc", "one"));
    char sc[512];
    host_path("._Doc", sc, sizeof sc);
    ino_t before = inode_of(sc);
    ASSERT_EQ_INT((int)ERR_OK, (int)add_comment(dt, "Doc", "two"));
    ASSERT_TRUE(inode_of(sc) != before);

    set_backup_date(0xC0000000u);
    char rec[512];
    snprintf(rec, sizeof rec, "%s/%s/volume", g_root, AFP_CONTROL_DIR);
    before = inode_of(rec);
    set_backup_date(0xC0000001u);
    ASSERT_TRUE(inode_of(rec) != before);
    fixture_down();
}

// A volume record written counted from 1904 (before the 2000 epoch) is read
// as such and rewritten; and the volume's creation date is recorded once, so
// adding files to the root does not move it (it was the root's ctime).
TEST(the_volume_record_migrates_and_keeps_its_creation_date) {
    fixture_up("volrec");
    char err[192];
    char dir[600], rec[700];
    snprintf(dir, sizeof dir, "%s/oldvol", g_root);
    ASSERT_EQ_INT(0, mkdir(dir, 0755));
    snprintf(rec, sizeof rec, "%s/%s", dir, AFP_CONTROL_DIR);
    ASSERT_EQ_INT(0, mkdir(rec, 0755));
    snprintf(rec, sizeof rec, "%s/%s/volume", dir, AFP_CONTROL_DIR);
    // 'GSV1', backup date 2010-01-01 counted from 1904: 3029529600 + 315532800
    uint8_t v1[8] = {'G', 'S', 'V', '1'};
    uint32_t b1904 = 3029529600u + 315532800u;
    v1[4] = (uint8_t)(b1904 >> 24), v1[5] = (uint8_t)(b1904 >> 16), v1[6] = (uint8_t)(b1904 >> 8),
    v1[7] = (uint8_t)b1904;
    FILE *f = fopen(rec, "wb");
    ASSERT_TRUE(f != NULL);
    ASSERT_EQ_INT(8, (int)fwrite(v1, 1, 8, f));
    fclose(f);
    uint8_t got[12];
    ASSERT_TRUE(atalk_afp_volume_add("OldVol", dir, err, sizeof err) >= 0);
    ASSERT_EQ_INT(0, atalk_afp_volume_remove("OldVol", err, sizeof err));
    f = fopen(rec, "rb");
    ASSERT_TRUE(f != NULL);
    ASSERT_EQ_INT(12, (int)fread(got, 1, 12, f));
    fclose(f);
    ASSERT_EQ_INT(0, memcmp(got, "GSV2", 4)); // rewritten in the current form
    ASSERT_EQ_INT(315532800, (int)rd32(got + 4)); // 2010-01-01, now from 2000
    uint32_t created = rd32(got + 8);
    ASSERT_TRUE(llabs((int64_t)(int32_t)created - ((int64_t)time(NULL) - 946684800)) < 86400);

    // Re-added later, after a file appeared in the root: the same date.
    char file[700];
    snprintf(file, sizeof file, "%s/new", dir);
    f = fopen(file, "wb");
    ASSERT_TRUE(f != NULL);
    fclose(f);
    ASSERT_TRUE(atalk_afp_volume_add("OldVol", dir, err, sizeof err) >= 0);
    ASSERT_EQ_INT(0, atalk_afp_volume_remove("OldVol", err, sizeof err));
    f = fopen(rec, "rb");
    ASSERT_TRUE(f != NULL);
    ASSERT_EQ_INT(12, (int)fread(got, 1, 12, f));
    fclose(f);
    ASSERT_EQ_INT((int)created, (int)rd32(got + 8));
    fixture_down();
}

// A Finder-Info-only change -- the Finder's sequence after a copy -- patches
// the sidecar in place: same inode, the fork's bytes untouched (it was
// copied out to a temporary file and back, twice the fork per call).  A
// change that adds an entry still rewrites the sidecar whole.
TEST(a_fixed_size_metadata_change_patches_the_sidecar_in_place) {
    fixture_up("inplace");
    write_file("App", "data");
    char path[512], sc[512];
    host_path("App", path, sizeof path);
    host_path("._App", sc, sizeof sc);
    uint8_t fork[8192];
    for (size_t i = 0; i < sizeof fork; i++)
        fork[i] = (uint8_t)(i * 7);
    afp_meta_t m;
    memset(&m, 0, sizeof m);
    m.has_finder = true;
    memcpy(m.finder, "APPLaaaa", 8);
    m.has_dates = true;
    m.create_date = 1000;
    ASSERT_EQ_INT(0, afp_meta_store(path, &m, fork, sizeof fork));
    ino_t before = inode_of(sc);

    memcpy(m.finder, "APPLbbbb", 8);
    m.create_date = 2000;
    ASSERT_EQ_INT(0, afp_meta_update(path, &m));
    ASSERT_TRUE(inode_of(sc) == before);
    afp_meta_t back;
    ASSERT_TRUE(afp_meta_load(path, &back));
    ASSERT_EQ_INT(0, memcmp(back.finder, "APPLbbbb", 8));
    ASSERT_EQ_INT(2000, (int)back.create_date);
    ASSERT_EQ_INT((int)sizeof fork, (int)back.rsrc_len);
    FILE *dst = tmpfile();
    ASSERT_TRUE(dst != NULL);
    ASSERT_EQ_INT((int)sizeof fork, (int)afp_meta_copy_rsrc(path, dst));
    rewind(dst);
    uint8_t got[sizeof fork];
    ASSERT_EQ_INT((int)sizeof got, (int)fread(got, 1, sizeof got, dst));
    fclose(dst);
    ASSERT_EQ_INT(0, memcmp(got, fork, sizeof fork));

    // A comment is a new entry: the whole sidecar is rewritten, fork kept.
    m.has_comment = true;
    m.comment_len = 3;
    memcpy(m.comment, "hey", 4);
    ASSERT_EQ_INT(0, afp_meta_update(path, &m));
    ASSERT_TRUE(inode_of(sc) != before);
    ASSERT_TRUE(afp_meta_load(path, &back) && back.has_comment && back.rsrc_len == sizeof fork);
    fixture_down();
}

// --- a rename that cannot be published changes nothing ----------------------------

// The server's new name is published before it is stored: a name another
// entity holds ("Taken", in this suite's registry) leaves the server named as
// it was.  It stored the name first, so the tree showed one nobody could find.
TEST(a_server_rename_that_cannot_be_published_changes_nothing) {
    fixture_up("rename");
    char err[192];
    ASSERT_EQ_INT(0, atalk_afp_set_name("Before", err, sizeof err));
    ASSERT_TRUE(atalk_afp_set_name("Taken", err, sizeof err) != 0);
    ASSERT_TRUE(strstr(err, "taken") != NULL);
    ASSERT_EQ_INT(0, strcmp(atalk_afp_get_name(), "Before"));
    ASSERT_EQ_INT(0, atalk_afp_set_name("After", err, sizeof err));
    ASSERT_EQ_INT(0, strcmp(atalk_afp_get_name(), "After"));
    ASSERT_EQ_INT(0, atalk_afp_set_name("Shared Folders", err, sizeof err)); // the default, for later tests
    fixture_down();
}

// --- names longer than a Mac name ------------------------------------------------

// A host name longer than 31 MacRoman characters goes out as its first bytes
// and "#<CNID in hex>", 31 in all, and that name finds the file again; a name
// of 31 is left alone, and a real file whose name looks shortened is itself.
TEST(long_names_are_shortened_and_found_again) {
    fixture_up("longname");
    const char *long40 = "A name that runs to forty characters, ok";
    write_file(long40, "forty");
    write_file("Thirty-one characters, exactly.", "31");
    uint32_t cnid = file_number(long40); // adopts it, by its host name
    char expect[16]; // "#" and at most 8 hex digits
    snprintf(expect, sizeof expect, "#%X", (unsigned)cnid);
    char shortname[64]; // 31 in practice; sized for the compiler's worst case
    snprintf(shortname, sizeof shortname, "%.*s%s", (int)(31 - strlen(expect)), long40, expect);
    ASSERT_EQ_INT(31, (int)strlen(shortname));

    char names[8][96];
    int n = enum_root_names(names, 8);
    ASSERT_EQ_INT(2, n);
    ASSERT_TRUE(listed(shortname));
    ASSERT_TRUE(listed("Thirty-one characters, exactly."));
    for (int i = 0; i < n; i++)
        ASSERT_TRUE(strlen(names[i]) <= 31);

    ASSERT_EQ_INT((int)ERR_OK, (int)get_fd_parms(shortname, 0x0100, 0x0100)); // by its short name
    ASSERT_EQ_INT((int)cnid, (int)rd32(g_reply + 6));
    uint16_t ref = 0;
    ASSERT_EQ_INT((int)ERR_OK, (int)open_fork(shortname, false, 0x0001, &ref));
    req_reset();
    put8(0);
    put16(ref);
    put32(0);
    put32(16);
    put8(0);
    put8(0);
    call(OP_READ);
    ASSERT_EQ_INT(5, g_reply_len);
    ASSERT_EQ_INT(0, memcmp(g_reply, "forty", 5));
    close_fork(ref);

    write_file("Looks#1A", "real"); // a real name of that shape is itself
    ASSERT_EQ_INT((int)ERR_OK, (int)get_fd_parms("Looks#1A", 0x0100, 0x0100));
    ASSERT_TRUE(rd32(g_reply + 6) != 0x1A);
    fixture_down();
}

// --- names are case-insensitive, diacritical-sensitive --------------------------

static uint32_t rename_to(const char *from, const char *to) {
    req_reset();
    put8(0);
    put16(g_vol_id);
    put32(CNID_ROOT);
    put_path(from);
    put_path(to);
    return call(OP_RENAME);
}

static uint32_t cat_search_name(const char *mac_name) {
    put_catsearch_header(10, NULL, 0x0040, 0x0000, 0x00000040u);
    int spec1 = g_req_len;
    put8(0);
    put8(0);
    put16(2);
    put_pstr(mac_name);
    g_req[spec1] = (uint8_t)(g_req_len - spec1 - 2); // StructLength excludes itself and its filler
    int spec2 = g_req_len;
    put8(0);
    put8(0);
    put16(0);
    g_req[spec2] = (uint8_t)(g_req_len - spec2 - 2); // StructLength excludes itself and its filler
    uint32_t rc = call(OP_CAT_SEARCH);
    return (rc == ERR_OK || rc == ERR_EOF) ? rd32(g_reply + 20) : 0xFFFFFFFFu;
}

// A client's name finds the host file whose name folds equal under Inside
// AppleTalk's Table D-2 when none matches exactly; accents fold with their
// letter (é is É) but stay distinct from it (é is not e); names differing in
// case alone on the host are found only exactly; and a new name that folds onto
// a sibling is ObjectExists for every call that makes one, except the object's
// own name in another case.
TEST(names_are_case_insensitive_and_diacritical_sensitive) {
    fixture_up("case");
    write_file("ReadMe", "r");
    write_file("Caf\xC3\xA9", "c"); // host "Café"
    uint32_t cnid = file_number("ReadMe");

    ASSERT_EQ_INT((int)ERR_OK, (int)get_fd_parms("README", 0x0100, 0x0100));
    ASSERT_EQ_INT((int)cnid, (int)rd32(g_reply + 6));
    ASSERT_EQ_INT((int)ERR_OK, (int)get_fd_parms("readme", 0x0100, 0x0100));
    ASSERT_EQ_INT((int)ERR_OK, (int)get_fd_parms("CAF\x83", 0x0100, 0x0100)); // É ($83) is é ($8E)
    ASSERT_EQ_INT((int)ERR_OBJECT_NOT_FND, (int)get_fd_parms("Cafe", 0x0100, 0x0100));

    // Two host names differing in case alone: each exactly, neither by a third case.
    write_file("twin", "1");
    write_file("TWIN", "2");
    ASSERT_EQ_INT((int)ERR_OK, (int)get_fd_parms("twin", 0x0100, 0x0100));
    ASSERT_EQ_INT((int)ERR_OK, (int)get_fd_parms("TWIN", 0x0100, 0x0100));
    ASSERT_EQ_INT((int)ERR_OBJECT_NOT_FND, (int)get_fd_parms("Twin", 0x0100, 0x0100));

    // Creating what the Mac sees as an existing name.
    ASSERT_EQ_INT((int)ERR_OBJECT_EXISTS, (int)create_file("readme"));
    ASSERT_EQ_INT((int)ERR_OBJECT_EXISTS, (int)create_dir("README", NULL));
    write_file("Other", "o");
    ASSERT_EQ_INT((int)ERR_OBJECT_EXISTS, (int)rename_to("Other", "README"));
    req_reset(); // FPCopyFile to "readme"
    put8(0);
    put16(g_vol_id);
    put32(CNID_ROOT);
    put16(g_vol_id);
    put32(CNID_ROOT);
    put_path("Other");
    put_path("");
    put_path("readme");
    ASSERT_EQ_INT((int)ERR_OBJECT_EXISTS, (int)call(OP_COPY_FILE));
    uint32_t dir_id = 0;
    ASSERT_EQ_INT((int)ERR_OK, (int)create_dir("Sub", &dir_id));
    write_file("Sub/other", "s");
    req_reset(); // FPMoveAndRename "Other" into Sub, where "other" is
    put8(0);
    put16(g_vol_id);
    put32(CNID_ROOT);
    put32(dir_id);
    put_path("Other");
    put_path("");
    ASSERT_EQ_INT((int)ERR_OBJECT_EXISTS, (int)call(OP_MOVE_AND_RENAME));
    char path[512];
    host_path("readme", path, sizeof(path));
    ASSERT_TRUE(!host_exists(path));
    host_path("README", path, sizeof(path));
    ASSERT_TRUE(!host_exists(path));

    // Its own name in another case is a rename, and keeps the CNID.
    ASSERT_EQ_INT((int)ERR_OK, (int)rename_to("ReadMe", "README"));
    ASSERT_TRUE(host_exists(path));
    host_path("ReadMe", path, sizeof(path));
    ASSERT_TRUE(!host_exists(path));
    ASSERT_EQ_INT((int)cnid, (int)file_number("README"));

    // FPCatSearch compares names the same way.
    ASSERT_EQ_INT(1, (int)cat_search_name("CAF\x83"));
    ASSERT_EQ_INT(0, (int)cat_search_name("CAFE"));
    fixture_down();
}

// A listing is ordered by folded Mac name: "éa" before "Éb", whatever the
// bytes of their UTF-8 host names say (É is C3 89, é C3 A9).
TEST(listings_are_ordered_by_folded_mac_name) {
    fixture_up("caseorder");
    write_file("\xC3\x89"
               "b",
               "1"); // "Éb"
    write_file("\xC3\xA9"
               "a",
               "2"); // "éa"
    char names[4][96];
    ASSERT_EQ_INT(2, enum_root_names(names, 4));
    ASSERT_EQ_INT(0, strcmp(names[0], "\x8E"
                                      "a"));
    ASSERT_EQ_INT(0, strcmp(names[1], "\x83"
                                      "b"));
    fixture_down();
}

// A path may start at Directory ID 1, the root's parent, with the volume's
// name as its first element (Inside AppleTalk 13-26): System 7.5's AppleShare
// 3.5 asks for the root that way right after mounting.  The name folds like
// any other; one that is not the volume's names nothing.
TEST(a_path_from_the_roots_parent_starts_with_the_volume_name) {
    fixture_up("rootparent");
    write_file("Inner", "i");
    req_reset();
    put8(0);
    put16(g_vol_id);
    put32(1);
    put16(0x0100);
    put16(0x0100);
    put_path("TestVol");
    ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_GET_FD_PARMS));
    ASSERT_EQ_INT((int)CNID_ROOT, (int)rd32(g_reply + 6));

    const char *paths[] = {"testvol", "TestVol:Inner", ":TestVol:Inner"};
    for (int i = 0; i < 3; i++) {
        req_reset();
        put8(0);
        put16(g_vol_id);
        put32(1);
        put16(0x0100);
        put16(0x0100);
        put_path(paths[i]);
        ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_GET_FD_PARMS));
    }
    ASSERT_EQ_INT((int)file_number("Inner"), (int)rd32(g_reply + 6));

    const char *bad[] = {"Other", "", "TestVol::x"};
    const uint32_t want[] = {ERR_OBJECT_NOT_FND, ERR_OBJECT_NOT_FND, ERR_PARAM};
    for (int i = 0; i < 3; i++) {
        req_reset();
        put8(0);
        put16(g_vol_id);
        put32(1);
        put16(0x0100);
        put16(0x0100);
        put_path(bad[i]);
        ASSERT_EQ_INT((int)want[i], (int)call(OP_GET_FD_PARMS));
    }
    fixture_down();
}

// FPEnumerate adopts what it lists in name order, so a share's CNIDs do not
// depend on the host's readdir order (creation order on some filesystems, a
// seeded hash on ext4).  Twenty files made in a scrambled order must number
// in name order.
TEST(a_listing_numbers_its_entries_in_name_order) {
    fixture_up("cnidorder");
    const int order[20] = {7, 15, 2, 19, 11, 0, 13, 4, 17, 9, 1, 18, 6, 12, 3, 16, 8, 14, 5, 10};
    for (int i = 0; i < 20; i++) {
        char name[8];
        snprintf(name, sizeof(name), "f%02d", order[i]);
        write_file(name, "x");
    }
    char names[24][96];
    ASSERT_EQ_INT(20, enum_root_names(names, 24));
    uint32_t prev = 0;
    for (int i = 0; i < 20; i++) {
        char name[8];
        snprintf(name, sizeof(name), "f%02d", i);
        uint32_t id = file_number(name);
        ASSERT_TRUE(id > prev);
        prev = id;
    }
    fixture_down();
}

// The listing is sorted by Mac name folded as AFP compares names, not by
// host bytes: "apple", "Banana", "Zebra" (bytes would give B, Z, a).  Long
// names, so the sort keys are the converted names the snapshot keeps and the
// listed names are the shortened ones.
TEST(a_listing_sorts_long_names_by_folded_mac_name) {
    fixture_up("enumsort");
    write_file("Zebra with a name past thirty-one characters", "x");
    write_file("apple with a name past thirty-one characters", "x");
    write_file("Banana with a name past thirty-one characters", "x");
    char names[8][96];
    ASSERT_EQ_INT(3, enum_root_names(names, 8));
    ASSERT_EQ_INT(0, strncmp(names[0], "apple", 5));
    ASSERT_EQ_INT(0, strncmp(names[1], "Banana", 6));
    ASSERT_EQ_INT(0, strncmp(names[2], "Zebra", 5));
    fixture_down();
}

// FPCatSearch exactly as System 7.5's Find File sends it (AppleShare 3.5,
// captured from appletalk-afp-sys7): partial name "forty", visible files and
// directories.  Each specification's StructLength counts the parameters after
// its length and filler bytes -- 40 and 36 here, in a 115-byte request.  The
// server read it as counting those two bytes as well, found Specification2
// two bytes early, and answered ParamErr.
TEST(cat_search_parses_find_files_request) {
    fixture_up("catsearchreal");
    write_file("A name that runs to forty", "x");
    write_file("Other", "x");
    (void)file_number("A name that runs to forty"); // CatSearch walks the catalog
    (void)file_number("Other");
    static const uint8_t spec[] = {// Specification1: 40 bytes -- Finder Info (32), name offset 34, "forty".
                                   0x28, 0x00, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
                                   0, 0, 0, 0, 0, 0, 0, 0, 0x00, 0x22, 0x05, 'f', 'o', 'r', 't', 'y',
                                   // Specification2: 36 bytes -- the Finder Info mask (invisible bit),
                                   // then a nil name field and its pad.
                                   0x24, 0x00, 0, 0, 0, 0, 0, 0, 0, 0, 0x40, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
                                   0, 0, 0, 0, 0, 0, 0, 0, 0, 0x00, 0x22, 0x00, 0x00};
    put_catsearch_header(30, NULL, 0x0042, 0x0042, 0x80000060u);
    put_bytes(spec, sizeof(spec));
    ASSERT_EQ_INT(115, g_req_len);
    uint32_t rc = call(OP_CAT_SEARCH);
    ASSERT_TRUE(rc == ERR_OK || rc == ERR_EOF);
    ASSERT_EQ_INT(1, (int)rd32(g_reply + 20));
    fixture_down();
}

// ============================================================================
// Further servers and remote volumes (afp_remote.c)
// ============================================================================

#include "afp_remote.h"
#include "appletalk_asp.h"

extern const asp_client_t *stub_service_client[ASP_MAX_SERVICES];
extern void *stub_service_ctx[ASP_MAX_SERVICES];
extern int stub_retries;
extern char stub_last_event[2048];

#define REMOTE_SESSION 0x0031

static int g_svc; // the further server's ASP service, as the stub saw it
static char g_src[300], g_cache[300];
static uint16_t g_rvol;

// Dispatch the assembled request to the further server, as ASP does: through
// the client it registered, with its context.
static uint32_t rcall(uint8_t opcode) {
    g_reply_len = 0;
    memset(g_reply, 0, sizeof(g_reply));
    return stub_service_client[g_svc]->on_command(stub_service_ctx[g_svc], &g_call, REMOTE_SESSION, opcode, g_req,
                                                  g_req_len, g_reply, (int)sizeof(g_reply), &g_reply_len);
}

static void put_host_file(const char *path, const char *contents) {
    FILE *f = fopen(path, "wb");
    ASSERT_TRUE(f != NULL);
    fputs(contents, f);
    fclose(f);
}

static long host_size(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 ? (long)st.st_size : -1;
}

// A server "Archive" with the read-only volume "Remote" on `uri`, a session
// logged in to it at 2.1, and the volume open.
static void remote_up(const char *tag, const char *uri) {
    snprintf(g_src, sizeof g_src, "/tmp/gs-afp-test-%d-%s-src", (int)getpid(), tag);
    snprintf(g_cache, sizeof g_cache, "/tmp/gs-afp-test-%d-%s-cache", (int)getpid(), tag);
    rm_rf(g_src);
    rm_rf(g_cache);
    ASSERT_EQ_INT(0, mkdir(g_src, 0755));
    char err[192], full_uri[400];
    int idx = atalk_afp_server_add("Archive", err, sizeof err);
    ASSERT_TRUE(idx > 0);
    g_svc = -1;
    for (int i = 1; i < ASP_MAX_SERVICES; i++)
        if (stub_service_client[i])
            g_svc = i;
    ASSERT_TRUE(g_svc > 0);
    snprintf(full_uri, sizeof full_uri, "%s", uri ? uri : "");
    if (!uri)
        snprintf(full_uri, sizeof full_uri, "dir://%s", g_src);
    ASSERT_TRUE(afp_remote_volume_add("Archive", "Remote", full_uri, g_cache, err, sizeof err) >= 0);
    ASSERT_TRUE(stub_service_client[g_svc]->on_open(stub_service_ctx[g_svc], &g_call, REMOTE_SESSION));
    req_reset();
    put_pstr("AFPVersion 2.1");
    put_pstr("No User Authent");
    ASSERT_EQ_INT((int)ERR_OK, (int)rcall(OP_LOGIN));
    req_reset();
    put8(0);
    put16(0x0020);
    put_pstr("Remote");
    ASSERT_EQ_INT((int)ERR_OK, (int)rcall(OP_OPEN_VOL));
    g_rvol = rd16(g_reply + 2);
}

static void remote_down(void) {
    stub_service_client[g_svc]->on_close(stub_service_ctx[g_svc], &g_call, REMOTE_SESSION);
    char err[192];
    ASSERT_EQ_INT(0, atalk_afp_server_remove("Archive", err, sizeof err));
    rm_rf(g_src);
    rm_rf(g_cache);
}

static uint32_t renumerate(const char *path, uint16_t *out_actual) {
    req_reset();
    put8(0);
    put16(g_rvol);
    put32(CNID_ROOT);
    put16(0x0140);
    put16(0x0140);
    put16(100);
    put16(1);
    put16(4000);
    put_path(path);
    uint32_t rc = rcall(OP_ENUMERATE);
    if (out_actual)
        *out_actual = (rc == ERR_OK && g_reply_len >= 6) ? rd16(g_reply + 4) : 0;
    return rc;
}

static uint32_t rdata_len(const char *path, uint32_t *out_len) {
    req_reset();
    put8(0);
    put16(g_rvol);
    put32(CNID_ROOT);
    put16(0x0200); // data fork length
    put16(0);
    put_path(path);
    uint32_t rc = rcall(OP_GET_FD_PARMS);
    if (out_len)
        *out_len = rc == ERR_OK ? rd32(g_reply + 6) : 0;
    return rc;
}

static uint32_t ropen(const char *path, uint16_t access, uint16_t *out_ref) {
    req_reset();
    put8(0);
    put16(g_rvol);
    put32(CNID_ROOT);
    put16(0);
    put16(access);
    put_path(path);
    uint32_t rc = rcall(OP_OPEN_FORK);
    if (out_ref)
        *out_ref = (g_reply_len >= 4) ? rd16(g_reply + 2) : 0;
    return rc;
}

// The id and destination of the request the last event asked the page for.
static uint32_t last_request(char *dest, size_t cap) {
    const char *id = strstr(stub_last_event, "\"id\":");
    const char *d = strstr(stub_last_event, "\"dest\":\"");
    ASSERT_TRUE(id && d);
    d += 8;
    size_t n = strcspn(d, "\"");
    ASSERT_TRUE(n < cap);
    memcpy(dest, d, n);
    dest[n] = '\0';
    return (uint32_t)strtoul(id + 5, NULL, 10);
}

TEST(a_second_server_keeps_its_own_volumes) {
    fixture_up("servers");
    remote_up("servers", NULL);
    char err[192];
    ASSERT_TRUE(atalk_afp_server_add("Archive", err, sizeof err) < 0); // the name is taken
    ASSERT_EQ_INT(-EINVAL, atalk_afp_server_remove("Shared Folders", err, sizeof err)); // the first stays
    ASSERT_TRUE(g_rvol != g_vol_id); // volume IDs are unique across servers

    // Each server lists only its own volumes.
    req_reset();
    put8(0);
    ASSERT_EQ_INT((int)ERR_OK, (int)rcall(OP_GET_SRVR_PARMS));
    ASSERT_EQ_INT(1, (int)g_reply[4]);
    ASSERT_EQ_INT(0, memcmp(g_reply + 7, "Remote", 6));
    req_reset();
    put8(0);
    ASSERT_EQ_INT((int)ERR_OK, (int)call(OP_GET_SRVR_PARMS));
    ASSERT_EQ_INT(1, (int)g_reply[4]);
    ASSERT_EQ_INT(0, memcmp(g_reply + 7, "TestVol", 7));

    // The first server's volume is not the second server's to open.
    req_reset();
    put8(0);
    put16(0x0020);
    put_pstr("TestVol");
    ASSERT_EQ_INT((int)ERR_OBJECT_NOT_FND, (int)rcall(OP_OPEN_VOL));
    remote_down();
    fixture_down();
}

// A zip that is unpacked whole shows the archives it collects as the folders a
// larger one's listing makes of them; any other archive keeps the ones in it.
TEST(a_zips_archives_are_opened_with_it) {
    fixture_up("zip");
    remote_up("zip", NULL);
    char path[600];
    snprintf(path, sizeof path, "%s/games.zip", g_src);
    put_host_file(path, "PK\003\004"
                        "Alpha.sit|15|TOY!Game|4|playBeta.sit|6|brokenRead Me|2|hi"
                        "Delta.sit|29|TOY!Delta.image|10|TOY!d1|1|1");
    snprintf(path, sizeof path, "%s/other.sit", g_src);
    put_host_file(path, "TOY!Alpha.sit|15|TOY!Game|4|playRead Me|2|hi");
    uint16_t n = 0;
    ASSERT_EQ_INT((int)ERR_OK, (int)renumerate("", &n));
    ASSERT_EQ_INT((int)ERR_OK, (int)renumerate("games", &n));
    ASSERT_EQ_INT(4, (int)n);
    snprintf(path, sizeof path, "%s/games/Alpha/Game", g_cache);
    ASSERT_EQ_INT(4, (int)host_size(path));
    snprintf(path, sizeof path, "%s/games/Alpha.sit", g_cache);
    ASSERT_EQ_INT(-1, (int)host_size(path));
    snprintf(path, sizeof path, "%s/games/Beta.sit", g_cache); // does not open
    ASSERT_EQ_INT(6, (int)host_size(path));
    snprintf(path, sizeof path, "%s/games/Delta/d1", g_cache); // a disk in an archive
    ASSERT_EQ_INT(1, (int)host_size(path));
    ASSERT_EQ_INT((int)ERR_OK, (int)renumerate("other", &n));
    ASSERT_EQ_INT(2, (int)n);
    snprintf(path, sizeof path, "%s/other/Alpha.sit", g_cache);
    ASSERT_EQ_INT(15, (int)host_size(path));
    remote_down();
    fixture_down();
}

TEST(a_remote_volume_is_listed_and_fetched_on_demand_and_refuses_changes) {
    fixture_up("remote");
    remote_up("remote", NULL);
    char path[600];
    snprintf(path, sizeof path, "%s/hello.txt", g_src);
    put_host_file(path, "hello");
    snprintf(path, sizeof path, "%s/Sub", g_src);
    ASSERT_EQ_INT(0, mkdir(path, 0755));
    snprintf(path, sizeof path, "%s/Sub/inner", g_src);
    put_host_file(path, "in");
    snprintf(path, sizeof path, "%s/Game.sit", g_src);
    put_host_file(path, "not really a StuffIt archive");

    // The root is listed the first time it is enumerated: a file, a folder,
    // and the archive as a folder named without its ending.
    uint16_t n = 0;
    ASSERT_EQ_INT((int)ERR_OK, (int)renumerate("", &n));
    ASSERT_EQ_INT(3, (int)n);
    snprintf(path, sizeof path, "%s/hello.txt", g_cache);
    ASSERT_EQ_INT(0, (int)host_size(path)); // a placeholder
    uint32_t len = 0;
    ASSERT_EQ_INT((int)ERR_OK, (int)rdata_len("hello.txt", &len));
    ASSERT_EQ_INT(5, (int)len); // ... that reports the listed size

    // A read-only volume: changes are refused before they are tried.
    req_reset();
    put8(0);
    put16(g_rvol);
    put32(CNID_ROOT);
    put_path("new");
    ASSERT_EQ_INT((int)0xFFFFEC59u, (int)rcall(OP_CREATE_FILE)); // VolLocked
    req_vol_dir_path(g_rvol, CNID_ROOT, "hello.txt");
    ASSERT_EQ_INT((int)0xFFFFEC59u, (int)rcall(OP_DELETE));
    ASSERT_EQ_INT((int)ERR_ACCESS_DENIED, (int)ropen("hello.txt", 0x0003, NULL));
    // ... a comment too, which writes the file's sidecar (the DTRefNum is the
    // volume ID).  The desktop database's icon and APPL calls stay allowed:
    // the Finder registers icons on a read-only share as on any other.
    static const uint8_t desktop_ops[] = {OP_ADD_COMMENT, OP_RMV_COMMENT};
    for (size_t i = 0; i < sizeof desktop_ops; i++) {
        req_vol_dir_path(g_rvol, CNID_ROOT, "hello.txt");
        for (int pad = 0; pad < 16; pad++)
            put8(0);
        ASSERT_EQ_INT((int)0xFFFFEC59u, (int)rcall(desktop_ops[i]));
    }

    // Opening the data fork fetches the file.
    uint16_t ref = 0;
    ASSERT_EQ_INT((int)ERR_OK, (int)ropen("hello.txt", 0x0001, &ref));
    ASSERT_EQ_INT(5, (int)host_size(path));
    req_reset();
    put8(0);
    put16(ref);
    ASSERT_EQ_INT((int)ERR_OK, (int)rcall(OP_CLOSE_FORK));

    // A folder is listed when it is enumerated.
    ASSERT_EQ_INT((int)ERR_OK, (int)renumerate("Sub", &n));
    ASSERT_EQ_INT(1, (int)n);

    // An archive that does not unpack is shown as its file, in its folder.
    ASSERT_EQ_INT((int)ERR_OK, (int)renumerate("Game", &n));
    ASSERT_EQ_INT(1, (int)n);
    snprintf(path, sizeof path, "%s/Game/Game.sit", g_cache);
    ASSERT_EQ_INT(28, (int)host_size(path));

    // The listing and the data stay in the cache: a later session is served
    // from it, with no request.
    uint32_t issued = afp_remote_requests_issued();
    stub_service_client[g_svc]->on_close(stub_service_ctx[g_svc], &g_call, REMOTE_SESSION);
    char err[192];
    ASSERT_EQ_INT(0, atalk_afp_server_remove("Archive", err, sizeof err));
    ASSERT_TRUE(atalk_afp_server_add("Archive", err, sizeof err) > 0);
    char uri[400];
    snprintf(uri, sizeof uri, "dir://%s", g_src);
    ASSERT_TRUE(afp_remote_volume_add("Archive", "Remote", uri, g_cache, err, sizeof err) >= 0);
    ASSERT_TRUE(stub_service_client[g_svc]->on_open(stub_service_ctx[g_svc], &g_call, REMOTE_SESSION));
    req_reset();
    put_pstr("AFPVersion 2.1");
    put_pstr("No User Authent");
    ASSERT_EQ_INT((int)ERR_OK, (int)rcall(OP_LOGIN));
    req_reset();
    put8(0);
    put16(0x0020);
    put_pstr("Remote");
    ASSERT_EQ_INT((int)ERR_OK, (int)rcall(OP_OPEN_VOL));
    g_rvol = rd16(g_reply + 2);
    ASSERT_EQ_INT((int)ERR_OK, (int)renumerate("", &n));
    ASSERT_EQ_INT(3, (int)n);
    ASSERT_EQ_INT((int)ERR_OK, (int)ropen("hello.txt", 0x0001, &ref));
    ASSERT_EQ_INT((int)issued, (int)afp_remote_requests_issued());
    req_reset();
    put8(0);
    put16(ref);
    ASSERT_EQ_INT((int)ERR_OK, (int)rcall(OP_CLOSE_FORK));
    remote_down();
    fixture_down();
}

TEST(a_command_waits_for_the_page_and_runs_again) {
    fixture_up("wait");
    remote_up("wait", "test://root");
    char dest[600];

    // The root is not here: the command is deferred and the page asked.
    uint16_t n = 0;
    ASSERT_EQ_INT((int)ASP_RESULT_DEFERRED, (int)renumerate("", &n));
    ASSERT_TRUE(strstr(stub_last_event, "\"event\":\"afp_remote_request\"") != NULL);
    ASSERT_TRUE(strstr(stub_last_event, "\"op\":\"list\"") != NULL);
    ASSERT_TRUE(strstr(stub_last_event, "\"uri\":\"test://root\"") != NULL);
    uint32_t id = last_request(dest, sizeof dest);
    uint32_t q_id;
    const char *op, *uri, *qdest;
    ASSERT_TRUE(afp_remote_request_at(0, &q_id, &op, &uri, &qdest)); // also listed for a page that missed it
    ASSERT_EQ_INT((int)id, (int)q_id);

    // Asked again while it is on its way: still deferred, no second request.
    uint32_t issued = afp_remote_requests_issued();
    ASSERT_EQ_INT((int)ASP_RESULT_DEFERRED, (int)renumerate("", &n));
    ASSERT_EQ_INT((int)issued, (int)afp_remote_requests_issued());

    // The page answers: the waiting commands run again, and now succeed.
    put_host_file(
        dest, "# a listing\nf\tdoc.txt\t42\t1000000000\tTEXT\tttxt\ttest://doc\nd\tFolder\t0\t0\t\t\ttest://folder\n"
              "f\tbad/name\t1\t0\t\t\ttest://bad\nx\tignored\t1\t0\t\t\ttest://x\n"
              // a provider cannot name host paths: dir:// is the core's own scheme
              "d\tHost\t0\t0\t\t\tdir:///etc\n");
    int retries = stub_retries;
    ASSERT_EQ_INT(0, afp_remote_complete(id, 0, ""));
    ASSERT_EQ_INT(retries + 1, stub_retries);
    ASSERT_EQ_INT(-EINVAL, afp_remote_complete(id, 0, "")); // answered once
    ASSERT_EQ_INT((int)ERR_OK, (int)renumerate("", &n));
    ASSERT_EQ_INT(3, (int)n); // doc.txt, Folder, bad-name -- not Host
    uint32_t len = 0;
    ASSERT_EQ_INT((int)ERR_OK, (int)rdata_len("doc.txt", &len));
    ASSERT_EQ_INT(42, (int)len);

    // The listed type and creator are the placeholder's Finder info.
    char path[600];
    snprintf(path, sizeof path, "%s/doc.txt", g_cache);
    afp_meta_t meta;
    ASSERT_TRUE(afp_meta_load(path, &meta) && meta.has_finder);
    ASSERT_EQ_INT(0, memcmp(meta.finder, "TEXTttxt", 8));

    // A fetch that fails fails the command that waited for it, once; the
    // next open asks again.
    ASSERT_EQ_INT((int)ASP_RESULT_DEFERRED, (int)ropen("doc.txt", 0x0001, NULL));
    ASSERT_TRUE(strstr(stub_last_event, "\"op\":\"fetch\"") != NULL);
    id = last_request(dest, sizeof dest);
    ASSERT_EQ_INT(0, afp_remote_complete(id, 1, "HTTP 404"));
    ASSERT_EQ_INT((int)ERR_MISC, (int)ropen("doc.txt", 0x0001, NULL));
    ASSERT_EQ_INT((int)ASP_RESULT_DEFERRED, (int)ropen("doc.txt", 0x0001, NULL));
    id = last_request(dest, sizeof dest);
    put_host_file(dest, "forty-two bytes of text, more or less ok\n");
    ASSERT_EQ_INT(0, afp_remote_complete(id, 0, ""));
    uint16_t ref = 0;
    ASSERT_EQ_INT((int)ERR_OK, (int)ropen("doc.txt", 0x0001, &ref));
    ASSERT_EQ_INT(41, (int)host_size(path));
    ASSERT_TRUE(afp_meta_load(path, &meta) && memcmp(meta.finder, "TEXTttxt", 8) == 0); // kept
    req_reset();
    put8(0);
    put16(ref);
    ASSERT_EQ_INT((int)ERR_OK, (int)rcall(OP_CLOSE_FORK));

    // An answer for a volume that went away is dropped.
    ASSERT_EQ_INT((int)ASP_RESULT_DEFERRED, (int)renumerate("Folder", &n));
    id = last_request(dest, sizeof dest);
    remote_down();
    ASSERT_EQ_INT(-EINVAL, afp_remote_complete(id + 1000, 0, ""));
    ASSERT_EQ_INT(0, afp_remote_complete(id, 0, ""));
    fixture_down();
}

// The page's provider names things "ia:item/...", with no "//": its
// entries are taken (the scheme is what precedes the ':'), and a dir:// one
// in its listing is not.
TEST(a_listing_takes_entries_of_its_own_scheme_only) {
    fixture_up("scheme");
    remote_up("scheme", "ia:item/Thing");
    char dest[600];
    uint16_t n = 0;
    ASSERT_EQ_INT((int)ASP_RESULT_DEFERRED, (int)renumerate("", &n));
    uint32_t id = last_request(dest, sizeof dest);
    put_host_file(dest, "f\tRead Me\t18\t1000000000\tTEXT\tttxt\tia:file/Thing/Read%20Me\n"
                        "d\tHost\t0\t0\t\t\tdir:///etc\n");
    ASSERT_EQ_INT(0, afp_remote_complete(id, 0, ""));
    ASSERT_EQ_INT((int)ERR_OK, (int)renumerate("", &n));
    ASSERT_EQ_INT(1, (int)n);
    remote_down();
    fixture_down();
}

int main(void) {
    // The server is the network's, made once; it serves the plugged-in
    // connection's sessions -- here, one connection for the whole run.
    ASSERT_TRUE((g_srv = atalk_server_init()) != NULL);
    g_link = afp_link_new(NULL);
    stub_afp_link = g_link;
    RUN(vol_parms_report_real_sizes_and_dates);
    RUN(vol_parms_hold_an_afp20_session_below_1_gb);
    RUN(vol_space_keeps_the_used_fraction_above_the_ceiling);
    RUN(set_vol_parms_persists_the_backup_date);
    RUN(the_volume_record_migrates_and_keeps_its_creation_date);
    RUN(a_fixed_size_metadata_change_patches_the_sidecar_in_place);

    RUN(set_parms_finds_finder_info_behind_every_preceding_bit);
    RUN(set_parms_round_trips_dates_and_write_through_mtime);
    RUN(locked_attribute_blocks_delete_and_rename);
    RUN(write_inhibit_blocks_opening_a_fork_for_writing);
    RUN(set_parms_rejects_read_only_bits);
    RUN(set_dir_parms_accepts_owner_group_and_rights);

    RUN(cnid_survives_rename_move_and_is_never_reused);
    RUN(folder_renames_where_directories_cannot_be_renamed);
    RUN(cnids_persist_across_a_share_remove_and_readd);
    RUN(catalog_survives_a_torn_tail_record);
    RUN(out_of_band_files_are_adopted_on_first_touch);
    RUN(catalog_module_reconstructs_paths_and_sweeps_stale_entries);

    RUN(enumerate_lists_every_entry_of_a_large_directory);
    RUN(enumerate_pages_are_served_from_a_snapshot);
    RUN(enumerate_hides_sidecars_and_the_control_directory);
    RUN(enumerate_lists_host_dotfiles_but_not_sidecars);
    RUN(enumerate_rejects_an_empty_bitmap);

    RUN(file_id_lifecycle);
    RUN(create_id_refuses_directories_and_missing_files);
    RUN(exchange_files_moves_contents_and_keeps_ids_with_names);
    RUN(exchange_files_keeps_an_open_fork_pointed_at_its_bytes);
    RUN(cat_search_matches_on_name_and_resumes_from_cat_position);
    RUN(cat_search_partial_name_matches_several);
    RUN(cat_search_compares_dates_before_2000_as_signed);
    RUN(cat_search_finds_files_never_listed);
    RUN(cat_search_parses_find_files_request);
    RUN(cat_search_rejects_criteria_it_cannot_serve);
    RUN(server_message_round_trips_and_raises_an_attention);
    RUN(afp_21_commands_are_refused_on_a_20_session);
    RUN(login_negotiates_a_known_version_and_uam);

    RUN(open_fork_deny_matrix);
    RUN(deny_conflict_still_returns_the_file_parameters);
    RUN(byte_range_locks_report_overlap_and_release_on_close);
    RUN(two_opens_of_one_fork_see_each_other_writes);
    RUN(resource_fork_round_trips_through_the_sidecar);
    RUN(set_fork_parms_truncates_and_flush_persists);
    RUN(write_may_be_partial_and_reports_where_it_stopped);
    RUN(read_past_end_of_fork_is_eof);
    RUN(fork_refnums_are_never_reused_while_held);
    RUN(commands_need_an_open_logged_in_session);
    RUN(get_srvr_info_is_not_a_command);
    RUN(the_status_block_has_a_volume_icon);
    RUN(a_disabled_server_takes_no_sessions);
    RUN(new_names_cannot_leave_the_share);
    RUN(pathnames_separate_elements_with_nuls);
    RUN(path_type_and_length_are_checked);
    RUN(names_are_macroman_on_the_wire_and_utf8_on_the_host);
    RUN(host_paths_are_joined_from_real_names_only);
    RUN(forks_belong_to_the_session_that_opened_them);
    RUN(volume_ids_belong_to_the_sessions_that_opened_them);
    RUN(desktop_refnums_belong_to_their_session);
    RUN(open_forks_report_their_live_length_in_every_reply);
    RUN(a_command_refused_for_reply_room_has_no_effect);
    RUN(a_short_icon_bitmap_is_refused);
    RUN(every_icon_reads_back_its_own_bitmap);
    RUN(a_reopened_store_keeps_every_icon_bitmap);
    RUN(a_withdrawn_volume_takes_its_listings_with_it);
    RUN(closing_a_volume_keeps_the_sessions_listings_on_others);
    RUN(get_user_info_never_writes_past_the_reply_buffer);
    RUN(a_fork_never_grows_past_the_volume_ceiling);
    RUN(the_icon_store_is_bounded);
    RUN(a_listing_in_progress_is_not_evicted_first);
    RUN(get_icon_returns_at_most_the_length_asked);
    RUN(comments_follow_the_pad_the_pathname_needs);
    RUN(cat_search_resumes_without_losing_a_match);
    RUN(enumerate_start_index_counts_the_kinds_asked_for);
    RUN(remove_appl_of_a_missing_application_removes_nothing);
    RUN(open_dir_accepts_an_empty_pathname);
    RUN(the_catalog_keeps_what_is_written_after_a_torn_tail);
    RUN(the_desktop_keeps_what_is_written_after_a_torn_tail);
    RUN(a_rewritten_icon_does_not_grow_the_log);
    RUN(the_catalog_index_follows_every_change);
    RUN(a_directory_too_large_to_page_is_refused_whole);
    RUN(sidecars_and_the_volume_record_are_replaced_whole);
    RUN(a_server_rename_that_cannot_be_published_changes_nothing);
    RUN(long_names_are_shortened_and_found_again);
    RUN(names_are_case_insensitive_and_diacritical_sensitive);
    RUN(listings_are_ordered_by_folded_mac_name);
    RUN(a_path_from_the_roots_parent_starts_with_the_volume_name);
    RUN(a_listing_numbers_its_entries_in_name_order);
    RUN(a_listing_sorts_long_names_by_folded_mac_name);

    RUN(icons_survive_a_share_reopen);
    RUN(appl_mapping_is_cnid_keyed_and_survives_a_rename);
    RUN(comments_live_in_the_sidecar_and_follow_the_file);

    RUN(golden_error_codes_per_command);
    RUN(hard_create_that_cannot_open_the_file_keeps_its_sidecar);
    RUN(create_resets_data_and_sidecar);
    RUN(copy_file_copies_both_forks_and_refuses_an_existing_destination);
    RUN(get_srvr_parms_lists_every_volume);

    RUN(volume_add_reports_the_real_reason_it_failed);
    RUN(stats_track_commands_bytes_and_error_codes);
    RUN(disabling_the_server_refuses_commands);
    RUN(server_name_and_versions_are_readable_and_settable);

    RUN(meta_round_trips_every_entry_and_drops_an_empty_sidecar);
    RUN(meta_streams_a_fork_without_holding_it_in_memory);
    RUN(meta_hides_the_names_that_back_server_state);
    RUN(meta_time_conversions_round_trip);
    RUN(desktop_store_reopens_and_prunes);

    RUN(a_second_server_keeps_its_own_volumes);
    RUN(a_zips_archives_are_opened_with_it);
    RUN(a_remote_volume_is_listed_and_fetched_on_demand_and_refuses_changes);
    RUN(a_command_waits_for_the_page_and_runs_again);
    RUN(a_listing_takes_entries_of_its_own_scheme_only);

    fprintf(stderr, "All AFP tests passed\n");
    return 0;
}
