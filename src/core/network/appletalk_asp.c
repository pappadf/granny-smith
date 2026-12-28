// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// appletalk_asp.c
// ASP, the AppleTalk Session Protocol (Inside AppleTalk ch. 11) -- the server
// end, on ATP.  Sessions, tickle expiry, attentions, and the two-transaction
// SPWrite; what a command means is the client's business (appletalk_asp.h).
//
// This lived inside appletalk.c and called the AFP server by name: the one
// place in the stack where the transport depended on the application above
// it.  It now has ADSP's shape -- a client registered by the layer above -- so
// ASP can be driven, and tested, without AFP.
//
// Every packet but GetStatus and OpenSess names its session by the one-byte
// session id in ATP user byte 1 (Inside AppleTalk Fig. 11-10).  The session is
// found in one place, asp_find, which also requires the packet to come from
// the node that opened it.

#include "appletalk_asp.h"

#include "afp_wire.h"
#include "appletalk.h"
#include "appletalk_internal.h"
#include "atalk_id.h"
#include "common.h"
#include "gs_assert.h"
#include "log.h"
#include "scheduler.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

LOG_CLASS(atalk_asp);

// SPFunction, ATP user byte 0 (Inside AppleTalk 11-26)
#define ASP_CLOSE_SESS     1
#define ASP_COMMAND        2
#define ASP_GET_STAT       3
#define ASP_OPEN_SESS      4
#define ASP_TICKLE         5
#define ASP_WRITE          6
#define ASP_WRITE_CONTINUE 7
#define ASP_ATTENTION      8

// Events (log.h): one per ASP function a session sees.  A command (or
// write) is a span from cmd to its reply, inside the AFP call it carries;
// the ATP transactions that carry it (its request, a write's
// WriteContinue) are inside it.  The request's treq is written before the
// command is known to ATP, so the command's span id is taken when ATP asks
// (asp_log_parent) and the call's when the command is opened.
static const char *const s_asp_funcs[] = {"0",      "close_sess", "command",        "get_stat",  "open_sess",
                                          "tickle", "write",      "write_continue", "attention", NULL};
static const char *const s_asp_dirs[] = {"in", "out", NULL};
#define ASP_EV(var, name, kind, doc_, tmpl)                                                                            \
    LOG_EVENT_EX(var, atalk_asp, 3, name, kind, (.from = "src", .to = "dst", .doc = doc_), tmpl, F_U32(pkt),           \
                 F_ENUM(dir, s_asp_dirs), F_U8(src), F_U8(dst), F_U8(sess), F_U16(seq), F_ENUM(func, s_asp_funcs),     \
                 F_X32(result))
ASP_EV(asp_ev_open, "open", LOG_INSTANT, "A session opened, or refused (result: the error)",
       "open sess={sess} result={result}")
ASP_EV(asp_ev_close, "close", LOG_INSTANT, "A session closed: by the workstation, or expired (result 1)",
       "close sess={sess}")
ASP_EV(asp_ev_cmd, "cmd", LOG_BEGIN, "A command or write; ends with its reply", "{func} sess={sess} seq={seq}")
ASP_EV(asp_ev_reply, "reply", LOG_END, "A command's reply and its result",
       "reply sess={sess} seq={seq} result={result}")
ASP_EV(asp_ev_tickle, "tickle", LOG_INSTANT, "A keepalive, either way", "tickle {dir} sess={sess}")
ASP_EV(asp_ev_attention, "attention", LOG_INSTANT, "An attention to the workstation (result: the code)",
       "attention sess={sess} code={result}")

// Logs a command's reply, held until the frames that carry it are through
// (atalk_log_end): the command's span ends with its answer on the wire
static void asp_log_reply(struct atalk_conn *conn, uint32_t span, uint8_t func, uint8_t sess, uint8_t node,
                          unsigned seq, uint32_t result) {
    atalk_log_end(conn, &asp_ev_reply, atalk_asp_object(), span, 0, (unsigned)atalk_log_pkt(conn), 1u,
                  (unsigned)ATALK_HOST_NODE, (unsigned)node, (unsigned)sess, seq, (unsigned)func, (unsigned)result);
}

// Logs an ASP event of session `s` (or `sess` on `node` when it has none)
static uint32_t asp_log(struct atalk_conn *conn, log_event_t *ev, uint32_t span, uint32_t parent, int dir, uint8_t func,
                        uint8_t sess, uint8_t node, unsigned seq, uint32_t result) {
    unsigned src = dir == 0 ? node : ATALK_HOST_NODE, dst = dir == 0 ? ATALK_HOST_NODE : node;
    return log_event_span(ev, atalk_asp_object(), span, parent, (unsigned)atalk_log_pkt(conn), (unsigned)dir, src, dst,
                          (unsigned)sess, seq, (unsigned)func, (unsigned)result);
}

// The one ASP version (OpenSess user bytes 2-3)
#define ASP_VERSION 0x0100

// OpenSessReply error codes (Inside AppleTalk Appendix C)
#define ASP_ERR_BAD_VERS_NUM 0xFBD6u // -1066
#define ASP_ERR_SERVER_BUSY  0xFBD1u // -1071

// ASP requires a workstation to tickle every 30 seconds; a server may close a
// session after two minutes of silence (Inside AppleTalk ch. 11).  Expiry runs
// on a scheduler event so a guest that is reset — never sending CloseSess —
// still gets its forks and locks back.  The tickling goes both ways: the
// workstation closes a session it has not heard from in two minutes, so the
// server tickles each session too, from the same event.
#define ASP_SESSION_TIMEOUT_NS (120ULL * 1000000000ULL)
#define ASP_SESSION_SWEEP_NS   (15ULL * 1000000000ULL)
#define ASP_TICKLE_NS          (30ULL * 1000000000ULL)

// ASP SPWrite: the command arrives first, and the server fetches the data
// with a WriteContinue request to the workstation.  The factor of 8 matches
// the ATP burst size cap.
#define ASP_WRITE_QUANTUM (8 * ATP_MAX_ATP_PAYLOAD) // 4624 bytes max per WriteContinue

typedef struct asp_session asp_session_t;
typedef struct asp_service asp_service_t;

