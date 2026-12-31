// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// afp_volume.c
// The server and its volumes: the volume table, publishing and withdrawing a
// share, the object-model accessors, server identity, enablement and message,
// the NBP advertisement, and the ASP GetStatus service status block.
// Part of the AFP server; afp_internal.h has what its files share.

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
#include "host_file.h"
#include "log.h"
#include "macroman.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <stdarg.h>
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

LOG_USE_CLASS(atalk_afp);

// The status block's Machine Type: what a real server reports (the hardware
// it runs on), not the emulator's name.
#define AFP_MACHINE_TYPE "Macintosh"

// AFP versions we speak.  "AFPVersion 2.1" is only advertised because every
// 2.1 command below is implemented; the honest-negotiation rule is
// that this list and the dispatch table move together.  2.2 and 3.x are not
// offered: what they add (Unicode and long names, 64-bit offsets) does not
// map onto this server's HFS-style catalog, and the System 6/7 clients the
// project targets speak 2.1 at most; a newer client falls back to 2.1.
static const char *const k_afp_versions[] = {"AFPVersion 2.0", "AFPVersion 2.1"};

// ============================================================================
// Volume table
// ============================================================================

// Add a session to a handle's set.  Repeated opens from one session are
// idempotent, as the client expects; the set cannot fill, since it holds each
// of at most AFP_MAX_SESSIONS sessions once.
void session_set_add(afp_session_set_t *set, uint16_t session) {
    if (!session_set_has(set, session) && set->n < AFP_MAX_SESSIONS)
        set->ids[set->n++] = session;
}

void session_set_remove(afp_session_set_t *set, uint16_t session) {
    for (uint32_t i = 0; i < set->n; i++) {
        if (set->ids[i] != session)
            continue;
        set->ids[i] = set->ids[--set->n];
        return;
    }
}

bool session_set_has(const afp_session_set_t *set, uint16_t session) {
    for (uint32_t i = 0; i < set->n; i++)
        if (set->ids[i] == session)
            return true;
    return false;
}

// The largest volume ID.  The unit suites build with a small one, so a later
// volume reusing a withdrawn one's ID does not take 65,535 volumes.
#ifndef AFP_VOL_ID_MAX
#define AFP_VOL_ID_MAX 0xFFFFu
#endif

// Per-error-code tally, indexed by (0 - code) so -5000..-5047 map to 0..47.
#define AFP_ERR_TALLY_BASE 5000

afp_server_t *g_afp_servers[AFP_MAX_SERVERS];

// The network's file server (atalk_server_init): the one the atalk_afp_*
// accessors describe.  Every command and session callback names its own.
static afp_server_t *afp_primary(void) {
    return g_afp_servers[0];
}

// Record one command outcome for the stats subtree.
void afp_count_result(afp_server_t *srv, uint8_t opcode, uint32_t result) {
    srv->stats.commands_served++;
    if (result == AFPERR_NoErr) {
        srv->ok_tally[opcode]++;
        return;
    }
    srv->stats.errors++;
    int32_t code = (int32_t)result;
    int idx = -code - AFP_ERR_TALLY_BASE;
    if (idx >= 0 && idx < AFP_ERR_TALLY_COUNT)
        srv->err_tally[idx]++;
}

// ============================================================================
// Volume lifecycle and the object-model accessors
// ============================================================================

// Persisted volume record: the dates that have no per-file home.
//   'GSV2': magic, backup date, creation date (AFP times, 2000 epoch)
//   'GSV1': magic, backup date counted from 1904 (before the 2000 epoch)
#define AFP_VOLREC_MAGIC    0x47535632u // 'GSV2'
#define AFP_VOLREC_MAGIC_V1 0x47535631u // 'GSV1'
#define AFP_VOLREC_SIZE     12
// 1904-01-01 to 2000-01-01, in seconds
#define AFP_EPOCH_1904_TO_2000 3029529600u

// A backup date recorded counted from 1904, as AFP time
static uint32_t vol_backup_from_1904(uint32_t old) {
    if (old == 0 || old == AFP_DATE_NEVER)
        return AFP_DATE_NEVER; // never backed up
    int64_t v = (int64_t)old - (int64_t)AFP_EPOCH_1904_TO_2000;
    if (v <= INT32_MIN)
        v = (int64_t)INT32_MIN + 1;
    return (uint32_t)(int32_t)v;
}

// Path of a volume's control-directory record file.
static bool vol_record_path(const vol_t *v, char *out, size_t cap) {
    return afp_meta_control_path(v->root, "volume", out, cap);
}

