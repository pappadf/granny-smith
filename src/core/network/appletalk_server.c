// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// appletalk_server.c
// AFP file server over AppleTalk ASP/ATP protocols: the command handlers and
// their dispatch.  The volume table and server identity are in afp_volume.c,
// the parameter-area codec in afp_params.c, FPEnumerate in afp_enum.c.
//
// The wire reference is docs/internals/core/network/appletalk_server.md; the AFP 2.1
// additions (FPGetSrvrMsg, the file-ID calls, FPExchangeFiles, FPCatSearch)
// follow Apple's AppleTalk Filing Protocol v2.1/2.2 specification (AppleShare IP
// 6.3 Developer's Kit, 1999).  Persistent server state lives in three
// companion modules — afp_catalog.c (CNIDs), afp_desktop.c (icons and APPL
// mappings) and afp_meta.c (per-file AppleDouble metadata) — while open
// forks, deny modes and byte-range locks live in afp_fork.c.

#include "afp_internal.h"

#include "afp_catalog.h"
#include "afp_desktop.h"
#include "afp_fork.h"
#include "afp_meta.h"
#include "afp_remote.h"
#include "afp_server.h"
#include "afp_wire.h"
#include "appledouble.h"
#include "appletalk.h"
#include "appletalk_asp.h"
#include "appletalk_internal.h"
#include "atalk_id.h"
#include "common.h"
#include "gs_assert.h"
#include "log.h"
#include "macroman.h"
#include "vbuf.h"
#include "job/job.h" // EMU_THREAD_CHECK

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/time.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

// Logging for this module uses the same category as appletalk.c
LOG_CLASS(atalk_afp);

// Events (log.h): each AFP call is a span, inside the ASP command that
// carried it.  `cmd` is the opcode, named from the command table;
// `result` indexes s_afp_results (afp_result_index).
static const char *s_afp_cmds[257]; // filled from k_afp_command_handlers; NULL-terminated
static const char *const s_afp_results[] = {"NoErr",
                                            "AccessDenied",
                                            "AuthContinue",
                                            "BadUAM",
                                            "BadVersNum",
                                            "BitmapErr",
                                            "CantMove",
                                            "DenyConflict",
                                            "DirNotEmpty",
                                            "DiskFull",
                                            "EOFErr",
                                            "FileBusy",
                                            "FlatVol",
                                            "ItemNotFound",
                                            "LockErr",
                                            "MiscErr",
                                            "NoMoreLocks",
                                            "NoServer",
                                            "ObjectExists",
                                            "ObjectNotFound",
                                            "ParamErr",
                                            "RangeNotLocked",
                                            "RangeOverlap",
                                            "SessClosed",
                                            "UserNotAuth",
                                            "CallNotSupported",
                                            "ObjectTypeErr",
                                            "TooManyFilesOpen",
                                            "ServerGoingDown",
                                            "CantRename",
                                            "DirNotFound",
                                            "IconTypeError",
                                            "VolLocked",
                                            "ObjectLocked",
                                            "ContainsSharedErr",
                                            "IDNotFound",
                                            "IDExists",
                                            "DiffVolErr",
                                            "CatalogChanged",
                                            "SameObjectErr",
                                            "BadIDErr",
                                            "deferred",
                                            NULL};
#define AFP_RESULT_DEFERRED_INDEX 41
LOG_EVENT_EX(afp_ev_call, atalk_afp, 3, "call", LOG_BEGIN,
             (.from = "src", .to = "dst", .doc = "An AFP call, workstation to server; ends with done"),
             "{cmd} sess={sess} len={bytes}", F_U16(sess), F_ENUM(cmd, s_afp_cmds), F_U32(bytes), F_U8(src), F_U8(dst))
LOG_EVENT_EX(afp_ev_done, atalk_afp, 3, "done", LOG_END,
             (.from = "src", .to = "dst", .doc = "An AFP call's result and reply size, server to workstation"),
             "{cmd} {result} reply={bytes}", F_U16(sess), F_ENUM(cmd, s_afp_cmds), F_ENUM(result, s_afp_results),
             F_U32(bytes), F_U8(src), F_U8(dst))

// The index of an AFP result code in s_afp_results (the code itself when
// it is not there)
static unsigned afp_result_index(uint32_t r) {
    if (r == AFPERR_NoErr)
        return 0;
    if (r == ASP_RESULT_DEFERRED)
        return AFP_RESULT_DEFERRED_INDEX;
    int32_t code = (int32_t)r;
    if (code <= -5000 && code > -5000 - (AFP_RESULT_DEFERRED_INDEX - 1))
        return (unsigned)(1 + (-5000 - code));
    return r;
}

// Emit a short hex dump at LOG level 2 for AFP request/response payloads
void afp_log_hex(const char *label, const uint8_t *buf, int len) {
    // Gated: formatted only when level 2 prints (FPEnumerate calls this on
    // every request and reply)
    log_hex(log_local_gate(), NULL, 2, label ? label : "AFP hex", buf, len > 0 ? (size_t)len : 0, AFP_LOG_HEX_MAX);
}

// ============================================================================
// Per-command context and shared resolution
// ============================================================================

typedef uint32_t (*afp_command_handler_fn)(afp_req_t *r);

// What a session must have done before a command is served.
// The zero value is the common case, so the table names only the exceptions.
typedef enum {
    AFP_GATE_LOGIN = 0, // a logged-in session
    AFP_GATE_SESSION, // any open session: FPLogin and FPLoginCont
    AFP_GATE_21, // a session logged in at AFP 2.1: the 2.1 calls
} afp_gate_t;

typedef struct {
    uint8_t opcode;
    const char *name;
    afp_command_handler_fn handler;
    afp_gate_t gate;
} afp_command_handler_t;

// === Sessions, at the AFP level ===============================================
//
// ASP owns the session -- its id, its node, its liveness; the server owns what
// the session has done in AFP: whether it has logged in, and at which version.
// A record is made when ASP opens the session (the client's on_open) and
// dropped when it closes.  Commands used to be served to any session id,
// logged in or not, including ids that never existed.

typedef enum { AFP_SESS_OPEN, AFP_SESS_LOGGED_IN } afp_sess_state_t;

typedef struct {
    bool in_use;
    uint16_t ref;
    afp_sess_state_t state;
    char version[24]; // negotiated at FPLogin
} afp_session_t;

// The AFP server's part of a machine's connection (atalk_conn_t): what the
// sessions with that Mac have done in AFP -- their login state, the forks
// they hold open and their FPEnumerate snapshots.
struct afp_link {
    struct atalk_conn *conn; // the connection the sessions are on
    afp_session_t sessions[AFP_MAX_SESSIONS];
    afp_fork_table_t forks;
    afp_enum_table_t *enums;
};

static afp_session_t *afp_session(afp_link_t *link, uint16_t ref) {
    if (!link)
        return NULL;
    for (int i = 0; i < AFP_MAX_SESSIONS; i++)
        if (link->sessions[i].in_use && link->sessions[i].ref == ref)
            return &link->sessions[i];
    return NULL;
}

// The link a handler's session is on: its sessions are in it, as its forks are
static afp_link_t *afp_ctx_link(const afp_ctx_t *ctx) {
    return ctx && ctx->forks ? (afp_link_t *)(void *)((char *)ctx->forks - offsetof(afp_link_t, forks)) : NULL;
}

static void afp_session_release(afp_link_t *link, uint16_t session_id);

bool afp_session_opened(afp_server_t *srv, afp_link_t *link, uint16_t session_ref) {
    if (!srv || !srv->enabled || !link)
        return false; // a disabled server takes no new sessions
    if (afp_session(link, session_ref))
        return true;
    for (int i = 0; i < AFP_MAX_SESSIONS; i++)
        if (!link->sessions[i].in_use) {
            memset(&link->sessions[i], 0, sizeof(link->sessions[i]));
            link->sessions[i].in_use = true;
            link->sessions[i].ref = session_ref;
            link->sessions[i].state = AFP_SESS_OPEN;
            return true;
        }
    return false;
}

const char *afp_session_version(afp_link_t *link, uint16_t session_ref) {
    afp_session_t *s = afp_session(link, session_ref);
    return s ? s->version : NULL;
}

// True when this session negotiated AFP 2.1, which is what gates the 2.1
// capability advertising as well as the 2.1 commands themselves.
static bool afp_session_is_21(const afp_ctx_t *ctx) {
    afp_session_t *s = ctx ? afp_session(afp_ctx_link(ctx), ctx->session_id) : NULL;
    return s && s->state == AFP_SESS_LOGGED_IN && strcmp(s->version, "AFPVersion 2.1") == 0;
}

// Resolve the (Volume ID, Directory ID, Pathname) triple every catalog call
// carries into a volume plus a volume-relative path.  Returns an AFP result
// code; AFPERR_NoErr means `*out_vol` / `out_rel` are usable.
uint32_t afp_resolve_target(const afp_ctx_t *ctx, uint16_t vol_id, uint32_t dir_id, const afp_path_t *path,
                            vol_t **out_vol, char *out_rel, size_t rel_cap) {
    vol_t *vol = afp_session_vol(ctx, vol_id);
    if (!vol)
        return AFPERR_ParamErr; // unknown, or not opened by this session
    // Directory ID 1 is the root's parent, and a path from it starts with the
    // volume's name (Inside AppleTalk 13-26, the eighth example); the rest
    // resolves from the root.  System 7's AppleShare client asks this way.
    afp_path_t from_root;
    if (dir_id == AFP_CNID_ROOT_PARENT) {
        int start = (path && path->len > 0 && path->bytes[0] == 0) ? 1 : 0;
        int end = start;
        while (path && end < path->len && path->bytes[end] != 0)
            end++;
        uint8_t mac[AFP_MAX_NAME];
        int n = afp_mac_name(vol->name, mac, sizeof(mac));
        if (!path || end == start || afp_fold_cmp(path->bytes + start, (size_t)(end - start), mac, (size_t)n) != 0)
            return AFPERR_ObjectNotFound;
        from_root.len = path->len - end;
        memcpy(from_root.bytes, path->bytes + end, (size_t)from_root.len);
        path = &from_root;
        dir_id = AFP_CNID_ROOT;
    }
    char base[AFP_MAX_REL_PATH];
    if (!afp_dir_rel_path(vol, dir_id, base, sizeof(base)))
        return AFPERR_DirNotFound;
    if (!afp_walk_path(vol, base, path, out_rel, rel_cap))
        return AFPERR_ParamErr;
    if (out_vol)
        *out_vol = vol;
    return AFPERR_NoErr;
}

uint32_t afp_decode_target(const afp_req_t *r, int path_at, vol_t **out_vol, char *out_rel, size_t rel_cap, int *next) {
    afp_path_t path;
    int end = (r->in_len >= 7) ? afp_read_path(r->in, r->in_len, path_at, &path) : -1;
    if (end < 0)
        return AFPERR_ParamErr;
    uint32_t rc = afp_resolve_target(r->ctx, RD_BE16(r->in + 1), RD_BE32(r->in + 3), &path, out_vol, out_rel, rel_cap);
    if (rc == AFPERR_NoErr && next)
        *next = end;
    return rc;
}

// Map a fork-layer status onto the AFP result code the client expects.
static uint32_t afp_fork_status_to_err(afp_fork_status_t st) {
    switch (st) {
    case AFP_FORK_OK:
        return AFPERR_NoErr;
    case AFP_FORK_DENY_CONFLICT:
        return AFPERR_DenyConflict;
    case AFP_FORK_ACCESS_DENIED:
        return AFPERR_AccessDenied;
    case AFP_FORK_TOO_MANY:
        return AFPERR_TooManyFilesOpen;
    case AFP_FORK_NO_MORE_LOCKS:
        return AFPERR_NoMoreLocks;
    case AFP_FORK_LOCK_ERR:
        return AFPERR_LockErr;
    case AFP_FORK_RANGE_OVERLAP:
        return AFPERR_RangeOverlap;
    case AFP_FORK_RANGE_NOT_LOCKED:
        return AFPERR_RangeNotLocked;
    case AFP_FORK_DISK_FULL:
        return AFPERR_DiskFull;
    case AFP_FORK_PARAM_ERR:
        return AFPERR_ParamErr;
    default:
        return AFPERR_MiscErr;
    }
}

// The fork a request's OForkRefNum (offset 1) names, for this session and with
// the access the command needs.  ParamErr for a refnum the session did not
// open -- another session's included (Inside AppleTalk ch. 13).
static uint32_t afp_fork_from_req(const afp_req_t *r, uint16_t need_access, afp_fork_t **out) {
    if (r->in_len < 3)
        return AFPERR_ParamErr;
    afp_fork_t *fk = afp_fork_find(r->ctx->forks, RD_BE16(r->in + 1), r->ctx->session_id);
    if (!fk)
        return AFPERR_ParamErr;
    if ((afp_fork_access_mode(fk) & need_access) != need_access)
        return AFPERR_AccessDenied;
    *out = fk;
    return AFPERR_NoErr;
}

// True when an object's persisted attributes forbid a mutation.  `bit` is the
// inhibit being tested (AFP_ATTR_DELETEINHIBIT / RENAMEINHIBIT / WRITEINHIBIT).
static bool afp_inhibited(const char *host_path, uint16_t bit) {
    afp_meta_t meta;
    if (!afp_meta_load(host_path, &meta) || !meta.has_attrs)
        return false;
    return (meta.attrs & bit) != 0;
}

// ============================================================================
// Server-level commands
// ============================================================================

// FPGetSrvrParms (0x10) — server time plus the volume list.
static uint32_t afp_cmd_get_srvr_parms(afp_req_t *r) {
    int count = 0;
    for (int i = 0; i < AFP_MAX_VOLUMES; i++)
        if (r->ctx->srv->vols[i].in_use)
            count++;

    WR_BE32(r->out, afp_unix_time_to_afp(time(NULL)));
    int pos = 4;
    int count_at = pos++;
    int listed = 0;
    for (int i = 0; i < AFP_MAX_VOLUMES; i++) {
        if (!r->ctx->srv->vols[i].in_use)
            continue;
        // The name is listed whole: atalk_afp_volume_add holds it to
        // AFP_VOL_NAME_MAX, so FPOpenVol finds it under the same name.
        uint8_t name[255];
        size_t n = (size_t)afp_mac_name(r->ctx->srv->vols[i].name, name, sizeof(name));
        if (pos + 2 + (int)n > r->out_max)
            break;
        r->out[pos++] = 0x00; // flags: no volume password, not configured
        r->out[pos++] = (uint8_t)n;
        memcpy(&r->out[pos], name, n);
        pos += (int)n;
        listed++;
    }
    r->out[count_at] = (uint8_t)listed; // the entries that follow, not the volumes held
    r->out_len = pos;
    LOG(10, "AFP FPGetSrvrParms: numvols=%d listed=%d reply=%d", count, listed, pos);
    return AFPERR_NoErr;
}

// FPGetVolParms (0x11)
static uint32_t afp_cmd_get_vol_parms(afp_req_t *r) {
    if (r->in_len < 5)
        return AFPERR_ParamErr;
    uint16_t vol_id = RD_BE16(r->in + 1);
    uint16_t bitmap = RD_BE16(r->in + 3);
    vol_t *v = afp_session_vol(r->ctx, vol_id);
    if (!v)
        return AFPERR_ParamErr;
    int produced = afp_write_vol_param_block(v, &bitmap, r->out, r->out_max, afp_session_is_21(r->ctx));
    if (produced <= 0)
        return AFPERR_ParamErr;
    r->out_len = produced;
    LOG(10, "AFP FPGetVolParms: vol=0x%04X bitmap=0x%04X reply=%d", vol_id, bitmap, produced);
    return AFPERR_NoErr;
}

// FPOpenVol (0x18)
static uint32_t afp_cmd_open_vol(afp_req_t *r) {
    if (r->in_len < 4)
        return AFPERR_ParamErr;
    afp_log_hex("AFP FPOpenVol req", r->in, r->in_len);
    uint16_t bitmap = RD_BE16(r->in + 1);
    char mac_name[33];
    int pos = afp_read_pstring(r->in, r->in_len, 3, mac_name, sizeof(mac_name));
    if (pos < 0)
        return AFPERR_ParamErr;
    char vol_name[33 * 3 + 1];
    if (!macroman_name_to_host((const uint8_t *)mac_name, strlen(mac_name), vol_name, sizeof(vol_name)))
        return AFPERR_ObjectNotFound;

    vol_t *v = find_vol_by_name(r->ctx->srv, vol_name);
    if (!v)
        return AFPERR_ObjectNotFound;
    // The client must get the volume ID back to address anything on it.
    bitmap |= 0x0020;
    int written = afp_write_vol_param_block(v, &bitmap, r->out, r->out_max, afp_session_is_21(r->ctx));
    if (written <= 0)
        return AFPERR_ParamErr;
    session_set_add(&v->open_by, r->ctx->session_id);
    r->out_len = written;
    LOG(2, "AFP FPOpenVol: '%s' volId=0x%04X bitmap=0x%04X reply=%d (session 0x%04X)", v->name, v->vol_id, bitmap,
        written, r->ctx->session_id);
    afp_log_hex("AFP FPOpenVol resp", r->out, written);
    return AFPERR_NoErr;
}