// An SPWrite waiting for its data.  Allocated when the Write arrives, freed
// when its WriteContinue completes.
typedef struct {
    asp_session_t *owner; // NULL once the session is gone: complete silently
    atp_request_handle_t *request; // the WriteContinue
    ddp_header_t orig_ddp; // the Write, answered when the data is in
    atp_packet_t orig_atp;
    uint8_t orig_atp_data[ATP_MAX_ATP_PAYLOAD];
    uint8_t afp_opcode;
    uint8_t afp_params[ATP_MAX_ATP_PAYLOAD];
    int afp_params_len;
    uint8_t write_buf[ASP_WRITE_QUANTUM];
    int write_len;
    uint32_t span; // the write's log span (asp_ev_cmd)
    uint32_t call_span; // the span its call opens with (asp_client_t.call_span)
} asp_write_t;

struct asp_session {
    bool in_use;
    uint16_t sess_ref; // the client's key for the session, and the object model's
    uint8_t sess_id; // the one-byte id on the wire, unique among live sessions
    uint8_t wss; // workstation session socket (OpenSess user byte 1)
    uint8_t client_node; // LLAP node of the workstation
    uint64_t last_activity_ns; // guest time of the last packet from this client
    uint64_t last_tickle_ns; // guest time of the last Tickle sent to it
    asp_write_t *write; // an SPWrite waiting for its WriteContinue
    asp_service_t *service; // the server the session was opened with
    asp_link_t *link; // the connection's sessions it is one of
};

#define MAX_ASP_SESS ATALK_ASP_MAX_SESSIONS

// Deferred commands (ASP_RESULT_DEFERRED) the link holds at once
#define ASP_MAX_DEFERRED 8

// A command its client could not answer yet, kept to be run again: the
// request as it came (its data copied out of the receive buffer), and the
// session it belongs to.
typedef struct {
    bool in_use;
    uint16_t sess_ref;
    ddp_header_t ddp;
    atp_packet_t atp;
    uint8_t data[ATP_MAX_ATP_PAYLOAD];
    uint32_t span; // the command's log span (asp_ev_cmd)
    uint32_t call_span; // the span its call opens with, again on each replay
} asp_deferred_t;

struct asp_link {
    struct atalk_conn *conn; // the connection the sessions are on
    asp_server_t *server; // the network's ASP, whose services the sessions use
    asp_link_t *next; // the server's other links
    // Commands are being run (a deferred replay asked for meanwhile waits for
    // the outermost to be answered).
    int running;
    bool retry_wanted;
    asp_session_t sessions[MAX_ASP_SESS];
    uint32_t next_sess_ref; // atalk_id_alloc cursors
    uint32_t next_sess_id;
    atalk_timer_t sweep_timer; // idle-session expiry, armed while any session is open
    asp_deferred_t deferred[ASP_MAX_DEFERRED];
    // A command's reply, at most a full eight-packet response
    uint8_t reply_buf[ATP_MAX_RESPONSE_FRAGMENTS * ATP_MAX_ATP_PAYLOAD];
};

static void asp_in(const ddp_header_t *ddp, atp_packet_t *atp, void *ctx);
static void asp_arm_session_sweep(asp_link_t *link);
static void asp_link_retry_deferred(asp_link_t *link);
static void asp_sweep_cb(void *source, uint64_t data);

// === The clients ==============================================================

// One server on ASP: the socket workstations open sessions on, and the client
// whose commands they carry.  Service 0 is the AFP sockets' (8, and 54 too).
struct asp_service {
    bool in_use;
    uint8_t socket;
    const asp_client_t *client;
    void *client_ctx;
};

// ASP's part of the network: the servers whose sessions it carries.
struct asp_server {
    atalk_network_t *net; // whose ATP sockets the services take
    asp_service_t services[ASP_MAX_SERVICES];
    asp_link_t *links; // every connection's part (asp_link_new), each serving its sessions
};

// The network's, set by asp_init.
static asp_server_t *s_asp_server;

void asp_set_client(const asp_client_t *client, void *ctx) {
    s_asp_server->services[0].client = client;
    s_asp_server->services[0].client_ctx = client ? ctx : NULL;
}

// A span id for the call a command of `svc` will run, when its client logs calls
static uint32_t asp_client_call_span(const asp_service_t *svc) {
    if (!svc->client || !svc->client->on_command || !svc->client->call_span)
        return 0;
    return svc->client->call_span(svc->client_ctx);
}

// Opens a command's span: `span` is the id ATP's treq already names as
// parent (0: take one), inside the call `call` (0: the span open now)
static uint32_t asp_open_command(asp_session_t *s, const atp_packet_t *atp, uint8_t func, uint32_t call) {
    struct atalk_conn *conn = s->link->conn;
    return asp_log(conn, &asp_ev_cmd, atp->parent, call ? call : atalk_log_parent(conn), 0, func, s->sess_id,
                   s->client_node, RD_BE16(&atp->user[2]), 0);
}

// The session's context for its client: its connection and workstation
static asp_call_t asp_session_call(const asp_session_t *s, uint32_t call_span) {
    return (asp_call_t){.conn = s->link->conn, .node = s->client_node, .call_span = call_span};
}

// Runs one command of session `s` through its service's client: inside the
// command's span, its call opening with `call`
static uint32_t asp_client_command(asp_session_t *s, uint8_t opcode, const uint8_t *in, int in_len, uint8_t *out,
                                   int out_max, int *out_len, uint32_t span, uint32_t call) {
    *out_len = 0;
    asp_service_t *svc = s->service;
    if (!svc->client || !svc->client->on_command)
        return AFPERR_CallNotSupported; // nothing serves commands
    asp_link_t *link = s->link;
    link->running++;
    uint32_t prev = atalk_log_set_parent(link->conn, span); // requests the call starts are the command's
    asp_call_t ctx = asp_session_call(s, call);
    uint32_t r = svc->client->on_command(svc->client_ctx, &ctx, s->sess_ref, opcode, in, in_len, out, out_max, out_len);
    atalk_log_set_parent(link->conn, prev);
    link->running--;
    return r;
}

// === Sessions ===================================================================

static bool sess_ref_in_use(uint32_t ref, const void *ctx) {
    const asp_link_t *link = ctx;
    for (int i = 0; i < MAX_ASP_SESS; i++)
        if (link->sessions[i].in_use && link->sessions[i].sess_ref == ref)
            return true;
    return false;
}