// Read the volume record.  A volume seen for the first time gets its
// creation date now, and an old record is rewritten in the current form.
static void vol_record_load(vol_t *v) {
    v->backup_date = AFP_DATE_NEVER;
    v->create_date = 0;
    bool current = false;
    char path[PATH_MAX];
    if (!vol_record_path(v, path, sizeof(path)))
        return;
    FILE *f = fopen(path, "rb");
    if (f) {
        uint8_t rec[AFP_VOLREC_SIZE];
        size_t got = fread(rec, 1, sizeof(rec), f);
        if (got == AFP_VOLREC_SIZE && RD_BE32(rec) == AFP_VOLREC_MAGIC) {
            v->backup_date = RD_BE32(rec + 4);
            v->create_date = RD_BE32(rec + 8);
            current = true;
        } else if (got >= 8 && RD_BE32(rec) == AFP_VOLREC_MAGIC_V1) {
            v->backup_date = vol_backup_from_1904(RD_BE32(rec + 4));
        }
        fclose(f);
    }
    if (!current) {
        v->create_date = afp_meta_time_from_unix((int64_t)time(NULL));
        vol_record_store(v);
    }
}

void vol_record_store(const vol_t *v) {
    char path[PATH_MAX];
    if (!vol_record_path(v, path, sizeof(path)))
        return;
    uint8_t rec[AFP_VOLREC_SIZE];
    WR_BE32(rec, AFP_VOLREC_MAGIC);
    WR_BE32(rec + 4, v->backup_date);
    WR_BE32(rec + 8, v->create_date);
    if (file_write_atomic(path, rec, sizeof(rec)) != 0) // it was rewritten in place
        LOG(1, "AFP: cannot record the dates of volume '%s'", v->name);
}

// What find_vol_slot_by_name returns when no volume has the name.
#define VOL_SLOT_NONE (-1)

static int find_vol_slot_by_name(const afp_server_t *srv, const char *name) {
    if (!name)
        return VOL_SLOT_NONE;
    for (int i = 0; i < AFP_MAX_VOLUMES; i++)
        if (srv->vols[i].in_use && strcmp(srv->vols[i].name, name) == 0)
            return i;
    return VOL_SLOT_NONE;
}

vol_t *find_vol_by_id(afp_server_t *srv, uint16_t id) {
    for (int i = 0; i < AFP_MAX_VOLUMES; i++)
        if (srv->vols[i].in_use && srv->vols[i].vol_id == id)
            return &srv->vols[i];
    return NULL;
}

// The volume a request's Volume ID names, if the session has it open.  ParamErr
// for anything else -- an ID another session opened is not this one's to use.
vol_t *afp_session_vol(const afp_ctx_t *ctx, uint16_t vol_id) {
    vol_t *v = ctx ? find_vol_by_id(ctx->srv, vol_id) : NULL;
    return (v && session_set_has(&v->open_by, ctx->session_id)) ? v : NULL;
}

vol_t *afp_vol_by_id_any(uint16_t id, afp_server_t **out_srv) {
    for (int s = 0; s < AFP_MAX_SERVERS; s++) {
        afp_server_t *srv = g_afp_servers[s];
        for (int i = 0; srv && i < AFP_MAX_VOLUMES; i++)
            if (srv->vols[i].in_use && srv->vols[i].vol_id == id) {
                if (out_srv)
                    *out_srv = srv;
                return &srv->vols[i];
            }
    }
    return NULL;
}

vol_t *find_vol_by_name(afp_server_t *srv, const char *name) {
    int slot = find_vol_slot_by_name(srv, name);
    return slot < 0 ? NULL : &srv->vols[slot];
}