// FPCloseVol (0x02)
static uint32_t afp_cmd_close_vol(afp_req_t *r) {
    if (r->in_len < 3)
        return AFPERR_ParamErr;
    uint16_t vol_id = RD_BE16(r->in + 1);
    vol_t *v = afp_session_vol(r->ctx, vol_id);
    if (!v)
        return AFPERR_ParamErr;
    session_set_remove(&v->open_by, r->ctx->session_id);
    enum_snapshots_drop(r->ctx->enums, r->ctx->session_id, v->vol_id); // this volume's only
    LOG(10, "AFP FPCloseVol: volId=0x%04X", vol_id);
    return AFPERR_NoErr;
}

// FPSetVolParms (0x20) — only the backup date is settable, and it is now
// persisted in the volume's control record instead of being dropped.
static uint32_t afp_cmd_set_vol_parms(afp_req_t *r) {
    if (r->in_len < 5)
        return AFPERR_ParamErr;
    uint16_t vol_id = RD_BE16(r->in + 1);
    uint16_t bitmap = RD_BE16(r->in + 3);
    vol_t *v = afp_session_vol(r->ctx, vol_id);
    if (!v)
        return AFPERR_ParamErr;
    if (bitmap & ~0x0010u)
        return AFPERR_BitmapErr; // backup date is the only settable parameter
    if (r->in_len < 9)
        return AFPERR_ParamErr;
    v->backup_date = RD_BE32(r->in + 5);
    vol_record_store(v);
    LOG(10, "AFP FPSetVolParms: vol=0x%04X backupDate=%u", vol_id, v->backup_date);
    return AFPERR_NoErr;
}

// FPLogin (0x12) — guest-only, but the negotiated version is remembered so
// FPGetSrvrMsg and the other 2.1 calls can gate on it.
static uint32_t afp_cmd_login(afp_req_t *r) {
    if (r->in_len < 2)
        return AFPERR_ParamErr;
    char ver[64];
    int pos = afp_read_pstring(r->in, r->in_len, 0, ver, sizeof(ver));
    if (pos < 0)
        return AFPERR_ParamErr;
    char uam[64];
    if (afp_read_pstring(r->in, r->in_len, pos, uam, sizeof(uam)) < 0)
        return AFPERR_ParamErr;
    LOG(10, "AFP FPLogin: version='%s' uam='%s'", ver, uam);

    bool ver_ok = false;
    int n_versions = 0;
    const char *const *versions = atalk_afp_versions(&n_versions);
    for (int i = 0; i < n_versions; i++)
        if (strcmp(ver, versions[i]) == 0)
            ver_ok = true;
    // Every attempt leaves one line at level 2, accepted or not -- the
    // record of who logged in that a real UAM would build on.
    if (!ver_ok) {
        LOG(2, "AFP login refused: session 0x%04X version '%s' uam '%s': BadVersNum", r->ctx->session_id, ver, uam);
        return AFPERR_BadVersNum;
    }
    if (strcmp(uam, "No User Authent") != 0) {
        LOG(2, "AFP login refused: session 0x%04X version '%s' uam '%s': BadUAM", r->ctx->session_id, ver, uam);
        return AFPERR_BadUAM;
    }
    LOG(2, "AFP login: session 0x%04X version '%s' as guest", r->ctx->session_id, ver);
    afp_session_t *s = afp_session(afp_ctx_link(r->ctx), r->ctx->session_id);
    if (s) {
        s->state = AFP_SESS_LOGGED_IN;
        snprintf(s->version, sizeof(s->version), "%.*s", (int)sizeof(s->version) - 1, ver);
    }
    WR_BE16(r->out, 0x0000); // guest login carries no user ID
    r->out_len = 2;
    return AFPERR_NoErr;
}

// FPLoginCont (0x13) — unreachable while the only UAM is "No User Authent".
static uint32_t afp_cmd_login_cont(afp_req_t *r) {
    (void)r;
    LOG(10, "AFP FPLoginCont: rejected (no multi-step UAM)");
    return AFPERR_ParamErr;
}

// FPLogout (0x14) — drop everything this session held.
static uint32_t afp_cmd_logout(afp_req_t *r) {
    afp_session_release(afp_ctx_link(r->ctx), r->ctx->session_id);
    // Logged out: the session stays open, but serves nothing until it logs in
    // again.  It used to keep its version and go on working.
    afp_session_t *s = afp_session(afp_ctx_link(r->ctx), r->ctx->session_id);
    if (s) {
        s->state = AFP_SESS_OPEN;
        s->version[0] = '\0';
    }
    LOG(2, "AFP FPLogout: session 0x%04X", r->ctx->session_id);
    return AFPERR_NoErr;
}

// FPChangePassword (0x24) — correct answer for a guest-only server.
static uint32_t afp_cmd_change_password(afp_req_t *r) {
    (void)r;
    return AFPERR_CallNotSupported;
}

// FPMapID (0x15) / FPMapName (0x16) / FPGetUserInfo (0x25) — a consistent
// single-user fiction; appletalk_server.md §5 says where a real user database
// would plug in.
static uint32_t afp_cmd_map_id(afp_req_t *r) {
    if (r->in_len < 5)
        return AFPERR_ParamErr;
    uint8_t subfunc = r->in[0];
    uint32_t id = RD_BE32(r->in + 1);
    const char *name = (id == 0) ? "" : (subfunc == 1 ? "guest" : "staff");
    uint8_t name_len = (uint8_t)strlen(name); // "", "guest" or "staff": a Pascal length cannot overflow
    r->out[0] = name_len;
    if (name_len)
        memcpy(r->out + 1, name, name_len);
    r->out_len = 1 + (int)name_len;
    return AFPERR_NoErr;
}

static uint32_t afp_cmd_map_name(afp_req_t *r) {
    if (r->in_len < 1)
        return AFPERR_ParamErr;
    WR_BE32(r->out, 0); // every name maps to the guest ID
    r->out_len = 4;
    return AFPERR_NoErr;
}

static uint32_t afp_cmd_get_user_info(afp_req_t *r) {
    if (r->in_len < 5)
        return AFPERR_ParamErr;
    uint16_t bitmap = (r->in_len >= 7) ? RD_BE16(r->in + 5) : 0x0003;
    if (bitmap & ~0x0003u)
        return AFPERR_BitmapErr;
    int p = 0;
    WR_BE16(r->out + p, bitmap);
    p += 2;
    if (bitmap & 0x0001) {
        WR_BE32(r->out + p, 0);
        p += 4;
    }
    if (bitmap & 0x0002) {
        WR_BE32(r->out + p, 0);
        p += 4;
    }
    r->out_len = p;
    return AFPERR_NoErr;
}

// FPGetSrvrMsg (0x26) — AFP 2.1.  MsgType 0 = logon, 1 = server; the bitmap
// currently selects only the message string itself (AFP_21_22 p. 55).
static uint32_t afp_cmd_get_srvr_msg(afp_req_t *r) {
    if (r->in_len < 5)
        return AFPERR_ParamErr;
    uint16_t msg_type = RD_BE16(r->in + 1);
    uint16_t bitmap = RD_BE16(r->in + 3);
    if (bitmap & ~0x0001u)
        return AFPERR_BitmapErr;
    if (msg_type > 1)
        return AFPERR_ParamErr;

    uint8_t msg[AFP_META_COMMENT_MAX];
    size_t len = (size_t)afp_mac_text(r->ctx->srv->message, msg, sizeof(msg));
    WR_BE16(r->out + 0, msg_type);
    WR_BE16(r->out + 2, bitmap);
    r->out[4] = (uint8_t)len;
    if (len)
        memcpy(r->out + 5, msg, len);
    r->out_len = 5 + (int)len;
    LOG(10, "AFP FPGetSrvrMsg: type=%u len=%zu", msg_type, len);
    return AFPERR_NoErr;
}

// ============================================================================
// Directory and parameter commands
// ============================================================================

// FPOpenDir (0x19)
static uint32_t afp_cmd_open_dir(afp_req_t *r) {
    if (r->in_len < 9) // Pad VolumeID DirectoryID PathType, and an empty pathname
        return AFPERR_ParamErr;

    vol_t *vol = NULL;
    char target_rel[AFP_MAX_REL_PATH];
    uint32_t rc = afp_decode_target(r, 7, &vol, target_rel, sizeof(target_rel), NULL);
    if (rc != AFPERR_NoErr)
        return rc;
    struct stat st;
    if (!afp_stat_path(vol, target_rel, &st))
        return AFPERR_ObjectNotFound;
    if (!S_ISDIR(st.st_mode))
        return AFPERR_ObjectTypeErr;
    const afp_cat_entry_t *entry = afp_entry_for(vol, target_rel);
    if (!entry)
        return AFPERR_MiscErr;
    WR_BE32(r->out, entry->cnid);
    r->out_len = 4;
    LOG(10, "AFP FPOpenDir: vol=0x%04X parent=0x%08X path='%s' → cnid=0x%08X", vol->vol_id, RD_BE32(r->in + 3),
        target_rel[0] ? target_rel : "<root>", entry->cnid);
    return AFPERR_NoErr;
}

// FPCloseDir (0x03) — the server holds no per-open directory state; the call
// exists so a client can retire a Directory ID it no longer needs.
static uint32_t afp_cmd_close_dir(afp_req_t *r) {
    if (r->in_len < 7)
        return AFPERR_ParamErr;
    uint16_t vol_id = RD_BE16(r->in + 1);
    uint32_t dir_id = RD_BE32(r->in + 3);
    vol_t *vol = afp_session_vol(r->ctx, vol_id);
    if (!vol)
        return AFPERR_ParamErr;
    if (dir_id != 0 && dir_id != AFP_CNID_ROOT && !afp_catalog_find(vol->catalog, dir_id))
        return AFPERR_ParamErr;
    return AFPERR_NoErr;
}

// FPGetFileDirParms (0x22)
static uint32_t afp_cmd_get_file_dir_parms(afp_req_t *r) {
    if (r->in_len < 11)
        return AFPERR_ParamErr;
    afp_log_hex("AFP FPGetFileDirParms req", r->in, r->in_len);
    uint16_t file_bm = RD_BE16(r->in + 7);
    uint16_t dir_bm = RD_BE16(r->in + 9);
    if (file_bm == 0 && dir_bm == 0)
        return AFPERR_BitmapErr;

    vol_t *vol = NULL;
    char target_rel[AFP_MAX_REL_PATH];
    uint32_t rc = afp_decode_target(r, 11, &vol, target_rel, sizeof(target_rel), NULL);
    if (rc != AFPERR_NoErr)
        return rc;
    struct stat st;
    if (!afp_stat_path(vol, target_rel, &st))
        return AFPERR_ObjectNotFound;
    bool is_dir = S_ISDIR(st.st_mode);
    WR_BE16(r->out + 0, file_bm);
    WR_BE16(r->out + 2, dir_bm);
    // The FileDir byte: bit 7 set for a directory, clear for a file -- which
    // of the two bitmaps the parameters that follow obey -- then a pad byte.
    r->out[4] = is_dir ? 0x80 : 0x00;
    r->out[5] = 0x00;
    int vpos = afp_emit_params(is_dir, vol, target_rel, &st, is_dir ? dir_bm : file_bm, r->out, 6, r->out_max);
    if (vpos < 0)
        return AFPERR_ParamErr;
    r->out_len = vpos;
    afp_log_hex("AFP FPGetFileDirParms resp", r->out, vpos);
    LOG(2, "AFP FPGetFileDirParms: vol=0x%04X type=%s path='%s' reply=%d", vol->vol_id, is_dir ? "dir" : "file",
        target_rel[0] ? target_rel : "<root>", vpos);
    return AFPERR_NoErr;
}

// Apply the attributes word from an FPSet*Parms call.  Bit 15 (Set/Clear)
// selects whether the named bits are set or cleared, and the same bit applies
// to all of them (appletalk_server.md FPSetFileParms details).
static void afp_apply_attribute_word(afp_meta_t *meta, uint16_t word) {
    bool set = (word & AFP_ATTR_SETCLEAR) != 0;
    uint16_t mask = (uint16_t)(word & AFP_ATTR_PERSISTED);
    uint16_t cur = meta->has_attrs ? meta->attrs : 0;
    meta->attrs = set ? (uint16_t)(cur | mask) : (uint16_t)(cur & ~mask);
    meta->has_attrs = true;
}

// FPSetFileParms / FPSetDirParms / FPSetFileDirParms (0x1D/0x1E/0x23).
// The parameter block is walked bit by bit through the same width table the
// read path uses, so a Finder Info field preceded by dates lands at the right
// offset — the old hand-rolled 0..4 switch mis-computed exactly that case.
static uint32_t afp_parse_set_parms(const afp_req_t *r) {
    if (r->in_len < 9)
        return AFPERR_ParamErr;
    uint16_t bitmap = RD_BE16(r->in + 7);

    vol_t *vol = NULL;
    char target_rel[AFP_MAX_REL_PATH];
    int pos = 0;
    uint32_t rc = afp_decode_target(r, 9, &vol, target_rel, sizeof(target_rel), &pos);
    if (rc != AFPERR_NoErr)
        return rc;
    struct stat st;
    if (!afp_stat_path(vol, target_rel, &st))
        return AFPERR_ObjectNotFound;
    bool is_dir = S_ISDIR(st.st_mode);
    char full[PATH_MAX];
    if (!afp_host_path(vol, target_rel, full, sizeof(full)))
        return AFPERR_ParamErr;

    // Only the settable bits may appear; the rest are read-only parameters.
    const uint16_t settable = (1u << 0) | (1u << 2) | (1u << 3) | (1u << 4) | (1u << 5) | (1u << 13);
    if (bitmap == 0 || (bitmap & ~settable))
        return AFPERR_BitmapErr;

    // A null byte may follow the pathname to align the parameter block on an
    // even boundary of the AFP command block.  Rather than re-deriving that
    // boundary (our buffer starts one byte past the opcode), detect the pad
    // from the byte count the bitmap accounts for.
    int need = afp_fixed_param_len(is_dir, bitmap);
    int avail = r->in_len - pos;
    if (avail == need + 1)
        pos++;
    else if (avail < need)
        return AFPERR_ParamErr;

    afp_meta_t meta;
    afp_meta_load(full, &meta);
    bool touched = false;
    bool set_mtime = false;
    uint32_t new_mtime = 0;

    for (int bit = 0; bit < 16; bit++) {
        if (!(bitmap & (1u << bit)))
            continue;
        int width = afp_param_field_width(is_dir, bit);
        if (width == 0)
            continue;
        if (pos + width > r->in_len)
            return AFPERR_ParamErr;
        const uint8_t *field = r->in + pos;
        pos += width;
        switch (bit) {
        case 0: // Attributes
            afp_apply_attribute_word(&meta, RD_BE16(field));
            touched = true;
            break;
        case 2: // Creation date
            meta.create_date = RD_BE32(field);
            meta.has_dates = true;
            touched = true;
            break;
        case 3: // Modification date — written through to the host too
            new_mtime = RD_BE32(field);
            set_mtime = true;
            meta.modify_date = new_mtime;
            meta.has_dates = true;
            touched = true;
            break;
        case 4: // Backup date
            meta.backup_date = RD_BE32(field);
            meta.has_dates = true;
            touched = true;
            break;
        case 5: // Finder Info
            memcpy(meta.finder, field, AFP_META_FINDER_SIZE);
            meta.has_finder = true;
            touched = true;
            break;
        case 13: // ProDOS info — accepted and ignored, as a Mac server does
            break;
        default:
            break;
        }
    }

    if (touched) {
        if (!meta.has_dates) {
            meta.create_date = afp_unix_time_to_afp(st.st_mtime);
            meta.modify_date = afp_unix_time_to_afp(st.st_mtime);
            meta.backup_date = AFP_DATE_NEVER;
        }
        if (afp_meta_update(full, &meta) != 0) {
            LOG(1, "AFP SetParms: cannot write metadata for '%s'", target_rel);
            return AFPERR_AccessDenied;
        }
    }
    if (set_mtime) {
        // Keep the host and the Mac in agreement about the modification time.
        struct timeval times[2];
        int64_t secs = afp_meta_time_to_unix(new_mtime);
        times[0].tv_sec = (time_t)secs;
        times[0].tv_usec = 0;
        times[1] = times[0];
        if (utimes(full, times) != 0)
            LOG(2, "AFP SetParms: utimes('%s') failed (%s)", target_rel, strerror(errno));
    }
    LOG(2, "AFP SetParms: vol=0x%04X bitmap=0x%04X path='%s'", vol->vol_id, bitmap,
        target_rel[0] ? target_rel : "<root>");
    return AFPERR_NoErr;
}