static bool sess_id_in_use(uint32_t id, const void *ctx) {
    const asp_link_t *link = ctx;
    for (int i = 0; i < MAX_ASP_SESS; i++)
        if (link->sessions[i].in_use && link->sessions[i].sess_id == id)
            return true;
    return false;
}

// The session a packet from `ddp` names by `sess_id`.  The id is one byte by
// spec ("a unique (per SLS) 1-byte session ID", 11-24): it is allocated unique
// among live sessions, and a packet must come from the node that opened the
// session.  It used to be the low byte of a 16-bit counter, so two live
// sessions 256 opens apart shared it, and any node could drive any session by
// guessing one byte.
static asp_session_t *asp_find(asp_link_t *link, uint8_t sess_id, const ddp_header_t *ddp) {
    if (!link)
        return NULL;
    for (int i = 0; i < MAX_ASP_SESS; i++) {
        asp_session_t *s = &link->sessions[i];
        if (s->in_use && s->sess_id == sess_id && s->client_node == ddp->llap.src)
            return s;
    }
    return NULL;
}

static asp_session_t *asp_by_ref(asp_link_t *link, uint16_t ref) {
    for (int i = 0; i < MAX_ASP_SESS; i++)
        if (link->sessions[i].in_use && link->sessions[i].sess_ref == ref)
            return &link->sessions[i];
    return NULL;
}

// Close a session, however it ends -- CloseSess, expiry, the stack detaching.
// A write waiting for its data is abandoned without an answer (its client is
// gone), and the client lets go of the forks, locks and snapshots the session
// held.
static void asp_session_release(asp_session_t *s) {
    if (!s->in_use)
        return;
    uint16_t ref = s->sess_ref;
    asp_write_t *w = s->write;
    asp_link_t *link = s->link;
    asp_log(link->conn, &asp_ev_close, 0, 0, 1, ASP_CLOSE_SESS, s->sess_id, s->client_node, 0, 0);
    s->write = NULL;
    s->in_use = false;
    if (w) {
        w->owner = NULL;
        atp_request_cancel(w->request); // completes it; asp_wc_on_complete frees it
    }
    for (int i = 0; i < ASP_MAX_DEFERRED; i++) // its deferred commands are nobody's now
        if (link->deferred[i].in_use && link->deferred[i].sess_ref == ref)
            link->deferred[i].in_use = false;
    asp_service_t *svc = s->service;
    if (svc && svc->client && svc->client->on_close) {
        asp_call_t ctx = asp_session_call(s, 0);
        svc->client->on_close(svc->client_ctx, &ctx, ref);
    }
}

// Session numbering travels in the connection's checkpoint block.
void asp_link_numbering(const asp_link_t *link, uint16_t *next_ref, uint8_t *next_id) {
    *next_ref = (uint16_t)link->next_sess_ref;
    *next_id = (uint8_t)link->next_sess_id;
}
void asp_link_set_numbering(asp_link_t *link, uint16_t next_ref, uint8_t next_id) {
    if (next_ref)
        link->next_sess_ref = next_ref;
    if (next_id)
        link->next_sess_id = next_id;
}

// === ASP session views, attention and expiry ================================

// Session-table accessors for `appletalk.afp.sessions`.
int atalk_asp_session_max(void) {
    return MAX_ASP_SESS;
}

// The sessions of `conn` (none for a connection that has no ASP part)
bool atalk_asp_session_in_use(const struct atalk_conn *conn, int index) {
    const asp_link_t *link = conn ? atalk_conn_asp(conn) : NULL;
    return link && index >= 0 && index < MAX_ASP_SESS && link->sessions[index].in_use;
}

bool atalk_asp_session_info(const struct atalk_conn *conn, int index, atalk_session_info_t *out) {
    if (!atalk_asp_session_in_use(conn, index) || !out)
        return false;
    const asp_session_t *s = &atalk_conn_asp(conn)->sessions[index];
    asp_call_t ctx = asp_session_call(s, 0);
    memset(out, 0, sizeof(*out));
    out->session_ref = s->sess_ref;
    out->client_node = s->client_node;
    out->socket = s->wss;
    const asp_service_t *svc = s->service;
    out->server_socket = svc ? svc->socket : 0;
    const char *ver = (svc && svc->client && svc->client->session_version)
                          ? svc->client->session_version(svc->client_ctx, &ctx, s->sess_ref)
                          : NULL;
    snprintf(out->afp_version, sizeof(out->afp_version), "%s", ver ? ver : "");
    out->open_forks = (svc && svc->client && svc->client->open_forks)
                          ? svc->client->open_forks(svc->client_ctx, &ctx, s->sess_ref)
                          : 0;
    uint64_t now = atalk_now_ns(conn);
    out->idle_ns = (now > s->last_activity_ns) ? (now - s->last_activity_ns) : 0;
    return true;
}

// A server-originated request to a session's workstation session socket,
// with no data: an Attention or a Tickle (Inside AppleTalk ch. 11).
static int asp_send_to_workstation(asp_session_t *s, const uint8_t user[4], int retry_limit, bool one_way) {
    if (!s->client_node || !s->wss)
        return -EINVAL;
    atp_request_params_t params = {
        .dest = {.net = 0, .node = s->client_node, .socket = s->wss},
        .src_socket = s->service ? s->service->socket : ATALK_HOST_AFP_SOCKET,
        .bitmap = 0x01, // one response packet is enough
        .mode = ATP_TRANSACTION_ALO,
        .trel_timer_hint = 0,
        .user = {user[0], user[1], user[2], user[3]},
        .payload = NULL,
        .payload_len = 0,
        .retry_timeout_ms = 2000,
        .retry_limit = retry_limit,
        .one_way = one_way,
    };
    return atp_request_submit(s->link->conn, &params, NULL, NULL) ? 0 : -1;
}

// Send an ASP Attention to one session.  The code travels in the ATP user
// bytes (AFP_21_22 Table 1-7 for the code values).
static int asp_send_attention(asp_session_t *s, uint16_t code) {
    const uint8_t user[4] = {ASP_ATTENTION, s->sess_id, (uint8_t)(code >> 8), (uint8_t)code};
    LOG(4, "ASP Attention: session=0x%02X code=0x%04X → node=%u socket=%u", s->sess_id, code, s->client_node, s->wss);
    int rc = asp_send_to_workstation(s, user, 2, false);
    asp_log(s->link->conn, &asp_ev_attention, 0, 0, 1, ASP_ATTENTION, s->sess_id, s->client_node, 0, code);
    return rc;
}