// Report a failure through the caller's message buffer as well as the log, so
// the object model can surface the real reason instead of "see log": errors
// travel in-band.
static int vol_fail(char *err, size_t err_len, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static int vol_fail(char *err, size_t err_len, const char *fmt, ...) {
    char buf[192];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (err && err_len)
        snprintf(err, err_len, "%s", buf);
    LOG(2, "AFP volume: %s", buf);
    return -EINVAL;
}

int atalk_afp_volume_max(void) {
    return AFP_MAX_VOLUMES;
}

// Volume IDs are unique across every server: forks and enumeration snapshots
// are keyed by them alone.
static bool vol_id_in_use(uint32_t id, const void *ctx) {
    (void)ctx;
    for (int s = 0; s < AFP_MAX_SERVERS; s++) {
        const afp_server_t *srv = g_afp_servers[s];
        for (int i = 0; srv && i < AFP_MAX_VOLUMES; i++)
            if (srv->vols[i].in_use && srv->vols[i].vol_id == id)
                return true;
    }
    return false;
}

// Publish `path` as volume `name`, under the next free volume id.
int afp_server_volume_add(afp_server_t *srv, const char *name, const char *path, char *err, size_t err_len) {
    if (err && err_len)
        err[0] = '\0';
    if (!name || !*name)
        return vol_fail(err, err_len, "volume name is required");
    if (!path || !*path)
        return vol_fail(err, err_len, "volume path is required");
    // Clients see the name in MacRoman, so that is what it is measured in, and
    // one MacRoman cannot hold is refused rather than sent as UTF-8.
    uint8_t mac_name[32 * 4];
    int mac_len = macroman_from_utf8(name, mac_name, sizeof(mac_name));
    if (mac_len < 0)
        return vol_fail(err, err_len, "volume name '%s' cannot be written in MacRoman, the Mac's character set", name);
    if (mac_len > AFP_VOL_NAME_MAX)
        return vol_fail(err, err_len, "volume name max %d chars ('%s' is %d)", AFP_VOL_NAME_MAX, name, mac_len);
    if (strchr(name, ':') || strchr(name, '/'))
        return vol_fail(err, err_len, "volume name may not contain ':' or '/'");
    struct stat st;
    if (stat(path, &st) != 0)
        return vol_fail(err, err_len, "path '%s' does not exist (%s)", path, strerror(errno));
    if (!S_ISDIR(st.st_mode))
        return vol_fail(err, err_len, "path '%s' is not a directory", path);
    if (find_vol_slot_by_name(srv, name) >= 0)
        return vol_fail(err, err_len, "volume '%s' already exists", name);

    int slot = -1;
    for (int i = 0; i < AFP_MAX_VOLUMES; i++)
        if (!srv->vols[i].in_use) {
            slot = i;
            break;
        }
    if (slot < 0)
        return vol_fail(err, err_len, "volume table full (max %d)", AFP_MAX_VOLUMES);

    vol_t *v = &srv->vols[slot];
    memset(v, 0, sizeof(*v));
    snprintf(v->name, sizeof(v->name), "%s", name);
    char resolved[PATH_MAX];
    snprintf(v->root, sizeof(v->root), "%s", realpath(path, resolved) ? resolved : path);
    uint32_t id = 0;
    // One cursor for every server's volumes (the first server's), so a later
    // server does not hand out an ID another one used recently.
    if (!atalk_id_alloc(&g_afp_servers[0]->next_vol_id, 1, AFP_VOL_ID_MAX, vol_id_in_use, NULL, &id)) {
        memset(v, 0, sizeof(*v)); // cannot happen: at most AFP_MAX_VOLUMES of 65,535 are held
        return vol_fail(err, err_len, "no volume id is free");
    }
    v->vol_id = (uint16_t)id;
    v->catalog = afp_catalog_open(v->root);
    if (!v->catalog) {
        memset(v, 0, sizeof(*v));
        return vol_fail(err, err_len, "cannot open the CNID catalog under '%s'", path);
    }
    v->desktop = afp_desktop_open(v->root);
    vol_record_load(v);
    v->in_use = true;
    LOG(1, "AFP: added volume '%s' -> '%s' (vol %u, %u catalog entries)", v->name, v->root, (unsigned)v->vol_id,
        afp_catalog_count(v->catalog));
    return slot;
}

// Release a volume's live state without touching the table entry itself.
static void vol_teardown(vol_t *v) {
    afp_fork_close_volume(v->vol_id);
    afp_remote_vol_free(v->remote);
    v->remote = NULL;
    enum_snapshots_drop(NULL, ENUM_ANY, v->vol_id); // in every connection's table
    if (v->catalog)
        afp_catalog_close(v->catalog);
    if (v->desktop)
        afp_desktop_close(v->desktop);
    v->catalog = NULL;
    v->desktop = NULL;
}

int afp_server_volume_remove(afp_server_t *srv, const char *name, char *err, size_t err_len) {
    if (err && err_len)
        err[0] = '\0';
    int slot = find_vol_slot_by_name(srv, name);
    if (slot < 0)
        return vol_fail(err, err_len, "no such volume '%s'", name ? name : "");
    vol_teardown(&srv->vols[slot]);
    memset(&srv->vols[slot], 0, sizeof(srv->vols[slot]));
    LOG(1, "AFP: removed volume '%s'", name);
    return 0;
}

int atalk_afp_volume_add(const char *name, const char *path, char *err, size_t err_len) {
    return afp_server_volume_add(afp_primary(), name, path, err, err_len);
}

int atalk_afp_volume_remove(const char *name, char *err, size_t err_len) {
    return afp_server_volume_remove(afp_primary(), name, err, err_len);
}

int atalk_afp_volume_find(const char *name) {
    const afp_server_t *srv = afp_primary();
    return find_vol_slot_by_name(srv, name);
}

bool atalk_afp_volume_in_use(int slot) {
    afp_server_t *srv = afp_primary();
    return slot >= 0 && slot < AFP_MAX_VOLUMES && srv->vols[slot].in_use;
}
const char *atalk_afp_volume_name(int slot) {
    afp_server_t *srv = afp_primary();
    return atalk_afp_volume_in_use(slot) ? srv->vols[slot].name : NULL;
}
const char *atalk_afp_volume_path(int slot) {
    afp_server_t *srv = afp_primary();
    return atalk_afp_volume_in_use(slot) ? srv->vols[slot].root : NULL;
}
unsigned atalk_afp_volume_vol_id(int slot) {
    afp_server_t *srv = afp_primary();
    return atalk_afp_volume_in_use(slot) ? srv->vols[slot].vol_id : 0;
}
unsigned atalk_afp_volume_open_forks(int slot) {
    afp_server_t *srv = afp_primary();
    return atalk_afp_volume_in_use(slot) ? afp_fork_count_volume(srv->vols[slot].vol_id) : 0;
}
unsigned atalk_afp_volume_sessions_using(int slot) {
    afp_server_t *srv = afp_primary();
    return atalk_afp_volume_in_use(slot) ? srv->vols[slot].open_by.n : 0;
}
unsigned atalk_afp_volume_catalog_generation(int slot) {
    afp_server_t *srv = afp_primary();
    return atalk_afp_volume_in_use(slot) ? afp_catalog_generation(srv->vols[slot].catalog) : 0;
}
unsigned atalk_afp_volume_cnid_count(int slot) {
    afp_server_t *srv = afp_primary();
    return atalk_afp_volume_in_use(slot) ? afp_catalog_count(srv->vols[slot].catalog) : 0;
}

// ============================================================================
// Server identity, enablement, message
// ============================================================================

const char *atalk_afp_get_name(void) {
    afp_server_t *srv = afp_primary();
    return srv->object;
}

bool atalk_afp_get_enabled(void) {
    afp_server_t *srv = afp_primary();
    return srv->enabled;
}

const char *atalk_afp_get_message(void) {
    afp_server_t *srv = afp_primary();
    return srv->message;
}

const char *const *atalk_afp_versions(int *count) {
    if (count)
        *count = GS_ARRAY_COUNT(k_afp_versions);
    return k_afp_versions;
}

const atalk_afp_stats_t *atalk_afp_get_stats(void) {
    afp_server_t *srv = afp_primary();
    srv->stats.open_forks = afp_fork_count_total();
    return &srv->stats;
}

uint64_t atalk_afp_error_count(int32_t code) {
    afp_server_t *srv = afp_primary();
    int idx = -code - AFP_ERR_TALLY_BASE;
    if (idx < 0 || idx >= AFP_ERR_TALLY_COUNT)
        return 0;
    return srv->err_tally[idx];
}

uint64_t afp_ok_count(uint8_t opcode) {
    afp_server_t *srv = afp_primary();
    return srv->ok_tally[opcode];
}

int atalk_afp_error_code_at(int index, int32_t *out_code, uint64_t *out_count) {
    afp_server_t *srv = afp_primary();
    int seen = 0;
    for (int i = 0; i < AFP_ERR_TALLY_COUNT; i++) {
        if (!srv->err_tally[i])
            continue;
        if (seen++ != index)
            continue;
        if (out_code)
            *out_code = -(AFP_ERR_TALLY_BASE + i);
        if (out_count)
            *out_count = srv->err_tally[i];
        return 0;
    }
    return -EINVAL;
}

// Advertise the server as `object` (registering, or renaming in place).  On
// failure the advertisement -- and the caller's stored name -- stay as they were.
static int afp_nbp_publish(afp_server_t *srv, const char *object) {
    return atalk_nbp_publish_host(&srv->nbp_entry, object, AFP_ENTITY_TYPE, srv->socket);
}

// Withdraw the NBP advertisement so the Chooser stops listing the server.
static void afp_nbp_withdraw(afp_server_t *srv) {
    atalk_nbp_withdraw(&srv->nbp_entry);
}

int atalk_afp_set_name(const char *name, char *err, size_t err_len) {
    afp_server_t *srv = afp_primary();
    if (err && err_len)
        err[0] = '\0';
    // Published under the new name first, stored after: a name another entity
    // holds leaves the server advertised, and named, as it was.
    if (atalk_nbp_rename(&srv->nbp_entry, "server name", name, AFP_ENTITY_TYPE, srv->socket, srv->enabled, err,
                         err_len) != 0)
        return -EINVAL;
    snprintf(srv->object, sizeof(srv->object), "%s", name);
    LOG(1, "AFP: server name is now '%s'", srv->object);
    return 0;
}

int atalk_afp_set_enabled(bool enabled, char *err, size_t err_len) {
    afp_server_t *srv = afp_primary();
    if (err && err_len)
        err[0] = '\0';
    if (enabled == srv->enabled)
        return 0;
    srv->enabled = enabled;
    if (enabled) {
        if (afp_nbp_publish(srv, srv->object) != 0) {
            srv->enabled = false;
            return vol_fail(err, err_len, "NBP registration failed");
        }
        LOG(1, "AFP: server enabled");
    } else {
        // Tell every live client the server is going away, then drop their
        // state: NBP lookups stop resolving and OpenSess is refused.
        asp_service_broadcast_attention(srv->asp_service, ATALK_ATTN_SHUTDOWN);
        afp_nbp_withdraw(srv);
        for (int i = 0; i < AFP_MAX_VOLUMES; i++) // this server's forks only
            if (srv->vols[i].in_use)
                afp_fork_close_volume(srv->vols[i].vol_id);
        asp_service_close_sessions(srv->asp_service);
        for (int i = 0; i < AFP_MAX_VOLUMES; i++) {
            srv->vols[i].open_by.n = 0;
            srv->vols[i].dt_open_by.n = 0;
        }
        LOG(1, "AFP: server disabled");
    }
    return 0;
}

int atalk_afp_set_message(const char *message, char *err, size_t err_len) {
    afp_server_t *srv = afp_primary();
    if (err && err_len)
        err[0] = '\0';
    if (message && strlen(message) > AFP_META_COMMENT_MAX)
        return vol_fail(err, err_len, "server message max %d chars", AFP_META_COMMENT_MAX);
    snprintf(srv->message, sizeof(srv->message), "%s", message ? message : "");
    // Nudge every logged-in client to fetch it (AFP_21_22 Table 1-7, "0010").
    if (srv->message[0])
        asp_service_broadcast_attention(srv->asp_service, ATALK_ATTN_SERVER_MSG);
    return 0;
}

// The ASP client: what a session's commands, status request and close mean.
// `ctx` is the server the session is with.
// The connection's AFP part a session callback is for
static afp_link_t *afp_call_link(const asp_call_t *call) {
    return call ? atalk_conn_afp(call->conn) : NULL;
}

static uint32_t afp_asp_command(void *ctx, const asp_call_t *call, uint16_t session_ref, uint8_t opcode,
                                const uint8_t *in, int in_len, uint8_t *out, int out_max, int *out_len) {
    return afp_handle_command(ctx, afp_call_link(call), call, session_ref, opcode, in, in_len, out, out_max, out_len);
}
// The call span of the next command (asp_client_t.call_span)
static uint32_t afp_asp_call_span(void *ctx) {
    (void)ctx;
    return afp_log_call_span();
}
static void afp_asp_close(void *ctx, const asp_call_t *call, uint16_t session_ref) {
    (void)ctx;
    afp_session_closed(afp_call_link(call), session_ref);
}
static int afp_asp_status(void *ctx, uint8_t **out, size_t *out_len) {
    const afp_server_t *srv = ctx ? ctx : afp_primary();
    return atalk_build_status_block(srv->object, AFP_MACHINE_TYPE, out, out_len);
}
static uint32_t afp_asp_open_forks(void *ctx, const asp_call_t *call, uint16_t session_ref) {
    (void)ctx; // forks are keyed by session, which is unique across servers
    return afp_session_open_forks(afp_call_link(call), session_ref);
}
// A disabled server takes no new sessions: the workstation hears ServerBusy.
// (The comment in atalk_afp_set_enabled always said so; nothing did it until
// ASP gained a client.)
static bool afp_asp_open(void *ctx, const asp_call_t *call, uint16_t session_ref) {
    return afp_session_opened(ctx, afp_call_link(call), session_ref);
}
static const char *afp_asp_version(void *ctx, const asp_call_t *call, uint16_t session_ref) {
    (void)ctx;
    return afp_session_version(afp_call_link(call), session_ref);
}
static const asp_client_t k_afp_asp_client = {
    .on_open = afp_asp_open,
    .on_close = afp_asp_close,
    .on_command = afp_asp_command,
    .call_span = afp_asp_call_span,
    .get_status = afp_asp_status,
    .open_forks = afp_asp_open_forks,
    .session_version = afp_asp_version,
};

// Once, when the network comes up: the server is made, takes ASP's sessions
// and advertises itself.  The network owns it (atalk_network_t): its shares,
// name, message and counters, which no machine's lifecycle touches.
afp_server_t *atalk_server_init(void) {
    afp_server_t *srv = calloc(1, sizeof(*srv));
    if (!srv)
        return NULL;
    srv->next_vol_id = 1;
    snprintf(srv->object, sizeof(srv->object), "%s", AFP_ENTITY_OBJECT);
    srv->enabled = true;
    srv->socket = ATALK_HOST_AFP_SOCKET;
    srv->asp_service = 0;
    g_afp_servers[0] = srv;
    asp_set_client(&k_afp_asp_client, srv);
    if (afp_nbp_publish(srv, srv->object) != 0)
        LOG(1, "AFP: failed to register NBP advertisement");
    return srv;
}

// ============================================================================
// Further servers
// ============================================================================

// The ASP sockets of servers 1..3: statically assigned, free of the stack's
// others (6 PAP, 8 and 54 AFP, 9 the ImageWriter).
#define AFP_EXTRA_SOCKET_BASE 10

int atalk_afp_server_max(void) {
    return AFP_MAX_SERVERS;
}

int atalk_afp_server_find(const char *name) {
    for (int i = 0; name && i < AFP_MAX_SERVERS; i++)
        if (g_afp_servers[i] && strcmp(g_afp_servers[i]->object, name) == 0)
            return i;
    return AFP_SERVER_NONE;
}

const char *atalk_afp_server_name(int index) {
    return (index >= 0 && index < AFP_MAX_SERVERS && g_afp_servers[index]) ? g_afp_servers[index]->object : NULL;
}

afp_server_t *afp_server_at(int index) {
    return (index >= 0 && index < AFP_MAX_SERVERS) ? g_afp_servers[index] : NULL;
}

// Another file server on the network: its own Chooser entry (NBP name, type
// AFPServer) on its own ASP socket, with no volumes yet.
int atalk_afp_server_add(const char *name, char *err, size_t err_len) {
    if (err && err_len)
        err[0] = '\0';
    if (atalk_nbp_name_check("server name", name, err, err_len) != 0)
        return -EINVAL;
    if (atalk_afp_server_find(name) >= 0)
        return vol_fail(err, err_len, "a server named '%s' already exists", name);
    int slot = -1;
    for (int i = 1; i < AFP_MAX_SERVERS && slot < 0; i++)
        if (!g_afp_servers[i])
            slot = i;
    if (slot < 0)
        return vol_fail(err, err_len, "server table full (max %d)", AFP_MAX_SERVERS);
    afp_server_t *srv = calloc(1, sizeof(*srv));
    if (!srv)
        return vol_fail(err, err_len, "out of memory");
    snprintf(srv->object, sizeof(srv->object), "%s", name);
    srv->socket = (uint8_t)(AFP_EXTRA_SOCKET_BASE + slot - 1);
    srv->enabled = true;
    srv->asp_service = asp_add_service(srv->socket, &k_afp_asp_client, srv);
    if (srv->asp_service < 0) {
        free(srv);
        return vol_fail(err, err_len, "ASP socket %u is not free", (unsigned)(AFP_EXTRA_SOCKET_BASE + slot - 1));
    }
    g_afp_servers[slot] = srv;
    int rc = afp_nbp_publish(srv, srv->object);
    if (rc != 0) {
        asp_remove_service(srv->asp_service);
        g_afp_servers[slot] = NULL;
        free(srv);
        return vol_fail(err, err_len, "the name '%s' is already taken on the network", name);
    }
    LOG(1, "AFP: server '%s' added on socket %u", srv->object, (unsigned)srv->socket);
    return slot;
}

// Withdraw a server added with atalk_afp_server_add: its sessions close, its
// volumes go, and the Chooser stops listing it.
int atalk_afp_server_remove(const char *name, char *err, size_t err_len) {
    if (err && err_len)
        err[0] = '\0';
    int slot = atalk_afp_server_find(name);
    if (slot < 0)
        return vol_fail(err, err_len, "no such server '%s'", name ? name : "");
    if (slot == 0)
        return vol_fail(err, err_len, "the first server cannot be removed (disable it instead)");
    afp_server_t *srv = g_afp_servers[slot];
    asp_service_broadcast_attention(srv->asp_service, ATALK_ATTN_SHUTDOWN);
    asp_remove_service(srv->asp_service); // closes the sessions
    afp_nbp_withdraw(srv);
    for (int i = 0; i < AFP_MAX_VOLUMES; i++)
        if (srv->vols[i].in_use)
            vol_teardown(&srv->vols[i]);
    g_afp_servers[slot] = NULL;
    free(srv);
    LOG(1, "AFP: server '%s' removed", name);
    return 0;
}

// ============================================================================
// ASP GetStatus - Service Status Block
// ============================================================================

// Helper: write a Pascal string (length byte + bytes). Returns bytes written.
static size_t write_pstr(uint8_t *dst, const char *cstr) {
    // The Mac name for a host string (the server name a script set).
    uint8_t mac[255];
    int m = afp_mac_name(cstr ? cstr : "", mac, sizeof(mac));
    dst[0] = (uint8_t)m;
    if (m)
        memcpy(dst + 1, mac, (size_t)m);
    return 1 + (size_t)m;
}

// Flags word we advertise.  Every bit here is backed by an implementation:
// FPCopyFile is dispatched, FPChangePassword is not, and server messages are
// live through FPGetSrvrMsg and ASP Attention.
static uint16_t afp_srvr_flags(void) {
    return (uint16_t)(AFP_SRVR_FLAG_COPYFILE | AFP_SRVR_FLAG_SERVERMESSAGES | AFP_SRVR_FLAG_NOSAVEPWD);
}

// The server's icon, a folder on a network cable: 32 rows of bitmap, then 32
// of mask, as in an 'ICN#'.  The Finder draws a mounted volume with it.  The
// protocol lets a server leave it out, but the AppleShare client of System
// 7.0.1 then copies a default icon and goes on with that icon's address in
// place of its volume record's: it writes a string over its own code and
// the system heap after it, and the Finder is out of memory from then on.
#define AFP_ICON_AND_MASK_SIZE 256
static const uint8_t k_server_icon[AFP_ICON_AND_MASK_SIZE] = {
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x07, 0xFC, 0x00, 0x00, 0x04, 0x04, 0x00,
    0x00, 0x04, 0x04, 0x00, 0x00, 0x1C, 0x07, 0xFF, 0xF8, 0x10, 0x00, 0x00, 0x08, 0x10, 0x00, 0x00, 0x08, 0x1F, 0xFF,
    0xFF, 0xF8, 0x10, 0x00, 0x00, 0x08, 0x10, 0x00, 0x00, 0x08, 0x10, 0x00, 0x00, 0x08, 0x10, 0x00, 0x00, 0x08, 0x10,
    0x00, 0x00, 0x08, 0x10, 0x00, 0x00, 0x08, 0x10, 0x00, 0x00, 0x08, 0x10, 0x00, 0x00, 0x08, 0x10, 0x00, 0x00, 0x08,
    0x10, 0x00, 0x00, 0x08, 0x1F, 0xFF, 0xFF, 0xF8, 0x00, 0x01, 0x80, 0x00, 0x00, 0x01, 0x80, 0x00, 0x00, 0x01, 0x80,
    0x00, 0x00, 0x01, 0x80, 0x00, 0x00, 0x0F, 0xF0, 0x00, 0x00, 0x08, 0x10, 0x00, 0xFF, 0xF8, 0x1F, 0xFF, 0xFF, 0xF8,
    0x1F, 0xFF, 0x00, 0x0F, 0xF0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x07, 0xFC, 0x00, 0x00, 0x07, 0xFC, 0x00, 0x00, 0x07, 0xFC, 0x00, 0x00,
    0x1F, 0xFF, 0xFF, 0xF8, 0x1F, 0xFF, 0xFF, 0xF8, 0x1F, 0xFF, 0xFF, 0xF8, 0x1F, 0xFF, 0xFF, 0xF8, 0x1F, 0xFF, 0xFF,
    0xF8, 0x1F, 0xFF, 0xFF, 0xF8, 0x1F, 0xFF, 0xFF, 0xF8, 0x1F, 0xFF, 0xFF, 0xF8, 0x1F, 0xFF, 0xFF, 0xF8, 0x1F, 0xFF,
    0xFF, 0xF8, 0x1F, 0xFF, 0xFF, 0xF8, 0x1F, 0xFF, 0xFF, 0xF8, 0x1F, 0xFF, 0xFF, 0xF8, 0x1F, 0xFF, 0xFF, 0xF8, 0x1F,
    0xFF, 0xFF, 0xF8, 0x00, 0x01, 0x80, 0x00, 0x00, 0x01, 0x80, 0x00, 0x00, 0x01, 0x80, 0x00, 0x00, 0x01, 0x80, 0x00,
    0x00, 0x0F, 0xF0, 0x00, 0x00, 0x0F, 0xF0, 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0x0F, 0xF0,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};

// Build Service Status Block per docs/reference/protocols/afp.md
int atalk_build_status_block(const char *server_name, const char *machine_type, uint8_t **out_buf, size_t *out_len) {
    if (!out_buf || !out_len)
        return -EINVAL;
    *out_buf = NULL;
    *out_len = 0;

    const size_t versions_count = GS_ARRAY_LEN(k_afp_versions);
    static const char *const kUams[] = {"No User Authent"};
    const size_t uams_count = GS_ARRAY_LEN(kUams);

    // First, compute total size by simulating layout
    size_t pos = 10; // after the 2-byte offsets (0,2,4,6) + 2-byte Flags (8)
    // The server name in MacRoman, as NBP advertises it, so the Chooser's
    // list and the login dialog show one name.  The setter refused a name
    // MacRoman cannot hold (atalk_nbp_name_check).
    uint8_t mac_name[ATALK_NBP_NAME_MAX];
    int mac_len = macroman_from_utf8(server_name ? server_name : "", mac_name, sizeof(mac_name));
    if (mac_len < 0)
        mac_len = 0;
    size_t server_name_len = 1 + (size_t)mac_len;
    size_t machine_type_len = 1 + (machine_type ? (strlen(machine_type) > 255 ? 255 : strlen(machine_type)) : 0);
    pos += server_name_len; // Server Name P-string
    size_t machine_type_off = pos; // remember offset
    pos += machine_type_len; // Machine Type P-string
    size_t afp_versions_cnt_off = pos; // 1 byte count
    pos += 1;
    for (size_t i = 0; i < versions_count; i++) {
        size_t s = strlen(k_afp_versions[i]);
        if (s > 255)
            s = 255;
        pos += 1 + s;
    }
    size_t uam_cnt_off = pos; // 1 byte count
    pos += 1;
    for (size_t i = 0; i < uams_count; i++) {
        size_t s = strlen(kUams[i]);
        if (s > 255)
            s = 255;
        pos += 1 + s;
    }
    size_t icon_off = pos;
    pos += sizeof(k_server_icon);

    size_t total = pos;
    uint8_t *buf = (uint8_t *)malloc(total);
    if (!buf)
        return -2;
    memset(buf, 0, total);

    WR_BE16(&buf[0], (uint16_t)machine_type_off);
    WR_BE16(&buf[2], (uint16_t)afp_versions_cnt_off);
    WR_BE16(&buf[4], (uint16_t)uam_cnt_off);
    WR_BE16(&buf[6], (uint16_t)icon_off);
    WR_BE16(&buf[8], afp_srvr_flags());

    pos = 10;
    buf[pos++] = (uint8_t)mac_len;
    memcpy(&buf[pos], mac_name, (size_t)mac_len);
    pos += (size_t)mac_len;
    pos += write_pstr(&buf[pos], machine_type ? machine_type : "");
    buf[pos++] = (uint8_t)versions_count;
    for (size_t i = 0; i < versions_count; i++)
        pos += write_pstr(&buf[pos], k_afp_versions[i]);
    buf[pos++] = (uint8_t)uams_count;
    for (size_t i = 0; i < uams_count; i++)
        pos += write_pstr(&buf[pos], kUams[i]);
    memcpy(&buf[icon_off], k_server_icon, sizeof(k_server_icon));

    *out_buf = buf;
    *out_len = total;
    return 0;
}