static uint32_t afp_cmd_set_file_parms(afp_req_t *r) {
    return afp_parse_set_parms(r);
}

static uint32_t afp_cmd_set_dir_parms(afp_req_t *r) {
    return afp_parse_set_parms(r);
}

static uint32_t afp_cmd_set_file_dir_parms(afp_req_t *r) {
    return afp_parse_set_parms(r);
}

// ============================================================================
// Fork commands
// ============================================================================

// FPOpenFork (0x1A)
static uint32_t afp_cmd_open_fork(afp_req_t *r) {
    if (r->in_len < 12)
        return AFPERR_ParamErr;
    bool is_resource = (r->in[0] & 0x80) != 0;
    uint16_t vol_id = RD_BE16(r->in + 1);
    uint16_t bitmap = RD_BE16(r->in + 7);
    uint16_t access_mode = RD_BE16(r->in + 9);

    vol_t *vol = NULL;
    char target_rel[AFP_MAX_REL_PATH];
    uint32_t rc = afp_decode_target(r, 11, &vol, target_rel, sizeof(target_rel), NULL);
    if (rc != AFPERR_NoErr)
        return rc;
    struct stat st;
    if (!afp_stat_path(vol, target_rel, &st))
        return AFPERR_ObjectNotFound;
    if (S_ISDIR(st.st_mode))
        return AFPERR_ObjectTypeErr;
    // A remote file's data -- and, from a source that has them, its forks --
    // arrive before either fork opens; the command waits for them.
    if (!afp_remote_need_file(vol, target_rel))
        return AFPERR_MiscErr; // deferred, or failed: the dispatcher says which
    if (!afp_stat_path(vol, target_rel, &st))
        return AFPERR_ObjectNotFound;
    char full[PATH_MAX];
    if (!afp_host_path(vol, target_rel, full, sizeof(full)))
        return AFPERR_ParamErr;
    // A WriteInhibit file may still be read, never written.
    if ((access_mode & AFP_ACCESS_WRITE) && afp_inhibited(full, AFP_ATTR_WRITEINHIBIT))
        return AFPERR_AccessDenied;

    afp_fork_t *fk = NULL;
    afp_fork_status_t st_open =
        afp_fork_open(r->ctx->forks, vol_id, r->ctx->session_id, full, target_rel, is_resource, access_mode, &fk);
    // On DenyConflict the client still gets the file parameters, so it can
    // work out whether it is the holder (Inside AppleTalk ch. 13, FPOpenFork).
    if (st_open != AFP_FORK_OK && st_open != AFP_FORK_DENY_CONFLICT)
        return afp_fork_status_to_err(st_open);

    afp_catalog_resolve_path(vol->catalog, target_rel, true, false);
    WR_BE16(r->out + 0, bitmap);
    WR_BE16(r->out + 2, fk ? afp_fork_ref(fk) : 0);
    int p = afp_emit_params(false, vol, target_rel, &st, bitmap, r->out, 4, r->out_max);
    if (p < 0) {
        if (fk)
            afp_fork_close(fk);
        return AFPERR_ParamErr;
    }
    r->out_len = p;
    if (st_open == AFP_FORK_DENY_CONFLICT) {
        LOG(2, "AFP FPOpenFork: deny conflict on '%s' (%s)", target_rel, is_resource ? "rsrc" : "data");
        return AFPERR_DenyConflict;
    }
    LOG(2, "AFP FPOpenFork: vol=0x%04X %s path='%s' → ref=0x%04X reply=%d", vol_id, is_resource ? "rsrc" : "data",
        target_rel, afp_fork_ref(fk), p);
    return AFPERR_NoErr;
}

// FPCloseFork (0x04)
static uint32_t afp_cmd_close_fork(afp_req_t *r) {
    afp_fork_t *fk = NULL;
    uint32_t rc = afp_fork_from_req(r, 0, &fk);
    if (rc != AFPERR_NoErr)
        return rc;
    afp_fork_close(fk);
    return AFPERR_NoErr;
}

// FPRead (0x1B)
static uint32_t afp_cmd_read(afp_req_t *r) {
    if (r->in_len < 11)
        return AFPERR_ParamErr;
    uint32_t offset = RD_BE32(r->in + 3);
    uint32_t req_count = RD_BE32(r->in + 7);
    uint8_t newline_mask = (r->in_len > 11) ? r->in[11] : 0;
    uint8_t newline_char = (r->in_len > 12) ? r->in[12] : 0;

    afp_fork_t *fk = NULL;
    uint32_t rc = afp_fork_from_req(r, AFP_ACCESS_READ, &fk);
    if (rc != AFPERR_NoErr)
        return rc;

    // Nothing asked for is nothing read, wherever it starts: the AppleShare
    // client passes a zero-length FSRead on (an application that reads a file
    // to its end and then reads 0 bytes more expects noErr, as from a disk).
    if (req_count == 0) {
        r->out_len = 0;
        return AFPERR_NoErr;
    }
    uint32_t fork_len = afp_fork_length(fk);
    if (offset >= fork_len)
        return AFPERR_EOFErr;
    uint32_t to_read = req_count;
    if (to_read > fork_len - offset)
        to_read = fork_len - offset;
    if (to_read > (uint32_t)r->out_max)
        to_read = (uint32_t)r->out_max;

    uint32_t got = 0;
    afp_fork_status_t st = afp_fork_read(fk, offset, to_read, r->out, &got);
    if (st != AFP_FORK_OK)
        return afp_fork_status_to_err(st);

    // Newline mode: stop at the first byte matching under the mask.
    if (newline_mask) {
        for (uint32_t i = 0; i < got; i++) {
            if ((r->out[i] & newline_mask) == (newline_char & newline_mask)) {
                got = i + 1;
                break;
            }
        }
    }
    r->ctx->srv->stats.bytes_read += got;
    r->out_len = (int)got;
    LOG(2, "AFP FPRead: ref=0x%04X off=%u req=%u got=%u", afp_fork_ref(fk), offset, req_count, got);
    if (got < req_count && offset + got >= fork_len)
        return AFPERR_EOFErr;
    return AFPERR_NoErr;
}

// FPWrite (0x21) — the payload follows the 11-byte parameter header.
static uint32_t afp_cmd_write(afp_req_t *r) {
    if (r->in_len < 11)
        return AFPERR_ParamErr;
    bool from_end = (r->in[0] & 0x80) != 0;
    uint32_t offset = RD_BE32(r->in + 3);
    uint32_t req_count = RD_BE32(r->in + 7);

    afp_fork_t *fk = NULL;
    uint32_t rc = afp_fork_from_req(r, AFP_ACCESS_WRITE, &fk);
    if (rc != AFPERR_NoErr)
        return rc;

    const uint8_t *payload = r->in + 11;
    uint32_t payload_len = (uint32_t)(r->in_len - 11);
    // A partial write is legal: the transport may split a large write across
    // ASP requests, and the reply's LastWritten is exactly how the client
    // learns where to resume (appletalk_server.md FPWrite details).  What is
    // not legal is a non-zero ReqCount carrying no payload at all — that is a
    // truncated request, and writing nothing while reporting success would
    // stall the client forever.
    if (req_count > 0 && payload_len == 0)
        return AFPERR_ParamErr;
    uint32_t to_write = payload_len < req_count ? payload_len : req_count;

    uint32_t start = offset;
    if (from_end) {
        uint32_t len = afp_fork_length(fk);
        int64_t abs = (int64_t)len + (int32_t)offset;
        if (abs < 0)
            return AFPERR_ParamErr;
        start = (uint32_t)abs;
    }

    uint32_t written = 0;
    afp_fork_status_t st = afp_fork_write(fk, start, payload, to_write, &written);
    if (st != AFP_FORK_OK)
        return afp_fork_status_to_err(st);
    r->ctx->srv->stats.bytes_written += written;
    WR_BE32(r->out, start + written);
    r->out_len = 4;
    LOG(2, "AFP FPWrite: ref=0x%04X off=%u req=%u wrote=%u", afp_fork_ref(fk), start, req_count, written);
    return AFPERR_NoErr;
}

// FPGetForkParms (0x0E)
static uint32_t afp_cmd_get_fork_parms(afp_req_t *r) {
    if (r->in_len < 5)
        return AFPERR_ParamErr;
    uint16_t bitmap = RD_BE16(r->in + 3);
    afp_fork_t *fk = NULL;
    uint32_t rc = afp_fork_from_req(r, 0, &fk);
    if (rc != AFPERR_NoErr)
        return rc;
    vol_t *vol = find_vol_by_id(r->ctx->srv, afp_fork_vol_id(fk));
    if (!vol)
        return AFPERR_ParamErr;
    struct stat st;
    if (stat(afp_fork_host_path(fk), &st) != 0)
        return AFPERR_ObjectNotFound;

    WR_BE16(r->out + 0, bitmap);
    int p = afp_emit_params(false, vol, afp_fork_rel_path(fk), &st, bitmap, r->out, 2, r->out_max);
    if (p < 0)
        return AFPERR_ParamErr;
    r->out_len = p;
    return AFPERR_NoErr;
}

// FPSetForkParms (0x1F) — the only settable parameter is the fork length.
static uint32_t afp_cmd_set_fork_parms(afp_req_t *r) {
    if (r->in_len < 9)
        return AFPERR_ParamErr;
    uint16_t bitmap = RD_BE16(r->in + 3);
    afp_fork_t *fk = NULL;
    uint32_t rc = afp_fork_from_req(r, 0, &fk);
    if (rc != AFPERR_NoErr)
        return rc;
    // The one length bit that names the fork the refnum opened: bit 9 for a
    // data fork, bit 10 for a resource fork.  Any other bit, or the other
    // fork's, is BitmapErr (as Netatalk answers); either bit used to
    // truncate the handle's own fork.
    uint16_t own_bit = afp_fork_is_resource(fk) ? (1u << 10) : (1u << 9);
    if (bitmap != own_bit)
        return AFPERR_BitmapErr;
    uint32_t new_len = RD_BE32(r->in + 5);
    afp_fork_status_t st = afp_fork_truncate(fk, new_len);
    if (st != AFP_FORK_OK)
        return afp_fork_status_to_err(st);
    LOG(10, "AFP FPSetForkParms: ref=0x%04X len=%u", afp_fork_ref(fk), new_len);
    return AFPERR_NoErr;
}

// FPFlush (0x0A)
static uint32_t afp_cmd_flush(afp_req_t *r) {
    if (r->in_len < 3)
        return AFPERR_ParamErr;
    uint16_t vol_id = RD_BE16(r->in + 1);
    if (!afp_session_vol(r->ctx, vol_id))
        return AFPERR_ParamErr;
    afp_fork_flush_volume(vol_id);
    return AFPERR_NoErr;
}

// FPFlushFork (0x0B)
static uint32_t afp_cmd_flush_fork(afp_req_t *r) {
    afp_fork_t *fk = NULL;
    uint32_t rc = afp_fork_from_req(r, 0, &fk);
    if (rc != AFPERR_NoErr)
        return rc;
    afp_fork_flush(fk);
    return AFPERR_NoErr;
}

// FPByteRangeLock (0x01) — real ranges now, checked against every other open
// of the same fork.
static uint32_t afp_cmd_byte_range_lock(afp_req_t *r) {
    if (r->in_len < 11)
        return AFPERR_ParamErr;
    uint8_t flag = r->in[0];
    bool unlock = (flag & 0x01) != 0; // bit 0: 0 = lock, 1 = unlock
    bool end_relative = (flag & 0x80) != 0; // bit 7: offset measured from EOF
    int32_t offset = (int32_t)RD_BE32(r->in + 3);
    uint32_t length = RD_BE32(r->in + 7);

    afp_fork_t *fk = NULL;
    uint32_t rc = afp_fork_from_req(r, 0, &fk);
    if (rc != AFPERR_NoErr)
        return rc;
    uint32_t range_start = 0;
    afp_fork_status_t st = afp_fork_range_lock(fk, unlock, end_relative, offset, length, &range_start);
    if (st != AFP_FORK_OK)
        return afp_fork_status_to_err(st);
    WR_BE32(r->out, range_start);
    r->out_len = 4;
    LOG(10, "AFP FPByteRangeLock: ref=0x%04X %s start=%u len=%u", afp_fork_ref(fk), unlock ? "unlock" : "lock",
        range_start, length);
    return AFPERR_NoErr;
}

// ============================================================================
// File and directory mutations
// ============================================================================

// Move a file's AppleDouble sidecar alongside it.  True when it moved or
// there was none to move; false leaves it where it was.
static bool afp_sidecar_rename(const char *old_full, const char *new_full) {
    char old_sc[PATH_MAX], new_sc[PATH_MAX];
    if (!afp_meta_sidecar_path(old_full, old_sc, sizeof(old_sc)) ||
        !afp_meta_sidecar_path(new_full, new_sc, sizeof(new_sc)))
        return false;
    return rename(old_sc, new_sc) == 0 || errno == ENOENT;
}

// Remove a file's AppleDouble sidecar.  True when it is gone, or never was.
static bool afp_sidecar_remove(const char *full) {
    char sidecar[PATH_MAX];
    if (!afp_meta_sidecar_path(full, sidecar, sizeof(sidecar)))
        return false;
    return remove(sidecar) == 0 || errno == ENOENT;
}