void atalk_asp_close_all_sessions(asp_link_t *link) {
    if (!link)
        return;
    for (int i = 0; i < MAX_ASP_SESS; i++)
        asp_session_release(&link->sessions[i]);
}

// A service's sessions are on every connection the server serves
void asp_service_broadcast_attention(int service, uint16_t code) {
    if (service < 0 || service >= ASP_MAX_SERVICES)
        return;
    const asp_service_t *svc = &s_asp_server->services[service];
    for (asp_link_t *link = s_asp_server->links; link; link = link->next)
        for (int i = 0; i < MAX_ASP_SESS; i++)
            if (link->sessions[i].in_use && link->sessions[i].service == svc)
                asp_send_attention(&link->sessions[i], code);
}

void asp_service_close_sessions(int service) {
    if (service < 0 || service >= ASP_MAX_SERVICES)
        return;
    const asp_service_t *svc = &s_asp_server->services[service];
    for (asp_link_t *link = s_asp_server->links; link; link = link->next)
        for (int i = 0; i < MAX_ASP_SESS; i++)
            if (link->sessions[i].service == svc)
                asp_session_release(&link->sessions[i]);
}

// Whether a command of the session is deferred: the server owes it an answer.
static bool asp_session_waiting(const asp_session_t *s) {
    for (int i = 0; i < ASP_MAX_DEFERRED; i++)
        if (s->link->deferred[i].in_use && s->link->deferred[i].sess_ref == s->sess_ref)
            return true;
    return false;
}

// Close every session that has gone quiet past the ASP timeout, returning
// their forks, locks and desktop references.  A session waiting for a
// deferred command is not quiet, however long the wait: its workstation is
// retrying the command, but the retries are ATP duplicates the XO cache
// takes, and the workstation's own tickles can be far apart.  This closed
// sessions whose folder listing or file took two minutes to come.
static void asp_expire_sessions(asp_link_t *link) {
    uint64_t now = atalk_now_ns(link->conn);
    for (int i = 0; i < MAX_ASP_SESS; i++) {
        asp_session_t *s = &link->sessions[i];
        if (s->in_use && asp_session_waiting(s))
            s->last_activity_ns = now;
        if (!s->in_use || now < s->last_activity_ns + ASP_SESSION_TIMEOUT_NS)
            continue;
        LOG(1, "ASP: session 0x%04X expired after %llu s of silence", s->sess_ref,
            (unsigned long long)((now - s->last_activity_ns) / 1000000000ULL));
        asp_session_release(s);
    }
}

// Tickle each session not tickled for ASP_TICKLE_NS.  Nothing else tells
// the workstation the server is there while a command waits for its data,
// and a workstation that hears nothing for two minutes closes the session
// ("the file server's connection has unexpectedly closed down").  A Tickle
// gets no response; one try each time is enough.
static void asp_tickle_sessions(asp_link_t *link) {
    uint64_t now = atalk_now_ns(link->conn);
    for (int i = 0; i < MAX_ASP_SESS; i++) {
        asp_session_t *s = &link->sessions[i];
        if (!s->in_use || now < s->last_tickle_ns + ASP_TICKLE_NS)
            continue;
        const uint8_t user[4] = {ASP_TICKLE, s->sess_id, 0, 0};
        LOG(6, "ASP Tickle: session=0x%02X → node=%u socket=%u", s->sess_id, s->client_node, s->wss);
        asp_send_to_workstation(s, user, 0, true); // nothing answers a Tickle
        asp_log(link->conn, &asp_ev_tickle, 0, 0, 1, ASP_TICKLE, s->sess_id, s->client_node, 0, 0);
        s->last_tickle_ns = now;
    }
}

// Scheduler callback: expire stale sessions, tickle the rest, and re-arm
// while any remain.
static void asp_sweep_cb(void *source, uint64_t data) {
    (void)data;
    asp_link_t *link = (asp_link_t *)(void *)((char *)source - offsetof(asp_link_t, sweep_timer));
    asp_expire_sessions(link);
    asp_tickle_sessions(link);
    asp_arm_session_sweep(link);
}

static void asp_arm_session_sweep(asp_link_t *link) {
    bool any = false;
    for (int i = 0; i < MAX_ASP_SESS; i++)
        any |= link->sessions[i].in_use;
    if (!any)
        return; // nothing to watch; the next OpenSess re-arms
    atalk_timer_arm(&link->sweep_timer, 0, ASP_SESSION_SWEEP_NS);
}

// === Replies =====================================================================

// How many response packets a request's bitmap leaves room for: up to its
// highest set bit.  A first request asks for a run of low bits, one per
// buffer; a retransmitted one (ALO) clears the bits of the packets already
// received, so counting only the low run read 0xFC as one packet.
static int asp_bitmap_packets(uint8_t bitmap) {
    int n = 0;
    for (int i = 0; i < ATP_MAX_RESPONSE_FRAGMENTS; i++)
        if (bitmap & (1u << i))
            n = i + 1;
    return n > 0 ? n : 1;
}

// Answer a request with `user` and `data`, split across as many response
// packets as the request's bitmap allows.
static void asp_reply(const ddp_header_t *ddp, const atp_packet_t *atp, const uint8_t user[4], const uint8_t *data,
                      int len) {
    if (len <= ATP_MAX_ATP_PAYLOAD) {
        atp_responder_send_simple(ddp, atp, user, len > 0 ? data : NULL, len, false);
        return;
    }
    int max_packets = asp_bitmap_packets(atp->bitmap);
    int num_packets = (len + ATP_MAX_ATP_PAYLOAD - 1) / ATP_MAX_ATP_PAYLOAD;
    if (num_packets > max_packets) {
        // The command handlers size their replies to the bitmap; only a reply
        // that ignores it (a status block too big for the request) lands here.
        LOG(1, "ASP: %d-byte reply cut to the %d packet(s) the request has room for", len, max_packets);
        num_packets = max_packets;
    }
    atp_response_packet_desc_t descs[ATP_MAX_RESPONSE_FRAGMENTS];
    int offset = 0;
    for (int i = 0; i < num_packets; i++) {
        int chunk = len - offset;
        if (chunk > ATP_MAX_ATP_PAYLOAD)
            chunk = ATP_MAX_ATP_PAYLOAD;
        descs[i].payload = data + offset;
        descs[i].payload_len = chunk;
        descs[i].user = user;
        descs[i].sts = false;
        descs[i].eom = (i == num_packets - 1);
        offset += chunk;
    }
    atp_responder_send_packets(ddp, atp, descs, (size_t)num_packets);
}

// A command's reply: the 32-bit result in the four user bytes (CmdResult).
// Data goes with NoErr and with afpEofError: FPRead's last bytes and
// FPCatSearch's last matches arrive in an EofError reply (AFP_21_22).  It
// was sent with NoErr only, so the client parsed whatever its reply buffer
// last held -- System 7.5's Find File took a stale FPGetFileDirParms reply
// for the search's CatPosition and a match count (#169).  Any other error
// carries no data.
static void asp_reply_result(const ddp_header_t *ddp, const atp_packet_t *atp, uint32_t result, const uint8_t *data,
                             int len) {
    uint8_t user[4];
    WR_BE32(user, result);
    bool with_data = result == AFPERR_NoErr || result == AFPERR_EOFErr;
    asp_reply(ddp, atp, user, with_data ? data : NULL, with_data ? len : 0);
}

// === SPWrite ======================================================================

// Called for each ATP response fragment from the client's WriteContinueReply
static void asp_wc_on_response(const atp_response_fragment_t *fragment, void *ctx) {
    asp_write_t *w = (asp_write_t *)ctx;
    if (!w || !fragment || !fragment->data)
        return;
    int avail = ASP_WRITE_QUANTUM - w->write_len;
    int copy = (fragment->data_len < avail) ? fragment->data_len : avail;
    if (copy > 0) {
        memcpy(w->write_buf + w->write_len, fragment->data, (size_t)copy);
        w->write_len += copy;
    }
}

// The WriteContinue finished: run the write and answer the original Write --
// unless the session has gone, in which case nobody is listening.
static void asp_wc_on_complete(atp_request_handle_t *handle, atp_request_result_t result, void *ctx) {
    (void)handle;
    asp_write_t *w = (asp_write_t *)ctx;
    if (!w)
        return;
    asp_session_t *s = w->owner;
    if (!s) {
        free(w);
        return;
    }
    s->write = NULL;
    asp_link_t *link = s->link;
    // The write's call and reply end when the answer to the Write is through
    uint32_t answering = atalk_log_answering(link->conn, w->orig_atp.span);

    uint32_t afp_result;
    uint8_t afp_out[ATP_MAX_ATP_PAYLOAD];
    int afp_len = 0;
    // A WriteContinueReply with no data is a zero-length write (FPWrite with
    // ReqCount 0, an empty FPAddIcon): legal, and the command decides.
    if (result != ATP_REQUEST_RESULT_OK) {
        LOG(2, "ASP WriteContinue failed: result=%d write_len=%d", (int)result, w->write_len);
        afp_result = AFPERR_MiscErr;
    } else {
        // The command's parameters, then the data (FPWrite: 11 bytes + data)
        // Both lengths are bounded by their buffers (578 + 4624 bytes), so
        // the sum cannot overflow; it is sized as size_t all the same.
        size_t combined_len = (size_t)w->afp_params_len + (size_t)w->write_len;
        uint8_t *combined = (uint8_t *)malloc(combined_len ? combined_len : 1);
        if (!combined) {
            afp_result = AFPERR_MiscErr;
        } else {
            memcpy(combined, w->afp_params, (size_t)w->afp_params_len);
            memcpy(combined + w->afp_params_len, w->write_buf, (size_t)w->write_len);
            afp_result = asp_client_command(s, w->afp_opcode, combined, (int)combined_len, afp_out,
                                            (int)sizeof(afp_out), &afp_len, w->span, w->call_span);
            free(combined);
            // A write is not replayed (its data is gone): one the client cannot
            // finish now fails.
            if (afp_result == ASP_RESULT_DEFERRED)
                afp_result = AFPERR_MiscErr;
        }
    }
    LOG(6, "ASP Write complete: opcode=0x%02X result=0x%08X replyLen=%d dataLen=%d", w->afp_opcode, afp_result, afp_len,
        w->write_len);
    asp_reply_result(&w->orig_ddp, &w->orig_atp, afp_result, afp_out, afp_len);
    asp_log_reply(link->conn, w->span, ASP_WRITE, s->sess_id, s->client_node, RD_BE16(&w->orig_atp.user[2]),
                  afp_result);
    atalk_log_answered(link->conn, answering);
    free(w);
    if (link->retry_wanted && !link->running)
        asp_link_retry_deferred(link);
}

static const atp_request_callbacks_t s_asp_wc_callbacks = {
    .on_response = asp_wc_on_response,
    .on_complete = asp_wc_on_complete,
};