// Move every entry of directory `from` into the existing directory `to`,
// renaming files and, where a subdirectory will not rename, recreating it
// and moving its entries the same way.  Sidecars are ordinary files and go
// with their entries.  0 on success, a negative errno with errno set when an entry would
// not move (what moved before it stays moved).
int afp_move_entries(const char *from, const char *to) {
    DIR *dir = opendir(from);
    if (!dir)
        return -EIO;
    // Collect the names first: renaming entries out of a directory while
    // reading it may skip some
    char **names = NULL;
    size_t n = 0, cap = 0;
    struct dirent *ent;
    int rc = 0;
    while ((ent = readdir(dir)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
            continue;
        char **grown = gs_grow(names, &cap, n + 1, sizeof(*names), 16);
        if (!grown) {
            rc = -1;
            errno = ENOMEM;
            break;
        }
        names = grown;
        if (!(names[n] = strdup(ent->d_name))) {
            rc = -1;
            errno = ENOMEM;
            break;
        }
        n++;
    }
    closedir(dir);
    for (size_t i = 0; i < n && rc == 0; i++) {
        char a[PATH_MAX], b[PATH_MAX];
        if ((size_t)snprintf(a, sizeof a, "%s/%s", from, names[i]) >= sizeof a ||
            (size_t)snprintf(b, sizeof b, "%s/%s", to, names[i]) >= sizeof b) {
            errno = ENAMETOOLONG;
            rc = -1;
            break;
        }
        if (rename(a, b) == 0)
            continue;
        struct stat st;
        if (stat(a, &st) != 0 || !S_ISDIR(st.st_mode)) {
            rc = -1;
            break;
        }
        // A subdirectory that will not rename: recreate it and move its entries
        if ((mkdir(b, 0755) != 0 && errno != EEXIST) || afp_move_entries(a, b) != 0 || rmdir(a) != 0)
            rc = -1;
    }
    int err = errno;
    for (size_t i = 0; i < n; i++)
        free(names[i]);
    free(names);
    errno = err;
    return rc;
}

// Rename a directory on a backend that renames files only (WasmFS's OPFS
// backend, S1018-23): create `new_full`, move the entries into it and remove
// `old_full`.  On failure the entries are moved back.  0 on success, a negative errno with
// errno set.
static int afp_rename_dir_by_entries(const char *old_full, const char *new_full) {
    if (mkdir(new_full, 0755) != 0)
        return -EIO;
    if (afp_move_entries(old_full, new_full) == 0 && rmdir(old_full) == 0)
        return 0;
    int err = errno;
    if (afp_move_entries(new_full, old_full) != 0 || rmdir(new_full) != 0)
        LOG(1, "AFP: moving '%s' to '%s' failed (%s), and moving its contents back failed", old_full, new_full,
            strerror(err));
    errno = err;
    return -EIO;
}

// rename(), and for a directory the filesystem will not rename, the move
// entry by entry.  0 on success, a negative errno with errno set.
static int afp_rename_path(const char *old_full, const char *new_full) {
    if (rename(old_full, new_full) == 0)
        return 0;
    int err = errno;
    struct stat st;
    if (stat(old_full, &st) != 0 || !S_ISDIR(st.st_mode) || stat(new_full, &st) == 0) {
        errno = err;
        return -EIO;
    }
    return afp_rename_dir_by_entries(old_full, new_full);
}

// Rename a file or directory and its sidecar together: the data first, then
// the sidecar, and when the sidecar cannot follow, the data is put back, so
// no file is left apart from its resource fork and Finder Info.  False, with
// nothing moved, on failure (and a log line if even the undo failed).
static bool afp_rename_with_sidecar(const char *old_full, const char *new_full) {
    if (afp_rename_path(old_full, new_full) != 0)
        return false;
    if (afp_sidecar_rename(old_full, new_full))
        return true;
    int err = errno;
    if (afp_rename_path(new_full, old_full) != 0)
        LOG(1, "AFP: '%s' moved to '%s' but its sidecar did not (%s), and moving it back failed", old_full, new_full,
            strerror(err));
    errno = err;
    return false;
}

// FPCreateDir (0x06)
static uint32_t afp_cmd_create_dir(afp_req_t *r) {
    if (r->in_len < 8)
        return AFPERR_ParamErr;

    vol_t *vol = NULL;
    char target_rel[AFP_MAX_REL_PATH];
    uint32_t rc = afp_decode_target(r, 7, &vol, target_rel, sizeof(target_rel), NULL);
    if (rc != AFPERR_NoErr)
        return rc;
    if (!target_rel[0])
        return AFPERR_ParamErr;
    char full[PATH_MAX];
    if (!afp_host_path(vol, target_rel, full, sizeof(full)))
        return AFPERR_ParamErr;
    struct stat st;
    if (stat(full, &st) == 0)
        return AFPERR_ObjectExists;
    if (mkdir(full, 0755) != 0)
        return errno == ENOSPC ? AFPERR_DiskFull : AFPERR_AccessDenied;

    char parent_rel[AFP_MAX_REL_PATH];
    afp_extract_parent(target_rel, parent_rel, sizeof(parent_rel));
    const afp_cat_entry_t *parent = afp_entry_for(vol, parent_rel);
    uint32_t parent_cnid = parent ? parent->cnid : AFP_CNID_ROOT;
    const afp_cat_entry_t *entry = afp_catalog_add(vol->catalog, parent_cnid, afp_last_component(target_rel), true);
    if (!entry)
        return AFPERR_MiscErr;
    afp_vol_touch(vol);
    WR_BE32(r->out, entry->cnid);
    r->out_len = 4;
    LOG(10, "AFP FPCreateDir: '%s' → cnid=0x%08X", target_rel, entry->cnid);
    return AFPERR_NoErr;
}

// FPCreateFile (0x07) — flag bit 7 selects a hard create (overwrite).
static uint32_t afp_cmd_create_file(afp_req_t *r) {
    if (r->in_len < 8)
        return AFPERR_ParamErr;
    bool hard_create = (r->in[0] & 0x80) != 0;

    vol_t *vol = NULL;
    char target_rel[AFP_MAX_REL_PATH];
    uint32_t rc = afp_decode_target(r, 7, &vol, target_rel, sizeof(target_rel), NULL);
    if (rc != AFPERR_NoErr)
        return rc;
    if (!target_rel[0])
        return AFPERR_ParamErr;
    char full[PATH_MAX];
    if (!afp_host_path(vol, target_rel, full, sizeof(full)))
        return AFPERR_ParamErr;

    struct stat st;
    bool exists = stat(full, &st) == 0;
    if (exists && S_ISDIR(st.st_mode))
        return AFPERR_ObjectTypeErr;
    if (exists) {
        if (!hard_create)
            return AFPERR_ObjectExists;
        if (afp_fork_path_busy(full))
            return AFPERR_FileBusy;
        if (afp_inhibited(full, AFP_ATTR_WRITEINHIBIT))
            return AFPERR_ObjectLocked;
    }
    // A create resets the file completely, metadata included.  The data file
    // is opened first, without truncating it: when that fails (a read-only
    // host file, a full disk) the old file keeps its data and its sidecar --
    // resource fork and Finder Info -- untouched.  A soft create is O_EXCL, so
    // a file made between the stat and here is neither overwritten nor
    // stripped of its sidecar.  O_NONBLOCK keeps a FIFO at the name from
    // stalling the worker thread.  (A symlink at the name of a hard create is
    // followed, as every symlink in a share is: appletalk_server.md §4.)
    int flags = O_WRONLY | O_NONBLOCK | (exists ? O_CREAT : O_CREAT | O_EXCL);
    int fd = open(full, flags, 0644);
    if (fd < 0)
        return errno == EEXIST ? AFPERR_ObjectExists : errno == ENOSPC ? AFPERR_DiskFull : AFPERR_AccessDenied;
    // Only now the sidecar goes (a hard create's, or one a deletion left
    // behind), then the data: a file is never left truncated under its old
    // resource fork.
    if (!afp_sidecar_remove(full)) {
        close(fd);
        if (!exists)
            unlink(full); // the soft create made it: leave nothing behind
        return AFPERR_AccessDenied;
    }
    if (exists && ftruncate(fd, 0) != 0) {
        int err = errno;
        close(fd);
        return err == ENOSPC ? AFPERR_DiskFull : AFPERR_AccessDenied;
    }
    close(fd);

    // A newly created file gets its dates from the server clock and a backup
    // date of "never" (appletalk_server.md FPCreateFile details).
    afp_meta_t meta;
    memset(&meta, 0, sizeof(meta));
    meta.has_dates = true;
    meta.create_date = afp_unix_time_to_afp(time(NULL));
    meta.modify_date = meta.create_date;
    meta.backup_date = AFP_DATE_NEVER;
    afp_meta_update(full, &meta);

    char parent_rel[AFP_MAX_REL_PATH];
    afp_extract_parent(target_rel, parent_rel, sizeof(parent_rel));
    const afp_cat_entry_t *parent = afp_entry_for(vol, parent_rel);
    uint32_t parent_cnid = parent ? parent->cnid : AFP_CNID_ROOT;
    afp_catalog_add(vol->catalog, parent_cnid, afp_last_component(target_rel), false);
    afp_vol_touch(vol);
    LOG(10, "AFP FPCreateFile: '%s' hard=%d", target_rel, hard_create ? 1 : 0);
    return AFPERR_NoErr;
}

// FPDelete (0x08)
static uint32_t afp_cmd_delete(afp_req_t *r) {
    if (r->in_len < 8)
        return AFPERR_ParamErr;

    vol_t *vol = NULL;
    char target_rel[AFP_MAX_REL_PATH];
    uint32_t rc = afp_decode_target(r, 7, &vol, target_rel, sizeof(target_rel), NULL);
    if (rc != AFPERR_NoErr)
        return rc;
    if (!target_rel[0])
        return AFPERR_AccessDenied; // the volume root is not deletable
    char full[PATH_MAX];
    if (!afp_host_path(vol, target_rel, full, sizeof(full)))
        return AFPERR_ParamErr;
    struct stat st;
    if (stat(full, &st) != 0)
        return AFPERR_ObjectNotFound;
    if (afp_inhibited(full, AFP_ATTR_DELETEINHIBIT))
        return AFPERR_ObjectLocked;

    if (S_ISDIR(st.st_mode)) {
        // Emptiness is judged the way a client sees the directory: sidecars
        // and the control directory are metadata, not files.
        DIR *dir = opendir(full);
        if (!dir)
            return AFPERR_AccessDenied;
        bool empty = true;
        struct dirent *ent;
        while ((ent = readdir(dir)) != NULL) {
            if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
                continue;
            if (afp_meta_is_hidden(ent->d_name))
                continue;
            empty = false;
            break;
        }
        if (!empty) {
            closedir(dir);
            return AFPERR_DirNotEmpty;
        }
        rewinddir(dir);
        while ((ent = readdir(dir)) != NULL) {
            if (!afp_meta_is_hidden(ent->d_name))
                continue;
            char child_rel[AFP_MAX_REL_PATH], child[PATH_MAX];
            if (afp_build_child_path(target_rel, ent->d_name, child_rel, sizeof(child_rel)) &&
                afp_host_path(vol, child_rel, child, sizeof(child)))
                remove(child);
        }
        closedir(dir);
        if (rmdir(full) != 0)
            return AFPERR_AccessDenied;
    } else {
        // A file with any fork open is busy; the client must close it first.
        if (afp_fork_path_busy(full))
            return AFPERR_FileBusy;
        if (unlink(full) != 0)
            return AFPERR_AccessDenied;
        // A sidecar left behind is hidden but not harmless: a file created
        // under the name would inherit its fork.  FPCreateFile clears one;
        // a failure here is logged.
        if (!afp_sidecar_remove(full))
            LOG(1, "AFP FPDelete: '%s' deleted, but not its sidecar (%s)", target_rel, strerror(errno));
    }

    const afp_cat_entry_t *entry = afp_catalog_resolve_path(vol->catalog, target_rel, false, false);
    if (entry)
        afp_catalog_remove(vol->catalog, entry->cnid);
    afp_vol_touch(vol);
    LOG(10, "AFP FPDelete: '%s' (%s)", target_rel, S_ISDIR(st.st_mode) ? "dir" : "file");
    return AFPERR_NoErr;
}

// FPRename (0x1C) — same parent, new name; the CNID is preserved.
static uint32_t afp_cmd_rename(afp_req_t *r) {
    if (r->in_len < 8)
        return AFPERR_ParamErr;
    uint16_t vol_id = RD_BE16(r->in + 1);
    uint32_t dir_id = RD_BE32(r->in + 3);
    afp_path_t old_name;
    int pos = afp_read_path(r->in, r->in_len, 7, &old_name);
    if (pos < 0 || pos >= r->in_len)
        return AFPERR_ParamErr;
    // The new name is one element, decoded like any other: "..", a name with a
    // separator in it, or one of the server's own names is a bad NewName.  It
    // went straight into a host path join, so "../../x" renamed a file out of
    // the share.
    afp_path_t new_path;
    char new_name[AFP_MAX_NAME * 3 + 1];
    if (afp_read_path(r->in, r->in_len, pos, &new_path) < 0 || !afp_parse_leaf(&new_path, new_name, sizeof(new_name)))
        return AFPERR_ParamErr;

    vol_t *vol = NULL;
    char old_rel[AFP_MAX_REL_PATH];
    uint32_t rc = afp_resolve_target(r->ctx, vol_id, dir_id, &old_name, &vol, old_rel, sizeof(old_rel));
    if (rc != AFPERR_NoErr)
        return rc;
    if (!old_rel[0])
        return AFPERR_CantRename; // renaming the volume itself is not supported
    char old_full[PATH_MAX];
    if (!afp_host_path(vol, old_rel, old_full, sizeof(old_full)))
        return AFPERR_ParamErr;
    struct stat st;
    if (stat(old_full, &st) != 0)
        return AFPERR_ObjectNotFound;
    if (afp_inhibited(old_full, AFP_ATTR_RENAMEINHIBIT))
        return AFPERR_ObjectLocked;

    char parent_rel[AFP_MAX_REL_PATH];
    afp_extract_parent(old_rel, parent_rel, sizeof(parent_rel));
    char new_rel[AFP_MAX_REL_PATH];
    if (!afp_build_child_path(parent_rel, new_name, new_rel, sizeof(new_rel)))
        return AFPERR_ParamErr;
    char new_full[PATH_MAX];
    if (!afp_host_path(vol, new_rel, new_full, sizeof(new_full)))
        return AFPERR_ParamErr;
    if (strcmp(old_rel, new_rel) == 0)
        return AFPERR_NoErr;
    if (afp_name_taken(vol, parent_rel, new_name, old_rel))
        return AFPERR_ObjectExists;
    if (!afp_rename_with_sidecar(old_full, new_full))
        return AFPERR_CantRename;
    afp_fork_repoint(old_full, new_full, new_rel);

    const afp_cat_entry_t *entry = afp_catalog_resolve_path(vol->catalog, old_rel, true, S_ISDIR(st.st_mode));
    if (entry)
        afp_catalog_rename(vol->catalog, entry->cnid, afp_last_component(new_rel));

    afp_vol_touch(vol);
    LOG(10, "AFP FPRename: '%s' → '%s'", old_rel, new_rel);
    return AFPERR_NoErr;
}

// FPMoveAndRename (0x17) — new parent and optionally a new name; the CNID and
// every descendant CNID survive the move.
static uint32_t afp_cmd_move_and_rename(afp_req_t *r) {
    if (r->in_len < 12)
        return AFPERR_ParamErr;
    uint16_t vol_id = RD_BE16(r->in + 1);
    uint32_t src_dir_id = RD_BE32(r->in + 3);
    uint32_t dst_dir_id = RD_BE32(r->in + 7);
    afp_path_t src_path;
    int pos = afp_read_path(r->in, r->in_len, 11, &src_path);
    if (pos < 0 || pos >= r->in_len)
        return AFPERR_ParamErr;
    afp_path_t dst_path;
    pos = afp_read_path(r->in, r->in_len, pos, &dst_path);
    if (pos < 0)
        return AFPERR_ParamErr;
    // An optional new name, checked like FPRename's.
    char new_name[AFP_MAX_NAME * 3 + 1] = "";
    if (pos < r->in_len) {
        afp_path_t new_path;
        if (afp_read_path(r->in, r->in_len, pos, &new_path) < 0)
            return AFPERR_ParamErr;
        if (new_path.len > 0 && !afp_parse_leaf(&new_path, new_name, sizeof(new_name)))
            return AFPERR_ParamErr;
    }

    vol_t *vol = NULL;
    char src_rel[AFP_MAX_REL_PATH];
    uint32_t rc = afp_resolve_target(r->ctx, vol_id, src_dir_id, &src_path, &vol, src_rel, sizeof(src_rel));
    if (rc != AFPERR_NoErr)
        return rc;
    if (!src_rel[0])
        return AFPERR_CantMove;
    char dst_dir_rel[AFP_MAX_REL_PATH];
    rc = afp_resolve_target(r->ctx, vol_id, dst_dir_id, &dst_path, &vol, dst_dir_rel, sizeof(dst_dir_rel));
    if (rc != AFPERR_NoErr)
        return rc;

    char src_full[PATH_MAX];
    if (!afp_host_path(vol, src_rel, src_full, sizeof(src_full)))
        return AFPERR_ParamErr;
    struct stat st;
    if (stat(src_full, &st) != 0)
        return AFPERR_ObjectNotFound;
    if (afp_inhibited(src_full, AFP_ATTR_RENAMEINHIBIT))
        return AFPERR_ObjectLocked;

    const char *final_name = new_name[0] ? new_name : afp_last_component(src_rel);
    if (!final_name)
        return AFPERR_ParamErr;
    char dst_rel[AFP_MAX_REL_PATH];
    if (!afp_build_child_path(dst_dir_rel, final_name, dst_rel, sizeof(dst_rel)))
        return AFPERR_ParamErr;
    // Moving a directory into itself would detach the subtree.
    if (S_ISDIR(st.st_mode) && strncmp(dst_rel, src_rel, strlen(src_rel)) == 0 &&
        (dst_rel[strlen(src_rel)] == '/' || dst_rel[strlen(src_rel)] == '\0'))
        return AFPERR_CantMove;
    char dst_full[PATH_MAX];
    if (!afp_host_path(vol, dst_rel, dst_full, sizeof(dst_full)))
        return AFPERR_ParamErr;
    if (afp_name_taken(vol, dst_dir_rel, final_name, src_rel))
        return AFPERR_ObjectExists;
    if (!afp_rename_with_sidecar(src_full, dst_full))
        return AFPERR_CantMove;
    afp_fork_repoint(src_full, dst_full, dst_rel);

    // Resolve both ends to CNIDs before mutating: adoption can grow the
    // catalog and invalidate an entry pointer taken before it.
    const afp_cat_entry_t *entry = afp_catalog_resolve_path(vol->catalog, src_rel, true, S_ISDIR(st.st_mode));
    uint32_t moved_cnid = entry ? entry->cnid : 0;
    const afp_cat_entry_t *new_parent = afp_entry_for(vol, dst_dir_rel);
    uint32_t new_parent_cnid = new_parent ? new_parent->cnid : AFP_CNID_ROOT;
    if (moved_cnid)
        afp_catalog_move(vol->catalog, moved_cnid, new_parent_cnid, final_name);
    afp_vol_touch(vol);
    LOG(10, "AFP FPMoveAndRename: '%s' → '%s'", src_rel, dst_rel);
    return AFPERR_NoErr;
}

// Copy one host file's bytes.  Returns an AFP result code.  The copy is
// synced before it is reported done -- the client takes NoErr as "the copy
// exists" -- and it runs to completion on the worker thread: a large file
// stalls the machine for as long as the host takes to copy it (forks are
// capped at 2 GB, AFP_FORK_MAX_LENGTH).
static uint32_t afp_copy_bytes(const char *src, const char *dst) {
    switch (afp_file_copy(src, dst, true)) {
    case AFP_COPY_OK:
        return AFPERR_NoErr;
    case AFP_COPY_NO_SOURCE:
        return AFPERR_ObjectNotFound;
    case AFP_COPY_NO_DEST:
        return AFPERR_AccessDenied;
    default:
        remove(dst);
        return AFPERR_DiskFull;
    }
}

// FPCopyFile (0x05) — a server-side copy of both forks and all metadata.
static uint32_t afp_cmd_copy_file(afp_req_t *r) {
    if (r->in_len < 14)
        return AFPERR_ParamErr;
    // Pad(1) SrcVolID(2) SrcDirID(4) DstVolID(2) DstDirID(4) — the two volume
    // IDs are not adjacent; the source's directory ID sits between them.
    uint16_t src_vol_id = RD_BE16(r->in + 1);
    uint32_t src_dir = RD_BE32(r->in + 3);
    uint16_t dst_vol_id = RD_BE16(r->in + 7);
    uint32_t dst_dir = RD_BE32(r->in + 9);
    afp_path_t src_name;
    int pos = afp_read_path(r->in, r->in_len, 13, &src_name);
    if (pos < 0 || pos >= r->in_len)
        return AFPERR_ParamErr;
    afp_path_t dst_name;
    pos = afp_read_path(r->in, r->in_len, pos, &dst_name);
    if (pos < 0)
        return AFPERR_ParamErr;
    // An optional new name, checked like FPRename's.
    char new_name[AFP_MAX_NAME * 3 + 1] = "";
    if (pos < r->in_len) {
        afp_path_t new_path;
        if (afp_read_path(r->in, r->in_len, pos, &new_path) < 0)
            return AFPERR_ParamErr;
        if (new_path.len > 0 && !afp_parse_leaf(&new_path, new_name, sizeof(new_name)))
            return AFPERR_ParamErr;
    }

    vol_t *svol = NULL, *dvol = NULL;
    char src_rel[AFP_MAX_REL_PATH], dst_dir_rel[AFP_MAX_REL_PATH];
    uint32_t rc = afp_resolve_target(r->ctx, src_vol_id, src_dir, &src_name, &svol, src_rel, sizeof(src_rel));
    if (rc != AFPERR_NoErr)
        return rc;
    rc = afp_resolve_target(r->ctx, dst_vol_id, dst_dir, &dst_name, &dvol, dst_dir_rel, sizeof(dst_dir_rel));
    if (rc != AFPERR_NoErr)
        return rc;

    char src_full[PATH_MAX];
    if (!afp_host_path(svol, src_rel, src_full, sizeof(src_full)))
        return AFPERR_ParamErr;
    struct stat st;
    if (stat(src_full, &st) != 0)
        return AFPERR_ObjectNotFound;
    if (S_ISDIR(st.st_mode))
        return AFPERR_ObjectTypeErr;

    const char *final_name = new_name[0] ? new_name : afp_last_component(src_rel);
    if (!final_name)
        return AFPERR_ParamErr;
    char dst_rel[AFP_MAX_REL_PATH];
    if (!afp_build_child_path(dst_dir_rel, final_name, dst_rel, sizeof(dst_rel)))
        return AFPERR_ParamErr;
    char dst_full[PATH_MAX];
    if (!afp_host_path(dvol, dst_rel, dst_full, sizeof(dst_full)))
        return AFPERR_ParamErr;
    if (afp_name_taken(dvol, dst_dir_rel, final_name, NULL))
        return AFPERR_ObjectExists;

    // The source is held for reading with writers denied for the duration of
    // the copy (Inside AppleTalk ch. 13, FPCopyFile: "Read, DenyWrite").
    afp_fork_t *guard = NULL;
    afp_fork_status_t gs = afp_fork_open(r->ctx->forks, src_vol_id, r->ctx->session_id, src_full, src_rel, false,
                                         AFP_ACCESS_READ | AFP_DENY_WRITE, &guard);
    if (gs == AFP_FORK_DENY_CONFLICT)
        return AFPERR_DenyConflict;
    if (gs != AFP_FORK_OK)
        return afp_fork_status_to_err(gs);

    rc = afp_copy_bytes(src_full, dst_full);
    if (rc == AFPERR_NoErr) {
        // The sidecar carries the resource fork, Finder Info, dates and
        // comment: a copy without it is not a copy, so its failure undoes
        // the data fork's.
        char src_sc[PATH_MAX], dst_sc[PATH_MAX];
        if (afp_meta_sidecar_path(src_full, src_sc, sizeof(src_sc)) &&
            afp_meta_sidecar_path(dst_full, dst_sc, sizeof(dst_sc)) && access(src_sc, R_OK) == 0) {
            rc = afp_copy_bytes(src_sc, dst_sc);
            if (rc != AFPERR_NoErr)
                remove(dst_full);
        }
    }
    afp_fork_close(guard);
    if (rc != AFPERR_NoErr)
        return rc;

    const afp_cat_entry_t *parent = afp_entry_for(dvol, dst_dir_rel);
    uint32_t parent_cnid = parent ? parent->cnid : AFP_CNID_ROOT;
    afp_catalog_add(dvol->catalog, parent_cnid, final_name, false);
    afp_vol_touch(dvol);
    LOG(10, "AFP FPCopyFile: '%s' → '%s'", src_rel, dst_rel);
    return AFPERR_NoErr;
}

// ============================================================================
// Desktop database
// ============================================================================

// A volume's DTRefNum is its volume ID: one per volume, never 0, and never
// handed out twice -- unlike the counter it replaces, which wrapped to 0.
static uint16_t afp_dt_ref(const vol_t *v) {
    return v->vol_id;
}

// Resolve a client's DTRefNum to its volume, if this session opened it
// (FPOpenDT); ParamErr for another session's refnum, as for a fork's.
static vol_t *find_vol_by_dt_ref(const afp_ctx_t *ctx, uint16_t dt_ref) {
    vol_t *v = find_vol_by_id(ctx->srv, dt_ref);
    return (v && session_set_has(&v->dt_open_by, ctx->session_id)) ? v : NULL;
}

// FPOpenDT (0x30)
static uint32_t afp_cmd_open_dt(afp_req_t *r) {
    if (r->in_len < 3)
        return AFPERR_ParamErr;
    vol_t *v = afp_session_vol(r->ctx, RD_BE16(r->in + 1));
    if (!v)
        return AFPERR_ParamErr;
    if (!v->desktop)
        v->desktop = afp_desktop_open(v->root);
    session_set_add(&v->dt_open_by, r->ctx->session_id);
    WR_BE16(r->out, afp_dt_ref(v));
    r->out_len = 2;
    LOG(10, "AFP FPOpenDT: vol='%s' → DTRef=0x%04X", v->name, afp_dt_ref(v));
    return AFPERR_NoErr;
}

// FPCloseDT (0x31) — the stores stay open (and persistent); only the client's
// reference goes away.
static uint32_t afp_cmd_close_dt(afp_req_t *r) {
    if (r->in_len < 3)
        return AFPERR_ParamErr;
    vol_t *v = find_vol_by_dt_ref(r->ctx, RD_BE16(r->in + 1));
    if (!v)
        return AFPERR_ParamErr;
    session_set_remove(&v->dt_open_by, r->ctx->session_id); // another session's refnum stays open
    return AFPERR_NoErr;
}

// FPAddIcon (0xC0) — arrives as an ASP Write, so the bitmap follows the header.
static uint32_t afp_cmd_add_icon(afp_req_t *r) {
    // Pad(1) DTRefNum(2) FileCreator(4) FileType(4) IconType(1) Pad(1)
    // IconTag(4) BitmapSize(2), then the bitmap streamed via ASP Write.
    if (r->in_len < 19)
        return AFPERR_ParamErr;
    uint16_t dt_ref = RD_BE16(r->in + 1);
    uint32_t creator = RD_BE32(r->in + 3);
    uint32_t file_type = RD_BE32(r->in + 7);
    uint8_t icon_type = r->in[11];
    uint32_t icon_tag = RD_BE32(r->in + 13);
    uint16_t icon_size = RD_BE16(r->in + 17);

    vol_t *v = find_vol_by_dt_ref(r->ctx, dt_ref);
    if (!v || !v->desktop)
        return AFPERR_ParamErr;
    const uint8_t *data = r->in + 19;
    if (icon_size > AFP_ICON_MAX_BYTES)
        return AFPERR_IconTypeError;
    // A bitmap shorter than its BitmapSize is a bad request, as a short FPWrite
    // is -- not a smaller icon.
    if (icon_size > r->in_len - 19)
        return AFPERR_ParamErr;
    // Replacing an existing icon with one of a different size is an error,
    // not a silent resize (appletalk_server.md FPAddIcon details).
    const afp_icon_t *existing = afp_desktop_get_icon(v->desktop, creator, file_type, icon_type);
    if (existing && existing->size != icon_size)
        return AFPERR_IconTypeError;
    if (afp_desktop_put_icon(v->desktop, creator, file_type, icon_type, icon_tag, data, icon_size) != 0)
        return AFPERR_MiscErr;
    LOG(10, "AFP FPAddIcon: creator=0x%08X type=0x%08X iconType=%u size=%u", creator, file_type, icon_type, icon_size);
    return AFPERR_NoErr;
}

// FPGetIcon (0x33)
static uint32_t afp_cmd_get_icon(afp_req_t *r) {
    // Pad(1) DTRefNum(2) FileCreator(4) FileType(4) IconType(1) Pad(1)
    // Length(2) -- Inside AppleTalk p. 13-92.  Length was once read from the
    // pad: 256 asked for 1 byte, 128 got 256.
    if (r->in_len < 15)
        return AFPERR_ParamErr;
    vol_t *v = find_vol_by_dt_ref(r->ctx, RD_BE16(r->in + 1));
    if (!v || !v->desktop)
        return AFPERR_ParamErr;
    uint32_t creator = RD_BE32(r->in + 3);
    uint32_t file_type = RD_BE32(r->in + 7);
    uint8_t icon_type = r->in[11];
    uint16_t req_size = RD_BE16(r->in + 13);

    const afp_icon_t *icon = afp_desktop_get_icon(v->desktop, creator, file_type, icon_type);
    if (!icon)
        return AFPERR_ItemNotFound; // DTDBMgr.a requires afpItemNotFound on a miss
    int sz = icon->size;
    if (req_size && sz > req_size)
        sz = req_size;
    if (sz > r->out_max)
        sz = r->out_max;
    memcpy(r->out, icon->bitmap, (size_t)sz);
    r->out_len = sz;
    return AFPERR_NoErr;
}

// FPGetIconInfo (0x34)
static uint32_t afp_cmd_get_icon_info(afp_req_t *r) {
    if (r->in_len < 9)
        return AFPERR_ParamErr;
    vol_t *v = find_vol_by_dt_ref(r->ctx, RD_BE16(r->in + 1));
    if (!v || !v->desktop)
        return AFPERR_ParamErr;
    uint32_t creator = RD_BE32(r->in + 3);
    uint16_t index = RD_BE16(r->in + 7);
    const afp_icon_t *icon = afp_desktop_icon_at(v->desktop, creator, index);
    if (!icon)
        return AFPERR_ItemNotFound;
    WR_BE32(r->out + 0, icon->tag);
    WR_BE32(r->out + 4, icon->file_type);
    r->out[8] = icon->icon_type;
    r->out[9] = 0;
    WR_BE16(r->out + 10, icon->size);
    r->out_len = 12;
    return AFPERR_NoErr;
}

// FPAddAPPL (0x35) — the mapping is keyed by the application's CNID, so
// renaming it through AFP no longer orphans the entry.
static uint32_t afp_cmd_add_appl(afp_req_t *r) {
    if (r->in_len < 15)
        return AFPERR_ParamErr;
    vol_t *v = find_vol_by_dt_ref(r->ctx, RD_BE16(r->in + 1));
    if (!v || !v->desktop)
        return AFPERR_ParamErr;
    uint32_t dir_id = RD_BE32(r->in + 3);
    uint32_t creator = RD_BE32(r->in + 7);
    uint32_t appl_tag = RD_BE32(r->in + 11);
    afp_path_t path;
    if (afp_read_path(r->in, r->in_len, 15, &path) < 0)
        return AFPERR_ParamErr;

    vol_t *resolved = NULL;
    char target_rel[AFP_MAX_REL_PATH];
    uint32_t rc = afp_resolve_target(r->ctx, v->vol_id, dir_id, &path, &resolved, target_rel, sizeof(target_rel));
    if (rc != AFPERR_NoErr)
        return rc;
    struct stat st;
    if (!afp_stat_path(v, target_rel, &st))
        return AFPERR_ObjectNotFound;
    const afp_cat_entry_t *entry = afp_entry_for(v, target_rel);
    if (!entry)
        return AFPERR_MiscErr;
    if (afp_desktop_put_appl(v->desktop, creator, entry->cnid, appl_tag) != 0)
        return AFPERR_MiscErr;
    LOG(10, "AFP FPAddAPPL: creator=0x%08X cnid=0x%08X path='%s'", creator, entry->cnid, target_rel);
    return AFPERR_NoErr;
}

// FPRemoveAPPL (0x36)
static uint32_t afp_cmd_remove_appl(afp_req_t *r) {
    if (r->in_len < 11)
        return AFPERR_ParamErr;
    vol_t *v = find_vol_by_dt_ref(r->ctx, RD_BE16(r->in + 1));
    if (!v || !v->desktop)
        return AFPERR_ParamErr;
    uint32_t dir_id = RD_BE32(r->in + 3);
    uint32_t creator = RD_BE32(r->in + 7);
    // The application is named by its path.  One that did not resolve left
    // the CNID 0, which the store takes as "every mapping for this creator".
    afp_path_t path;
    if (afp_read_path(r->in, r->in_len, 11, &path) < 0)
        return AFPERR_ParamErr;
    vol_t *resolved = NULL;
    char target_rel[AFP_MAX_REL_PATH];
    uint32_t rc = afp_resolve_target(r->ctx, v->vol_id, dir_id, &path, &resolved, target_rel, sizeof(target_rel));
    if (rc != AFPERR_NoErr)
        return rc;
    struct stat st;
    if (!afp_stat_path(v, target_rel, &st))
        return AFPERR_ObjectNotFound;
    const afp_cat_entry_t *entry = afp_catalog_resolve_path(v->catalog, target_rel, false, false);
    if (!entry || afp_desktop_remove_appl(v->desktop, creator, entry->cnid) == 0)
        return AFPERR_ItemNotFound;
    return AFPERR_NoErr;
}

// FPGetAPPL (0x37)
static uint32_t afp_cmd_get_appl(afp_req_t *r) {
    if (r->in_len < 9)
        return AFPERR_ParamErr;
    vol_t *v = find_vol_by_dt_ref(r->ctx, RD_BE16(r->in + 1));
    if (!v || !v->desktop)
        return AFPERR_ParamErr;
    uint32_t creator = RD_BE32(r->in + 3);
    uint16_t index = RD_BE16(r->in + 7);
    uint16_t bitmap = (r->in_len >= 11) ? RD_BE16(r->in + 9) : 0;

    const afp_appl_t *appl = afp_desktop_appl_at(v->desktop, creator, index);
    if (!appl)
        return AFPERR_ItemNotFound;
    char rel[AFP_MAX_REL_PATH];
    if (!afp_catalog_path(v->catalog, appl->cnid, rel, sizeof(rel)))
        return AFPERR_ItemNotFound;
    struct stat st;
    if (!afp_stat_path(v, rel, &st))
        return AFPERR_ItemNotFound; // the application is gone; the mapping is stale

    WR_BE16(r->out + 0, bitmap);
    WR_BE32(r->out + 2, appl->tag);
    int p = afp_emit_params(false, v, rel, &st, bitmap, r->out, 6, r->out_max);
    if (p < 0)
        return AFPERR_ParamErr;
    r->out_len = p;
    return AFPERR_NoErr;
}

// Resolve the (DTRefNum, DirectoryID, Pathname) triple the comment calls use.
static uint32_t afp_resolve_dt_target(const afp_req_t *r, vol_t **out_vol, char *out_rel, size_t rel_cap,
                                      int *out_pos) {
    if (r->in_len < 8)
        return AFPERR_ParamErr;
    vol_t *v = find_vol_by_dt_ref(r->ctx, RD_BE16(r->in + 1));
    if (!v)
        return AFPERR_ParamErr;
    uint32_t dir_id = RD_BE32(r->in + 3);
    afp_path_t path;
    int pos = afp_read_path(r->in, r->in_len, 7, &path);
    if (pos < 0)
        return AFPERR_ParamErr;
    if (out_pos)
        *out_pos = pos;
    vol_t *resolved = NULL;
    uint32_t rc = afp_resolve_target(r->ctx, v->vol_id, dir_id, &path, &resolved, out_rel, rel_cap);
    if (rc != AFPERR_NoErr)
        return rc;
    if (out_vol)
        *out_vol = v;
    return AFPERR_NoErr;
}

// FPAddComment (0x38) — comments live in the file's sidecar, so they follow it
// through renames and copies for free.
static uint32_t afp_cmd_add_comment(afp_req_t *r) {
    vol_t *v = NULL;
    char rel[AFP_MAX_REL_PATH];
    int pos = 0;
    uint32_t rc = afp_resolve_dt_target(r, &v, rel, sizeof(rel), &pos);
    if (rc != AFPERR_NoErr)
        return rc;
    char full[PATH_MAX];
    struct stat st;
    if (!afp_host_path(v, rel, full, sizeof(full)) || stat(full, &st) != 0)
        return AFPERR_ObjectNotFound;

    afp_meta_t meta;
    afp_meta_load(full, &meta);
    meta.comment_len = 0;
    meta.comment[0] = '\0';
    meta.has_comment = true;
    // A pad follows the pathname when the comment would start on an odd
    // offset of the command block -- which begins one byte before r->in, with
    // the opcode.  It was read as the comment's length.
    if (pos % 2 == 0)
        pos++;
    if (pos < r->in_len) {
        int len = r->in[pos++];
        if (len > AFP_META_COMMENT_MAX)
            len = AFP_META_COMMENT_MAX;
        if (pos + len > r->in_len)
            len = r->in_len - pos;
        if (len > 0)
            memcpy(meta.comment, r->in + pos, (size_t)len);
        meta.comment[len] = '\0';
        meta.comment_len = (uint8_t)len;
    }
    if (afp_meta_update(full, &meta) != 0)
        return AFPERR_AccessDenied;
    LOG(10, "AFP FPAddComment: '%s' len=%u", rel, meta.comment_len);
    return AFPERR_NoErr;
}

// FPRemoveComment (0x39)
static uint32_t afp_cmd_remove_comment(afp_req_t *r) {
    vol_t *v = NULL;
    char rel[AFP_MAX_REL_PATH];
    uint32_t rc = afp_resolve_dt_target(r, &v, rel, sizeof(rel), NULL);
    if (rc != AFPERR_NoErr)
        return rc;
    char full[PATH_MAX];
    if (!afp_host_path(v, rel, full, sizeof(full)))
        return AFPERR_ParamErr;
    afp_meta_t meta;
    afp_meta_load(full, &meta);
    if (!meta.has_comment)
        return AFPERR_ItemNotFound;
    meta.has_comment = false;
    meta.comment_len = 0;
    meta.comment[0] = '\0';
    if (afp_meta_update(full, &meta) != 0)
        return AFPERR_AccessDenied;
    return AFPERR_NoErr;
}

// FPGetComment (0x3A)
static uint32_t afp_cmd_get_comment(afp_req_t *r) {
    vol_t *v = NULL;
    char rel[AFP_MAX_REL_PATH];
    uint32_t rc = afp_resolve_dt_target(r, &v, rel, sizeof(rel), NULL);
    if (rc != AFPERR_NoErr)
        return rc;
    char full[PATH_MAX];
    if (!afp_host_path(v, rel, full, sizeof(full)))
        return AFPERR_ParamErr;
    afp_meta_t meta;
    afp_meta_load(full, &meta);
    if (!meta.has_comment || meta.comment_len == 0)
        return AFPERR_ItemNotFound;
    int clen = meta.comment_len;
    r->out[0] = (uint8_t)clen;
    memcpy(r->out + 1, meta.comment, (size_t)clen);
    r->out_len = 1 + clen;
    return AFPERR_NoErr;
}

// ============================================================================
// AFP 2.1 file-ID calls
// ============================================================================

// FPCreateID (0x27) — attach a file-ID thread to a file.  The CNID is already
// the file's FileNumber; the thread is what makes it resolvable.
static uint32_t afp_cmd_create_id(afp_req_t *r) {
    if (r->in_len < 8)
        return AFPERR_ParamErr;

    vol_t *vol = NULL;
    char rel[AFP_MAX_REL_PATH];
    uint32_t rc = afp_decode_target(r, 7, &vol, rel, sizeof(rel), NULL);
    if (rc != AFPERR_NoErr)
        return rc;
    struct stat st;
    if (!afp_stat_path(vol, rel, &st))
        return AFPERR_ObjectNotFound;
    if (S_ISDIR(st.st_mode))
        return AFPERR_ObjectTypeErr;
    const afp_cat_entry_t *entry = afp_entry_for(vol, rel);
    if (!entry)
        return AFPERR_MiscErr;
    uint32_t cnid = entry->cnid;
    bool existed = entry->has_file_id;
    WR_BE32(r->out, cnid);
    r->out_len = 4;
    if (existed)
        return AFPERR_IDExists; // the ID is still returned, per the spec
    if (!afp_catalog_set_file_id(vol->catalog, cnid, true))
        return AFPERR_MiscErr;
    LOG(10, "AFP FPCreateID: '%s' → id=0x%08X", rel, cnid);
    return AFPERR_NoErr;
}

// FPDeleteID (0x28)
static uint32_t afp_cmd_delete_id(afp_req_t *r) {
    if (r->in_len < 7)
        return AFPERR_ParamErr;
    vol_t *vol = afp_session_vol(r->ctx, RD_BE16(r->in + 1));
    if (!vol)
        return AFPERR_ParamErr;
    uint32_t file_id = RD_BE32(r->in + 3);
    const afp_cat_entry_t *entry = afp_catalog_find(vol->catalog, file_id);
    if (!entry)
        return AFPERR_IDNotFound;
    if (entry->is_dir)
        return AFPERR_ObjectTypeErr;
    if (!entry->has_file_id)
        return AFPERR_IDNotFound;
    afp_catalog_set_file_id(vol->catalog, file_id, false);
    LOG(10, "AFP FPDeleteID: id=0x%08X", file_id);
    return AFPERR_NoErr;
}

// FPResolveID (0x29) — parameters for the file a file ID names.
static uint32_t afp_cmd_resolve_id(afp_req_t *r) {
    if (r->in_len < 9)
        return AFPERR_ParamErr;
    vol_t *vol = afp_session_vol(r->ctx, RD_BE16(r->in + 1));
    if (!vol)
        return AFPERR_ParamErr;
    uint32_t file_id = RD_BE32(r->in + 3);
    uint16_t bitmap = RD_BE16(r->in + 7);

    // No thread for this ID -- never created, deleted, or 0 -- is
    // afpIDNotFound, as FPDeleteID answers.  System 7.5's Find File resolves
    // ID 0 for every match it holds no ID for, and accepts only that code (or
    // fidNotFound) as "nothing recorded"; afpBadIDErr made it report each
    // AFP match missing (#169).
    const afp_cat_entry_t *entry = afp_catalog_find(vol->catalog, file_id);
    if (entry && entry->is_dir)
        return AFPERR_ObjectTypeErr;
    if (!entry || !entry->has_file_id) {
        LOG(10, "AFP FPResolveID: id=0x%08X has no file thread", file_id);
        return AFPERR_IDNotFound;
    }
    char rel[AFP_MAX_REL_PATH];
    if (!afp_catalog_path(vol->catalog, file_id, rel, sizeof(rel)))
        return AFPERR_IDNotFound;
    struct stat st;
    if (!afp_stat_path(vol, rel, &st))
        return AFPERR_IDNotFound; // dangling thread — the file is gone

    WR_BE16(r->out + 0, bitmap);
    int p = afp_emit_params(false, vol, rel, &st, bitmap, r->out, 2, r->out_max);
    if (p < 0)
        return AFPERR_ParamErr;
    r->out_len = p;
    LOG(10, "AFP FPResolveID: id=0x%08X → '%s'", file_id, rel);
    return AFPERR_NoErr;
}

// FPExchangeFiles (0x2A) — the safe-save primitive.  Only the filename, parent
// directory ID, file ID and creation date are exchanged (AFP_21_22 Fig 1-17);
// the bytes, the byte-range locks and the deny modes stay with the fork
// reference that owns them.  On a path-addressed host filesystem that means
// physically swapping the two files (and their sidecars), keeping each name's
// catalog entry — hence its ID — in place, restoring each name's creation
// date, and re-pointing any open fork at wherever its bytes moved.
static uint32_t afp_cmd_exchange_files(afp_req_t *r) {
    if (r->in_len < 12)
        return AFPERR_ParamErr;
    uint16_t vol_id = RD_BE16(r->in + 1);
    uint32_t src_dir = RD_BE32(r->in + 3);
    uint32_t dst_dir = RD_BE32(r->in + 7);
    afp_path_t src_path;
    int pos = afp_read_path(r->in, r->in_len, 11, &src_path);
    if (pos < 0 || pos >= r->in_len)
        return AFPERR_ParamErr;
    afp_path_t dst_path;
    if (afp_read_path(r->in, r->in_len, pos, &dst_path) < 0)
        return AFPERR_ParamErr;

    vol_t *vol = NULL;
    char src_rel[AFP_MAX_REL_PATH], dst_rel[AFP_MAX_REL_PATH];
    uint32_t rc = afp_resolve_target(r->ctx, vol_id, src_dir, &src_path, &vol, src_rel, sizeof(src_rel));
    if (rc != AFPERR_NoErr)
        return rc;
    rc = afp_resolve_target(r->ctx, vol_id, dst_dir, &dst_path, &vol, dst_rel, sizeof(dst_rel));
    if (rc != AFPERR_NoErr)
        return rc;
    if (strcmp(src_rel, dst_rel) == 0)
        return AFPERR_SameObjectErr;

    char src_full[PATH_MAX], dst_full[PATH_MAX];
    if (!afp_host_path(vol, src_rel, src_full, sizeof(src_full)) ||
        !afp_host_path(vol, dst_rel, dst_full, sizeof(dst_full)))
        return AFPERR_ParamErr;
    struct stat src_st, dst_st;
    if (stat(src_full, &src_st) != 0 || stat(dst_full, &dst_st) != 0)
        return AFPERR_ObjectNotFound;
    if (S_ISDIR(src_st.st_mode) || S_ISDIR(dst_st.st_mode))
        return AFPERR_ObjectTypeErr;

    // Creation dates belong to the names, so capture them before the swap.
    afp_meta_t src_meta, dst_meta;
    bool src_has = afp_meta_load(src_full, &src_meta);
    bool dst_has = afp_meta_load(dst_full, &dst_meta);
    uint32_t src_create =
        (src_has && src_meta.has_dates) ? src_meta.create_date : afp_unix_time_to_afp(src_st.st_mtime);
    uint32_t dst_create =
        (dst_has && dst_meta.has_dates) ? dst_meta.create_date : afp_unix_time_to_afp(dst_st.st_mtime);

    // Three-way rename of the data files, then of the sidecars.
    char tmp_full[PATH_MAX];
    if ((size_t)snprintf(tmp_full, sizeof(tmp_full), "%s.gsxchg", src_full) >= sizeof(tmp_full))
        return AFPERR_ParamErr;
    if (rename(src_full, tmp_full) != 0)
        return AFPERR_AccessDenied;
    if (rename(dst_full, src_full) != 0) {
        rename(tmp_full, src_full); // put the source back
        return AFPERR_AccessDenied;
    }
    if (rename(tmp_full, dst_full) != 0) {
        rename(src_full, dst_full);
        rename(tmp_full, src_full);
        return AFPERR_AccessDenied;
    }
    char src_sc[PATH_MAX], dst_sc[PATH_MAX], tmp_sc[PATH_MAX];
    if (afp_meta_sidecar_path(src_full, src_sc, sizeof(src_sc)) &&
        afp_meta_sidecar_path(dst_full, dst_sc, sizeof(dst_sc)) &&
        (size_t)snprintf(tmp_sc, sizeof(tmp_sc), "%s.gsxchg", src_sc) < sizeof(tmp_sc)) {
        // Either sidecar may be absent; rename() simply fails harmlessly then.
        rename(src_sc, tmp_sc);
        rename(dst_sc, src_sc);
        rename(tmp_sc, dst_sc);
    }

    // Give each name its own creation date back.
    afp_meta_t after;
    afp_meta_load(src_full, &after);
    after.create_date = src_create;
    after.has_dates = true;
    afp_meta_update(src_full, &after);
    afp_meta_load(dst_full, &after);
    after.create_date = dst_create;
    after.has_dates = true;
    afp_meta_update(dst_full, &after);

    // Open forks follow their bytes, which have swapped places.
    afp_fork_repoint(src_full, tmp_full, NULL); // park the source handles
    afp_fork_repoint(dst_full, src_full, src_rel);
    afp_fork_repoint(tmp_full, dst_full, dst_rel);

    // Both names keep their catalog entries — and so their file IDs.
    afp_catalog_resolve_path(vol->catalog, src_rel, true, false);
    afp_catalog_resolve_path(vol->catalog, dst_rel, true, false);
    afp_vol_touch(vol);
    LOG(2, "AFP FPExchangeFiles: '%s' <-> '%s'", src_rel, dst_rel);
    return AFPERR_NoErr;
}

// ============================================================================
// FPCatSearch (0x2B)
// ============================================================================

// The bits of RequestBitmap this server can actually search on — everything
// FPGetFileDirParms serves from the catalog or the sidecar.  Anything else in
// the request is a bitmap error rather than a silently ignored criterion.
#define AFP_CATSEARCH_SUPPORTED                                                                                        \
    ((1u << 0) | (1u << 1) | (1u << 2) | (1u << 3) | (1u << 4) | (1u << 5) | (1u << 6) | (1u << 9) | (1u << 10))

// Bit 31 of RequestBitmap selects partial-name matching (AFP_21_22 p. 36).
#define AFP_CATSEARCH_PARTIAL_NAME 0x80000000u

// One decoded search specification.  Specification1 carries values and range
// lower bounds; Specification2 carries masks and range upper bounds.
typedef struct {
    uint16_t attrs;
    uint16_t attrs_mask;
    uint32_t parent;
    // Dates are signed (AFP's 2000 epoch): one before 2000 is negative
    int32_t create_lo, create_hi;
    int32_t modify_lo, modify_hi;
    int32_t backup_lo, backup_hi;
    uint8_t finder[AFP_META_FINDER_SIZE];
    uint8_t finder_mask[AFP_META_FINDER_SIZE];
    char name[AFP_MAX_NAME * 3 + 1]; // as a host name
    uint32_t dlen_lo, dlen_hi;
    uint32_t rlen_lo, rlen_hi;
} catsearch_spec_t;

// Walk one specification record, handing each present field to `store`.
// The record is Size(1) + filler(1) + parameters packed in bitmap order, with
// variable-length values addressed by offsets from the parameter start.
static bool catsearch_parse_spec(const uint8_t *in, int in_len, int pos, uint32_t request_bm, bool is_dir,
                                 catsearch_spec_t *spec, bool second, int *out_next) {
    if (pos >= in_len)
        return false;
    // StructLength counts the parameters after it and its filler byte, not
    // those two: System 7.5's AppleShare 3.5 sends 0x28, 40 bytes of
    // parameters, and its Specification2 starts 42 bytes on.
    int size = in[pos];
    int base = pos + 2;
    int end = base + size;
    if (end > in_len)
        return false;
    if (out_next)
        *out_next = end;
    int p = base;
    for (int bit = 0; bit < 16; bit++) {
        if (!(request_bm & (1u << bit)))
            continue;
        int width = afp_param_field_width(is_dir, bit);
        if (width == 0)
            continue;
        if (p + width > end)
            return false;
        const uint8_t *f = in + p;
        p += width;
        switch (bit) {
        case 0:
            if (second)
                spec->attrs_mask = RD_BE16(f);
            else
                spec->attrs = RD_BE16(f);
            break;
        case 1:
            if (!second)
                spec->parent = RD_BE32(f);
            break;
        case 2:
            if (second)
                spec->create_hi = (int32_t)RD_BE32(f);
            else
                spec->create_lo = (int32_t)RD_BE32(f);
            break;
        case 3:
            if (second)
                spec->modify_hi = (int32_t)RD_BE32(f);
            else
                spec->modify_lo = (int32_t)RD_BE32(f);
            break;
        case 4:
            if (second)
                spec->backup_hi = (int32_t)RD_BE32(f);
            else
                spec->backup_lo = (int32_t)RD_BE32(f);
            break;
        case 5:
            memcpy(second ? spec->finder_mask : spec->finder, f, AFP_META_FINDER_SIZE);
            break;
        case 6: {
            // Specification2 must carry a nil name field, so only the first
            // record's offset is followed.
            if (second)
                break;
            uint16_t off = RD_BE16(f);
            int np = base + off;
            if (off == 0 || np >= end)
                break;
            int nlen = in[np];
            if (np + 1 + nlen > end)
                break;
            if (nlen > AFP_MAX_NAME)
                nlen = AFP_MAX_NAME;
            // The criterion is a Mac name; compare it as the host name it
            // stands for.  One that cannot be a host name matches nothing.
            if (!macroman_name_to_host(in + np + 1, (size_t)nlen, spec->name, sizeof(spec->name))) {
                memcpy(spec->name, in + np + 1, (size_t)nlen);
                spec->name[nlen] = '\0';
            }
            break;
        }
        case 9:
            if (second)
                spec->dlen_hi = (width == 2) ? RD_BE16(f) : RD_BE32(f);
            else
                spec->dlen_lo = (width == 2) ? RD_BE16(f) : RD_BE32(f);
            break;
        case 10:
            if (second)
                spec->rlen_hi = RD_BE32(f);
            else
                spec->rlen_lo = RD_BE32(f);
            break;
        default:
            break;
        }
    }
    return true;
}

// Test one candidate against the decoded specifications.
static bool catsearch_matches(vol_t *vol, const char *rel, const char *name, bool is_dir, const struct stat *st,
                              uint32_t request_bm, const catsearch_spec_t *s1, const catsearch_spec_t *s2,
                              bool partial_name) {
    char full[PATH_MAX];
    if (!afp_host_path(vol, rel, full, sizeof(full)))
        return false;
    afp_meta_t meta;
    afp_meta_load(full, &meta);

    if (request_bm & (1u << 0)) {
        uint16_t attrs = afp_attributes_of(full, st, &meta);
        uint16_t mask = s2->attrs_mask;
        if ((attrs & mask) != (s1->attrs & mask))
            return false;
    }
    if ((request_bm & (1u << 1)) && afp_parent_cnid(vol, rel) != s1->parent)
        return false;
    if (request_bm & (1u << 2)) {
        int32_t v = (int32_t)(meta.has_dates ? meta.create_date : afp_unix_time_to_afp(st->st_mtime));
        if (v < s1->create_lo || v > s2->create_hi)
            return false;
    }
    if (request_bm & (1u << 3)) {
        int32_t v = (int32_t)afp_unix_time_to_afp(st->st_mtime);
        if (v < s1->modify_lo || v > s2->modify_hi)
            return false;
    }
    if (request_bm & (1u << 4)) {
        int32_t v = (int32_t)(meta.has_dates ? meta.backup_date : AFP_DATE_NEVER);
        if (v < s1->backup_lo || v > s2->backup_hi)
            return false;
    }
    if (request_bm & (1u << 5)) {
        for (int i = 0; i < AFP_META_FINDER_SIZE; i++) {
            uint8_t have = meta.has_finder ? meta.finder[i] : 0;
            if ((have & s2->finder_mask[i]) != (s1->finder[i] & s2->finder_mask[i]))
                return false;
        }
    }
    if (request_bm & (1u << 6)) {
        // Folded as Mac names: case-insensitive, diacritical-sensitive.
        if (partial_name ? !afp_name_fold_contains(name, s1->name) : afp_name_fold_cmp(name, s1->name) != 0)
            return false;
    }
    if (request_bm & (1u << 9)) {
        uint32_t v = is_dir ? afp_count_offspring(full) : (uint32_t)st->st_size;
        if (v < s1->dlen_lo || v > s2->dlen_hi)
            return false;
    }
    if ((request_bm & (1u << 10)) && !is_dir) {
        uint32_t v = meta.rsrc_len; // read with the metadata, from the one sidecar open
        if (v < s1->rlen_lo || v > s2->rlen_hi)
            return false;
    }
    return true;
}

// How deep the fresh-search adoption walk descends: a bound against a host
// symlink cycle, which stat() follows like any directory.
#define AFP_CATSEARCH_MAX_DEPTH 32

// A child found by the adoption walk: its host name, its Mac name for the
// sort (converted once, not per comparison), and what readdir said it is.
typedef struct {
    char *name;
    uint8_t mac[AFP_MAX_NAME];
    uint8_t mac_len;
    unsigned char d_type;
} catsearch_child_t;

// Order host names as FPEnumerate lists them (Mac fold first, then bytes).
static int catsearch_name_cmp(const void *a, const void *b) {
    const catsearch_child_t *ca = (const catsearch_child_t *)a;
    const catsearch_child_t *cb = (const catsearch_child_t *)b;
    int rc = afp_fold_cmp(ca->mac, ca->mac_len, cb->mac, cb->mac_len);
    return rc ? rc : strcmp(ca->name, cb->name);
}

// Adopt every visible entry under `dir_rel` into the catalog, so a search
// walks the share and not only what the client happened to list before.
// Children are adopted in FPEnumerate's name order, as enumeration does, so
// the CNIDs a search hands out are the ones a listing would have.  Each
// entry the walk finds is confirmed present (afp_catalog_confirm), so the
// sweep after it need not stat it again.
static void catsearch_adopt_tree(vol_t *vol, const char *dir_rel, int depth) {
    char full_dir[PATH_MAX];
    if (depth > AFP_CATSEARCH_MAX_DEPTH || !afp_host_path(vol, dir_rel, full_dir, sizeof(full_dir)))
        return;
    DIR *dir = opendir(full_dir);
    if (!dir)
        return;
    size_t count = 0, cap = 0;
    catsearch_child_t *kids = NULL;
    struct dirent *dent;
    while ((dent = afp_readdir_visible(dir)) != NULL) {
        catsearch_child_t *tmp = gs_grow(kids, &cap, count + 1, sizeof(*kids), 32);
        if (!tmp)
            break;
        kids = tmp;
        catsearch_child_t *k = &kids[count];
        k->name = strdup(dent->d_name);
        if (!k->name)
            continue;
        int ml = afp_mac_name(k->name, k->mac, sizeof(k->mac));
        k->mac_len = (uint8_t)(ml > 0 ? ml : 0);
#ifdef DT_DIR
        k->d_type = dent->d_type;
#else
        k->d_type = 0;
#endif
        count++;
    }
    closedir(dir);
    if (count)
        qsort(kids, count, sizeof(*kids), catsearch_name_cmp);
    for (size_t i = 0; i < count; i++) {
        char child_rel[AFP_MAX_REL_PATH];
        // A name too long for a catalog path, or gone since the listing, is
        // skipped.  readdir's type saves a stat where the host fills it in; a
        // symlink is stat'ed, since a search follows it like the listing does.
        if (afp_build_child_path(dir_rel, kids[i].name, child_rel, sizeof(child_rel))) {
            bool known = false, is_dir = false;
#ifdef DT_DIR
            if (kids[i].d_type == DT_DIR || kids[i].d_type == DT_REG) {
                known = true;
                is_dir = kids[i].d_type == DT_DIR;
            }
#endif
            struct stat st;
            if (!known && afp_stat_path(vol, child_rel, &st)) {
                known = true;
                is_dir = S_ISDIR(st.st_mode);
            }
            if (known) {
                const afp_cat_entry_t *e = afp_catalog_resolve_path(vol->catalog, child_rel, true, is_dir);
                if (e)
                    afp_catalog_confirm(vol->catalog, e->cnid);
                if (is_dir)
                    catsearch_adopt_tree(vol, child_rel, depth + 1);
            }
        }
        free(kids[i].name);
    }
    free(kids);
}

static uint32_t afp_cmd_cat_search(afp_req_t *r) {
    if (r->in_len < 35)
        return AFPERR_ParamErr;
    uint16_t vol_id = RD_BE16(r->in + 1);
    uint32_t req_matches = RD_BE32(r->in + 3);
    // in + 7: Reserved (must be zero)
    const uint8_t *catpos = r->in + 11; // 16 bytes
    uint16_t file_bm = RD_BE16(r->in + 27);
    uint16_t dir_bm = RD_BE16(r->in + 29);
    uint32_t request_bm = RD_BE32(r->in + 31);
    int pos = 35;

    vol_t *vol = afp_session_vol(r->ctx, vol_id);
    if (!vol || !vol->catalog)
        return AFPERR_ParamErr;
    if (file_bm == 0 && dir_bm == 0)
        return AFPERR_BitmapErr;
    bool partial_name = (request_bm & AFP_CATSEARCH_PARTIAL_NAME) != 0;
    uint32_t criteria = request_bm & 0xFFFFu;
    if (criteria == 0 || (criteria & ~(uint32_t)AFP_CATSEARCH_SUPPORTED))
        return AFPERR_BitmapErr;
    // Attribute searches are only defined when one of files/directories is
    // being searched, not both (AFP_21_22 p. 42).
    if ((criteria & (1u << 0)) && file_bm && dir_bm)
        return AFPERR_BitmapErr;
    // Nor are the fields the two kinds do not share: bit 9 is a directory's
    // two-byte offspring count but a file's four-byte data-fork length, and
    // bit 10 is a file's resource-fork length.  A search of both kinds is
    // limited to the common fields; parsing them with one width mis-reads
    // every field after.
    if ((criteria & ((1u << 9) | (1u << 10))) && file_bm && dir_bm)
        return AFPERR_BitmapErr;

    // CatPosition: a zero first word restarts the walk; otherwise it carries
    // the generation the client last saw plus the CNID it stopped at.
    uint16_t pos_valid = RD_BE16(catpos);
    uint32_t last_cnid = 0;
    if (pos_valid) {
        uint32_t gen = RD_BE32(catpos + 4);
        last_cnid = RD_BE32(catpos + 8);
        if (gen != afp_catalog_generation(vol->catalog))
            return AFPERR_CatalogChanged;
    } else {
        // A fresh search reconciles the catalog with the host tree first, so
        // out-of-band deletions cannot surface as phantom matches, and adopts
        // the whole share: the walk below follows the catalog, which holds
        // only what the client listed, so a folder never opened was never
        // searched and System 7.5's Find File found nothing.
        // The walk confirms what it finds; the sweep then stats only the
        // entries it did not (one stat per entry fewer on a large share).
        afp_catalog_confirm_begin(vol->catalog);
        catsearch_adopt_tree(vol, "", 0);
        afp_catalog_sweep_unconfirmed(vol->catalog);
    }

    bool search_dirs = dir_bm != 0;
    catsearch_spec_t s1, s2;
    memset(&s1, 0, sizeof(s1));
    memset(&s2, 0, sizeof(s2));
    s2.create_hi = s2.modify_hi = s2.backup_hi = INT32_MAX;
    s1.create_lo = s1.modify_lo = s1.backup_lo = INT32_MIN;
    s2.dlen_hi = s2.rlen_hi = UINT32_MAX;
    memset(s2.finder_mask, 0xFF, sizeof(s2.finder_mask));
    s2.attrs_mask = 0xFFFF;
    int next = pos;
    if (!catsearch_parse_spec(r->in, r->in_len, pos, criteria, search_dirs, &s1, false, &next))
        return AFPERR_ParamErr;
    if (!catsearch_parse_spec(r->in, r->in_len, next, criteria, search_dirs, &s2, true, NULL))
        return AFPERR_ParamErr;

    // Reply header: CatPosition(16) FileRsltBitmap(2) DirRsltBitmap(2)
    // ActualCount(4), then the result records.
    int w = 24;
    uint32_t actual = 0;
    uint32_t cursor = last_cnid;
    bool exhausted = true;
    if (req_matches == 0)
        req_matches = UINT32_MAX;

    // The cursor moves past an entry only once it is written or rejected: an
    // entry the reply had no room for, or that came after the last match
    // asked for, is where the next call resumes.  It moved first, so every
    // resume lost one match (1999 of 2000).
    for (const afp_cat_entry_t *e = afp_catalog_next(vol->catalog, cursor); e;
         e = afp_catalog_next(vol->catalog, cursor)) {
        if (actual >= req_matches) {
            exhausted = false;
            break;
        }
        // Copied now: matching adopts ancestors into the catalog, which can
        // move `e`.
        uint32_t cnid = e->cnid;
        char name[AFP_CAT_MAX_NAME + 1];
        snprintf(name, sizeof(name), "%s", e->name);
        char rel[AFP_MAX_REL_PATH];
        struct stat st;
        bool is_dir = false;
        bool candidate = cnid != AFP_CNID_ROOT && afp_name_visible(name) &&
                         afp_catalog_path(vol->catalog, cnid, rel, sizeof(rel)) &&
                         afp_stat_path(vol, rel, &st); // a vanished file is swept by the next full search
        if (candidate) {
            is_dir = S_ISDIR(st.st_mode);
            candidate = (is_dir ? dir_bm : file_bm) != 0 &&
                        catsearch_matches(vol, rel, name, is_dir, &st, criteria, &s1, &s2, partial_name);
        }
        if (candidate) {
            // Result records use FPEnumerate's framing.
            int end = afp_emit_record(is_dir, vol, rel, &st, is_dir ? dir_bm : file_bm, r->out, w, r->out_max);
            if (end < 0) {
                exhausted = false;
                break;
            }
            w = end;
            actual++;
        }
        cursor = cnid;
    }

    memset(r->out, 0, 16);
    WR_BE16(r->out + 0, 1); // a real catalog position, not a hint
    WR_BE32(r->out + 4, afp_catalog_generation(vol->catalog));
    WR_BE32(r->out + 8, cursor);
    WR_BE16(r->out + 16, file_bm);
    WR_BE16(r->out + 18, dir_bm);
    WR_BE32(r->out + 20, actual);
    r->out_len = w;
    LOG(10, "AFP FPCatSearch: vol=0x%04X requestBm=0x%08X matches=%u cursor=0x%08X%s", vol_id, request_bm, actual,
        cursor, exhausted ? " (end)" : "");
    // afpEofError means "the whole tree has been walked", not "no matches".
    return exhausted ? AFPERR_EOFErr : AFPERR_NoErr;
}

// ============================================================================
// Dispatch
// ============================================================================

static const afp_command_handler_t k_afp_command_handlers[] = {
    {AFP_ByteRangeLock,   "FPByteRangeLock",   afp_cmd_byte_range_lock,    AFP_GATE_LOGIN  },
    {AFP_CloseVol,        "FPCloseVol",        afp_cmd_close_vol,          AFP_GATE_LOGIN  },
    {AFP_CloseDir,        "FPCloseDir",        afp_cmd_close_dir,          AFP_GATE_LOGIN  },
    {AFP_CloseFork,       "FPCloseFork",       afp_cmd_close_fork,         AFP_GATE_LOGIN  },
    {AFP_CopyFile,        "FPCopyFile",        afp_cmd_copy_file,          AFP_GATE_LOGIN  },
    {AFP_CreateDir,       "FPCreateDir",       afp_cmd_create_dir,         AFP_GATE_LOGIN  },
    {AFP_CreateFile,      "FPCreateFile",      afp_cmd_create_file,        AFP_GATE_LOGIN  },
    {AFP_Delete,          "FPDelete",          afp_cmd_delete,             AFP_GATE_LOGIN  },
    {AFP_Enumerate,       "FPEnumerate",       afp_cmd_enumerate,          AFP_GATE_LOGIN  },
    {AFP_Flush,           "FPFlush",           afp_cmd_flush,              AFP_GATE_LOGIN  },
    {AFP_FlushFork,       "FPFlushFork",       afp_cmd_flush_fork,         AFP_GATE_LOGIN  },
    {AFP_GetForkParms,    "FPGetForkParms",    afp_cmd_get_fork_parms,     AFP_GATE_LOGIN  },
    {AFP_GetSrvrParms,    "FPGetSrvrParms",    afp_cmd_get_srvr_parms,     AFP_GATE_LOGIN  },
    {AFP_GetVolParms,     "FPGetVolParms",     afp_cmd_get_vol_parms,      AFP_GATE_LOGIN  },
    {AFP_Login,           "FPLogin",           afp_cmd_login,              AFP_GATE_SESSION},
    {AFP_LoginCont,       "FPLoginCont",       afp_cmd_login_cont,         AFP_GATE_SESSION},
    {AFP_Logout,          "FPLogout",          afp_cmd_logout,             AFP_GATE_LOGIN  },
    {AFP_MapID,           "FPMapID",           afp_cmd_map_id,             AFP_GATE_LOGIN  },
    {AFP_MapName,         "FPMapName",         afp_cmd_map_name,           AFP_GATE_LOGIN  },
    {AFP_MoveAndRename,   "FPMoveAndRename",   afp_cmd_move_and_rename,    AFP_GATE_LOGIN  },
    {AFP_OpenVol,         "FPOpenVol",         afp_cmd_open_vol,           AFP_GATE_LOGIN  },
    {AFP_OpenDir,         "FPOpenDir",         afp_cmd_open_dir,           AFP_GATE_LOGIN  },
    {AFP_OpenFork,        "FPOpenFork",        afp_cmd_open_fork,          AFP_GATE_LOGIN  },
    {AFP_Read,            "FPRead",            afp_cmd_read,               AFP_GATE_LOGIN  },
    {AFP_Rename,          "FPRename",          afp_cmd_rename,             AFP_GATE_LOGIN  },
    {AFP_SetDirParms,     "FPSetDirParms",     afp_cmd_set_dir_parms,      AFP_GATE_LOGIN  },
    {AFP_SetFileParms,    "FPSetFileParms",    afp_cmd_set_file_parms,     AFP_GATE_LOGIN  },
    {AFP_SetForkParms,    "FPSetForkParms",    afp_cmd_set_fork_parms,     AFP_GATE_LOGIN  },
    {AFP_SetVolParms,     "FPSetVolParms",     afp_cmd_set_vol_parms,      AFP_GATE_LOGIN  },
    {AFP_Write,           "FPWrite",           afp_cmd_write,              AFP_GATE_LOGIN  },
    {AFP_GetFileDirParms, "FPGetFileDirParms", afp_cmd_get_file_dir_parms, AFP_GATE_LOGIN  },
    {AFP_SetFileDirParms, "FPSetFileDirParms", afp_cmd_set_file_dir_parms, AFP_GATE_LOGIN  },
    {AFP_ChangePassword,  "FPChangePassword",  afp_cmd_change_password,    AFP_GATE_LOGIN  },
    {AFP_GetUserInfo,     "FPGetUserInfo",     afp_cmd_get_user_info,      AFP_GATE_LOGIN  },
    {AFP_GetSrvrMsg,      "FPGetSrvrMsg",      afp_cmd_get_srvr_msg,       AFP_GATE_21     },
    {AFP_CreateID,        "FPCreateID",        afp_cmd_create_id,          AFP_GATE_21     },
    {AFP_DeleteID,        "FPDeleteID",        afp_cmd_delete_id,          AFP_GATE_21     },
    {AFP_ResolveID,       "FPResolveID",       afp_cmd_resolve_id,         AFP_GATE_21     },
    {AFP_ExchangeFiles,   "FPExchangeFiles",   afp_cmd_exchange_files,     AFP_GATE_21     },
    {AFP_CatSearch,       "FPCatSearch",       afp_cmd_cat_search,         AFP_GATE_21     },
    {AFP_OpenDT,          "FPOpenDT",          afp_cmd_open_dt,            AFP_GATE_LOGIN  },
    {AFP_CloseDT,         "FPCloseDT",         afp_cmd_close_dt,           AFP_GATE_LOGIN  },
    {AFP_GetIcon,         "FPGetIcon",         afp_cmd_get_icon,           AFP_GATE_LOGIN  },
    {AFP_GetIconInfo,     "FPGetIconInfo",     afp_cmd_get_icon_info,      AFP_GATE_LOGIN  },
    {AFP_AddAPPL,         "FPAddAPPL",         afp_cmd_add_appl,           AFP_GATE_LOGIN  },
    {AFP_RmvAPPL,         "FPRemoveAPPL",      afp_cmd_remove_appl,        AFP_GATE_LOGIN  },
    {AFP_GetAPPL,         "FPGetAPPL",         afp_cmd_get_appl,           AFP_GATE_LOGIN  },
    {AFP_AddComment,      "FPAddComment",      afp_cmd_add_comment,        AFP_GATE_LOGIN  },
    {AFP_RmvComment,      "FPRemoveComment",   afp_cmd_remove_comment,     AFP_GATE_LOGIN  },
    {AFP_GetComment,      "FPGetComment",      afp_cmd_get_comment,        AFP_GATE_LOGIN  },
    {AFP_AddIcon,         "FPAddIcon",         afp_cmd_add_icon,           AFP_GATE_LOGIN  },
};

// A change to a read-only volume is refused before its handler runs: the
// calls that write name their volume at offset 1 (FPCopyFile its destination
// at 7), and FPOpenFork may not open for writing.  Returns the refusal, or
// NoErr.
static uint32_t afp_read_only_gate(const afp_ctx_t *ctx, uint8_t opcode, const uint8_t *in, int in_len) {
    int vol_at = -1;
    switch (opcode) {
    case AFP_CreateDir:
    case AFP_CreateFile:
    case AFP_Delete:
    case AFP_MoveAndRename:
    case AFP_Rename:
    case AFP_SetDirParms:
    case AFP_SetFileParms:
    case AFP_SetFileDirParms:
    case AFP_SetVolParms:
    case AFP_DeleteID:
    case AFP_ExchangeFiles:
    // A comment lives in the file's own sidecar, which is file metadata; the
    // call addresses the volume by DTRefNum, its volume ID (afp_dt_ref), at
    // the same offset.  The desktop database proper (FPAddIcon, FPAddAPPL,
    // FPRemoveAPPL) and FPCreateID stay allowed: they change only
    // server-side stores (the desktop files and the CNID catalog, which
    // lazy adoption writes on a read-only volume anyway), as AppleShare
    // maintains a locked or CD volume's desktop -- and the Finder registers
    // the icons it draws a read-only share's files with through them.
    case AFP_AddComment:
    case AFP_RmvComment:
        vol_at = 1;
        break;
    case AFP_CopyFile:
        vol_at = 7;
        break;
    case AFP_OpenFork:
        // Flag, Volume ID (1), Directory ID (3), Bitmap (7), AccessMode (9)
        if (in_len >= 11 && (RD_BE16(in + 9) & 0x0002)) {
            vol_t *v = afp_session_vol(ctx, RD_BE16(in + 1));
            if (v && v->read_only)
                return AFPERR_AccessDenied;
        }
        return AFPERR_NoErr;
    default:
        return AFPERR_NoErr;
    }
    if (in_len < vol_at + 2)
        return AFPERR_NoErr; // the handler refuses a short request
    vol_t *v = afp_session_vol(ctx, RD_BE16(in + vol_at));
    return (v && v->read_only) ? AFPERR_VolLocked : AFPERR_NoErr;
}

// Names the opcodes for the call events: the command table's, without "FP"
__attribute__((constructor)) static void afp_name_commands(void) {
    for (size_t i = 0; i < GS_ARRAY_LEN(k_afp_command_handlers); i++) {
        const char *n = k_afp_command_handlers[i].name;
        s_afp_cmds[k_afp_command_handlers[i].opcode] = strncmp(n, "FP", 2) == 0 ? n + 2 : n;
    }
    for (int i = 0; i < 256; i++)
        if (!s_afp_cmds[i])
            s_afp_cmds[i] = "unknown";
}

static const afp_command_handler_t *afp_find_handler(uint8_t opcode) {
    for (size_t i = 0; i < GS_ARRAY_LEN(k_afp_command_handlers); i++)
        if (k_afp_command_handlers[i].opcode == opcode)
            return &k_afp_command_handlers[i];
    return NULL;
}

int atalk_afp_ok_command_at(int index, const char **out_name, uint64_t *out_count) {
    int seen = 0;
    for (size_t i = 0; i < GS_ARRAY_LEN(k_afp_command_handlers); i++) {
        uint64_t n = afp_ok_count(k_afp_command_handlers[i].opcode);
        if (!n || seen++ != index)
            continue;
        if (out_name)
            *out_name = k_afp_command_handlers[i].name;
        if (out_count)
            *out_count = n;
        return 0;
    }
    return -EINVAL;
}

// Runs one command (afp_handle_command, which logs it as a call).  The 2.1
// calls are only legal once the session has negotiated 2.1; before that the
// client must use its 2.0 fallbacks (AFP_21_22 result codes).
static uint32_t afp_run_command(afp_server_t *srv, afp_link_t *link, uint16_t session_id, uint8_t opcode,
                                const uint8_t *in, int in_len, uint8_t *out, int out_max, int *out_len) {
    // Handlers write their fixed-size replies without checking the room: the
    // reply buffer is never smaller than one ATP packet.  They used to check
    // it one by one, some only after acting -- FPOpenFork after opening the
    // fork, FPLogin after recording the version.
    if (!out || out_max < AFP_MIN_REPLY) {
        LOG(1, "AFP: command 0x%02X refused — reply buffer of %d bytes", opcode, out_max);
        afp_count_result(srv, opcode, AFPERR_ParamErr);
        return AFPERR_ParamErr;
    }
    if (!srv->enabled) {
        LOG(2, "AFP: command 0x%02X refused — the server is disabled", opcode);
        return AFPERR_ServerGoingDown;
    }
    const afp_command_handler_t *handler = afp_find_handler(opcode);
    if (!handler) {
        LOG(1, "AFP unknown opcode 0x%02X (len=%d)", opcode, in_len);
        afp_count_result(srv, opcode, AFPERR_CallNotSupported);
        return AFPERR_CallNotSupported;
    }
    // The gate: every command needs an open session, and all but FPLogin and
    // FPLoginCont a logged-in one; the 2.1 calls need a 2.1 login.
    afp_session_t *sess = afp_session(link, session_id);
    uint32_t refused = AFPERR_NoErr;
    if (!sess)
        refused = AFPERR_SessClosed;
    else if (handler->gate != AFP_GATE_SESSION && sess->state != AFP_SESS_LOGGED_IN)
        refused = AFPERR_UserNotAuth;
    else if (handler->gate == AFP_GATE_21 && strcmp(sess->version, "AFPVersion 2.1") != 0)
        refused = AFPERR_CallNotSupported;
    if (refused != AFPERR_NoErr) {
        LOG(2, "AFP %s from session 0x%04X refused (0x%08X)", handler->name, session_id, refused);
        afp_count_result(srv, opcode, refused);
        return refused;
    }
    afp_ctx_t ctx = {.session_id = session_id, .srv = srv, .forks = &link->forks, .enums = link->enums};
    refused = afp_read_only_gate(&ctx, opcode, in, in_len);
    if (refused != AFPERR_NoErr) {
        LOG(3, "AFP %s refused: read-only volume", handler->name);
        afp_count_result(srv, opcode, refused);
        return refused;
    }
    afp_req_t req = {.ctx = &ctx, .in = in, .in_len = in_len, .out = out, .out_max = out_max};
    LOG(10, "AFP >> %s (0x%02X) in_len=%d session=0x%04X", handler->name, opcode, in_len, session_id);
    afp_remote_command_begin();
    uint32_t result = handler->handler(&req);
    // A remote volume did not have what the command needed: it runs again
    // when that arrives (ASP holds it), or fails if it could not be had.
    if (afp_remote_command_deferred()) {
        LOG(3, "AFP << %s deferred: waiting for remote data", handler->name);
        return ASP_RESULT_DEFERRED;
    }
    if (afp_remote_command_failed()) {
        result = AFPERR_MiscErr;
        req.out_len = 0;
    }
    afp_count_result(srv, opcode, result);
    *out_len = req.out_len;
    return result;
}

uint32_t afp_log_call_span(void) {
    return log_event_on(&afp_ev_call) ? log_span_new() : 0;
}

uint32_t afp_handle_command(afp_server_t *srv, afp_link_t *link, const asp_call_t *call, uint16_t session_id,
                            uint8_t opcode, const uint8_t *in, int in_len, uint8_t *out, int out_max, int *out_len) {
    // The server's tables are unlocked globals: single worker thread only
    EMU_THREAD_CHECK("afp_handle_command");
    // The call travels from the workstation's node to the server's, and is
    // the outermost span: the ASP command carrying it, opened first, took
    // its id (asp_command_call_span) and names it as parent.  So a refused
    // command is a call too.
    unsigned ws = call ? call->node : 0;
    uint32_t pre = call ? call->call_span : 0;
    struct atalk_conn *conn = call ? call->conn : NULL;
    uint32_t span =
        log_event_span(&afp_ev_call, atalk_afp_object(), pre, pre ? 0 : atalk_log_parent(conn), (unsigned)session_id,
                       (unsigned)opcode, (unsigned)in_len, ws, (unsigned)ATALK_HOST_NODE);
    int reply_len = 0;
    uint32_t result = afp_run_command(srv, link, session_id, opcode, in, in_len, out, out_max, &reply_len);
    if (out_len)
        *out_len = reply_len;
    // Held, when the call answers a request, until the answer is through
    atalk_log_end(conn, &afp_ev_done, atalk_afp_object(), span, 0, (unsigned)session_id, (unsigned)opcode,
                  afp_result_index(result), (unsigned)reply_len, (unsigned)ATALK_HOST_NODE, ws);
    return result;
}

// Release everything a departing session owned.  Called from the ASP layer on
// CloseSess and on tickle expiry.
// Release what a session holds: its forks, snapshots, and volume and desktop
// references.
static void afp_session_release(afp_link_t *link, uint16_t session_id) {
    if (!link)
        return;
    afp_fork_close_session(&link->forks, session_id);
    enum_snapshots_drop(link->enums, session_id, ENUM_ANY);
    for (int s = 0; s < AFP_MAX_SERVERS; s++) {
        afp_server_t *srv = afp_server_at(s);
        for (int i = 0; srv && i < AFP_MAX_VOLUMES; i++) {
            if (!srv->vols[i].in_use)
                continue;
            session_set_remove(&srv->vols[i].open_by, session_id);
            session_set_remove(&srv->vols[i].dt_open_by, session_id);
        }
    }
}

void afp_session_closed(afp_link_t *link, uint16_t session_id) {
    afp_session_release(link, session_id);
    afp_session_t *s = afp_session(link, session_id);
    if (s)
        memset(s, 0, sizeof(*s));
}

uint32_t afp_session_open_forks(afp_link_t *link, uint16_t session_id) {
    return link ? afp_fork_count_session(&link->forks, session_id) : 0;
}

// === The connection's AFP state ================================================

afp_link_t *afp_link_new(struct atalk_conn *conn) {
    afp_link_t *link = calloc(1, sizeof(*link));
    if (!link)
        return NULL;
    link->conn = conn;
    afp_fork_table_init(&link->forks);
    link->enums = enum_table_new();
    if (!link->enums) {
        free(link);
        return NULL;
    }
    return link;
}

void afp_link_free(afp_link_t *link) {
    if (!link)
        return;
    afp_fork_table_fini(&link->forks);
    enum_table_free(link->enums);
    free(link);
}

afp_fork_table_t *afp_link_forks(afp_link_t *link) {
    return link ? &link->forks : NULL;
}

void afp_link_unplug(afp_link_t *link) {
    if (!link)
        return;
    // The Mac is gone: what its sessions held goes with it.  ASP closed the
    // sessions first, so this is what a session left behind.
    for (int i = 0; i < AFP_MAX_SESSIONS; i++)
        if (link->sessions[i].in_use)
            afp_session_closed(link, link->sessions[i].ref);
    afp_fork_close_session_all(&link->forks);
    enum_snapshots_drop(link->enums, ENUM_ANY, ENUM_ANY);
    for (int s = 0; s < AFP_MAX_SERVERS; s++) {
        afp_server_t *srv = afp_server_at(s);
        for (int i = 0; srv && i < AFP_MAX_VOLUMES; i++) {
            srv->vols[i].open_by.n = 0;
            srv->vols[i].dt_open_by.n = 0;
        }
    }
}