// SPWrite: hold the command, fetch the data with a WriteContinue, answer when
// it is in.  One write per session at a time; a second one while the first
// waits is answered with an error rather than dropped.  There used to be one
// pending write for the whole server: a second session's Write got no reply
// at all, and its XO entry swallowed the retransmissions for 30 s.
static void asp_write(asp_session_t *s, const ddp_header_t *ddp, const atp_packet_t *atp) {
    const uint8_t *cmd = atp->data;
    int cmd_len = atp->data_len;
    uint8_t opcode = (cmd_len > 0) ? cmd[0] : 0;
    uint32_t call = asp_client_call_span(s->service);
    uint32_t span = asp_open_command(s, atp, ASP_WRITE, call);
    LOG(6, "ASP Write: session=0x%02X seq=0x%04X opcode=0x%02X len=%d", s->sess_id, (unsigned)RD_BE16(&atp->user[2]),
        opcode, cmd_len);
    if (s->write) {
        LOG(2, "ASP Write: session 0x%02X already has a write waiting for its data", s->sess_id);
        asp_reply_result(ddp, atp, AFPERR_MiscErr, NULL, 0);
        return;
    }
    asp_write_t *w = (asp_write_t *)calloc(1, sizeof(*w));
    if (!w) {
        asp_reply_result(ddp, atp, AFPERR_MiscErr, NULL, 0);
        return;
    }
    w->owner = s;
    w->span = span;
    w->call_span = call;
    w->orig_ddp = *ddp;
    w->orig_atp = *atp;
    // The ATP data points into the receive buffer; keep a copy.
    if (atp->data && atp->data_len > 0) {
        int dlen = (atp->data_len > (int)sizeof(w->orig_atp_data)) ? (int)sizeof(w->orig_atp_data) : atp->data_len;
        memcpy(w->orig_atp_data, atp->data, (size_t)dlen);
        w->orig_atp.data = w->orig_atp_data;
        w->orig_atp.data_len = dlen;
    }
    w->afp_opcode = opcode;
    if (cmd_len > 1) {
        w->afp_params_len = cmd_len - 1;
        if (w->afp_params_len > (int)sizeof(w->afp_params))
            w->afp_params_len = (int)sizeof(w->afp_params);
        memcpy(w->afp_params, cmd + 1, (size_t)w->afp_params_len);
    }

    uint8_t wc_data[2];
    WR_BE16(wc_data, ASP_WRITE_QUANTUM);
    atp_request_params_t wc_params = {
        .dest = {.net = 0, .node = s->client_node, .socket = s->wss},
        .src_socket = s->service->socket,
        .bitmap = 0xFF, // request up to 8 response packets
        .mode = ATP_TRANSACTION_XO,
        .trel_timer_hint = 0,
        .user = {ASP_WRITE_CONTINUE, s->sess_id, atp->user[2], atp->user[3]},
        .payload = wc_data,
        .payload_len = 2,
        .retry_timeout_ms = 5000,
        .retry_limit = 10,
    };
    LOG(6, "ASP WriteContinue: node=%u wss=%u bufSize=%u", s->client_node, s->wss, ASP_WRITE_QUANTUM);
    s->write = w;
    struct atalk_conn *conn = s->link->conn;
    uint32_t prev = atalk_log_set_parent(conn, span); // the WriteContinue is the write's
    w->request = atp_request_submit(conn, &wc_params, &s_asp_wc_callbacks, w);
    atalk_log_set_parent(conn, prev);
    if (!w->request) {
        LOG(2, "ASP WriteContinue: failed to submit ATP request");
        s->write = NULL;
        free(w);
        asp_reply_result(ddp, atp, AFPERR_MiscErr, NULL, 0);
    }
    // otherwise the answer is deferred until the WriteContinue completes
}

// === The server socket ===========================================================

// SPGetStatus: the service status block, whatever the request carried.  It
// used to hand a GetStatus that carried data to the AFP dispatcher as a
// command from session 0 -- a second, session-free command channel.
static void asp_get_status(asp_service_t *svc, const ddp_header_t *ddp, const atp_packet_t *atp) {
    LOG(3, "ASP GetStatus: request from node=%u socket=%u", ddp->llap.src, ddp->src_socket);
    uint8_t *block = NULL;
    size_t block_len = 0;
    int rc =
        (svc->client && svc->client->get_status) ? svc->client->get_status(svc->client_ctx, &block, &block_len) : -1;
    static const uint8_t zero[4] = {0, 0, 0, 0};
    // A block longer than one packet goes out in as many as the request has
    // room for (asp_reply logs a block cut short); it used to be clamped to
    // one packet without a word.
    size_t max_len = (size_t)ATP_MAX_RESPONSE_FRAGMENTS * ATP_MAX_ATP_PAYLOAD;
    if (rc == 0 && block && block_len > max_len)
        LOG(1, "ASP GetStatus: status block of %zu bytes cut to %zu", block_len, max_len);
    int len = (rc == 0 && block) ? (int)(block_len > max_len ? max_len : block_len) : 0;
    asp_reply(ddp, atp, zero, len > 0 ? block : NULL, len);
    free(block);
}

// OpenSess: user bytes [4, WSS, version]; the reply's are [SSS, SessID, error]
// (Inside AppleTalk 11-26).  A refusal is by the spec's codes: BadVersNum for
// a version other than 1.0, ServerBusy when the table is full or the client
// will not take the session (the AFP server is disabled).  A full table used
// to answer "1", no ASP code at all.
static void asp_open_session(asp_link_t *link, asp_service_t *svc, const ddp_header_t *ddp, const atp_packet_t *atp) {
    uint8_t wss = atp->user[1];
    uint16_t version = RD_BE16(&atp->user[2]);
    uint16_t err = 0;
    asp_session_t *s = NULL;
    uint32_t ref = 0, id = 0;
    if (version != ASP_VERSION) {
        err = ASP_ERR_BAD_VERS_NUM;
    } else {
        for (int i = 0; i < MAX_ASP_SESS && !s; i++)
            if (!link->sessions[i].in_use)
                s = &link->sessions[i];
        asp_call_t ctx = {.conn = link->conn, .node = ddp->llap.src};
        if (!s || !atalk_id_alloc(&link->next_sess_ref, 1, 0xFFFF, sess_ref_in_use, link, &ref) ||
            !atalk_id_alloc(&link->next_sess_id, 1, 255, sess_id_in_use, link, &id)) {
            err = ASP_ERR_SERVER_BUSY;
            s = NULL;
        } else if (svc->client && svc->client->on_open && !svc->client->on_open(svc->client_ctx, &ctx, (uint16_t)ref)) {
            err = ASP_ERR_SERVER_BUSY;
            s = NULL;
        }
    }
    uint8_t user[4] = {0, 0, 0, 0};
    if (s) {
        memset(s, 0, sizeof(*s));
        s->in_use = true;
        s->link = link;
        s->sess_ref = (uint16_t)ref;
        s->sess_id = (uint8_t)id;
        s->wss = wss;
        s->client_node = ddp->llap.src;
        s->last_activity_ns = atalk_now_ns(link->conn);
        s->last_tickle_ns = s->last_activity_ns;
        s->service = svc;
        asp_arm_session_sweep(link);
        user[0] = svc->socket; // the session's server socket (SSS)
        user[1] = s->sess_id;
        LOG(4, "ASP OpenSess: id=0x%02X ref=0x%04X node=%u wss=%u", s->sess_id, s->sess_ref, s->client_node, wss);
    } else {
        WR_BE16(&user[2], err);
        LOG(1, "ASP OpenSess from node %u refused: %s", ddp->llap.src,
            err == ASP_ERR_BAD_VERS_NUM ? "unknown ASP version" : "server busy");
    }
    atp_responder_send_simple(ddp, atp, user, NULL, 0, false);
    asp_log(link->conn, &asp_ev_open, 0, atp->span, 1, ASP_OPEN_SESS, s ? s->sess_id : 0, ddp->llap.src, 0, err);
}

// Keep a command its client deferred, to be run again by asp_retry_deferred.
// False when the table is full.
static bool asp_defer(asp_session_t *s, const ddp_header_t *ddp, const atp_packet_t *atp, uint32_t span,
                      uint32_t call) {
    for (int i = 0; i < ASP_MAX_DEFERRED; i++) {
        asp_deferred_t *d = &s->link->deferred[i];
        if (d->in_use)
            continue;
        d->in_use = true;
        d->sess_ref = s->sess_ref;
        d->span = span;
        d->call_span = call;
        d->ddp = *ddp;
        d->atp = *atp;
        int len = atp->data_len > (int)sizeof(d->data) ? (int)sizeof(d->data) : atp->data_len;
        if (atp->data && len > 0)
            memcpy(d->data, atp->data, (size_t)len); // the ATP data points into the receive buffer
        d->atp.data = d->data;
        d->atp.data_len = len > 0 ? len : 0;
        return true;
    }
    return false;
}

// True when `atp` from `ddp` is a retransmission of a command already
// deferred: the workstation retries while it waits, and the answer goes to
// the original when it is ready.
static bool asp_is_deferred(const asp_link_t *link, const ddp_header_t *ddp, const atp_packet_t *atp) {
    for (int i = 0; i < ASP_MAX_DEFERRED; i++) {
        const asp_deferred_t *d = &link->deferred[i];
        if (d->in_use && d->atp.tid == atp->tid && d->ddp.llap.src == ddp->llap.src &&
            d->ddp.src_socket == ddp->src_socket)
            return true;
    }
    return false;
}

// Run one command and answer it -- or keep it, if its client defers it.  A
// replay (the request is already kept) that defers again sends nothing and
// returns false; true once the command is answered.
static bool asp_run_command(asp_session_t *s, const ddp_header_t *ddp, const atp_packet_t *atp, bool replay,
                            uint32_t span, uint32_t call) {
    const uint8_t *cmd = atp->data;
    int cmd_len = atp->data_len;
    uint8_t opcode = (cmd_len > 0) ? cmd[0] : 0;
    int max_packets = asp_bitmap_packets(atp->bitmap);
    // The reply is built in the link's buffer, not a 4.6 KB stack array:
    // commands run one at a time, to completion, on the worker thread.
    asp_link_t *link = s->link;
    uint8_t *afp_out = link->reply_buf;
    int afp_len = 0;
    // The call and the reply end when the answer is through (a replay runs
    // outside the request's own dispatch)
    uint32_t answering = atalk_log_answering(link->conn, atp->span);
    uint32_t result = asp_client_command(s, opcode, (cmd_len > 0) ? (cmd + 1) : NULL, (cmd_len > 0) ? (cmd_len - 1) : 0,
                                         afp_out, max_packets * ATP_MAX_ATP_PAYLOAD, &afp_len, span, call);
    LOG(6, "ASP Command result: opcode=0x%02X result=0x%08X replyLen=%d", opcode, result, afp_len);
    if (result == ASP_RESULT_DEFERRED) {
        atalk_log_answered(link->conn, answering);
        if (replay)
            return false; // still waiting; the caller keeps the entry
        if (asp_defer(s, ddp, atp, span, call)) {
            LOG(3, "ASP Command deferred: session=0x%02X opcode=0x%02X", s->sess_id, opcode);
            return false;
        }
        answering = atalk_log_answering(link->conn, atp->span);
        LOG(1, "ASP: no room to defer command 0x%02X", opcode);
        result = AFPERR_MiscErr;
        afp_len = 0;
    }
    asp_reply_result(ddp, atp, result, afp_out, afp_len);
    asp_log_reply(link->conn, span, ASP_COMMAND, s->sess_id, s->client_node, RD_BE16(&atp->user[2]), result);
    atalk_log_answered(link->conn, answering);
    return true;
}

static void asp_link_retry_deferred(asp_link_t *link) {
    if (link->running) {
        link->retry_wanted = true; // run once the command in progress is answered
        return;
    }
    do {
        link->retry_wanted = false;
        for (int i = 0; i < ASP_MAX_DEFERRED; i++) {
            asp_deferred_t *d = &link->deferred[i];
            if (!d->in_use)
                continue;
            asp_session_t *s = asp_by_ref(link, d->sess_ref);
            if (!s) {
                d->in_use = false;
                continue;
            }
            // Run from a copy: the command may close the session, which
            // clears the entry.
            asp_deferred_t copy = *d;
            copy.atp.data = copy.data;
            if (asp_run_command(s, &copy.ddp, &copy.atp, true, copy.span, copy.call_span))
                d->in_use = false;
        }
    } while (link->retry_wanted); // more data arrived during the replay
}

// The client's data is in: every connection's deferred commands run again
void asp_retry_deferred(void) {
    if (!s_asp_server)
        return;
    for (asp_link_t *link = s_asp_server->links; link; link = link->next)
        asp_link_retry_deferred(link);
}

static void asp_in(const ddp_header_t *ddp, atp_packet_t *atp, void *ctx) {
    asp_service_t *svc = (asp_service_t *)ctx;
    if (!ddp || !atp || !svc || !svc->in_use)
        return;
    asp_link_t *link = atalk_conn_asp(ddp->conn); // the connection the request came in on
    if (!link)
        return;
    uint8_t func = atp->user[0];
    if (func == ASP_GET_STAT) {
        asp_get_status(svc, ddp, atp);
        return;
    }
    if (func == ASP_OPEN_SESS) {
        asp_open_session(link, svc, ddp, atp);
        return;
    }

    static const uint8_t zero[4] = {0, 0, 0, 0};
    asp_session_t *s = asp_find(link, atp->user[1], ddp);
    if (!s) {
        switch (func) {
        case ASP_COMMAND:
        case ASP_WRITE:
            // A command on a session that is not open is answered, not run.
            // It used to run as "session 0", with no login.
            LOG(2, "ASP: function %u for unknown session 0x%02X from node %u", func, atp->user[1], ddp->llap.src);
            asp_reply_result(ddp, atp, AFPERR_SessClosed, NULL, 0);
            return;
        case ASP_CLOSE_SESS:
            atp_responder_send_simple(ddp, atp, zero, NULL, 0, false); // already closed
            return;
        default:
            if (func == ASP_TICKLE)
                atp_log_one_way(ddp, atp); // a stray Tickle: nothing answers it
            return;
        }
    }
    s->last_activity_ns = atalk_now_ns(link->conn); // any traffic is liveness

    switch (func) {
    case ASP_TICKLE:
        // One-way keepalive (no response).  It is what keeps a session
        // alive; a client that stops tickling is expired by the sweep.
        asp_log(link->conn, &asp_ev_tickle, 0, atp->span, 0, ASP_TICKLE, s->sess_id, s->client_node, 0, 0);
        atp_log_one_way(ddp, atp);
        return;
    case ASP_CLOSE_SESS:
        // The session is in user byte 1, and CloseSess carries no data
        // (Fig. 11-10).  This read a "session ref" from the ATP data, which
        // is always absent, so no CloseSess ever closed anything: every
        // unmount left the session held until the two-minute sweep, and with
        // four slots a fifth mount inside that window was refused.  The
        // reply's user bytes are zero, and it carries no data.
        LOG(4, "ASP CloseSess: session=0x%02X", s->sess_id);
        asp_session_release(s);
        atp_responder_send_simple(ddp, atp, zero, NULL, 0, false);
        return;
    case ASP_COMMAND: {
        if (s->service != svc)
            return; // a session is addressed on its own server's socket
        LOG(6, "ASP Command: session=0x%02X seq=0x%04X opcode=0x%02X len=%d", s->sess_id,
            (unsigned)RD_BE16(&atp->user[2]), atp->data_len > 0 ? atp->data[0] : 0, atp->data_len);
        if (asp_is_deferred(link, ddp, atp))
            return; // a retransmission of one still waiting for its data
        uint32_t call = asp_client_call_span(svc);
        uint32_t span = asp_open_command(s, atp, ASP_COMMAND, call);
        asp_run_command(s, ddp, atp, false, span, call);
        if (link->retry_wanted)
            asp_link_retry_deferred(link);
        return;
    }
    case ASP_WRITE:
        if (s->service != svc)
            return; // as for Command: a session is addressed on its own server's socket
        asp_write(s, ddp, atp);
        return;
    default:
        LOG(3, "ASP: unknown function %u on session 0x%02X", func, s->sess_id);
        atp_responder_send_simple(ddp, atp, zero, NULL, 0, false);
        return;
    }
}

// === Lifecycle ==================================================================

// Forget every session and every pending write without calling back: the
// connection is being unplugged (its ATP requests are dropped with it).
static void asp_reset(asp_link_t *link) {
    for (int i = 0; i < MAX_ASP_SESS; i++)
        free(link->sessions[i].write);
    memset(link->sessions, 0, sizeof(link->sessions));
    memset(link->deferred, 0, sizeof(link->deferred));
}

// ATP's question before a new request's treq is written: the span id of
// the command it carries, which asp_in opens with it (atp->parent).  Only
// the requests asp_in opens a command for: a Command on its session's own
// server that is not a deferred one's retransmission, and a Write on it.
static uint32_t asp_log_parent(const ddp_header_t *ddp, const atp_packet_t *atp, void *ctx) {
    asp_service_t *svc = (asp_service_t *)ctx;
    asp_link_t *link = ddp ? atalk_conn_asp(ddp->conn) : NULL;
    if (!link || !svc || !svc->in_use || !log_event_on(&asp_ev_cmd))
        return 0;
    uint8_t func = atp->user[0];
    if (func != ASP_COMMAND && func != ASP_WRITE)
        return 0;
    asp_session_t *s = asp_find(link, atp->user[1], ddp);
    if (!s || s->service != svc || (func == ASP_COMMAND && asp_is_deferred(link, ddp, atp)))
        return 0;
    return log_span_new();
}

static const atp_socket_handler_t k_asp_handler = {.handle_request = asp_in, .log_parent = asp_log_parent};

asp_server_t *asp_init(atalk_network_t *net) {
    asp_server_t *server = calloc(1, sizeof(*server));
    if (!server)
        return NULL;
    s_asp_server = server;
    server->net = net;
    asp_service_t *svc = &server->services[0];
    svc->in_use = true;
    svc->socket = ATALK_HOST_AFP_SOCKET;
    atp_register_socket_handler(net, ATALK_HOST_AFP_SOCKET, &k_asp_handler, svc);
    atp_register_socket_handler(net, ATALK_HOST_AFP_COMPAT_SOCKET, &k_asp_handler, svc);
    return server;
}

int asp_add_service(uint8_t socket, const asp_client_t *client, void *ctx) {
    for (int i = 1; i < ASP_MAX_SERVICES; i++) {
        asp_service_t *svc = &s_asp_server->services[i];
        if (svc->in_use)
            continue;
        if (atp_socket_handler_in_use(s_asp_server->net, socket) ||
            atp_register_socket_handler(s_asp_server->net, socket, &k_asp_handler, svc) != 0)
            return -EINVAL; // the socket is someone else's
        svc->in_use = true;
        svc->socket = socket;
        svc->client = client;
        svc->client_ctx = ctx;
        return i;
    }
    return -EINVAL;
}

void asp_remove_service(int service) {
    if (service <= 0 || service >= ASP_MAX_SERVICES || !s_asp_server->services[service].in_use)
        return;
    asp_service_close_sessions(service);
    asp_service_t *svc = &s_asp_server->services[service];
    atp_unregister_socket_handler(s_asp_server->net, svc->socket);
    memset(svc, 0, sizeof(*svc));
}

asp_link_t *asp_link_new(struct atalk_conn *conn, asp_server_t *server) {
    asp_link_t *link = calloc(1, sizeof(*link));
    if (!link)
        return NULL;
    link->conn = conn;
    link->server = server;
    if (server) {
        link->next = server->links;
        server->links = link;
    }
    link->next_sess_ref = 0x0021;
    link->next_sess_id = 1;
    return link;
}

void asp_link_free(asp_link_t *link) {
    if (!link)
        return;
    asp_reset(link);
    if (link->server)
        for (asp_link_t **pp = &link->server->links; *pp; pp = &(*pp)->next)
            if (*pp == link) {
                *pp = link->next;
                break;
            }
    free(link);
}

void asp_link_register_timers(struct atalk_conn *conn, asp_link_t *link) {
    atalk_timer_init(conn, &link->sweep_timer, "asp.session_sweep", &asp_sweep_cb);
}
