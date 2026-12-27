// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// appletalk.c
// AppleTalk networking protocol stack implementation.

// ============================================================================
// Includes
// ============================================================================

#include "appletalk.h"
#include "ether_common.h"
#include "iw_printer.h"
#include "system_internal.h"

#include "afp_server.h"
#include "appletalk_adsp.h"
#include "appletalk_aevt.h"
#include "appletalk_asp.h"
#include "appletalk_internal.h"
#include "appletalk_ppc.h"
#include "atalk_id.h"
#include "checkpoint.h"
#include "common.h"
#include "gs_assert.h"
#include "laserwriter_job.h"
#include "log.h"
#include "macroman.h"
#include "object.h"
#include "scc.h"
#include "scheduler.h"
#include "shell.h"
#include "system.h"
#include "value.h"
#include "job/job.h" // EMU_THREAD_CHECK

#include <assert.h>
#include <ctype.h>
#include <inttypes.h>
#include <limits.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// ============================================================================
// Constants and Macros
// ============================================================================

// LLAP's data field holds at most 600 bytes (Inside AppleTalk, LLAP chapter), the
// link's own limit: the longest DDP datagram, an extended header and a full
// 586-byte payload, fits it with a byte to spare.
#define LLAP_DATA_MAX_SIZE 600
static_assert(DDP_EXTENDED_HEADER_SIZE + DDP_MAX_DATA_SIZE <= LLAP_DATA_MAX_SIZE,
              "a DDP datagram must fit one LLAP frame");

#define LLAP_DDP_SHORT    0x01
#define LLAP_DDP_EXTENDED 0x02

#define LLAP_ENQ 0x81
#define LLAP_ACK 0x82
#define LLAP_RTS 0x84
#define LLAP_CTS 0x85

// One directed data frame parked for LocalTalk's RTS/CTS exchange: LLAP
// requires a directed transmission to open with lapRTS and send the data
// only after the receiver grants a lapCTS.  The classic 68k .MPP driver
// happens to latch a bare data frame anyway, but Mac OS 8.1's native
// PowerMac LocalTalk driver's receive state machine only accepts a data
// frame it has granted — without the handshake every directed reply
// (e.g. the Chooser's NBP LookupReply) is silently discarded by the
// guest.  Control frames and broadcasts stay direct (broadcasts open
// with an ungated lapRTS to $FF on the wire; our transport delivers
// whole frames, so the preamble is not needed there).
//
// A FIFO, not a single slot: an ATP response arrives here as a burst of up
// to eight directed frames, and every one of them has to complete its own
// RTS/CTS exchange in turn — a single parking slot would drop all but the
// last and stall every multi-packet transfer (the AFP file copy hung on
// exactly that).  One frame is in flight at a time; the next RTS goes out
// when the previous frame's CTS-triggered send has happened.
#define LLAP_RTS_QUEUE_DEPTH 32

// What a datagram of ours logs above the link once its frame is on the wire
// (a directed frame waits for its lapCTS): the ATP packet it carries, in
// transaction `span` inside `parent`.  A request's treq opens the span with
// the first frame of its dialog (its lapRTS); a tresp or trel ends it, and a
// one-way request closes it, when the frame has finished on the wire.
typedef struct {
    bool atp; // it carries an ATP packet to log
    bool retry; // a retransmission
    bool one_way; // a request no response answers: its span ends with its frame
    bool begun; // its treq is logged (at its lapRTS)
    uint32_t span, parent;
} tx_log_t;

typedef struct {
    uint8_t dst;
    size_t len;
    uint8_t buf[3 + LLAP_DATA_MAX_SIZE]; // header + payload
    uint32_t pkt; // its packet number in the log (atalk_log_pkt)
    uint32_t parent; // the span it was sent inside
    tx_log_t tx; // what it logs above the link when it goes out
} llap_queued_frame_t;

// The RTS/CTS queue of one connection.
typedef struct {
    llap_queued_frame_t q[LLAP_RTS_QUEUE_DEPTH];
    int head, count; // ring; q[head] is the frame whose RTS is on the wire
    bool rts_out; // an RTS for q[head] has been sent and awaits its CTS
    int attempts; // RTSs sent for q[head] without a CTS
    uint32_t generation; // bumps on every RTS; a stale timeout is ignored
} llap_rts_queue_t;

#define ATP_MAX_HANDLERS     8
#define ATP_MAX_OUTGOING     16
#define ATP_MAX_XO_CACHE     16
#define ATP_DEFAULT_RETRY_MS 2000u

// A server socket's request handler (ASP on 8 and 54, PAP on 6).
typedef struct {
    bool in_use;
    uint8_t socket;
    atp_socket_handler_t handler;
    void *ctx;
} atp_handler_slot_t;

// One transaction this host originated.
struct atp_request_handle {
    struct atalk_conn *conn; // the connection the request was submitted on (its slot pool's owner)
    bool in_use;
    bool xo;
    bool infinite_retries;
    uint8_t src_socket;
    uint16_t tid;
    uint8_t base_ctl;
    uint8_t trel_hint;
    uint8_t initial_bitmap;
    uint8_t pending_bitmap;
    uint8_t user[4];
    uint8_t payload[ATP_MAX_ATP_PAYLOAD];
    int payload_len;
    atalk_socket_addr_t dest;
    uint64_t retry_timeout_ns;
    int retries_remaining;
    uint32_t timer_generation;
    atp_request_callbacks_t callbacks;
    void *cb_ctx;
    uint32_t span, parent; // the transaction's log span and what it runs inside
    bool one_way; // no response comes (a tickle): its span ends with its frame
    // Responses are handed up in sequence order: next_seq is the lowest
    // requested sequence number not yet delivered, held_mask the packets
    // that arrived ahead of it (their bytes wait in the connection's
    // atp_held table, indexed like atp_requests).
    uint8_t next_seq;
    uint8_t held_mask;
};

// A response packet that arrived ahead of a lower-numbered one it follows
typedef struct {
    bool eom, sts;
    uint8_t user[4];
    int len;
    uint8_t data[ATP_MAX_ATP_PAYLOAD];
} atp_held_packet_t;

typedef struct {
    bool valid;
    uint8_t seq;
    int len;
    uint8_t bytes[DDP_MAX_DATA_SIZE];
} atp_resp_packet_cache_t;

// An exactly-once transaction the guest sent us: the response, kept for a
// retransmitted request until the release timer or the guest's TRel.
typedef struct {
    bool in_use;
    bool response_ready;
    uint16_t tid;
    uint8_t requester_node;
    uint8_t requester_socket;
    uint8_t responder_socket;
    uint8_t trel_hint;
    uint32_t release_generation;
    uint32_t span; // the transaction's log span: a retransmitted request repeats it
    uint32_t parent; // the span its handler opened around it (atp_packet_t.parent)
    atp_resp_packet_cache_t packets[ATP_MAX_RESPONSE_FRAGMENTS];
} atp_xo_entry_t;

#define NBP_OBJECT_MAX            ATALK_NBP_NAME_MAX
#define NBP_TYPE_MAX              ATALK_NBP_NAME_MAX
#define NBP_ZONE_MAX              ATALK_NBP_NAME_MAX
#define NBP_MAX_ENTRIES           ATALK_NBP_MAX_ENTRIES
#define NBP_MAX_TUPLES_PER_PACKET 8
#define NBP_APPROX_CHAR           0xC5 // MacRoman "≈" wildcard per Inside AppleTalk

struct atalk_nbp_entry {
    bool in_use;
    char object[NBP_OBJECT_MAX + 1];
    char type[NBP_TYPE_MAX + 1];
    char zone[NBP_ZONE_MAX + 1];
    uint8_t object_len;
    uint8_t type_len;
    uint8_t zone_len;
    uint16_t net;
    uint8_t node;
    uint8_t socket;
    uint8_t enumerator;
};

// One outstanding outgoing lookup.  The PPC browse is the only client, and it
// re-issues rather than queueing, so a single slot is enough.
typedef struct {
    bool active;
    uint8_t nbp_id;
    atalk_nbp_reply_fn cb;
    void *ctx;
} nbp_lookup_t;

// EtherTalk Phase 2 on a machine's Ethernet port (Inside AppleTalk, 2nd ed.,
// ch. 3, "EtherTalk and TokenTalk"; ch. 2, "AARP").
#define ELAP_LLC_SIZE    8 // AA AA 03 + the SNAP protocol identifier
#define ELAP_HEADER_SIZE (14 + ELAP_LLC_SIZE)
#define ELAP_MAX_FRAME   (ELAP_HEADER_SIZE + DDP_EXTENDED_HEADER_SIZE + DDP_MAX_DATA_SIZE)
#define AARP_PACKET_SIZE 28
#define AARP_REQUEST     1
#define AARP_RESPONSE    2
#define AARP_PROBE       3
#define ELAP_AARP_CACHE  8

// What the network knows of the Ethernet cable: the port's hooks, the
// host's address on it, and the stations it has heard.
typedef struct {
    ether_link_t to_nic; // the controller's receive side (no hook: no Ethernet port attached)
    uint16_t net; // the host's network number on the cable (the guest's)
    bool net_known;
    uint8_t guest_mac[6]; // the last station heard: the default destination
    bool guest_known;
    struct {
        bool valid;
        uint16_t net;
        uint8_t node;
        uint8_t mac[6];
    } aarp[ELAP_AARP_CACHE];
    int aarp_next; // round-robin replacement cursor
} atalk_ether_t;

// Every timer one connection has registered with its machine's scheduler,
// so unplugging it can drop their pending events: the link and transport
// timers below, and those of the layers above (ASP, ADSP, the printer's PAP
// and LaserWriter timers).
#define ATALK_MAX_TIMERS 16

// ============================================================================
// The network and the connection (appletalk.h, "Lifecycle")
// ============================================================================

// An ATP record that ends a transaction (a tresp, a trel, a close), waiting
// for the end of the frame that carries it: a span ends when its last frame
// has finished on the wire, so the frames nest inside it in time
typedef struct {
    bool in_use;
    bool retry;
    uint8_t dir, src, dst;
    uint8_t close; // 0: the packet's own record; else an atp close reason + 1
    uint8_t hdr[8]; // the ATP header (control, bitmap, tid, user bytes)
    uint32_t pkt, span, parent;
} atp_log_end_t;

#define ATP_LOG_ENDS 32

// A machine's connection to the network: its end of the cable and everything
// that exists only between the network and that one Mac -- the link's state
// and counters, the RTS/CTS exchange and the wire's timing, ATP transactions
// in either direction, the NBP lookup in flight, and the session tables of
// the layers above.
// An end record of a layer above ATP, held for the response of transaction
// `atp_span`
typedef struct {
    bool in_use;
    uint32_t seq; // order of holding: released newest first (inner spans end first)
    uint32_t atp_span;
    log_event_t *ev;
    struct object *src;
    uint32_t span, parent;
    log_fval_t vals[LOG_EVENT_MAX_FIELDS];
} atalk_held_end_t;

#define ATALK_HELD_ENDS 16

// A connection's log context: the packet being handled and the spans open
// around the running code, for that machine's traffic
typedef struct {
    uint32_t pkt; // the packet being handled
    uint32_t parent; // the span open around the running code
    // The span an inbound packet belongs to, found when its frame was logged:
    // the frame and its datagram name it as their parent, and a new request
    // takes it as its transaction's span (in_pkt: the packet it is for)
    uint32_t in_pkt;
    uint32_t in_span;
    // The wire time of the inbound LocalTalk frame of packet wire_pkt: what an
    // ATP end it carries waits for (the frame reaches the stack at its start)
    uint32_t wire_pkt;
    double wire_ns;
    atalk_held_end_t held[ATALK_HELD_ENDS];
    uint32_t held_seq;
    uint32_t answering; // the transaction whose answer the running code produces (0: none)
} atalk_log_ctx_t;

struct atalk_conn {
    atalk_log_ctx_t log;
    scc_t *scc;
    scheduler_t *scheduler;
    struct object *object; // machine.appletalk, once attached
    struct object *peer_object; // machine.appletalk.peer: the network's end of the cable
    // Attached to the link.  The object model is the user's switch to take
    // the machine off the network; every frame in and out passes this guard.
    bool enabled;
    atalk_stats_t stats; // published as `appletalk.stats`

    atalk_timer_t *timers[ATALK_MAX_TIMERS];
    int num_timers;
    // The process-level printer services' timers (atalk_peer_timer)
    atalk_timer_t peer_timers[ATALK_PEER_TIMERS];

    // LLAP
    llap_rts_queue_t llap_rts;
    atalk_timer_t llap_rts_timer; // CTS did not come: retry the RTS (data = generation)
    atalk_timer_t llap_kick_timer; // the wire is free again: open the next dialog
    double wire_busy_until_ns; // scheduler time the wire frees up
    // Set between answering the guest's lapRTS with lapCTS and the arrival of
    // its data frame: the wire is reserved for that dialog, and our own lapRTS
    // must wait (see llap_wire_note_peer_frame).
    bool peer_reserved;

    // EtherTalk (the machine's Ethernet port, when it has one cabled)
    atalk_ether_t ether;
    // The port the guest last sent DDP on: where traffic this host
    // originates (ATP requests, ADSP, NBP lookups) goes.
    uint8_t ddp_port;

    // ATP
    atp_request_handle_t atp_requests[ATP_MAX_OUTGOING];
    atp_held_packet_t atp_held[ATP_MAX_OUTGOING][ATP_MAX_RESPONSE_FRAGMENTS];
    atp_xo_entry_t xo_entries[ATP_MAX_XO_CACHE];
    uint32_t next_tid; // atalk_id_alloc cursor
    // Per-request retry and per-transaction XO release; many can be pending at
    // once, told apart by their data (atp_encode_event_data).
    atalk_timer_t atp_retry_timer;
    atalk_timer_t atp_release_timer;
    // Transaction ends waiting for their frame to finish (data: the slot)
    atp_log_end_t atp_log_ends[ATP_LOG_ENDS];
    atalk_timer_t atp_log_timer;

    // NBP
    nbp_lookup_t nbp_lookup;
    uint8_t nbp_next_lookup_id;

    // The layers above: their sessions with this Mac
    asp_link_t *asp;
    afp_link_t *afp;
    adsp_link_t *adsp;
    ppc_link_t *ppc;
    aevt_link_t *aevt;
    pap_link_t *pap;
    iw_link_t *iw;
};

// The network: one per process, created by appletalk_network_init.  The
// nodes it provides keep their own state in their modules (the AFP server in
// afp_volume.c, the printer in appletalk_printer.c and laserwriter_job.c, the
// program-linking peer in appletalk_ppc.c and appletalk_aevt.c); what is
// gathered here is the registry they share and the cable.
struct atalk_network {
    bool up; // appletalk_network_init has run
    // The cable: the one connection the network is serving, or NULL.  The
    // active machine's connection is plugged in (atalk_conn_plug, from
    // system_install); deleting it leaves the cable empty.
    atalk_conn_t *plugged;
    atalk_nbp_entry_t nbp_entries[NBP_MAX_ENTRIES]; // names this host registers
    // Enumerator cursor.  One for every socket: an enumerator only has to
    // be unique on its own socket, which nbp_alloc_enumerator checks, so a
    // cursor per socket number (256 of them) bought nothing.
    uint8_t nbp_next_enum;
    atp_handler_slot_t atp_handlers[ATP_MAX_HANDLERS];
    // The nodes' parts, each made by its module when the network comes up
    // and reached by that module through its own pointer to it: the file
    // server and the ASP sessions it serves, the LaserWriter, and the
    // program-linking peer (ADSP carries PPC sessions, which carry Apple
    // events).  They live as long as the network, which is the process.
    asp_server_t *asp;
    afp_server_t *afp;
    pap_printer_t *printer;
    adsp_host_t *adsp;
    ppc_host_t *ppc;
    aevt_host_t *aevt;
    uint32_t pkt_next; // the log's packet counter (atalk_log_pkt)
};

static atalk_network_t g_net;

// The connection a timer belongs to, from the address of its timer member.
#define CONN_OF(source, member) ((atalk_conn_t *)(void *)((char *)(source) - offsetof(atalk_conn_t, member)))

// Counters read while no machine is plugged in.
static const atalk_stats_t k_no_stats;

scheduler_t *atalk_scheduler(const atalk_conn_t *c) {
    return (c && c == g_net.plugged) ? c->scheduler : NULL;
}

uint64_t atalk_now_ns(const atalk_conn_t *c) {
    scheduler_t *s = atalk_scheduler(c);
    return s ? (uint64_t)scheduler_time_ns(s) : 0;
}

asp_link_t *atalk_conn_asp(const atalk_conn_t *c) {
    return c ? c->asp : NULL;
}

afp_link_t *atalk_conn_afp(const atalk_conn_t *c) {
    return c ? c->afp : NULL;
}

adsp_link_t *atalk_conn_adsp(const atalk_conn_t *c) {
    return c ? c->adsp : NULL;
}

ppc_link_t *atalk_conn_ppc(const atalk_conn_t *c) {
    return c ? c->ppc : NULL;
}

aevt_link_t *atalk_conn_aevt(const atalk_conn_t *c) {
    return c ? c->aevt : NULL;
}

pap_link_t *atalk_conn_pap(const atalk_conn_t *c) {
    return c ? c->pap : NULL;
}

iw_link_t *atalk_conn_iw(const atalk_conn_t *c) {
    return c ? c->iw : NULL;
}

atalk_conn_t *atalk_plugged_conn(void) {
    return g_net.plugged;
}

bool atalk_conn_live(const atalk_conn_t *c) {
    return c && c == g_net.plugged && c->enabled;
}

// === Timers (appletalk_internal.h) ===========================================

void atalk_timer_init(atalk_conn_t *c, atalk_timer_t *t, const char *event_name, atalk_timer_fn cb) {
    GS_ASSERT(c && t && cb && c->scheduler);
    if (!c || !t || !cb || !c->scheduler)
        return;
    // Host-side: the network's timers are not the guest's (a restore is a
    // server restart, with no transaction in flight)
    t->ev = scheduler_new_unsaved_event_type(c->scheduler, t, event_name, cb);
    t->conn = c;
    for (int i = 0; i < c->num_timers; i++)
        if (c->timers[i] == t)
            return;
    GS_ASSERT(c->num_timers < ATALK_MAX_TIMERS);
    if (c->num_timers < ATALK_MAX_TIMERS)
        c->timers[c->num_timers++] = t;
    if (c->peer_object)
        scheduler_set_source_object(c->scheduler, t, c->peer_object);
}

// The scheduler a timer arms on: its own connection's, while that
// connection is the one on the cable (an unplugged connection's timers do
// nothing)
static scheduler_t *timer_scheduler(const atalk_timer_t *t) {
    return (t && t->conn && t->conn == g_net.plugged) ? t->conn->scheduler : NULL;
}

void atalk_timer_arm(atalk_timer_t *t, uint64_t data, uint64_t delay_ns) {
    scheduler_t *s = timer_scheduler(t);
    if (!s)
        return;
    GS_ASSERT(t->ev); // a registration hook missed atalk_timer_init
    if (!t->ev)
        return;
    if (delay_ns < ATALK_TIMER_MIN_NS)
        delay_ns = ATALK_TIMER_MIN_NS;
    remove_event_by_data(s, t->ev, data);
    scheduler_new_cpu_event(s, t->ev, data, 0, delay_ns);
}

void atalk_timer_cancel(atalk_timer_t *t, uint64_t data) {
    scheduler_t *s = timer_scheduler(t);
    if (s && t && t->ev)
        remove_event_by_data(s, t->ev, data);
}

void atalk_timer_cancel_all(atalk_timer_t *t) {
    scheduler_t *s = timer_scheduler(t);
    if (s && t && t->ev)
        remove_event(s, t->ev);
}

atalk_timer_t *atalk_peer_timer(atalk_conn_t *c, atalk_peer_timer_t which) {
    return (c && which < ATALK_PEER_TIMERS) ? &c->peer_timers[which] : NULL;
}

// Drop every pending event of the timers the connection registered, and
// their types: it is coming off the cable.
static void atalk_timers_forget(atalk_conn_t *c) {
    if (!c->scheduler)
        return;
    for (int i = 0; i < c->num_timers; i++) {
        scheduler_forget_source(c->scheduler, c->timers[i]);
        c->timers[i]->ev = NULL;
    }
}

// The connection's checkpoint block -- all a machine checkpoint carries of
// AppleTalk.  The network is not in it: the shares, the server's identity,
// the printer and the program-linking peer are host state.  Nor are the
// sessions: a restored connection has none, which is what the guest sees
// when a server restarts.  The session numbering keeps the restored server
// from handing out a session reference or wire id the guest still holds, so
// a request on a stale session is refused rather than taken for a new one's.
// The ATP TID cursor is kept for the same reason: a restored connection that
// restarted at 0x2000 would reuse TIDs the guest's responder may still hold
// in its exactly-once cache, and take a new request for a retransmission --
// and a replay from the checkpoint numbers its requests as the original did.
typedef struct {
    bool enabled;
    uint8_t next_sess_id;
    uint16_t next_sess_ref;
    uint32_t next_tid; // ATP TID cursor (atalk_conn.next_tid)
    uint32_t reserved[2]; // zero; keeps stats 8-byte aligned
    atalk_stats_t stats;
} atalk_persist_t;

// ============================================================================
// Forward Declarations
// ============================================================================

// Lower layers at top of file, higher at bottom. These prototypes resolve circular references.
static void ddp_short_in(atalk_conn_t *c, llap_header_t *llap, const uint8_t *buf, size_t len);
static void ddp_extended_in(atalk_conn_t *c, uint8_t port, const llap_header_t *llap, const uint8_t *buf, size_t len);
static void ddp_in(atalk_conn_t *c, ddp_header_t *ddp, const uint8_t *buf, size_t len);
static int elap_send_ddp(atalk_conn_t *c, const ddp_header_t *header, const uint8_t *data, int size, tx_log_t *tx);
static void nbp_in(atalk_conn_t *c, ddp_header_t *ddp, const uint8_t *buf, size_t len);
static void atp_in(atalk_conn_t *c, const ddp_header_t *ddp, const uint8_t *buf, int len);
static uint32_t inbound_frame_parent(atalk_conn_t *c, const uint8_t *d, size_t len, bool extended);
static void atp_timers_init(atalk_conn_t *c);
static void atp_reset(atalk_conn_t *c, bool teardown);
// Logging: DDP and the stack's own business log as the `appletalk` class;
// the link layer (LLAP, ELAP, AARP), ATP and NBP through their own objects'
// gates (appletalk.llap, appletalk.atp, appletalk.nbp), so one protocol can
// be turned up alone.
LOG_CLASS(appletalk);
LOG_GATE(atalk_llap);
LOG_GATE(atalk_atp);
LOG_GATE(atalk_nbp);
#define LOG_LLAP(level, fmt, ...) LOG_CLASS_OBJ(atalk_llap, atalk_llap_object(), (level), fmt, ##__VA_ARGS__)
#define LOG_ATP(level, fmt, ...)  LOG_CLASS_OBJ(atalk_atp, atalk_atp_object(), (level), fmt, ##__VA_ARGS__)
#define LOG_NBP(level, fmt, ...)  LOG_CLASS_OBJ(atalk_nbp, atalk_nbp_object(), (level), fmt, ##__VA_ARGS__)

// === Events =====================================================================
//
// Each layer logs what it knows of a frame as it handles it; every event of
// one frame carries the same `pkt`, so a view can show them as one row.

enum { ATALK_DIR_IN, ATALK_DIR_OUT };
static const char *const s_dirs[] = {"in", "out", NULL};
static const char *const s_ports[] = {"localtalk", "ethertalk", NULL};
// A frame's type, as atalk_frame_type numbers it
enum {
    FRAME_OTHER,
    FRAME_DDP,
    FRAME_DDP_EXT,
    FRAME_ENQ,
    FRAME_ACK,
    FRAME_RTS,
    FRAME_CTS,
    FRAME_AARP,
};
static const char *const s_frame_types[] = {"other", "ddp", "ddp_ext", "enq", "ack", "rts", "cts", "aarp", NULL};
static const char *const s_drop_reasons[] = {"malformed", "unhandled", "not_transmitted", NULL};
// Indexed by the DDP type byte
static const char *const s_ddp_types[] = {"0", "rtmp_resp", "nbp", "atp", "aep", "rtmp_req", "zip", "adsp", NULL};

LOG_EVENT_EX(llap_ev_frame, atalk_llap, 3, "frame", LOG_INSTANT,
             (.from = "src", .to = "dst", .duration = "wire_ns",
              .doc = "A frame on the cable (LLAP, or ELAP on EtherTalk) and its wire time"),
             "{dir} {type} {src}->{dst} len={len}", F_U32(pkt), F_ENUM(dir, s_dirs), F_U8(src), F_U8(dst),
             F_ENUM(type, s_frame_types), F_U32(len), F_ENUM(port, s_ports), F_F64(wire_ns))
LOG_EVENT_EX(llap_ev_drop, atalk_llap, 3, "drop", LOG_INSTANT, (.doc = "A frame the stack threw away, and why"),
             "dropped ({reason}): {why}", F_U32(pkt), F_ENUM(reason, s_drop_reasons), F_STR(why))
LOG_EVENT_EX(llap_ev_rts_timeout, atalk_llap, 3, "rts_timeout", LOG_INSTANT,
             (.doc = "A lapRTS went unanswered; the frame's RTS is retried or the frame dropped"),
             "no CTS from {dst} (attempt {attempt})", F_U32(pkt), F_U8(dst), F_U32(attempt))
LOG_EVENT_EX(ddp_ev, appletalk, 3, "ddp", LOG_INSTANT, (.from = "src_node", .to = "dst_node", .doc = "A DDP datagram"),
             "DDP {dir} {type} {src_net}.{src_node}:{src_sock} -> {dst_net}.{dst_node}:{dst_sock} len={len}",
             F_U32(pkt), F_ENUM(dir, s_dirs), F_X16(src_net), F_U8(src_node), F_U8(src_sock), F_X16(dst_net),
             F_U8(dst_node), F_U8(dst_sock), F_ENUM(type, s_ddp_types), F_U32(len))
LOG_EVENT_EX(atp_ev_treq, atalk_atp, 3, "treq", LOG_BEGIN,
             (.from = "src", .to = "dst",
              .doc = "A transaction request, as its first frame goes on the wire; the transaction ends when its last "
                     "tresp (or its trel, or a tclose) has finished on the wire"),
             "TReq {dir} tid={tid} bitmap={bitmap} xo={xo} retry={retry}", F_U32(pkt), F_ENUM(dir, s_dirs), F_U8(src),
             F_U8(dst), F_X16(tid), F_BOOL(xo), F_X8(bitmap), F_BOOL(retry))
LOG_EVENT_EX(atp_ev_tresp, atalk_atp, 3, "tresp", LOG_END,
             (.from = "src", .to = "dst", .doc = "A transaction response, once its frame has finished on the wire"),
             "TResp {dir} tid={tid} seq={seq} eom={eom} sts={sts} retry={retry}", F_U32(pkt), F_ENUM(dir, s_dirs),
             F_U8(src), F_U8(dst), F_X16(tid), F_U8(seq), F_BOOL(eom), F_BOOL(sts), F_BOOL(retry))
LOG_EVENT_EX(atp_ev_trel, atalk_atp, 3, "trel", LOG_END,
             (.from = "src", .to = "dst",
              .doc = "An exactly-once transaction's release, which ends it once its frame has finished on the wire"),
             "TRel {dir} tid={tid}", F_U32(pkt), F_ENUM(dir, s_dirs), F_U8(src), F_U8(dst), F_X16(tid))
// Why a transaction ended with no response: a one-way request (a tickle,
// which none answers) once its frame is through, or one that timed out or
// was cancelled
enum { ATP_CLOSE_ONE_WAY, ATP_CLOSE_TIMEOUT, ATP_CLOSE_ABORTED };
static const char *const s_close_reasons[] = {"one_way", "timeout", "aborted", NULL};
LOG_EVENT_EX(atp_ev_tclose, atalk_atp, 3, "tclose", LOG_END,
             (.from = "src", .to = "dst",
              .doc = "A transaction that ends with no response: a one-way request (a tickle) once its frame is "
                     "through, or one that timed out or was cancelled"),
             "TClose {dir} tid={tid} ({reason})", F_U32(pkt), F_ENUM(dir, s_dirs), F_U8(src), F_U8(dst), F_X16(tid),
             F_ENUM(reason, s_close_reasons))

LOG_EVENT_EX(nbp_ev_lookup, atalk_nbp, 3, "lookup", LOG_INSTANT,
             (.from = "src", .to = "dst", .doc = "A name lookup (or broadcast request): its first tuple"),
             "lookup {dir} '{object}:{type}@{zone}' id={id} reply to {node}:{sock}", F_U32(pkt), F_ENUM(dir, s_dirs),
             F_U8(src), F_U8(dst), F_U8(id), F_STR(object), F_STR(type), F_STR(zone), F_U8(node), F_U8(sock))
LOG_EVENT_EX(nbp_ev_reply, atalk_nbp, 3, "reply", LOG_INSTANT,
             (.from = "src", .to = "dst", .doc = "A lookup reply: its first tuple and how many it has"),
             "reply {dir} '{object}:{type}@{zone}' at {node}:{sock} id={id} ({tuples} tuples)", F_U32(pkt),
             F_ENUM(dir, s_dirs), F_U8(src), F_U8(dst), F_U8(id), F_STR(object), F_STR(type), F_STR(zone), F_U8(node),
             F_U8(sock), F_U8(tuples))
LOG_EVENT_EX(nbp_ev_register, atalk_nbp, 3, "register", LOG_INSTANT, (.doc = "A name this host registered"),
             "register '{object}:{type}@{zone}' at {node}:{sock} enum={id}", F_U8(id), F_STR(object), F_STR(type),
             F_STR(zone), F_U8(node), F_U8(sock))

// True when the ATP records are on (they share one gate and level)
static inline bool atp_log_on(void) {
    return log_event_on(&atp_ev_treq) || log_event_on(&atp_ev_tresp) || log_event_on(&atp_ev_trel) ||
           log_event_on(&atp_ev_tclose);
}

// Numbers a new packet: a frame in, or a datagram or control frame out
static uint32_t pkt_new(atalk_conn_t *c) {
    return c->log.pkt = ++g_net.pkt_next;
}

uint32_t atalk_log_pkt(const atalk_conn_t *c) {
    return c ? c->log.pkt : 0;
}

uint32_t atalk_log_parent(const atalk_conn_t *c) {
    return c ? c->log.parent : 0;
}

uint32_t atalk_log_set_parent(atalk_conn_t *c, uint32_t span) {
    if (!c)
        return 0;
    uint32_t prev = c->log.parent;
    c->log.parent = span;
    return prev;
}

// The type of an LLAP frame from its type byte
static unsigned llap_frame_type(uint8_t type) {
    switch (type) {
    case LLAP_DDP_SHORT:
        return FRAME_DDP;
    case LLAP_DDP_EXTENDED:
        return FRAME_DDP_EXT;
    case LLAP_ENQ:
        return FRAME_ENQ;
    case LLAP_ACK:
        return FRAME_ACK;
    case LLAP_RTS:
        return FRAME_RTS;
    case LLAP_CTS:
        return FRAME_CTS;
    default:
        return FRAME_OTHER;
    }
}

// Logs a DDP datagram (`len`: its whole length, header included)
static void log_ddp(atalk_conn_t *c, int dir, const ddp_header_t *d, unsigned src_node, unsigned src_net,
                    unsigned len) {
    uint32_t parent = dir == ATALK_DIR_IN ? (c->log.in_pkt == c->log.pkt ? c->log.in_span : 0) : c->log.parent;
    log_event_in(&ddp_ev, atalk_object(), parent, (unsigned)c->log.pkt, (unsigned)dir, src_net, src_node,
                 (unsigned)d->src_socket, (unsigned)d->dst_net, (unsigned)d->llap.dst, (unsigned)d->dst_socket,
                 (unsigned)d->type, len);
}

// Logs one ATP packet (its header in `buf`) of the packet being handled.
// `span` is the transaction's (0: a new request takes one), `parent` what
// it runs inside.  Returns the transaction's span.
static uint32_t log_atp(atalk_conn_t *c, int dir, unsigned src, unsigned dst, const uint8_t *buf, int len,
                        uint32_t span, uint32_t parent, bool retry) {
    if (len < 8)
        return span;
    uint8_t ctl = buf[0];
    unsigned tid = ((unsigned)buf[2] << 8) | buf[3];
    struct object *o = atalk_atp_object();
    switch (ctl & 0xC0) {
    case 0x40: // TReq
        return log_event_span(&atp_ev_treq, o, span, parent, (unsigned)c->log.pkt, (unsigned)dir, src, dst, tid,
                              (int)((ctl & 0x20) != 0), (unsigned)buf[1], (int)retry);
    case 0x80: // TResp
        log_event_span(&atp_ev_tresp, o, span, parent, (unsigned)c->log.pkt, (unsigned)dir, src, dst, tid,
                       (unsigned)(buf[1] & 7), (int)((ctl & 0x10) != 0), (int)((ctl & 0x08) != 0), (int)retry);
        return span;
    case 0xC0: // TRel: the end of the transaction it releases (0: not known)
        log_event_span(&atp_ev_trel, o, span, parent, (unsigned)c->log.pkt, (unsigned)dir, src, dst, tid);
        return span;
    default:
        return span;
    }
}

// === Spans on the wire's time =====================================================
//
// A transaction's span runs from its request's first frame on the wire to
// the end of the frame that answers (or releases) it, and the spans above it
// -- an ASP command, the AFP call it carries -- end no earlier: their end
// records are held (atalk_log_end) until the response that carries their
// answer is through.  The server answers in the instant a request arrives,
// so without this every span was a point, and the frames of its response
// fell after it.

// Emits the ends held for `atp_span` (every one when `all`), newest first
static void atalk_held_flush(atalk_conn_t *c, uint32_t atp_span, bool all) {
    for (;;) {
        int pick = -1;
        for (int i = 0; i < ATALK_HELD_ENDS; i++)
            if (c->log.held[i].in_use && (all || c->log.held[i].atp_span == atp_span) &&
                (pick < 0 || c->log.held[i].seq > c->log.held[pick].seq))
                pick = i;
        if (pick < 0)
            return;
        atalk_held_end_t h = c->log.held[pick];
        c->log.held[pick].in_use = false;
        log_event_emitv(h.ev, h.src, h.span, h.parent, -1, h.vals);
    }
}

// True while transaction `span` has not finished: a frame of its answer is
// queued for the wire, an end waits for its frame to finish, or an
// exactly-once response waits for its release (the spans above end after it)
static bool atp_in_flight(const atalk_conn_t *c, uint32_t span) {
    if (!c)
        return false;
    for (int i = 0; i < ATP_MAX_XO_CACHE; i++)
        if (c->xo_entries[i].in_use && c->xo_entries[i].response_ready && c->xo_entries[i].span == span)
            return true;
    for (int k = 0; k < c->llap_rts.count; k++) {
        const llap_queued_frame_t *f = &c->llap_rts.q[(c->llap_rts.head + k) % LLAP_RTS_QUEUE_DEPTH];
        if (f->tx.atp && f->tx.span == span)
            return true;
    }
    for (int i = 0; i < ATP_LOG_ENDS; i++)
        if (c->atp_log_ends[i].in_use && c->atp_log_ends[i].span == span)
            return true;
    return false;
}

// Releases the ends held for `atp_span` once nothing of its answer is pending
static void atalk_log_settle(atalk_conn_t *c, uint32_t atp_span) {
    if (!atp_span || atp_span == c->log.answering || atp_in_flight(c, atp_span))
        return;
    atalk_held_flush(c, atp_span, false);
}

uint32_t atalk_log_answering(atalk_conn_t *c, uint32_t atp_span) {
    if (!c)
        return 0;
    uint32_t prev = c->log.answering;
    c->log.answering = atp_span;
    return prev;
}

void atalk_log_answered(atalk_conn_t *c, uint32_t prev) {
    if (!c)
        return;
    uint32_t span = c->log.answering;
    c->log.answering = prev;
    atalk_log_settle(c, span);
}

void atalk_log_end(atalk_conn_t *c, log_event_t *ev, struct object *src, uint32_t span, uint32_t parent, ...) {
    if (!log_event_on(ev))
        return;
    log_fval_t vals[LOG_EVENT_MAX_FIELDS];
    va_list ap;
    va_start(ap, parent);
    log_event_vcollect(ev, vals, ap);
    va_end(ap);
    // Held only while answering, and when no value points at the caller's data
    bool keep = c && c->log.answering != 0;
    for (int i = 0; keep && i < ev->nfields; i++)
        keep = ev->fields[i].type != LOG_FT_STR && ev->fields[i].type != LOG_FT_BYTES;
    for (int i = 0; keep && i < ATALK_HELD_ENDS; i++)
        if (!c->log.held[i].in_use) {
            atalk_held_end_t *h = &c->log.held[i];
            h->in_use = true;
            h->seq = ++c->log.held_seq;
            h->atp_span = c->log.answering;
            h->ev = ev;
            h->src = src;
            h->span = span;
            h->parent = parent;
            memcpy(h->vals, vals, sizeof vals);
            return;
        }
    log_event_emitv(ev, src, span, parent, -1, vals);
}

// Logs a pending transaction end now, as the packet it was for
static void atp_log_end_emit(atalk_conn_t *c, const atp_log_end_t *e) {
    uint32_t saved = c->log.pkt;
    c->log.pkt = e->pkt;
    if (e->close) {
        unsigned tid = ((unsigned)e->hdr[2] << 8) | e->hdr[3];
        log_event_span(&atp_ev_tclose, atalk_atp_object(), e->span, e->parent, (unsigned)e->pkt, (unsigned)e->dir,
                       (unsigned)e->src, (unsigned)e->dst, tid, (unsigned)(e->close - 1));
    } else {
        log_atp(c, e->dir, e->src, e->dst, e->hdr, (int)sizeof e->hdr, e->span, e->parent, e->retry);
    }
    c->log.pkt = saved;
}

// Logs the end of transaction `span` that packet `pkt` carries (its ATP
// header at `hdr`: a tresp or a trel; with `close`, a tclose for reason
// close - 1) once `delay_ns` has passed: the rest of its frame's wire time.
// At once when there is none, or no room to keep it.
static void atp_log_end_after(atalk_conn_t *c, int dir, unsigned src, unsigned dst, const uint8_t *hdr, uint32_t pkt,
                              uint32_t span, uint32_t parent, bool retry, int close, double delay_ns) {
    atp_log_end_t e = {.in_use = true,
                       .retry = retry,
                       .dir = (uint8_t)dir,
                       .src = (uint8_t)src,
                       .dst = (uint8_t)dst,
                       .close = (uint8_t)close,
                       .pkt = pkt,
                       .span = span,
                       .parent = parent};
    memcpy(e.hdr, hdr, sizeof e.hdr);
    if (c && c->scheduler && c->atp_log_timer.ev && delay_ns >= 1.0)
        for (int i = 0; i < ATP_LOG_ENDS; i++)
            if (!c->atp_log_ends[i].in_use) {
                c->atp_log_ends[i] = e;
                // A microsecond over, so the clock's rounding never lands the
                // end inside the frame
                atalk_timer_arm(&c->atp_log_timer, (uint64_t)i, (uint64_t)delay_ns + 1000u);
                return;
            }
    atp_log_end_emit(c, &e);
    atalk_log_settle(c, span);
}

// The atp_log_timer: a frame has finished on the wire; the transaction end
// it carried is logged, and what was held for that transaction released
static void atp_log_end_cb(void *source, uint64_t data) {
    atalk_conn_t *c = CONN_OF(source, atp_log_timer);
    if (data >= ATP_LOG_ENDS || !c->atp_log_ends[data].in_use)
        return;
    atp_log_end_t e = c->atp_log_ends[data];
    c->atp_log_ends[data].in_use = false;
    atp_log_end_emit(c, &e);
    atalk_log_settle(c, e.span);
}

// Logs every pending transaction end now and releases every held end: the
// link is reset, and the frames they waited for will not go out
static void atp_log_ends_flush(atalk_conn_t *c) {
    if (c) {
        atalk_timer_cancel_all(&c->atp_log_timer);
        for (int i = 0; i < ATP_LOG_ENDS; i++)
            if (c->atp_log_ends[i].in_use) {
                atp_log_end_t e = c->atp_log_ends[i];
                c->atp_log_ends[i].in_use = false;
                atp_log_end_emit(c, &e);
            }
    }
    atalk_held_flush(c, 0, true);
}

// Opens the transaction of a request of ours as the first frame of its
// dialog goes out (its lapRTS, or the datagram itself): `atp` is the ATP
// packet the datagram carries to node `dst`
static void tx_log_begin(atalk_conn_t *c, tx_log_t *tx, uint32_t pkt, unsigned dst, const uint8_t *atp,
                         size_t atp_len) {
    if (!tx || !tx->atp || tx->begun || atp_len < 8 || (atp[0] & 0xC0) != ATP_CONTROL_TREQ)
        return;
    tx->begun = true;
    uint32_t saved = c->log.pkt;
    c->log.pkt = pkt;
    tx->span = log_atp(c, ATALK_DIR_OUT, ATALK_HOST_NODE, dst, atp, (int)atp_len, tx->span, tx->parent, tx->retry);
    c->log.pkt = saved;
}

// The datagram's frame went on the wire for `wire_ns`: a request's span
// opens (unless its lapRTS opened it); a response or a release -- for a
// one-way request, its close -- ends the span once the frame is through
static void tx_log_sent(atalk_conn_t *c, tx_log_t *tx, uint32_t pkt, unsigned dst, const uint8_t *atp, size_t atp_len,
                        double wire_ns) {
    if (!tx || !tx->atp || atp_len < 8)
        return;
    if ((atp[0] & 0xC0) == ATP_CONTROL_TREQ) {
        tx_log_begin(c, tx, pkt, dst, atp, atp_len);
        if (tx->one_way && tx->span)
            atp_log_end_after(c, ATALK_DIR_OUT, ATALK_HOST_NODE, dst, atp, pkt, tx->span, 0, false,
                              ATP_CLOSE_ONE_WAY + 1, wire_ns);
        return;
    }
    atp_log_end_after(c, ATALK_DIR_OUT, ATALK_HOST_NODE, dst, atp, pkt, tx->span, tx->parent, tx->retry, 0, wire_ns);
}

// Copies NBP name field `i` (0 object, 1 type, 2 zone) of the tuple at `t`
// (its entity name starts at t + 5) into `out`; "" when the packet is short
static void nbp_log_field(const uint8_t *t, const uint8_t *end, int i, char *out, size_t cap) {
    out[0] = '\0';
    const uint8_t *p = t + 5;
    for (int k = 0; p < end; k++) {
        size_t n = *p++;
        if (p + n > end)
            return;
        if (k == i) {
            if (n >= cap)
                n = cap - 1;
            memcpy(out, p, n);
            out[n] = '\0';
            return;
        }
        p += n;
    }
}

// Logs an NBP packet: a lookup (LkUp, BrRq) or a reply, by its first tuple
static void log_nbp(atalk_conn_t *c, int dir, unsigned src, unsigned dst, const uint8_t *buf, size_t len) {
    if (len < 2 + 5 || !(log_event_on(&nbp_ev_lookup) || log_event_on(&nbp_ev_reply)))
        return;
    int function = buf[0] >> 4;
    const uint8_t *t = buf + 2, *end = buf + len;
    char object[NBP_OBJECT_MAX + 1], type[NBP_TYPE_MAX + 1], zone[NBP_ZONE_MAX + 1];
    nbp_log_field(t, end, 0, object, sizeof object);
    nbp_log_field(t, end, 1, type, sizeof type);
    nbp_log_field(t, end, 2, zone, sizeof zone);
    if (function == 3) // LkUp-Reply
        log_event_in(&nbp_ev_reply, atalk_nbp_object(), c->log.parent, (unsigned)c->log.pkt, (unsigned)dir, src, dst,
                     (unsigned)buf[1], (const char *)object, (const char *)type, (const char *)zone, (unsigned)t[2],
                     (unsigned)t[3], (unsigned)(buf[0] & 0x0F));
    else if (function == 1 || function == 2) // BrRq, LkUp
        log_event_in(&nbp_ev_lookup, atalk_nbp_object(), c->log.parent, (unsigned)c->log.pkt, (unsigned)dir, src, dst,
                     (unsigned)buf[1], (const char *)object, (const char *)type, (const char *)zone, (unsigned)t[2],
                     (unsigned)t[3]);
}

// Every frame the stack discards goes through here, counted by why, so
// `appletalk.stats` says what was thrown away.  There is no
// CRC anywhere in the stack -- the SCC hands over whole frames -- so there is
// no "CRC error"; what the old crc_errors counted was malformed frames, and
// only three of the thirty-odd places that drop one counted anything.
typedef enum {
    ATALK_DROP_MALFORMED, // cannot be parsed: short, lengths disagree, bad type
    ATALK_DROP_UNHANDLED, // well-formed, but nothing here serves it
    ATALK_DROP_TX, // one of ours that could not be transmitted
} atalk_drop_t;

static void atalk_drop(atalk_conn_t *c, atalk_drop_t kind, const char *fmt, ...)
#ifdef __GNUC__
    __attribute__((format(printf, 3, 4)))
#endif
    ;

// ============================================================================
// Operations
// ============================================================================

// =============================== LLAP (LocalTalk) - lowest layer ===============================

// A node that does not answer lapRTS with lapCTS is busy or gone.  Real
// LLAP waits an interframe gap (200 us) for the CTS, retries the RTS up to
// 32 times and then gives up on that frame — it does NOT hold every later
// frame hostage.  Without the timeout a single unanswered RTS (the guest's
// .MPP mid-hunt, or simply not listening yet) wedged the queue for good and
// every subsequent directed frame — NBP replies included — was lost.
// The wait is deliberately far longer than the real 200 us: an emulated
// Mac Plus answers in ~500 us of guest time, and a retry that lands before
// its CTS opens a duplicate exchange (two CTSs, one data frame) that leaves
// the driver waiting for data that never comes.  The timeout only has to
// unwedge a dead exchange, so a lazy 2 ms x 8 does that without ever racing
// a live one.
#define LLAP_RTS_TIMEOUT_NS   2000000.0
#define LLAP_RTS_MAX_ATTEMPTS 8

// LocalTalk is 230.4 kbit/s: ~35 us per byte on the wire.  Our transport
// hands a whole frame to the guest's SCC at once, but the guest's driver
// still spends the frame's real wire time taking it (the PDM's .MPP reads
// the rest of a frame through the AMIC DMA engine, which paces itself at
// that rate).  A lapRTS for the NEXT frame must not go out until the wire
// would be free — on real LocalTalk it physically cannot — or it arrives
// while the driver is inside ReadRest, is never answered, and the RTS
// timeout below throws the frame away (the AFP copy lost every frame but
// the first of each 8-frame ATP response that way).
#define LLAP_BYTE_NS 35000.0
#define LLAP_IFG_NS  200000.0 // interframe gap before the next dialog opens

// The longest LLAP frame on the wire (header + data + CRC + flags), the
// reservation's ceiling should the guest never send the frame it asked for.
#define LLAP_MAX_FRAME_NS ((3.0 + LLAP_DATA_MAX_SIZE + 4.0) * LLAP_BYTE_NS)

// Logs a frame of `len` bytes; LocalTalk frames last their wire time
static void log_frame(uint32_t pkt, uint32_t parent, int dir, unsigned src, unsigned dst, unsigned type, size_t len,
                      int port) {
    if (!log_event_on(&llap_ev_frame))
        return;
    double wire_ns = port == ATALK_PORT_LOCALTALK ? (double)len * LLAP_BYTE_NS : 0.0;
    log_event_in(&llap_ev_frame, atalk_llap_object(), parent, (unsigned)pkt, (unsigned)dir, src & 0xFF, dst & 0xFF,
                 type, (unsigned)len, (unsigned)port, wire_ns);
}
static void llap_rts_timeout_cb(void *source, uint64_t data);
static void llap_rts_kick_cb(void *source, uint64_t data);
static void llap_wire_send(atalk_conn_t *c, const uint8_t *buf, size_t total, uint32_t pkt, uint32_t parent,
                           tx_log_t *tx);

static void llap_timers_init(atalk_conn_t *c) {
    atalk_timer_init(c, &c->llap_rts_timer, "llap.rts_timeout", &llap_rts_timeout_cb);
    atalk_timer_init(c, &c->llap_kick_timer, "llap.rts_kick", &llap_rts_kick_cb);
}

static void llap_rts_reset(atalk_conn_t *c) {
    atp_log_ends_flush(c); // the queued frames never go out: end what waited for them
    atalk_timer_cancel_all(&c->llap_rts_timer);
    atalk_timer_cancel_all(&c->llap_kick_timer);
    memset(&c->llap_rts, 0, sizeof(c->llap_rts));
    c->wire_busy_until_ns = 0;
    c->peer_reserved = false;
}

// A data frame of `total` bytes just went out: the wire stays busy for its
// transmission time plus the interframe gap.
static void llap_wire_note_busy(atalk_conn_t *c, size_t total) {
    if (!c->scheduler)
        return;
    double until = scheduler_time_ns(c->scheduler) + (double)total * LLAP_BYTE_NS + LLAP_IFG_NS;
    if (until > c->wire_busy_until_ns)
        c->wire_busy_until_ns = until;
}

// The guest's frames occupy the wire too.  The SCC completes the driver's
// transmission the instant it finishes writing (wr0's faked underrun), so a
// frame reaches us with none of its wire time elapsed: hold the wire for that
// time plus the interframe gap, as llap_wire_note_busy does for our own.
// Without this our lapRTS went out in the same instant the guest finished a
// frame -- or between its lapRTS and the data frame that follows -- which on
// real LocalTalk cannot happen; the driver, still transmitting, never saw it,
// and a read it had outstanding never completed.
static void llap_wire_note_peer_frame(atalk_conn_t *c, size_t total) {
    if (!c->scheduler)
        return;
    double until = scheduler_time_ns(c->scheduler) + (double)total * LLAP_BYTE_NS + LLAP_IFG_NS;
    if (c->peer_reserved) {
        // The frame the reservation was for has arrived; only its own wire
        // time remains, not the reservation's ceiling.
        c->peer_reserved = false;
        c->wire_busy_until_ns = until;
    } else if (until > c->wire_busy_until_ns) {
        c->wire_busy_until_ns = until;
    }
}

// We answered the guest's lapRTS with lapCTS: its data frame is next on the
// wire.  Reserve the wire until it arrives, up to the longest frame.
static void llap_wire_reserve_for_peer(atalk_conn_t *c) {
    if (!c->scheduler)
        return;
    double until = scheduler_time_ns(c->scheduler) + LLAP_IFG_NS + LLAP_MAX_FRAME_NS;
    if (until > c->wire_busy_until_ns)
        c->wire_busy_until_ns = until;
    c->peer_reserved = true;
}

static void llap_rts_kick(atalk_conn_t *c);

static void llap_rts_kick_cb(void *source, uint64_t data) {
    (void)data;
    llap_rts_kick(CONN_OF(source, llap_kick_timer));
}

// Put the RTS for the frame at the queue head on the wire (if any) — once
// the wire is free.
static void llap_rts_kick(atalk_conn_t *c) {
    if (c->llap_rts.rts_out || c->llap_rts.count == 0)
        return;
    if (c->scheduler) {
        double now = scheduler_time_ns(c->scheduler);
        if (now < c->wire_busy_until_ns) {
            // atalk_timer_arm never waits less than ATALK_TIMER_MIN_NS: a
            // sub-ns remainder would fire with time unchanged and re-arm
            // forever.
            atalk_timer_arm(&c->llap_kick_timer, 0, (uint64_t)(c->wire_busy_until_ns - now));
            return;
        }
    }
    llap_queued_frame_t *f = &c->llap_rts.q[c->llap_rts.head];
    uint8_t rts[3] = {f->dst, f->buf[1], LLAP_RTS};
    // The lapRTS is the first frame of a request's dialog: its span opens here
    if (f->len > LLAP_HEADER_SIZE + DDP_SHORT_HEADER_SIZE && f->buf[2] == LLAP_DDP_SHORT &&
        f->buf[LLAP_HEADER_SIZE + 4] == DDP_TYPE_ATP)
        tx_log_begin(c, &f->tx, f->pkt, f->dst, f->buf + LLAP_HEADER_SIZE + DDP_SHORT_HEADER_SIZE,
                     f->len - LLAP_HEADER_SIZE - DDP_SHORT_HEADER_SIZE);
    c->llap_rts.rts_out = true;
    c->llap_rts.attempts++;
    c->llap_rts.generation++;
    LOG_LLAP(8, "LLAP tx: RTS to %02X, %zu-byte data queued for CTS (%d queued, attempt %d)", f->dst, f->len,
             c->llap_rts.count, c->llap_rts.attempts);
    llap_wire_send(c, rts, sizeof(rts), f->pkt, f->parent, NULL);
    atalk_timer_arm(&c->llap_rts_timer, c->llap_rts.generation, (uint64_t)LLAP_RTS_TIMEOUT_NS);
}

static void llap_rts_timeout_cb(void *source, uint64_t data) {
    atalk_conn_t *c = CONN_OF(source, llap_rts_timer);
    if (!c->llap_rts.rts_out || data != c->llap_rts.generation)
        return; // the CTS came (or a newer RTS is out): stale timeout
    c->llap_rts.rts_out = false;
    {
        llap_queued_frame_t *f = &c->llap_rts.q[c->llap_rts.head];
        log_event(&llap_ev_rts_timeout, atalk_llap_object(), (unsigned)f->pkt, (unsigned)f->dst,
                  (unsigned)c->llap_rts.attempts);
    }
    if (c->llap_rts.attempts >= LLAP_RTS_MAX_ATTEMPTS) {
        llap_queued_frame_t *f = &c->llap_rts.q[c->llap_rts.head];
        LOG_LLAP(2, "LLAP tx: no CTS from %02X after %d RTS attempts, dropping a %zu-byte frame", f->dst,
                 c->llap_rts.attempts, f->len);
        c->stats.tx_dropped++;
        uint32_t span = f->tx.atp ? f->tx.span : 0;
        c->llap_rts.head = (c->llap_rts.head + 1) % LLAP_RTS_QUEUE_DEPTH;
        c->llap_rts.count--;
        c->llap_rts.attempts = 0;
        atalk_log_settle(c, span); // what waited for the frame's answer waits no more
    }
    llap_rts_kick(c); // retry this frame's RTS, or open the next frame's exchange
}

// Puts a frame on the wire.  `tx`: what a datagram of ours logs above the
// link (its DDP and ATP records), NULL for a control frame
static void llap_wire_send(atalk_conn_t *c, const uint8_t *buf, size_t total, uint32_t pkt, uint32_t parent,
                           tx_log_t *tx) {
    // llap_send checks this too, but a frame queued for its CTS goes out from
    // the RTS timer, which does not pass through llap_send again.
    if (!c->enabled)
        return;
    bool ddp = tx && total >= LLAP_HEADER_SIZE + DDP_SHORT_HEADER_SIZE && buf[2] == LLAP_DDP_SHORT;
    const uint8_t *atp = buf + LLAP_HEADER_SIZE + DDP_SHORT_HEADER_SIZE;
    size_t atp_len = ddp && buf[LLAP_HEADER_SIZE + 4] == DDP_TYPE_ATP ? total - (atp - buf) : 0;
    if (atp_len)
        tx_log_begin(c, tx, pkt, buf[0], atp, atp_len); // a broadcast request: no lapRTS opened it
    log_frame(pkt, parent, ATALK_DIR_OUT, buf[1], buf[0], llap_frame_type(buf[2]), total, ATALK_PORT_LOCALTALK);
    if (ddp) {
        // The datagram and its ATP packet, as the frame carries them now
        ddp_header_t d;
        memset(&d, 0, sizeof d);
        d.llap.dst = buf[0];
        d.dst_socket = buf[LLAP_HEADER_SIZE + 2];
        d.src_socket = buf[LLAP_HEADER_SIZE + 3];
        d.type = buf[LLAP_HEADER_SIZE + 4];
        uint32_t saved_pkt = c->log.pkt, saved_parent = c->log.parent;
        c->log.pkt = pkt;
        c->log.parent = parent;
        log_ddp(c, ATALK_DIR_OUT, &d, ATALK_HOST_NODE, 0, (unsigned)(total - LLAP_HEADER_SIZE));
        c->log.pkt = saved_pkt;
        c->log.parent = saved_parent;
        if (atp_len)
            tx_log_sent(c, tx, pkt, buf[0], atp, atp_len, (double)total * LLAP_BYTE_NS);
    }
    atalk_capture_frame(ATALK_PORT_LOCALTALK, buf, total, (double)atalk_now_ns(c));
    log_hex(&log_gate_atalk_llap, atalk_llap_object(), 11, "LLAP tx dump", buf, total, 0);
    c->stats.llap_tx++;
    if (c->scc)
        scc_sdlc_send(c->scc, (uint8_t *)buf, total);
}

// Returns 0 on success, -1 if `len` exceeds the LLAP payload max (caller bug).
// We refuse to transmit truncated frames rather than silently emit a corrupted
// one — the peer would see a malformed LLAP and discard it anyway, but in
// our local trace it would look like a successful send.
// `tx`: what a datagram logs above the link once its frame goes out (NULL:
// a control frame)
static int llap_send(atalk_conn_t *c, const llap_header_t *llap, const uint8_t *data, size_t len, const tx_log_t *tx) {
    if (!c->enabled)
        return -1; // the stack is detached from the link
    if (c->scc && !scc_sdlc_ready(c->scc)) {
        // Nothing is listening yet: the guest has not put the SCC into SDLC
        // mode, so its AppleTalk driver is not loaded.  Replies never reach
        // here (they answer a frame the guest just sent), but traffic we
        // originate can, and it must not be forced onto a dead link.
        LOG_LLAP(4, "LLAP tx: dropped, the guest's AppleTalk driver is not up");
        c->stats.tx_dropped++;
        return -1;
    }
    if (len > LLAP_DATA_MAX_SIZE) {
        LOG_LLAP(1, "LLAP tx: refused oversize frame (%zu > %d)", len, LLAP_DATA_MAX_SIZE);
        c->stats.tx_dropped++;
        return -1;
    }
    uint8_t buf[LLAP_HEADER_SIZE + LLAP_DATA_MAX_SIZE];
    if (llap->type >= 0x80)
        pkt_new(c); // a control frame (ENQ's ACK, a CTS) is a packet of its own

    buf[0] = llap->dst;
    buf[1] = llap->src;
    buf[2] = llap->type;

    if (len > 0 && data) {
        memcpy((char *)(buf + 3), data, len);
    }

    size_t total = len + LLAP_HEADER_SIZE;

    // Directed DATA frames go through the RTS/CTS exchange (see c->llap_rts).
    if (llap->dst != 0xFF && llap->type < 0x80) {
        if (c->llap_rts.count >= LLAP_RTS_QUEUE_DEPTH) {
            // The wire cannot keep up; the upper layers (ATP) retransmit.
            LOG_LLAP(2, "LLAP tx: RTS queue full, dropping a %zu-byte frame to %02X", total, llap->dst);
            c->stats.tx_dropped++;
            return -1;
        }
        int slot = (c->llap_rts.head + c->llap_rts.count) % LLAP_RTS_QUEUE_DEPTH;
        llap_queued_frame_t *f = &c->llap_rts.q[slot];
        memcpy(f->buf, buf, total);
        f->len = total;
        f->dst = llap->dst;
        f->pkt = c->log.pkt;
        f->parent = c->log.parent;
        f->tx = tx ? *tx : (tx_log_t){0};
        c->llap_rts.count++;
        llap_rts_kick(c);
        return 0;
    }

    tx_log_t sent = tx ? *tx : (tx_log_t){0};
    llap_wire_send(c, buf, total, c->log.pkt, c->log.parent, tx ? &sent : NULL);
    return 0;
}

static void atalk_drop(atalk_conn_t *c, atalk_drop_t kind, const char *fmt, ...) {
    switch (kind) {
    case ATALK_DROP_MALFORMED:
        c->stats.malformed++;
        break;
    case ATALK_DROP_UNHANDLED:
        c->stats.unhandled++;
        break;
    case ATALK_DROP_TX:
        c->stats.tx_dropped++;
        break;
    }
    if (!log_event_on(&llap_ev_drop))
        return;
    char msg[160];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    log_event_in(&llap_ev_drop, atalk_llap_object(), c->log.parent, (unsigned)c->log.pkt, (unsigned)kind,
                 (const char *)msg);
}

// The parent of a node's lapRTS to us, and of the lapCTS that answers it:
// the transaction of the frame it announces, when that transaction is open
// already -- an exactly-once request of ours to the node still waiting for
// its response (a tickle, at-least-once, never gets one), or a response of
// ours whose release it owes.  A frame that will open a transaction has
// none: its lapRTS comes before the request, and a span holds only what
// happens inside it.
static uint32_t llap_in_rts_parent(atalk_conn_t *c, uint8_t src) {
    if (!log_event_on(&llap_ev_frame) || !log_event_on(&atp_ev_treq))
        return 0;
    for (int i = 0; i < ATP_MAX_OUTGOING; i++) {
        const atp_request_handle_t *req = &c->atp_requests[i];
        if (req->in_use && req->xo && req->span && req->dest.node == src && req->pending_bitmap)
            return req->span;
    }
    for (int i = 0; i < ATP_MAX_XO_CACHE; i++) {
        const atp_xo_entry_t *e = &c->xo_entries[i];
        if (e->in_use && e->span && e->response_ready && e->requester_node == src)
            return e->span;
    }
    return 0;
}

// The parent of an inbound control frame: a lapRTS to us (and so the CTS
// we answer with) as llap_in_rts_parent says, a lapCTS the frame of ours
// it clears.  0 for anything else.
static uint32_t llap_in_control_parent(atalk_conn_t *c, const uint8_t *buf) {
    if (buf[0] != ATALK_HOST_NODE)
        return 0;
    if (buf[2] == LLAP_RTS)
        return llap_in_rts_parent(c, buf[1]);
    if (buf[2] == LLAP_CTS && c->llap_rts.rts_out && c->llap_rts.count > 0 &&
        buf[1] == c->llap_rts.q[c->llap_rts.head].dst)
        return c->llap_rts.q[c->llap_rts.head].parent;
    return 0;
}

static void llap_in(atalk_conn_t *c, const uint8_t *buf, size_t len) {
    llap_header_t header;

    if (!c->enabled)
        return; // the stack is detached from the link
    pkt_new(c);
    c->log.wire_pkt = c->log.pkt;
    c->log.wire_ns = (double)len * LLAP_BYTE_NS;
    atalk_capture_frame(ATALK_PORT_LOCALTALK, buf, len, (double)atalk_now_ns(c));
    // The transaction the frame belongs to; a lapRTS's is its CTS's too
    uint32_t parent = 0;
    if (len >= LLAP_HEADER_SIZE) {
        parent = buf[2] == LLAP_DDP_SHORT
                     ? inbound_frame_parent(c, buf + LLAP_HEADER_SIZE, len - LLAP_HEADER_SIZE, false)
                     : llap_in_control_parent(c, buf);
        log_frame(c->log.pkt, parent, ATALK_DIR_IN, buf[1], buf[0], llap_frame_type(buf[2]), len, ATALK_PORT_LOCALTALK);
    }

    // Short/malformed packets can arrive from the SCC during A/UX
    // initialization.
    if (len < LLAP_HEADER_SIZE) {
        atalk_drop(c, ATALK_DROP_MALFORMED, "LLAP frame of %zu bytes", len);
        return;
    }
    c->stats.llap_rx++;

    header.dst = buf[0];
    header.src = buf[1];
    header.type = buf[2];
    llap_wire_note_peer_frame(c, len);

    // LLAP rx hexdump at high verbosity
    log_hex(&log_gate_atalk_llap, atalk_llap_object(), 11, "LLAP rx dump", buf, len, 0);

    switch (header.type) {

    case LLAP_ENQ:
        if (len != LLAP_HEADER_SIZE) {
            // Control frames are exactly 3 bytes; drop wire junk instead of
            // dying on it (guest drivers do emit malformed traffic).
            atalk_drop(c, ATALK_DROP_MALFORMED, "LLAP ENQ of %zu bytes", len);
            break;
        }
        LOG_LLAP(11, "LLAP ENQ src=%02X dst=%02X", (unsigned)header.src, (unsigned)header.dst);
        // Reply with ACK if this ENQ targets our node (dynamic node ID probe/ack).
        if (header.dst == ATALK_HOST_NODE) {
            llap_header_t ack;
            ack.dst = header.src;
            ack.src = ATALK_HOST_NODE;
            ack.type = LLAP_ACK;
            LOG_LLAP(11, "LLAP send ACK to=%02X", (unsigned)ack.dst);
            llap_send(c, &ack, NULL, 0, NULL);
        }
        break;

    case LLAP_RTS:
        if (len != LLAP_HEADER_SIZE) {
            atalk_drop(c, ATALK_DROP_MALFORMED, "LLAP RTS of %zu bytes", len);
            break;
        }
        LOG_LLAP(11, "LLAP RTS src=%02X dst=%02X", (unsigned)header.src, (unsigned)header.dst);
        // Respond with CTS for directed traffic addressed to us so the sender may transmit.
        if (header.dst == ATALK_HOST_NODE) {
            llap_header_t cts;
            cts.dst = header.src;
            cts.src = ATALK_HOST_NODE;
            cts.type = LLAP_CTS;
            LOG_LLAP(11, "LLAP send CTS to=%02X", (unsigned)cts.dst);
            uint32_t prev = atalk_log_set_parent(c, parent);
            llap_send(c, &cts, NULL, 0, NULL);
            atalk_log_set_parent(c, prev);
            llap_wire_reserve_for_peer(c);
        }
        break;

    case LLAP_CTS:
        if (len != LLAP_HEADER_SIZE) {
            atalk_drop(c, ATALK_DROP_MALFORMED, "LLAP CTS of %zu bytes", len);
            break;
        }
        // The receiver granted our lapRTS: transmit the parked data frame.
        LOG_LLAP(8, "LLAP CTS src=%02X dst=%02X", (unsigned)header.src, (unsigned)header.dst);
        if (c->llap_rts.rts_out && c->llap_rts.count > 0 && header.dst == ATALK_HOST_NODE &&
            header.src == c->llap_rts.q[c->llap_rts.head].dst) {
            llap_queued_frame_t *f = &c->llap_rts.q[c->llap_rts.head];
            c->llap_rts.rts_out = false;
            c->llap_rts.attempts = 0;
            c->llap_rts.head = (c->llap_rts.head + 1) % LLAP_RTS_QUEUE_DEPTH;
            c->llap_rts.count--;
            llap_wire_send(c, f->buf, f->len, f->pkt, f->parent, &f->tx);
            llap_wire_note_busy(c, f->len);
            llap_rts_kick(c); // next queued frame opens its own exchange (after the wire frees up)
        }
        break;

    case LLAP_DDP_SHORT:
        LOG_LLAP(11, "LLAP DDP_SHORT rx len=%zu", len - 3);
        ddp_short_in(c, &header, buf + 3, len - 3);
        break;

    case LLAP_DDP_EXTENDED:
        // A node may send an extended header on its own network (Inside
        // AppleTalk p. 4-14), so a receiver takes it as well as a short one.
        if (header.dst != ATALK_HOST_NODE && header.dst != 0xFF) {
            atalk_drop(c, ATALK_DROP_UNHANDLED, "DDP for node %02X", (unsigned)header.dst);
            break;
        }
        ddp_extended_in(c, ATALK_PORT_LOCALTALK, &header, buf + 3, len - 3);
        break;

    default:
        atalk_drop(c, ATALK_DROP_UNHANDLED, "LLAP type %02X from %02X", (unsigned)header.type, (unsigned)header.src);
        break;
    }
}

// The SCC's frame sink (scc_set_frame_sink): a frame the guest transmitted on
// the LocalTalk port of the machine whose connection `ctx` is.  The sink is
// installed only while that connection is plugged in.
// Every frame, and so every protocol layer above, enters here.  The stack's
// state -- the network, the connection, the server tables -- is unlocked
// globals, sound because all of it runs on the one worker thread: the
// guest's frames and the scheduler's timers there, the object model's calls
// through the mailbox.  A debug build checks it.
static void llap_receive(void *ctx, const uint8_t *buf, size_t size) {
    EMU_THREAD_CHECK("llap_receive");
    llap_in((atalk_conn_t *)ctx, buf, size);
}

// =============================== DDP (Datagram Delivery Protocol) ===============================

// [1]: ddp type field values (shared with the ADSP/PPC modules)
#define DDP_RTMP_RESPONSE DDP_TYPE_RTMP_RESPONSE
#define DDP_NBP           DDP_TYPE_NBP
#define DDP_ATP           DDP_TYPE_ATP
#define DDP_AEP           DDP_TYPE_AEP
#define AEP_ECHO_REQUEST  1
#define AEP_ECHO_REPLY    2
#define DDP_RTMP_REQUEST  DDP_TYPE_RTMP_REQUEST
#define DDP_ZIP           DDP_TYPE_ZIP
#define DDP_ADSP          DDP_TYPE_ADSP

// Construct a DDP reply header by reversing source and destination
static void ddp_setup_reply(const ddp_header_t *request, ddp_header_t *reply) {
    reply->llap.dst = request->llap.src;
    reply->llap.src = ATALK_HOST_NODE;
    reply->llap.type = request->llap.type;
    reply->port = request->port; // the reply goes back the way the request came

    reply->len = request->len;
    reply->dst_net = request->src_net;
    reply->src_net = request->dst_net;

    reply->dst_socket = request->src_socket;
    reply->src_socket = request->dst_socket;
    reply->type = request->type; // preserve DDP protocol type in reply
}

// Construct an outbound short DDP header from the host's `src_socket` to
// `dest`, carrying `payload_len` bytes of `type`
static void ddp_header_to(const atalk_conn_t *c, ddp_header_t *ddp, const atalk_socket_addr_t *dest, uint8_t src_socket,
                          uint8_t type, int payload_len) {
    memset(ddp, 0, sizeof(*ddp));
    ddp->llap.dst = dest->node;
    ddp->llap.src = ATALK_HOST_NODE;
    ddp->llap.type = LLAP_DDP_SHORT;
    ddp->len = (uint16_t)(payload_len + DDP_SHORT_HEADER_SIZE);
    ddp->dst_net = dest->net; // on the wire only in an extended header (EtherTalk)
    ddp->port = c ? c->ddp_port : ATALK_PORT_LOCALTALK;
    if (ddp->port == ATALK_PORT_ETHER)
        ddp->llap.type = LLAP_DDP_EXTENDED;
    ddp->dst_socket = dest->socket;
    ddp->src_socket = src_socket;
    ddp->type = type;
}

// Write the 8-byte ATP header {ctl, bitmap or sequence, TID, user bytes}
// into `out`; returns its size
static int atp_encode_header(uint8_t out[8], uint8_t ctl, uint8_t bitmap_or_seq, uint16_t tid, const uint8_t user[4]) {
    out[0] = ctl;
    out[1] = bitmap_or_seq;
    out[2] = (uint8_t)(tid >> 8);
    out[3] = (uint8_t)tid;
    if (user)
        memcpy(&out[4], user, 4);
    else
        memset(&out[4], 0, 4);
    return 8;
}

// ============================================================================
// Lifecycle: the network
// ============================================================================

atalk_network_t *appletalk_network_init(void) {
    if (g_net.up)
        return &g_net;
    // The nodes on the cable, each publishing its NBP name and taking its
    // sockets: the file server over ASP (8 and 54), the LaserWriter (6), and
    // the program-linking peer -- ADSP carries PPC sessions, which carry Apple
    // events (docs/internals/core/network/ppc_appleevents.md §1).
    // Each in turn: the file server is ASP's client, and the Apple-event
    // layer publishes PPC's host port.
    if (!(g_net.asp = asp_init(&g_net)) || !(g_net.afp = atalk_server_init()) ||
        !(g_net.printer = atalk_printer_register(&g_net)) || !(g_net.adsp = atalk_adsp_init()) ||
        !(g_net.ppc = atalk_ppc_init()) || !(g_net.aevt = atalk_aevt_init())) {
        LOG(0, "Error: out of memory creating the AppleTalk network");
        return NULL;
    }
    // The AppleTalk ImageWriter's PAP server: published by the printer, which
    // each machine with AppleTalk builds (machine.appletalk.printer)
    atalk_imagewriter_register(&g_net);
    g_net.up = true;
    atalk_install_objects();
    return &g_net;
}

atalk_network_t *appletalk_network(void) {
    return g_net.up ? &g_net : NULL;
}

// ============================================================================
// Lifecycle: the connection
// ============================================================================

// Put `c` on the cable: the network serves its machine from now on.
static void atalk_conn_plug_in(atalk_conn_t *c) {
    g_net.plugged = c;
    atalk_capture_epoch("a machine took the cable: guest time starts over");
    if (c->scc)
        scc_set_frame_sink(c->scc, llap_receive, c);
    // The machine's AppleTalk ImageWriter: its name is pulled now
    iw_printer_network_plug();
}

// Register every timer the connection and the layers above use with its
// machine's scheduler, while the machine is being built and before it is
// plugged in (atalk_timer_t).  Each is an unsaved type: a checkpoint carries
// none of them.
static void atalk_conn_register_timers(atalk_conn_t *c) {
    if (!c->scheduler)
        return;
    llap_timers_init(c);
    atp_timers_init(c);
    asp_link_register_timers(c, c->asp);
    atalk_adsp_link_register_timers(c, c->adsp);
    atalk_printer_register_timers(c, c->pap);
    atalk_imagewriter_register_timers(c, c->iw);
}

// Take `c` off the cable, as a server sees a Mac vanish: every session with
// it closes and every transaction with it ends, and the network itself --
// shares, names, printer -- is untouched.
static void atalk_conn_unplug(atalk_conn_t *c) {
    // Sessions first, top down: closing them hands the AFP layer its forks
    // back, and ADSP's close puts CLOSE advice on the wire.
    atalk_asp_close_all_sessions(c->asp);
    atalk_aevt_link_unplug(c->aevt);
    atalk_ppc_link_unplug(c->ppc);
    atalk_adsp_link_unplug(c->adsp);
    atalk_printer_link_unplug(c->pap);
    atalk_imagewriter_link_unplug(c->iw);
    afp_link_unplug(c->afp);

    // Then the transport: nothing above can call into it any more, so
    // requests are dropped without completing.
    atp_reset(c, true);
    atalk_nbp_lookup_cancel(c);
    llap_rts_reset(c);

    // Every timer last: the closes above can still transmit, and a frame that
    // waits for a CTS arms an LLAP timer.
    atalk_timers_forget(c);

    if (c->scc)
        scc_set_frame_sink(c->scc, NULL, NULL);
    g_net.plugged = NULL;
}

atalk_conn_t *atalk_conn_new(atalk_network_t *network, scheduler_t *scheduler, scc_t *scc) {
    (void)network; // unused when asserts compile out
    GS_ASSERT(network == &g_net && network->up);
    atalk_conn_t *c = calloc(1, sizeof(*c));
    if (!c)
        return NULL;
    c->scc = scc;
    c->scheduler = scheduler;
    c->enabled = true;
    c->next_tid = 0x2000;
    c->nbp_next_lookup_id = 1;
    c->asp = asp_link_new(c, g_net.asp);
    c->afp = afp_link_new(c);
    c->adsp = atalk_adsp_link_new(c);
    c->ppc = atalk_ppc_link_new(c);
    c->aevt = atalk_aevt_link_new(c);
    c->pap = atalk_printer_link_new(c);
    c->iw = atalk_imagewriter_link_new(c);
    if (!c->asp || !c->afp || !c->adsp || !c->ppc || !c->aevt || !c->pap || !c->iw) {
        atalk_conn_delete(c);
        return NULL;
    }

    // Built, not plugged in: the machine takes the cable when it becomes the
    // active one (atalk_conn_plug), so a build that fails touches nothing.
    atalk_conn_register_timers(c);
    return c;
}

// Load a saved connection's block over one as built.  The reader zero-fills
// on failure, and a checkpoint in error is not applied.
void atalk_conn_load(atalk_conn_t *c, checkpoint_t *checkpoint) {
    atalk_persist_t saved;
    system_read_checkpoint_data(checkpoint, &saved, sizeof(saved), "appletalk");
    if (!checkpoint_has_error(checkpoint)) {
        // A bool read off disk may hold any byte; take it as a byte.
        uint8_t enabled_byte;
        memcpy(&enabled_byte, &saved.enabled, 1);
        c->enabled = enabled_byte != 0;
        c->stats = saved.stats;
        c->next_tid = saved.next_tid & 0xFFFFu;
        asp_link_set_numbering(c->asp, saved.next_sess_ref, saved.next_sess_id);
        LOG(1, "atalk: connection restored from checkpoint (%s)", c->enabled ? "enabled" : "disabled");
    }
}

void atalk_conn_set_scc(atalk_conn_t *c, scc_t *scc) {
    if (c)
        c->scc = scc;
}

void atalk_conn_plug(atalk_conn_t *c) {
    if (!c || g_net.plugged == c)
        return;
    if (g_net.plugged)
        atalk_conn_unplug(g_net.plugged);
    atalk_conn_plug_in(c);
}

void atalk_conn_checkpoint(const atalk_conn_t *c, checkpoint_t *checkpoint) {
    if (!c || !checkpoint)
        return;
    atalk_persist_t out;
    memset(&out, 0, sizeof(out));
    out.enabled = c->enabled;
    out.next_tid = c->next_tid;
    asp_link_numbering(c->asp, &out.next_sess_ref, &out.next_sess_id);
    out.stats = c->stats;
    system_write_checkpoint_data(checkpoint, &out, sizeof(out), "appletalk");
}

// Deleting a connection unplugs it only if it is the one on the cable: the
// machine a new one replaced was unplugged when that one took the cable, and
// its delete leaves the new machine's connection alone; a build that failed
// was never plugged in.
void atalk_conn_delete(atalk_conn_t *c) {
    if (!c)
        return;
    if (g_net.plugged == c)
        atalk_conn_unplug(c);
    atalk_printer_link_free(c->pap);
    atalk_imagewriter_link_free(c->iw);
    atalk_aevt_link_free(c->aevt);
    atalk_ppc_link_free(c->ppc);
    atalk_adsp_link_free(c->adsp);
    afp_link_free(c->afp);
    asp_link_free(c->asp);
    object_destroy(&c->peer_object);
    object_destroy(&c->object);
    free(c);
}

// === Stack-level object-model accessors ====================================

bool atalk_get_enabled(void) {
    return g_net.plugged && g_net.plugged->enabled;
}

int atalk_set_enabled(bool enabled, char *err, size_t err_len) {
    atalk_conn_t *c = g_net.plugged;
    if (!c) {
        snprintf(err, err_len, "no machine is connected to the network");
        return -1;
    }
    if (enabled == c->enabled)
        return 0;
    c->enabled = enabled;
    if (!enabled) {
        // Detaching from the link strands every session; drop them rather than
        // leave forks and locks held by clients that can no longer be reached.
        atalk_asp_close_all_sessions(c->asp);
        atalk_ppc_close_all(c->ppc, "the stack was detached from the link");
        adsp_close_all(atalk_adsp_stack(c), "the stack was detached from the link");
        atalk_printer_link_down(c->pap);
        atalk_imagewriter_link_unplug(c->iw);
        // ...and nothing below them keeps talking: outgoing requests end as
        // ABORTED, the lookup is cancelled, and frames waiting for a CTS are
        // dropped.
        atp_reset(c, false);
        atalk_nbp_lookup_cancel(c);
        llap_rts_reset(c);
    }
    LOG(1, "atalk: stack %s", enabled ? "attached to the link" : "detached from the link");
    return 0;
}

// Our LLAP node address is fixed (ATALK_HOST_NODE) rather than acquired by the
// dynamic-node-assignment probe, so it is known as soon as the stack is up.
unsigned atalk_node_id(void) {
    return atalk_get_enabled() ? ATALK_HOST_NODE : 0;
}

const atalk_stats_t *atalk_get_stats(void) {
    return g_net.plugged ? &g_net.plugged->stats : &k_no_stats;
}

// Send a DDP packet to the Mac via LocalTalk
// Returns 0 once the frame is on the link, -1 if it could not be sent (the
// stack is detached, the guest's driver is not up, or the payload will not
// fit a DDP packet).  Callers that originate traffic report that upwards.
// `log` is what the datagram logs above the link (an ATP packet's
// transaction), logged as its frame goes out; NULL: nothing.
static int ddp_send(atalk_conn_t *c, const ddp_header_t *header, const uint8_t *data, int size, const tx_log_t *log) {
    tx_log_t tx = log ? *log : (tx_log_t){0};
    // A datagram with no data is legal (DDP carries 0-586 bytes)
    if (!header || size < 0 || size > DDP_MAX_DATA_SIZE || (size > 0 && !data))
        return -1;
    pkt_new(c);

    if (header->port == ATALK_PORT_ETHER)
        return elap_send_ddp(c, header, data, size, &tx);

    uint8_t buffer[DDP_SHORT_HEADER_SIZE + DDP_MAX_DATA_SIZE];
    uint16_t length = (uint16_t)(size + DDP_SHORT_HEADER_SIZE);

    // Short DDP header: low 2 bits carry the high bits of the 10-bit length.
    buffer[0] = (uint8_t)((length >> 8) & 0x03);
    buffer[1] = length & 0xFF;
    buffer[2] = header->dst_socket;
    buffer[3] = header->src_socket;
    buffer[4] = header->type;
    if (size > 0)
        memcpy(&buffer[5], data, (size_t)size);

    LOG_INDENT(4);
    log_hex(&log_gate_appletalk, NULL, 9, "DDP tx dump", buffer, length, 0);
    LOG_INDENT(-4);

    c->stats.ddp_out++;
    return llap_send(c, &header->llap, buffer, length, &tx);
}

// Send one datagram to a remote socket.  The higher protocol modules (ADSP,
// and the PPC layer above it) build their own payload and hand it here rather
// than reaching into the DDP header layout themselves.
int atalk_ddp_send_to(atalk_conn_t *c, const atalk_socket_addr_t *dest, uint8_t src_socket, uint8_t ddp_type,
                      const uint8_t *data, int len) {
    if (!dest || len < 0 || len > DDP_MAX_DATA_SIZE)
        return -1;
    if (!atalk_conn_live(c))
        return -1; // no machine on the cable, or it is detached from the link
    ddp_header_t ddp;
    ddp_header_to(c, &ddp, dest, src_socket, ddp_type, len);
    return ddp_send(c, &ddp, data, len, NULL);
}

// Process an incoming DDP packet and dispatch to appropriate protocol handler
static void ddp_in(atalk_conn_t *c, ddp_header_t *ddp, const uint8_t *buf, size_t len) {
    ddp->conn = c; // the request's context: its handler answers on this connection
    c->stats.ddp_in++;
    switch (ddp->type) {

    case DDP_NBP:
        // [1] each node implements an nbp process on socket number 2
        if (ddp->dst_socket != 2) {
            LOG(4, "NBP rx on unexpected dstSock=%u (expected 2)", (unsigned)ddp->dst_socket);
        }
        nbp_in(c, ddp, buf, len);
        break;

    case DDP_ATP:
        // Requests go to whoever registered the socket (ASP on 8 and 54, PAP on
        // 6), and responses to whoever sent the request; ATP drops -- and
        // counts -- the rest.  A list of sockets here duplicated that registry
        // and would have dropped the response to any request sent from a
        // socket not on it.
        atp_in(c, ddp, buf, (int)len);
        break;

    case DDP_AEP: {
        // AppleTalk Echo Protocol (Inside AppleTalk ch. 6): the Echoer listens
        // on socket 4, discards a packet with no data, and answers an Echo
        // Request (function 1) by sending it back with the function set to 2,
        // Echo Reply.  It used to echo anything on any socket unchanged -- so a
        // pinging client never saw a reply, only its own request coming back.
        if (ddp->dst_socket != 4) {
            atalk_drop(c, ATALK_DROP_UNHANDLED, "AEP on socket %u", (unsigned)ddp->dst_socket);
            break;
        }
        if (len == 0) {
            atalk_drop(c, ATALK_DROP_MALFORMED, "AEP packet with no data");
            break;
        }
        if (buf[0] != AEP_ECHO_REQUEST) {
            atalk_drop(c, ATALK_DROP_UNHANDLED, "AEP function %u", (unsigned)buf[0]);
            break;
        }
        uint8_t echo[DDP_MAX_DATA_SIZE];
        memcpy(echo, buf, len);
        echo[0] = AEP_ECHO_REPLY;
        ddp_header_t reply;
        ddp_setup_reply(ddp, &reply);
        reply.type = DDP_AEP;
        LOG(3, "AEP: echoing %zu bytes", len);
        ddp_send(c, &reply, echo, (int)len, NULL);
        break;
    }

    case DDP_ADSP:
        // Reliable byte streams; the PPC Toolbox endpoint rides on these.
        atalk_adsp_ddp_in(ddp, buf, (int)len);
        break;

    case DDP_RTMP_REQUEST:
        // An RTMP Request (one byte, function 1) asks for a router; there is
        // none on this cable, so it goes unanswered.  Only an odd one is logged.
        if (len == 0) {
            LOG(3, "RTMP req with no payload");
            break;
        }
        if (len != 1 || buf[0] != 1)
            LOG(3, "RTMP req unexpected payload len=%zu first=0x%02X", len, buf[0]);
        break;

    default:
        atalk_drop(c, ATALK_DROP_UNHANDLED, "DDP type %02X", (unsigned)ddp->type);
        break;
    }
}

// Process an incoming short DDP header and dispatch to ddp_in
static void ddp_short_in(atalk_conn_t *c, llap_header_t *llap, const uint8_t *buf, size_t len) {
    ddp_header_t ddp;

    // These three were asserts, on bytes the guest wrote.
    // In a build with asserts one bad frame aborted the emulator; in the
    // browser build, which compiles them out, a frame under five bytes was
    // parsed from stale buffer bytes and passed on with len - 5 wrapped.
    if (len < DDP_SHORT_HEADER_SIZE || len > DDP_MAX_DATA_SIZE + DDP_SHORT_HEADER_SIZE) {
        atalk_drop(c, ATALK_DROP_MALFORMED, "DDP frame of %zu bytes", len);
        return;
    }
    // Decode 10-bit length from short header: low 2 bits from first byte, then full second byte.
    ddp.len = (uint16_t)(((buf[0] & 0x03) << 8) | buf[1]);
    if (ddp.len != len) {
        atalk_drop(c, ATALK_DROP_MALFORMED, "DDP length field %u in a %zu-byte frame", (unsigned)ddp.len, len);
        return;
    }
    // Data for another node, or from us: nobody else is on this wire.
    if (llap->dst != ATALK_HOST_NODE && llap->dst != 0xFF) {
        atalk_drop(c, ATALK_DROP_UNHANDLED, "DDP for node %02X", (unsigned)llap->dst);
        return;
    }

    ddp.llap = *llap;
    ddp.port = ATALK_PORT_LOCALTALK;
    c->ddp_port = ATALK_PORT_LOCALTALK; // the guest is on LocalTalk (again)
    ddp.checksum = 0;
    ddp.dst_net = 0;
    ddp.src_net = 0;
    ddp.dst_socket = buf[2];
    ddp.src_socket = buf[3];
    ddp.type = buf[4];

    size_t payload_len = (len > DDP_SHORT_HEADER_SIZE) ? (len - DDP_SHORT_HEADER_SIZE) : 0;
    (void)payload_len;
    log_ddp(c, ATALK_DIR_IN, &ddp, ddp.llap.src, 0, ddp.len);

    LOG_INDENT(4);
    // Full DDP hexdump at high verbosity (includes 5-byte header + payload)
    log_hex(&log_gate_appletalk, NULL, 9, "DDP rx dump", buf, len, 0);
    ddp_in(c, &ddp, buf + 5, len - 5);
    LOG_INDENT(-4);
}

// =============================== ELAP / AARP (EtherTalk Phase 2) ===============================
//
// The machine's Ethernet port (appletalk.h, "EtherTalk").  Frames are 802.3
// with an 802.2 LLC/SNAP header: AA AA 03, then the protocol identifier --
// 08 00 07 80 9B for DDP, 00 00 00 80 F3 for AARP (Inside AppleTalk, 2nd
// ed., ch. 3, "EtherTalk and TokenTalk").  DDP rides with the 13-byte
// extended header; AARP maps (network, node) to station addresses and lets
// a node probe for a tentative address (ch. 2, "AARP").  There is no
// router: the guest, finding none, keeps its startup-range address, and the
// host answers on the guest's network at ATALK_HOST_NODE.

static const uint8_t k_host_mac[6] = ATALK_HOST_MAC_INIT;
static const uint8_t k_elap_snap_ddp[ELAP_LLC_SIZE] = {0xAA, 0xAA, 0x03, 0x08, 0x00, 0x07, 0x80, 0x9B};
static const uint8_t k_elap_snap_aarp[ELAP_LLC_SIZE] = {0xAA, 0xAA, 0x03, 0x00, 0x00, 0x00, 0x80, 0xF3};
static const uint8_t k_elap_broadcast[6] = {0x09, 0x00, 0x07, 0xFF, 0xFF, 0xFF}; // AppleTalk broadcast

void atalk_conn_attach_ether(atalk_conn_t *c, const ether_link_t *to_nic) {
    if (!c)
        return;
    c->ether.to_nic = to_nic ? *to_nic : (ether_link_t){0};
}

// The controller's transmit side: into the network
static void ether_link_in(void *ctx, const uint8_t *frame, int len) {
    atalk_conn_ether_input((atalk_conn_t *)ctx, frame, (size_t)len);
}

ether_link_t atalk_conn_ether_link(atalk_conn_t *c) {
    return (ether_link_t){.tx = ether_link_in, .ctx = c};
}

// Remember that (net, node) is at `mac`.
static void aarp_learn(atalk_conn_t *c, uint16_t net, uint8_t node, const uint8_t mac[6]) {
    atalk_ether_t *e = &c->ether;
    memcpy(e->guest_mac, mac, 6);
    e->guest_known = true;
    if (node == 0 || node >= 0xFE)
        return; // not a node address
    int slot = -1;
    for (int i = 0; i < ELAP_AARP_CACHE; i++)
        if (e->aarp[i].valid && e->aarp[i].net == net && e->aarp[i].node == node)
            slot = i;
    if (slot < 0) {
        slot = e->aarp_next;
        e->aarp_next = (e->aarp_next + 1) % ELAP_AARP_CACHE;
    }
    e->aarp[slot].valid = true;
    e->aarp[slot].net = net;
    e->aarp[slot].node = node;
    memcpy(e->aarp[slot].mac, mac, 6);
}

// The station address of (net, node): the broadcast for node $FF, the cached
// mapping, or else the station last heard (the only other one on the cable).
static bool aarp_resolve(const atalk_conn_t *c, uint16_t net, uint8_t node, uint8_t mac[6]) {
    const atalk_ether_t *e = &c->ether;
    if (node == 0xFF) {
        memcpy(mac, k_elap_broadcast, 6);
        return true;
    }
    for (int i = 0; i < ELAP_AARP_CACHE; i++)
        if (e->aarp[i].valid && e->aarp[i].node == node && (e->aarp[i].net == net || net == 0)) {
            memcpy(mac, e->aarp[i].mac, 6);
            return true;
        }
    if (!e->guest_known)
        return false;
    memcpy(mac, e->guest_mac, 6);
    return true;
}

// Put one 802.3 frame with `snap` and `payload` on the cable to `dst`.
static int elap_wire_send(atalk_conn_t *c, const uint8_t dst[6], const uint8_t *snap, const uint8_t *payload, int len) {
    if (!c->enabled || !c->ether.to_nic.tx) {
        c->stats.tx_dropped++;
        return -1;
    }
    uint8_t frame[ELAP_MAX_FRAME];
    if (len < 0 || ELAP_HEADER_SIZE + len > (int)sizeof(frame)) {
        c->stats.tx_dropped++;
        return -1;
    }
    memcpy(frame, dst, 6);
    memcpy(frame + 6, k_host_mac, 6);
    int field = ELAP_LLC_SIZE + len; // 802.3 length: LLC header and data
    frame[12] = (uint8_t)(field >> 8);
    frame[13] = (uint8_t)field;
    memcpy(frame + 14, snap, ELAP_LLC_SIZE);
    memcpy(frame + ELAP_HEADER_SIZE, payload, (size_t)len);
    log_hex(&log_gate_atalk_llap, atalk_llap_object(), 11, "ELAP tx dump", frame, (size_t)(ELAP_HEADER_SIZE + len), 0);
    bool is_ddp = snap == k_elap_snap_ddp && len >= DDP_EXTENDED_HEADER_SIZE;
    if (!is_ddp)
        pkt_new(c); // AARP: a packet of its own
    log_frame(c->log.pkt, c->log.parent, ATALK_DIR_OUT, is_ddp ? payload[9] : ATALK_HOST_NODE,
              is_ddp ? payload[8] : 0xFF, is_ddp ? FRAME_DDP_EXT : FRAME_AARP, (size_t)(ELAP_HEADER_SIZE + len),
              ATALK_PORT_ETHER);
    atalk_capture_frame(ATALK_PORT_ETHER, frame, (size_t)(ELAP_HEADER_SIZE + len), (double)atalk_now_ns(c));
    c->stats.elap_tx++;
    ether_link_send(&c->ether.to_nic, frame, ELAP_HEADER_SIZE + len);
    return 0;
}

// Send a DDP datagram on the Ethernet port, with the extended header.
static int elap_send_ddp(atalk_conn_t *c, const ddp_header_t *header, const uint8_t *data, int size, tx_log_t *tx) {
    uint8_t mac[6];
    if (!aarp_resolve(c, header->dst_net, header->llap.dst, mac)) {
        atalk_drop(c, ATALK_DROP_TX, "no station address for node %u", (unsigned)header->llap.dst);
        return -1;
    }
    uint8_t buffer[DDP_EXTENDED_HEADER_SIZE + DDP_MAX_DATA_SIZE];
    uint16_t length = (uint16_t)(size + DDP_EXTENDED_HEADER_SIZE);
    buffer[0] = (uint8_t)((length >> 8) & 0x03); // hop count 0
    buffer[1] = (uint8_t)length;
    buffer[2] = 0; // no checksum
    buffer[3] = 0;
    buffer[4] = (uint8_t)(header->dst_net >> 8);
    buffer[5] = (uint8_t)header->dst_net;
    buffer[6] = (uint8_t)(c->ether.net >> 8); // the host's network, whatever the request said
    buffer[7] = (uint8_t)c->ether.net;
    buffer[8] = header->llap.dst;
    buffer[9] = ATALK_HOST_NODE;
    buffer[10] = header->dst_socket;
    buffer[11] = header->src_socket;
    buffer[12] = header->type;
    if (size > 0)
        memcpy(&buffer[DDP_EXTENDED_HEADER_SIZE], data, (size_t)size);
    c->stats.ddp_out++;
    // EtherTalk has no lapRTS and no wire time worth drawing: a request opens
    // with its frame, and an answer ends its span with it
    bool atp = header->type == DDP_TYPE_ATP;
    if (atp)
        tx_log_begin(c, tx, c->log.pkt, header->llap.dst, data, (size_t)size);
    int rc = elap_wire_send(c, mac, k_elap_snap_ddp, buffer, length);
    if (rc == 0) {
        log_ddp(c, ATALK_DIR_OUT, header, ATALK_HOST_NODE, c->ether.net, length);
        if (atp)
            tx_log_sent(c, tx, c->log.pkt, header->llap.dst, data, (size_t)size, 0.0);
    }
    return rc;
}

// The host's AppleTalk address on the cable: its network (once heard) and
// ATALK_HOST_NODE.  True when (net, node) is that address.  Before any
// network is known, any network's ATALK_HOST_NODE is ours to defend.
static bool elap_is_host(const atalk_conn_t *c, uint16_t net, uint8_t node) {
    return node == ATALK_HOST_NODE && (!c->ether.net_known || net == c->ether.net || net == 0);
}

// The host takes its network number from the guest's first frame.
static void elap_adopt_net(atalk_conn_t *c, uint16_t net) {
    if (c->ether.net_known || net == 0)
        return;
    c->ether.net = net;
    c->ether.net_known = true;
    LOG(2, "EtherTalk: the host is node %u on network $%04X", (unsigned)ATALK_HOST_NODE, (unsigned)net);
}

// An AARP packet: requests and probes for the host's address are answered.
static void aarp_in(atalk_conn_t *c, const uint8_t *p, size_t len) {
    if (len < AARP_PACKET_SIZE) {
        atalk_drop(c, ATALK_DROP_MALFORMED, "AARP packet of %zu bytes", len);
        return;
    }
    // Hardware Ethernet ($0001), protocol AppleTalk ($809B), sizes 6 and 4.
    if (p[0] != 0x00 || p[1] != 0x01 || p[2] != 0x80 || p[3] != 0x9B || p[4] != 6 || p[5] != 4) {
        atalk_drop(c, ATALK_DROP_UNHANDLED, "AARP for another hardware/protocol pair");
        return;
    }
    unsigned function = ((unsigned)p[6] << 8) | p[7];
    const uint8_t *src_hw = p + 8;
    uint16_t src_net = (uint16_t)((p[15] << 8) | p[16]);
    uint8_t src_node = p[17];
    uint16_t dst_net = (uint16_t)((p[25] << 8) | p[26]);
    uint8_t dst_node = p[27];
    LOG(4, "AARP %u from $%04X.%u for $%04X.%u", function, src_net, src_node, dst_net, dst_node);
    if (function == AARP_PROBE) {
        // A probe's source is only tentative: nothing to learn, but a probe
        // for the host's own address is answered, so the guest picks another.
        if (!elap_is_host(c, dst_net, dst_node))
            return;
    } else {
        aarp_learn(c, src_net, src_node, src_hw);
        if (function == AARP_RESPONSE)
            return;
        if (function != AARP_REQUEST) {
            atalk_drop(c, ATALK_DROP_UNHANDLED, "AARP function %u", function);
            return;
        }
        if (!elap_is_host(c, dst_net, dst_node))
            return;
        elap_adopt_net(c, dst_net ? dst_net : src_net);
    }
    uint16_t net = c->ether.net_known ? c->ether.net : dst_net;
    uint8_t r[AARP_PACKET_SIZE];
    memcpy(r, p, 6); // hardware/protocol type and sizes
    r[6] = 0;
    r[7] = AARP_RESPONSE;
    memcpy(r + 8, k_host_mac, 6);
    r[14] = 0;
    r[15] = (uint8_t)(net >> 8);
    r[16] = (uint8_t)net;
    r[17] = ATALK_HOST_NODE;
    memcpy(r + 18, src_hw, 6);
    memcpy(r + 24, p + 14, 4); // back to the asker's (tentative) address
    elap_wire_send(c, src_hw, k_elap_snap_aarp, r, AARP_PACKET_SIZE);
}

// The DDP checksum (Inside AppleTalk ch. 4, "DDP checksum"): every byte
// after the checksum field, each added to a 16-bit sum that is then rotated
// left one bit; a result of 0 is sent as $FFFF, since 0 means "none".
static uint16_t ddp_checksum(const uint8_t *datagram, size_t len) {
    uint16_t sum = 0;
    for (size_t i = 4; i < len; i++) {
        sum = (uint16_t)(sum + datagram[i]);
        sum = (uint16_t)((sum << 1) | (sum >> 15));
    }
    return sum ? sum : 0xFFFF;
}

// An extended DDP datagram: from the Ethernet port, or from LocalTalk, where
// a node may use one in place of a short header (`llap` is then its LLAP
// header; NULL on Ethernet).
static void ddp_extended_in(atalk_conn_t *c, uint8_t port, const llap_header_t *llap, const uint8_t *buf, size_t len) {
    if (len < DDP_EXTENDED_HEADER_SIZE) {
        atalk_drop(c, ATALK_DROP_MALFORMED, "extended DDP of %zu bytes", len);
        return;
    }
    ddp_header_t ddp;
    memset(&ddp, 0, sizeof(ddp));
    ddp.hop = (uint8_t)((buf[0] >> 2) & 0x0F);
    ddp.len = (uint16_t)(((buf[0] & 0x03) << 8) | buf[1]);
    // The 802.3 frame may carry padding past the datagram, never less; an
    // LLAP frame is the datagram exactly.
    bool len_ok = port == ATALK_PORT_ETHER ? ddp.len <= len : ddp.len == len;
    if (ddp.len < DDP_EXTENDED_HEADER_SIZE || !len_ok || ddp.len > DDP_EXTENDED_HEADER_SIZE + DDP_MAX_DATA_SIZE) {
        atalk_drop(c, ATALK_DROP_MALFORMED, "DDP length field %u in a %zu-byte datagram", (unsigned)ddp.len, len);
        return;
    }
    ddp.checksum = (uint16_t)((buf[2] << 8) | buf[3]);
    // A datagram with a bad checksum is discarded; 0 means the sender
    // computed none.
    if (ddp.checksum != 0 && ddp.checksum != ddp_checksum(buf, ddp.len)) {
        atalk_drop(c, ATALK_DROP_MALFORMED, "DDP checksum %04X does not match", (unsigned)ddp.checksum);
        return;
    }
    ddp.dst_net = (uint16_t)((buf[4] << 8) | buf[5]);
    ddp.src_net = (uint16_t)((buf[6] << 8) | buf[7]);
    ddp.llap.dst = buf[8];
    ddp.llap.src = buf[9];
    ddp.llap.type = LLAP_DDP_EXTENDED;
    ddp.dst_socket = buf[10];
    ddp.src_socket = buf[11];
    ddp.type = buf[12];
    ddp.port = port;
    if (port == ATALK_PORT_LOCALTALK) {
        // This LocalTalk has no router and its network is 0 ("this
        // network"): a datagram for another network is not ours to take
        // (Inside AppleTalk p. 4-15).  The answer goes back with a short
        // header, to the frame's sender.
        if (ddp.dst_net != 0) {
            atalk_drop(c, ATALK_DROP_UNHANDLED, "DDP for network $%04X", (unsigned)ddp.dst_net);
            return;
        }
        if (ddp.llap.dst != 0xFF && ddp.llap.dst != ATALK_HOST_NODE) {
            atalk_drop(c, ATALK_DROP_UNHANDLED, "DDP for node %02X", (unsigned)ddp.llap.dst);
            return;
        }
        ddp.llap = *llap;
        ddp.llap.type = LLAP_DDP_SHORT; // so a reply (ddp_setup_reply) goes out short
        ddp.src_net = 0;
        c->ddp_port = ATALK_PORT_LOCALTALK;
    } else {
        if (ddp.llap.dst != 0xFF && !elap_is_host(c, ddp.dst_net, ddp.llap.dst)) {
            atalk_drop(c, ATALK_DROP_UNHANDLED, "DDP for $%04X.%u", (unsigned)ddp.dst_net, (unsigned)ddp.llap.dst);
            return;
        }
        elap_adopt_net(c, ddp.src_net);
        c->ddp_port = ATALK_PORT_ETHER; // the guest is on the Ethernet port now
    }
    size_t payload = (size_t)ddp.len - DDP_EXTENDED_HEADER_SIZE;
    log_ddp(c, ATALK_DIR_IN, &ddp, ddp.llap.src, ddp.src_net, ddp.len);
    LOG_INDENT(4);
    log_hex(&log_gate_appletalk, NULL, 9, "DDP rx dump", buf, ddp.len, 0);
    ddp_in(c, &ddp, buf + DDP_EXTENDED_HEADER_SIZE, payload);
    LOG_INDENT(-4);
}

// A frame the machine's Ethernet controller transmitted.
void atalk_conn_ether_input(atalk_conn_t *c, const uint8_t *frame, size_t len) {
    EMU_THREAD_CHECK("atalk_conn_ether_input");
    if (!c || g_net.plugged != c || !c->enabled)
        return;
    if (len < ELAP_HEADER_SIZE)
        return; // runts and bare headers carry nothing for AppleTalk
    // Only frames for the host or the AppleTalk multicasts concern it; the
    // guest's self-addressed loopback test frames, for one, do not.
    static const uint8_t k_bcast[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    bool for_us = memcmp(frame, k_host_mac, 6) == 0 || memcmp(frame, k_bcast, 6) == 0 ||
                  (frame[0] == 0x09 && frame[1] == 0x00 && frame[2] == 0x07);
    if (!for_us)
        return;
    unsigned field = ((unsigned)frame[12] << 8) | frame[13];
    if (field > 1500)
        return; // an Ethernet II frame (Phase 1 EtherTalk): not served here
    size_t body = len - 14;
    if (field < ELAP_LLC_SIZE || field > body) {
        atalk_drop(c, ATALK_DROP_MALFORMED, "802.3 length %u in a %zu-byte frame", field, len);
        return;
    }
    const uint8_t *llc = frame + 14;
    log_hex(&log_gate_atalk_llap, atalk_llap_object(), 11, "ELAP rx dump", frame, len, 0);
    pkt_new(c);
    atalk_capture_frame(ATALK_PORT_ETHER, frame, len, (double)atalk_now_ns(c));
    {
        bool is_ddp =
            memcmp(llc, k_elap_snap_ddp, ELAP_LLC_SIZE) == 0 && field >= ELAP_LLC_SIZE + DDP_EXTENDED_HEADER_SIZE;
        const uint8_t *d = llc + ELAP_LLC_SIZE;
        // The transaction the frame carries, for it and its datagram
        uint32_t parent = is_ddp ? inbound_frame_parent(c, d, field - ELAP_LLC_SIZE, true) : 0;
        log_frame(c->log.pkt, parent, ATALK_DIR_IN, is_ddp ? d[9] : 0, is_ddp ? d[8] : 0xFF,
                  is_ddp ? FRAME_DDP_EXT : FRAME_AARP, len, ATALK_PORT_ETHER);
    }
    if (memcmp(llc, k_elap_snap_ddp, ELAP_LLC_SIZE) == 0) {
        c->stats.elap_rx++;
        const uint8_t *d = llc + ELAP_LLC_SIZE;
        if (field >= ELAP_LLC_SIZE + DDP_EXTENDED_HEADER_SIZE) // the sender's address is in its header
            aarp_learn(c, (uint16_t)((d[6] << 8) | d[7]), d[9], frame + 6);
        ddp_extended_in(c, ATALK_PORT_ETHER, NULL, d, field - ELAP_LLC_SIZE);
    } else if (memcmp(llc, k_elap_snap_aarp, ELAP_LLC_SIZE) == 0) {
        c->stats.elap_rx++;
        aarp_in(c, llc + ELAP_LLC_SIZE, field - ELAP_LLC_SIZE);
    }
    // Any other SNAP protocol (IP over SNAP, ...) is not AppleTalk's.
}

#define NBP_BRRQ       1
#define NBP_LKUP       2
#define NBP_LKUP_REPLY 3
#define NBP_FWDREQ     4

// Returns a terse description of the NBP function code or NULL if unknown.
static const char *nbp_function_name(int function) {
    switch (function) {
    case NBP_BRRQ:
        return "BrRq";
    case NBP_LKUP:
        return "Lookup";
    case NBP_LKUP_REPLY:
        return "LookupReply";
    case NBP_FWDREQ:
        return "FwdReq";
    default:
        return NULL;
    }
}

// The wire packs function and tuple count into one byte, four bits each.
// They were `int : 4` bit-fields here, which gcc and clang make signed: a count
// of 8..15 read back as -8..-1, so an inbound packet with eight or more tuples
// was dropped whole and a reply carrying exactly eight said "8" and carried
// none.  The struct never touches the wire; plain bytes.
typedef struct {
    uint8_t function;
    uint8_t tuple_count;
    uint8_t nbp_id;
} nbp_header_t;

typedef struct {

    uint16_t net;
    uint8_t node;
    uint8_t socket;
    uint8_t enumerator;
    int object_len;
    uint8_t object[33];
    int type_len;
    uint8_t type[33];
    int zone_len;
    uint8_t zone[33];

} nbp_tuple_t;

// Helper: parse an NBP length-prefixed (P-string style) up to 32 bytes.
// Advances *p and reduces *len; writes dst and dst_len on success.
// `dst_cap` is the capacity of `dst`, asserted at compile-time by callers
// who pass `sizeof(field)`; minimum 33 (32 payload + NUL).
static bool nbp_parse_pstr32(const uint8_t **p, int *len, uint8_t *dst, size_t dst_cap, int *dst_len) {
    if (!p || !*p || !len || *len < 1 || !dst || !dst_len || dst_cap < 33)
        return false;
    uint8_t n = (*p)[0];
    if (n > 32)
        return false;
    if (*len < 1 + (int)n)
        return false;
    *dst_len = n;
    if (n)
        memcpy(dst, (*p) + 1, n);
    dst[n] = '\0';
    *p += 1 + n;
    *len -= 1 + n;
    return true;
}

// ATP layer wrappers (parallel to DDP): parse, setup reply, and send

// =============================== NBP (Name Binding Protocol) ===============================

static void nbp_send(atalk_conn_t *c, const ddp_header_t *ddp_header, const nbp_header_t *nbp_header,
                     const nbp_tuple_t *nbp_tuple);
static void nbp_deliver_lookup_reply(atalk_conn_t *c, uint8_t nbp_id, const nbp_tuple_t *tuples, int count);

// === NBP registry views (object model: `appletalk.nbp`) ====================

int atalk_nbp_entry_max(void) {
    return NBP_MAX_ENTRIES;
}

bool atalk_nbp_entry_in_use(int index) {
    return index >= 0 && index < NBP_MAX_ENTRIES && g_net.nbp_entries[index].in_use;
}

bool atalk_nbp_entry_info(int index, atalk_nbp_info_t *out) {
    if (!atalk_nbp_entry_in_use(index) || !out)
        return false;
    const atalk_nbp_entry_t *e = &g_net.nbp_entries[index];
    memset(out, 0, sizeof(*out));
    macroman_to_utf8((const uint8_t *)e->object, e->object_len, out->object, sizeof(out->object));
    macroman_to_utf8((const uint8_t *)e->type, e->type_len, out->type, sizeof(out->type));
    macroman_to_utf8((const uint8_t *)e->zone, e->zone_len, out->zone, sizeof(out->zone));
    out->socket = e->socket;
    out->node = e->node;
    out->net = e->net;
    return true;
}

static int nbp_entry_index(const atalk_nbp_entry_t *entry) {
    if (!entry)
        return -1;
    for (int i = 0; i < NBP_MAX_ENTRIES; i++) {
        if (&g_net.nbp_entries[i] == entry)
            return i;
    }
    return -1;
}

// The UTF-8 field `src` as MacRoman in `dst` (NUL-terminated, for logging):
// its length, or -1 when MacRoman cannot hold it or it does not fit.
static int nbp_copy_field(char *dst, size_t dst_cap, const char *src, bool allow_empty) {
    if (!dst || dst_cap == 0)
        return -1;
    int len = macroman_from_utf8(src ? src : "", (uint8_t *)dst, dst_cap - 1);
    if (len < 0 || (!allow_empty && len == 0))
        return -1;
    dst[len] = '\0';
    return len;
}

int atalk_nbp_name_check(const char *what, const char *name, char *err, size_t err_len) {
    uint8_t mac[ATALK_NBP_NAME_MAX * 4];
    const char *n = name ? name : "";
    if (!*n) {
        snprintf(err, err_len, "%s is required", what);
        return -1;
    }
    int len = macroman_from_utf8(n, mac, sizeof(mac));
    if (len < 0) {
        // Name the first character MacRoman lacks (or the bad byte).
        const uint8_t *p = (const uint8_t *)n;
        while (*p) {
            size_t cl = (*p < 0x80) ? 1 : (*p >= 0xF0) ? 4 : (*p >= 0xE0) ? 3 : (*p >= 0xC0) ? 2 : 1;
            char one[5] = {0};
            for (size_t i = 0; i < cl && p[i]; i++)
                one[i] = (char)p[i];
            uint8_t b;
            if (macroman_from_utf8(one, &b, 1) != 1) {
                snprintf(err, err_len, "%s '%s': '%s' cannot be written in MacRoman, the Mac's character set", what, n,
                         one);
                return -1;
            }
            p += strlen(one);
        }
        snprintf(err, err_len, "%s '%s' cannot be written in MacRoman", what, n);
        return -1;
    }
    if (len > ATALK_NBP_NAME_MAX) {
        snprintf(err, err_len, "%s max %d characters ('%s' is %d)", what, ATALK_NBP_NAME_MAX, n, len);
        return -1;
    }
    return 0;
}

// Enumerators tell apart entities on one socket, 1..255 (Inside AppleTalk 7-8).
static bool nbp_enumerator_in_use(uint32_t e, const void *ctx) {
    uint8_t socket = *(const uint8_t *)ctx;
    for (int i = 0; i < NBP_MAX_ENTRIES; i++) {
        const atalk_nbp_entry_t *entry = &g_net.nbp_entries[i];
        if (entry->in_use && entry->socket == socket && entry->enumerator == e)
            return true;
    }
    return false;
}

static uint8_t nbp_alloc_enumerator(uint8_t socket) {
    uint32_t cursor = g_net.nbp_next_enum, e = 1;
    // Cannot fail: at most NBP_MAX_ENTRIES of 255 are held.
    atalk_id_alloc(&cursor, 1, 255, nbp_enumerator_in_use, &socket, &e);
    g_net.nbp_next_enum = (uint8_t)cursor;
    return (uint8_t)e;
}

static bool nbp_field_equals_ci(const char *lhs, uint8_t lhs_len, const char *rhs, uint8_t rhs_len) {
    if (lhs_len != rhs_len)
        return false;
    for (uint8_t i = 0; i < lhs_len; i++) {
        if (macroman_fold((uint8_t)lhs[i]) != macroman_fold((uint8_t)rhs[i]))
            return false;
    }
    return true;
}

static bool nbp_entry_conflicts(const atalk_nbp_entry_t *candidate, int skip_index) {
    for (int i = 0; i < NBP_MAX_ENTRIES; i++) {
        if (i == skip_index)
            continue;
        const atalk_nbp_entry_t *existing = &g_net.nbp_entries[i];
        if (!existing->in_use)
            continue;
        if (!nbp_field_equals_ci(existing->object, existing->object_len, candidate->object, candidate->object_len))
            continue;
        if (!nbp_field_equals_ci(existing->type, existing->type_len, candidate->type, candidate->type_len))
            continue;
        if (!nbp_field_equals_ci(existing->zone, existing->zone_len, candidate->zone, candidate->zone_len))
            continue;
        return true;
    }
    return false;
}

static int nbp_populate_entry(atalk_nbp_entry_t *dst, const atalk_nbp_service_desc_t *desc) {
    if (!dst || !desc || !desc->object || !desc->type || desc->socket == 0)
        return -1;
    atalk_nbp_entry_t temp;
    memset(&temp, 0, sizeof(temp));
    temp.net = desc->net;
    temp.node = desc->node ? desc->node : ATALK_HOST_NODE;
    temp.socket = desc->socket;

    int obj_len = nbp_copy_field(temp.object, sizeof(temp.object), desc->object, false);
    if (obj_len < 0)
        return -1;
    temp.object_len = (uint8_t)obj_len;

    int type_len = nbp_copy_field(temp.type, sizeof(temp.type), desc->type, false);
    if (type_len < 0)
        return -1;
    temp.type_len = (uint8_t)type_len;

    const char *zone_src = (desc->zone && desc->zone[0]) ? desc->zone : "*";
    int zone_len = nbp_copy_field(temp.zone, sizeof(temp.zone), zone_src, false);
    if (zone_len < 0)
        return -1;
    temp.zone_len = (uint8_t)zone_len;

    *dst = temp;
    return 0;
}

static int nbp_register(const atalk_nbp_service_desc_t *desc, atalk_nbp_entry_t **out_entry) {
    if (!desc)
        return -1;
    int free_slot = -1;
    for (int i = 0; i < NBP_MAX_ENTRIES; i++) {
        if (!g_net.nbp_entries[i].in_use) {
            free_slot = i;
            break;
        }
    }
    if (free_slot < 0) {
        LOG(1, "NBP: registry full, cannot register '%s:%s'", desc->object ? desc->object : "",
            desc->type ? desc->type : "");
        return -1;
    }

    atalk_nbp_entry_t candidate;
    if (nbp_populate_entry(&candidate, desc) != 0)
        return -1;
    candidate.enumerator = nbp_alloc_enumerator(candidate.socket);
    candidate.in_use = true;

    if (nbp_entry_conflicts(&candidate, -1)) {
        LOG(2, "NBP: name conflict for '%s:%s@%s'", candidate.object, candidate.type, candidate.zone);
        return -1;
    }

    g_net.nbp_entries[free_slot] = candidate;
    if (out_entry)
        *out_entry = &g_net.nbp_entries[free_slot];
    log_event(&nbp_ev_register, atalk_nbp_object(), (unsigned)candidate.enumerator, (const char *)candidate.object,
              (const char *)candidate.type, (const char *)candidate.zone, (unsigned)candidate.node,
              (unsigned)candidate.socket);
    return 0;
}

static int nbp_update(atalk_nbp_entry_t *entry, const atalk_nbp_service_desc_t *desc) {
    int idx = nbp_entry_index(entry);
    if (idx < 0 || !desc)
        return -1;

    atalk_nbp_entry_t candidate;
    if (nbp_populate_entry(&candidate, desc) != 0)
        return -1;
    candidate.in_use = true;
    if (candidate.socket == g_net.nbp_entries[idx].socket)
        candidate.enumerator = g_net.nbp_entries[idx].enumerator;
    else
        candidate.enumerator = nbp_alloc_enumerator(candidate.socket);

    if (nbp_entry_conflicts(&candidate, idx))
        return -1;

    g_net.nbp_entries[idx] = candidate;
    return 0;
}

static int nbp_unregister(atalk_nbp_entry_t *entry) {
    int idx = nbp_entry_index(entry);
    if (idx < 0)
        return -1;
    if (!g_net.nbp_entries[idx].in_use)
        return 0;
    LOG(3, "NBP unregister: object='%s' type='%s'", g_net.nbp_entries[idx].object, g_net.nbp_entries[idx].type);
    memset(&g_net.nbp_entries[idx], 0, sizeof(g_net.nbp_entries[idx]));
    return 0;
}

int atalk_nbp_publish(atalk_nbp_entry_t **entry, const atalk_nbp_service_desc_t *desc) {
    if (!entry || !desc)
        return -1;
    return *entry ? nbp_update(*entry, desc) : nbp_register(desc, entry);
}

void atalk_nbp_withdraw(atalk_nbp_entry_t **entry) {
    if (!entry || !*entry)
        return;
    nbp_unregister(*entry);
    *entry = NULL;
}

static bool nbp_pattern_is_all(const uint8_t *field, int len) {
    return (len == 1 && field[0] == '=');
}

static bool nbp_zone_query_is_wildcard(const nbp_tuple_t *tuple) {
    return (tuple->zone_len == 0) || (tuple->zone_len == 1 && tuple->zone[0] == '*');
}

// Iterative two-pointer glob matcher with backtracking.  NBP_APPROX_CHAR
// (`≈`) is a `*`-style wildcard matching any run of bytes.  The recursive
// formulation was O(2^n) for patterns with many wildcards (a crafted NBP
// lookup tuple could DoS the server).  This version is O(n*m) worst-case.
// Both sides are MacRoman; case folds by Inside AppleTalk Table D-2.
static bool nbp_glob_match_ci(const char *value, int value_len, const uint8_t *pattern, int pat_len) {
    int v = 0;
    int p = 0;
    int star_p = -1;
    int star_v = 0;
    while (v < value_len) {
        if (p < pat_len && pattern[p] == NBP_APPROX_CHAR) {
            // Collapse consecutive wildcards into a single backtrack point.
            while (p < pat_len && pattern[p] == NBP_APPROX_CHAR)
                p++;
            star_p = p;
            star_v = v;
            continue;
        }
        if (p < pat_len && macroman_fold((uint8_t)value[v]) == macroman_fold(pattern[p])) {
            v++;
            p++;
            continue;
        }
        if (star_p >= 0) {
            // Backtrack: let the wildcard consume one more byte and retry.
            p = star_p;
            star_v++;
            v = star_v;
            continue;
        }
        return false;
    }
    // Skip trailing wildcards on the pattern side.
    while (p < pat_len && pattern[p] == NBP_APPROX_CHAR)
        p++;
    return p == pat_len;
}

static bool nbp_field_matches(const char *value, uint8_t value_len, const uint8_t *pattern, int pattern_len) {
    if (pattern_len <= 0)
        return value_len == 0;
    if (nbp_pattern_is_all(pattern, pattern_len))
        return true;
    return nbp_glob_match_ci(value, value_len, pattern, pattern_len);
}

static bool nbp_zone_matches(const nbp_tuple_t *query, const atalk_nbp_entry_t *entry) {
    if (nbp_zone_query_is_wildcard(query))
        return true;
    if (entry->zone_len == 1 && entry->zone[0] == '*')
        return true; // default zone matches all queries
    return nbp_field_matches(entry->zone, entry->zone_len, query->zone, query->zone_len);
}

static void nbp_build_tuple_from_entry(const atalk_nbp_entry_t *entry, nbp_tuple_t *tuple) {
    memset(tuple, 0, sizeof(*tuple));
    tuple->net = entry->net;
    tuple->node = entry->node;
    tuple->socket = entry->socket;
    tuple->enumerator = entry->enumerator;
    tuple->object_len = entry->object_len;
    memcpy(tuple->object, entry->object, entry->object_len);
    tuple->type_len = entry->type_len;
    memcpy(tuple->type, entry->type, entry->type_len);
    tuple->zone_len = entry->zone_len;
    memcpy(tuple->zone, entry->zone, entry->zone_len);
}

static void nbp_send_reply_batch(atalk_conn_t *c, const ddp_header_t *request, uint8_t nbp_id,
                                 const nbp_tuple_t *tuples, int count) {
    if (count <= 0)
        return;
    ddp_header_t reply;
    nbp_header_t nbp_header;
    ddp_setup_reply(request, &reply);
    nbp_header.function = NBP_LKUP_REPLY;
    nbp_header.tuple_count = (count > 15) ? 15 : count;
    nbp_header.nbp_id = nbp_id;
    if (reply.port == ATALK_PORT_ETHER) {
        // An extended network needs the host's real network number in the
        // tuple: the entries carry 0, LocalTalk's "this network".
        nbp_tuple_t on_net[NBP_MAX_TUPLES_PER_PACKET];
        int n = count < NBP_MAX_TUPLES_PER_PACKET ? count : NBP_MAX_TUPLES_PER_PACKET;
        memcpy(on_net, tuples, sizeof(on_net[0]) * (size_t)n);
        for (int i = 0; i < n; i++)
            if (on_net[i].net == 0)
                on_net[i].net = c->ether.net;
        nbp_header.tuple_count = (uint8_t)n;
        nbp_send(c, &reply, &nbp_header, on_net);
        return;
    }
    nbp_send(c, &reply, &nbp_header, tuples);
}

static void nbp_handle_lookup_tuple(atalk_conn_t *c, const ddp_header_t *request, uint8_t nbp_id,
                                    const nbp_tuple_t *query) {
    if (!request || !query)
        return;
    nbp_tuple_t batch[NBP_MAX_TUPLES_PER_PACKET];
    int batch_len = 0;
    // A reply is limited by bytes, not only by tuples: the 2-byte header and
    // each tuple's 5 bytes plus three length-prefixed names must fit one
    // datagram, or nbp_send refuses the whole batch.  Eight long names do
    // not fit, so a batch is sent when the next tuple would not.
    int batch_bytes = 2;

    for (int i = 0; i < NBP_MAX_ENTRIES; i++) {
        const atalk_nbp_entry_t *entry = &g_net.nbp_entries[i];
        if (!entry->in_use)
            continue;
        if (!nbp_zone_matches(query, entry))
            continue;
        if (!nbp_field_matches(entry->type, entry->type_len, query->type, query->type_len))
            continue;
        if (!nbp_field_matches(entry->object, entry->object_len, query->object, query->object_len))
            continue;
        int tuple_bytes = 5 + 3 + entry->object_len + entry->type_len + entry->zone_len;
        if (batch_len > 0 && batch_bytes + tuple_bytes > DDP_MAX_DATA_SIZE) {
            nbp_send_reply_batch(c, request, nbp_id, batch, batch_len);
            batch_len = 0;
            batch_bytes = 2;
        }
        nbp_build_tuple_from_entry(entry, &batch[batch_len++]);
        batch_bytes += tuple_bytes;
        if (batch_len == NBP_MAX_TUPLES_PER_PACKET) {
            nbp_send_reply_batch(c, request, nbp_id, batch, batch_len);
            batch_len = 0;
            batch_bytes = 2;
        }
    }
    if (batch_len > 0)
        nbp_send_reply_batch(c, request, nbp_id, batch, batch_len);
}

static void nbp_dispatch(atalk_conn_t *c, const ddp_header_t *ddp_header, const nbp_header_t *header,
                         nbp_tuple_t *tuples, int tuple_count) {
    if (!header || !ddp_header)
        return;
    switch (header->function) {
    case NBP_BRRQ:
    case NBP_LKUP:
    case NBP_FWDREQ:
        for (int i = 0; i < tuple_count; i++)
            nbp_handle_lookup_tuple(c, ddp_header, header->nbp_id, &tuples[i]);
        break;
    case NBP_LKUP_REPLY:
        // Replies to a lookup we issued (the PPC browse is the only client).
        nbp_deliver_lookup_reply(c, header->nbp_id, tuples, tuple_count);
        break;
    default:
        atalk_drop(c, ATALK_DROP_UNHANDLED, "NBP function %d", (int)header->function);
        break;
    }
}

static void nbp_parse_and_dispatch(atalk_conn_t *c, const ddp_header_t *ddp, const uint8_t *buf, size_t len) {
    if (!ddp || !buf)
        return;
    if (len < 2) {
        atalk_drop(c, ATALK_DROP_MALFORMED, "NBP packet of %zu bytes", len);
        return;
    }
    nbp_header_t header;
    nbp_tuple_t tuples[16]; // the tuple count is a 4-bit field: at most 15
    int parsed = 0;

    const uint8_t *p = buf;
    int rem = (int)len;
    header.function = (p[0] >> 4) & 0x0F;
    header.tuple_count = p[0] & 0x0F;
    header.nbp_id = p[1];
    p += 2;
    rem -= 2;

    for (int i = 0; i < header.tuple_count && parsed < (int)GS_ARRAY_COUNT(tuples); i++) {
        if (rem < 8)
            break;
        tuples[parsed].net = RD_BE16(p);
        tuples[parsed].node = p[2];
        tuples[parsed].socket = p[3];
        tuples[parsed].enumerator = p[4];
        p += 5;
        rem -= 5;
        if (!nbp_parse_pstr32(&p, &rem, tuples[parsed].object, sizeof(tuples[parsed].object),
                              &tuples[parsed].object_len))
            break;
        if (!nbp_parse_pstr32(&p, &rem, tuples[parsed].type, sizeof(tuples[parsed].type), &tuples[parsed].type_len))
            break;
        if (!nbp_parse_pstr32(&p, &rem, tuples[parsed].zone, sizeof(tuples[parsed].zone), &tuples[parsed].zone_len))
            break;
        parsed++;
    }
    // A packet whose tuples run out before its count does is not a shorter
    // packet: drop it rather than act on the part that parsed.
    if (parsed != header.tuple_count) {
        atalk_drop(c, ATALK_DROP_MALFORMED, "NBP packet claims %d tuples, %d parse", (int)header.tuple_count, parsed);
        return;
    }

    nbp_dispatch(c, ddp, &header, tuples, parsed);
}

static void nbp_send(atalk_conn_t *c, const ddp_header_t *ddp_header, const nbp_header_t *nbp_header,
                     const nbp_tuple_t *nbp_tuple) {
    uint8_t buffer[DDP_MAX_DATA_SIZE];
    int size = 0;

#define NBP_ENSURE(nbytes)                                                                                             \
    do {                                                                                                               \
        if (size + (int)(nbytes) > DDP_MAX_DATA_SIZE) {                                                                \
            LOG(2, "NBP reply too large (%d) – refusing", size + (int)(nbytes));                                       \
            return;                                                                                                    \
        }                                                                                                              \
    } while (0)

    NBP_ENSURE(2);
    buffer[size++] = (uint8_t)(((nbp_header->function & 0x0F) << 4) | (nbp_header->tuple_count & 0x0F));
    buffer[size++] = nbp_header->nbp_id;

    for (int i = 0; i < nbp_header->tuple_count; i++) {
        NBP_ENSURE(5);
        buffer[size++] = (uint8_t)((nbp_tuple[i].net >> 8) & 0xFF);
        buffer[size++] = (uint8_t)(nbp_tuple[i].net & 0xFF);
        buffer[size++] = nbp_tuple[i].node;
        buffer[size++] = nbp_tuple[i].socket;
        buffer[size++] = nbp_tuple[i].enumerator;

        int o_len = nbp_tuple[i].object_len;
        NBP_ENSURE(1 + o_len);
        buffer[size++] = (uint8_t)o_len;
        if (o_len) {
            memcpy(&buffer[size], nbp_tuple[i].object, (size_t)o_len);
            size += o_len;
        }

        int t_len = nbp_tuple[i].type_len;
        NBP_ENSURE(1 + t_len);
        buffer[size++] = (uint8_t)t_len;
        if (t_len) {
            memcpy(&buffer[size], nbp_tuple[i].type, (size_t)t_len);
            size += t_len;
        }

        int z_len = nbp_tuple[i].zone_len;
        NBP_ENSURE(1 + z_len);
        buffer[size++] = (uint8_t)z_len;
        if (z_len) {
            memcpy(&buffer[size], nbp_tuple[i].zone, (size_t)z_len);
            size += z_len;
        }
    }

    const char *fn_name = nbp_function_name(nbp_header->function);
    if (fn_name) {
        LOG(5, "NBP -> Mac %s: tuples=%d nbpId=%u bytes=%d", fn_name, nbp_header->tuple_count,
            (unsigned)nbp_header->nbp_id, size);
    } else {
        LOG(5, "NBP -> Mac func=%d: tuples=%d nbpId=%u bytes=%d", nbp_header->function, nbp_header->tuple_count,
            (unsigned)nbp_header->nbp_id, size);
    }
    LOG_INDENT(4);
    if (ddp_send(c, ddp_header, buffer, size, NULL) == 0)
        log_nbp(c, ATALK_DIR_OUT, ATALK_HOST_NODE, ddp_header->llap.dst, buffer, (size_t)size);
    LOG_INDENT(-4);

#undef NBP_ENSURE
}

// === Outgoing lookups (object model: the PPC browse) ========================

// Hand every tuple of a matching reply to the waiting caller.  Replies to a
// broadcast trickle in one packet per responder, so the slot stays armed
// until the caller issues another lookup.
static void nbp_deliver_lookup_reply(atalk_conn_t *c, uint8_t nbp_id, const nbp_tuple_t *tuples, int count) {
    if (!c->nbp_lookup.active || c->nbp_lookup.nbp_id != nbp_id || !c->nbp_lookup.cb)
        return;
    for (int i = 0; i < count; i++) {
        atalk_nbp_info_t info;
        memset(&info, 0, sizeof(info));
        // MacRoman on the wire, UTF-8 to the caller.
        macroman_to_utf8(tuples[i].object, (size_t)tuples[i].object_len, info.object, sizeof(info.object));
        macroman_to_utf8(tuples[i].type, (size_t)tuples[i].type_len, info.type, sizeof(info.type));
        macroman_to_utf8(tuples[i].zone, (size_t)tuples[i].zone_len, info.zone, sizeof(info.zone));
        info.net = tuples[i].net;
        info.node = tuples[i].node;
        info.socket = tuples[i].socket;
        LOG(4, "NBP reply: '%s:%s@%s' at %u:%u", info.object, info.type, info.zone, info.node, info.socket);
        c->nbp_lookup.cb(c->nbp_lookup.ctx, &info);
    }
}

int atalk_nbp_lookup(atalk_conn_t *c, const char *object, const char *type, const char *zone, uint8_t reply_socket,
                     atalk_nbp_reply_fn cb, void *ctx) {
    if (!object || !type || !cb || reply_socket == 0)
        return -1;
    if (!atalk_conn_live(c))
        return -1;

    // The pattern goes out in MacRoman, as every NBP name does: a UTF-8 "≈"
    // becomes the wildcard byte $C5.
    char obj_mac[NBP_OBJECT_MAX + 1], type_mac[NBP_TYPE_MAX + 1], zone_mac[NBP_ZONE_MAX + 1];
    const char *zone_str = (zone && zone[0]) ? zone : "*";
    int obj_n = nbp_copy_field(obj_mac, sizeof(obj_mac), object, true);
    int type_n = nbp_copy_field(type_mac, sizeof(type_mac), type, true);
    int zone_n = nbp_copy_field(zone_mac, sizeof(zone_mac), zone_str, true);
    if (obj_n < 0 || type_n < 0 || zone_n < 0)
        return -1;
    size_t obj_len = (size_t)obj_n, type_len = (size_t)type_n, zone_len = (size_t)zone_n;

    // The tuple of a lookup names where the replies should go, then the
    // pattern being looked up.
    uint8_t buf[2 + 5 + 3 * 33];
    int n = 0;
    buf[n++] = (uint8_t)((NBP_LKUP << 4) | 1);
    c->nbp_next_lookup_id = (uint8_t)(c->nbp_next_lookup_id == 255 ? 1 : c->nbp_next_lookup_id + 1);
    buf[n++] = c->nbp_next_lookup_id;
    buf[n++] = 0; // net high
    buf[n++] = 0; // net low
    buf[n++] = ATALK_HOST_NODE;
    buf[n++] = reply_socket;
    buf[n++] = 0; // enumerator
    buf[n++] = (uint8_t)obj_len;
    memcpy(&buf[n], obj_mac, obj_len);
    n += (int)obj_len;
    buf[n++] = (uint8_t)type_len;
    memcpy(&buf[n], type_mac, type_len);
    n += (int)type_len;
    buf[n++] = (uint8_t)zone_len;
    memcpy(&buf[n], zone_mac, zone_len);
    n += (int)zone_len;

    c->nbp_lookup.active = true;
    c->nbp_lookup.nbp_id = c->nbp_next_lookup_id;
    c->nbp_lookup.cb = cb;
    c->nbp_lookup.ctx = ctx;

    // NBP runs on socket 2 of every node; the lookup goes to the broadcast
    // node so every machine on the segment answers.
    atalk_socket_addr_t dest = {.net = 0, .node = 0xFF, .socket = 2};
    LOG(4, "NBP lookup '%s:%s@%s' (id=%u, replies to socket %u)", object, type, zone_str,
        (unsigned)c->nbp_next_lookup_id, (unsigned)reply_socket);
    int rc = atalk_ddp_send_to(c, &dest, reply_socket, DDP_NBP, buf, n);
    if (rc == 0)
        log_nbp(c, ATALK_DIR_OUT, ATALK_HOST_NODE, dest.node, buf, (size_t)n);
    return rc;
}

void atalk_nbp_lookup_cancel(atalk_conn_t *c) {
    if (c)
        memset(&c->nbp_lookup, 0, sizeof(c->nbp_lookup));
}

static void nbp_in(atalk_conn_t *c, ddp_header_t *ddp, const uint8_t *buf, size_t len) {
    c->stats.nbp_packets++;
    uint8_t header_byte = (len >= 1) ? buf[0] : 0;
    uint8_t nbp_id = (len >= 2) ? buf[1] : 0;
    int function = (header_byte >> 4) & 0x0F;
    int tuple_count = header_byte & 0x0F;
    const char *fn_name = nbp_function_name(function);
    if (fn_name) {
        LOG(4, "NBP <- Mac %s: tuples=%d nbpId=%u len=%zu", fn_name, tuple_count, (unsigned)nbp_id, len);
    } else {
        LOG(4, "NBP <- Mac func=%d: tuples=%d nbpId=%u len=%zu", function, tuple_count, (unsigned)nbp_id, len);
    }
    log_nbp(c, ATALK_DIR_IN, ddp->llap.src, ddp->llap.dst, buf, len);
    LOG_INDENT(4);
    nbp_parse_and_dispatch(c, ddp, buf, len);
    LOG_INDENT(-4);
}

// =============================== ATP (AppleTalk Transaction Protocol) ===============================

// Utility helpers -----------------------------------------------------------
static void atp_retry_timeout_cb(void *source, uint64_t data);
static void atp_release_timeout_cb(void *source, uint64_t data);
static int parse_atp(const uint8_t *buf, int len, atp_packet_t *atp);

static uint64_t atp_ms_to_ns(uint32_t ms) {
    if (ms == 0)
        return (uint64_t)ATP_DEFAULT_RETRY_MS * 1000000ULL;
    return (uint64_t)ms * 1000000ULL;
}

static uint64_t atp_seconds_to_ns(uint32_t seconds) {
    return (uint64_t)seconds * 1000000000ULL;
}

static uint32_t atp_trel_hint_seconds(uint8_t hint) {
    switch (hint & 0x07) {
    case 0:
        return 30;
    case 1:
        return 60;
    case 2:
        return 120;
    case 3:
        return 240;
    case 4:
        return 480;
    default:
        return 30;
    }
}

// A timer event's data: the slot's generation in the high 32 bits, its index
// (an outgoing request, or an XO cache entry) in the low 16.  The index is a
// uint16_t, so the tables it indexes must stay under 65,536 slots.
static_assert(ATP_MAX_OUTGOING <= 0xFFFF && ATP_MAX_XO_CACHE <= 0xFFFF, "ATP slot index must fit 16 bits");

static uint64_t atp_encode_event_data(uint16_t index, uint32_t generation) {
    return ((uint64_t)generation << 32) | (uint64_t)index;
}

static bool atp_decode_event_data(uint64_t data, uint16_t *index, uint32_t *generation) {
    if (!index || !generation)
        return false;
    *index = (uint16_t)(data & 0xFFFFu);
    *generation = (uint32_t)(data >> 32);
    return true;
}

// Registered as the connection is built (atalk_conn_register_timers), never
// lazily at first arm: an event type is registered in construct.  The timers
// are host-side and never saved.
static void atp_timers_init(atalk_conn_t *c) {
    atalk_timer_init(c, &c->atp_retry_timer, "atp.retry_timeout", &atp_retry_timeout_cb);
    atalk_timer_init(c, &c->atp_release_timer, "atp.xo_release", &atp_release_timeout_cb);
    atalk_timer_init(c, &c->atp_log_timer, "atp.log_end", &atp_log_end_cb);
}

// Handler registry ---------------------------------------------------------
static atp_handler_slot_t *atp_find_handler_slot(atalk_network_t *net, uint8_t socket) {
    for (int i = 0; i < ATP_MAX_HANDLERS; i++) {
        if (net->atp_handlers[i].in_use && net->atp_handlers[i].socket == socket)
            return &net->atp_handlers[i];
    }
    return NULL;
}

int atp_register_socket_handler(atalk_network_t *net, uint8_t socket, const atp_socket_handler_t *handler, void *ctx) {
    if (!net || !handler || !handler->handle_request)
        return -1;
    atp_handler_slot_t *existing = atp_find_handler_slot(net, socket);
    if (existing) {
        existing->handler = *handler;
        existing->ctx = ctx;
        return 0;
    }
    for (int i = 0; i < ATP_MAX_HANDLERS; i++) {
        if (!net->atp_handlers[i].in_use) {
            net->atp_handlers[i].in_use = true;
            net->atp_handlers[i].socket = socket;
            net->atp_handlers[i].handler = *handler;
            net->atp_handlers[i].ctx = ctx;
            return 0;
        }
    }
    LOG_ATP(1, "ATP: handler table full, cannot register socket %u", (unsigned)socket);
    return -1;
}

bool atp_socket_handler_in_use(const atalk_network_t *net, uint8_t socket) {
    return net && atp_find_handler_slot((atalk_network_t *)net, socket) != NULL;
}

void atp_unregister_socket_handler(atalk_network_t *net, uint8_t socket) {
    atp_handler_slot_t *slot = net ? atp_find_handler_slot(net, socket) : NULL;
    if (slot)
        slot->in_use = false;
}

// Request ID generator -----------------------------------------------------
// A TID is taken while another outstanding request from the same socket
// holds it (the request being numbered is already in the table).
typedef struct {
    const atalk_conn_t *conn;
    uint8_t socket;
    const atp_request_handle_t *self;
} atp_tid_scope_t;

static bool atp_tid_in_use(uint32_t tid, const void *ctx) {
    const atp_tid_scope_t *scope = ctx;
    for (int i = 0; i < ATP_MAX_OUTGOING; i++) {
        const atp_request_handle_t *r = &scope->conn->atp_requests[i];
        if (r != scope->self && r->in_use && r->src_socket == scope->socket && r->tid == tid)
            return true;
    }
    return false;
}

static atp_request_handle_t *atp_alloc_request_slot(atalk_conn_t *c) {
    for (int i = 0; i < ATP_MAX_OUTGOING; i++) {
        if (!c->atp_requests[i].in_use) {
            memset(&c->atp_requests[i], 0, sizeof(c->atp_requests[i]));
            c->atp_requests[i].in_use = true;
            return &c->atp_requests[i];
        }
    }
    return NULL;
}

static void atp_request_complete(atalk_conn_t *c, atp_request_handle_t *req, atp_request_result_t result) {
    if (!req || !req->in_use)
        return;
    // Cancel any pending retry timer
    uint16_t index = (uint16_t)(req - c->atp_requests);
    atalk_timer_cancel(&c->atp_retry_timer, atp_encode_event_data(index, req->timer_generation));
    req->timer_generation++;
    // The callback gets a copy, not the slot: once in_use clears, a submit
    // from inside the callback may take this very slot.  The handle it is
    // passed is only good for comparing against one it stored.
    // A transaction that got no response ends here (a one-way request's span
    // ended with its frame)
    if (result != ATP_REQUEST_RESULT_OK && req->span && !req->one_way && log_event_on(&atp_ev_tclose)) {
        uint8_t hdr[8] = {req->base_ctl, req->pending_bitmap, (uint8_t)(req->tid >> 8), (uint8_t)req->tid};
        atp_log_end_after(c, ATALK_DIR_OUT, ATALK_HOST_NODE, req->dest.node, hdr, 0, req->span, req->parent, false,
                          (result == ATP_REQUEST_RESULT_TIMEOUT ? ATP_CLOSE_TIMEOUT : ATP_CLOSE_ABORTED) + 1, 0.0);
    }
    atp_request_callbacks_t callbacks = req->callbacks;
    void *cb_ctx = req->cb_ctx;
    req->in_use = false;
    if (callbacks.on_complete)
        callbacks.on_complete(req, result, cb_ctx);
}

static void atp_send_trel(atalk_conn_t *c, const atp_request_handle_t *req) {
    if (!req || !req->xo)
        return;
    uint8_t buffer[8];
    // TRel packets should have the lower 3 bits set to zero (Inside AppleTalk, p. 9-13)
    atp_encode_header(buffer, ATP_CONTROL_TREL, 0, req->tid, NULL);
    ddp_header_t ddp;
    ddp_header_to(c, &ddp, &req->dest, req->src_socket, DDP_ATP, (int)sizeof(buffer));
    tx_log_t tx = {.atp = atp_log_on(), .span = req->span, .parent = req->parent};
    uint32_t prev = atalk_log_set_parent(c, req->span);
    ddp_send(c, &ddp, buffer, sizeof(buffer), &tx);
    atalk_log_set_parent(c, prev);
    LOG_ATP(4, "ATP: sent TRel tid=0x%04X srcSock=%u dstSock=%u", req->tid, (unsigned)req->src_socket,
            (unsigned)req->dest.socket);
}

static void atp_send_request_packets(atalk_conn_t *c, atp_request_handle_t *req, uint8_t bitmap, bool retry) {
    uint8_t atp_buf[DDP_MAX_DATA_SIZE];
    int total = atp_encode_header(atp_buf, req->base_ctl, bitmap, req->tid, req->user);
    if (req->payload_len > 0)
        memcpy(&atp_buf[total], req->payload, (size_t)req->payload_len);
    total += req->payload_len;

    ddp_header_t ddp;
    ddp_header_to(c, &ddp, &req->dest, req->src_socket, DDP_ATP, total);
    // The transaction's span exists before its first packet, so the frames
    // and datagram that carry it name it as their parent
    if (!req->span && log_event_on(&atp_ev_treq))
        req->span = log_span_new();
    // Its treq is logged when its first frame goes on the wire (tx_log_t)
    tx_log_t tx = {
        .atp = atp_log_on(), .retry = retry, .one_way = req->one_way, .span = req->span, .parent = req->parent};
    uint32_t prev = atalk_log_set_parent(c, req->span);
    ddp_send(c, &ddp, atp_buf, total, &tx);
    atalk_log_set_parent(c, prev);
    LOG_ATP(4, "ATP: sent TReq tid=0x%04X srcSock=%u dstSock=%u bitmap=0x%02X", req->tid, (unsigned)req->src_socket,
            (unsigned)req->dest.socket, (unsigned)bitmap);
}

// Cancel-then-arm is not atomic: it relies on the scheduler running every
// event and every AppleTalk entry point on the one worker thread, so no
// retry can fire between the cancel and the generation bump.  Revisit (with
// the other unsynchronized stack state) if the scheduler ever goes threaded.
static void atp_arm_retry_timer(atalk_conn_t *c, atp_request_handle_t *req) {
    uint16_t index = (uint16_t)(req - c->atp_requests);
    // Cancel any existing retry event before scheduling a new one
    atalk_timer_cancel(&c->atp_retry_timer, atp_encode_event_data(index, req->timer_generation));
    req->timer_generation++;
    LOG_ATP(5, "ATP: arm retry timer tid=0x%04X timeout_ns=%" PRIu64, req->tid, req->retry_timeout_ns);
    atalk_timer_arm(&c->atp_retry_timer, atp_encode_event_data(index, req->timer_generation), req->retry_timeout_ns);
}

static void atp_retry_request(atalk_conn_t *c, atp_request_handle_t *req, bool consume_retry) {
    if (!req || req->pending_bitmap == 0)
        return;
    if (!req->infinite_retries && consume_retry) {
        if (req->retries_remaining == 0) {
            LOG_ATP(2, "ATP: retries exhausted for tid=0x%04X", req->tid);
            atp_send_trel(c, req);
            atp_request_complete(c, req, ATP_REQUEST_RESULT_TIMEOUT);
            return;
        }
        req->retries_remaining--;
    }
    c->stats.atp_retries++;
    atp_send_request_packets(c, req, req->pending_bitmap, true);
    atp_arm_retry_timer(c, req);
}

static void atp_retry_timeout_cb(void *source, uint64_t data) {
    atalk_conn_t *c = CONN_OF(source, atp_retry_timer);
    uint16_t index;
    uint32_t generation;
    if (!atp_decode_event_data(data, &index, &generation))
        return;
    if (index >= ATP_MAX_OUTGOING)
        return;
    atp_request_handle_t *req = &c->atp_requests[index];
    if (!req->in_use || req->timer_generation != generation)
        return;
    LOG_ATP(3, "ATP: retry timeout tid=0x%04X bitmap=0x%02X", req->tid, (unsigned)req->pending_bitmap);
    atp_retry_request(c, req, true);
}

atp_request_handle_t *atp_request_submit(atalk_conn_t *c, const atp_request_params_t *params,
                                         const atp_request_callbacks_t *callbacks, void *ctx) {
    if (!c || c != g_net.plugged || !params || params->bitmap == 0)
        return NULL; // nobody is on the cable to ask
    if (params->payload_len < 0 || params->payload_len > ATP_MAX_ATP_PAYLOAD)
        return NULL;
    atp_request_handle_t *req = atp_alloc_request_slot(c);
    if (!req)
        return NULL;

    req->conn = c;
    req->src_socket = params->src_socket;
    req->dest = params->dest;
    req->initial_bitmap = params->bitmap;
    req->pending_bitmap = params->bitmap;
    req->payload_len = params->payload_len;
    if (req->payload_len > 0 && params->payload)
        memcpy(req->payload, params->payload, (size_t)req->payload_len);
    memcpy(req->user, params->user, sizeof(req->user));
    req->retry_timeout_ns = atp_ms_to_ns(params->retry_timeout_ms);
    req->retries_remaining = (params->retry_limit > 0) ? params->retry_limit : 0;
    req->infinite_retries = (params->retry_limit < 0);
    req->callbacks = callbacks ? *callbacks : (atp_request_callbacks_t){0};
    req->cb_ctx = ctx;
    req->xo = (params->mode == ATP_TRANSACTION_XO);
    req->one_way = params->one_way;
    req->trel_hint = params->trel_timer_hint & 0x07;
    req->base_ctl = ATP_CONTROL_TREQ;
    if (req->xo) {
        req->base_ctl |= ATP_CONTROL_XO;
        req->base_ctl |= req->trel_hint;
    }
    atp_tid_scope_t scope = {.conn = c, .socket = req->src_socket, .self = req};
    uint32_t tid = 0;
    if (!atalk_id_alloc(&c->next_tid, 0, 0xFFFF, atp_tid_in_use, &scope, &tid)) {
        req->in_use = false; // cannot happen: at most ATP_MAX_OUTGOING of 65,536 are held
        return NULL;
    }
    req->tid = (uint16_t)tid;

    c->stats.atp_requests++;
    req->span = 0;
    req->parent = c->log.parent;
    atp_send_request_packets(c, req, req->pending_bitmap, false);
    atp_arm_retry_timer(c, req);
    return req;
}

void atp_request_cancel(atp_request_handle_t *handle) {
    // A live request belongs to the connection it was submitted on (an
    // unplugged connection has dropped its requests: not in use)
    if (!handle || !handle->in_use || !handle->conn)
        return;
    atalk_conn_t *c = handle->conn;
    LOG_ATP(3, "ATP: cancel request tid=0x%04X", handle->tid);
    atp_request_complete(c, handle, ATP_REQUEST_RESULT_ABORTED);
}

// XO cache helpers ---------------------------------------------------------
static int atp_xo_find(atalk_conn_t *c, uint16_t tid, uint8_t requester_node, uint8_t requester_socket,
                       uint8_t responder_socket) {
    for (int i = 0; i < ATP_MAX_XO_CACHE; i++) {
        if (!c->xo_entries[i].in_use)
            continue;
        if (c->xo_entries[i].tid == tid && c->xo_entries[i].requester_node == requester_node &&
            c->xo_entries[i].requester_socket == requester_socket &&
            c->xo_entries[i].responder_socket == responder_socket) {
            return i;
        }
    }
    return -1;
}

// Forward declaration for atp_xo_alloc
static void atp_xo_schedule_release(atalk_conn_t *c, atp_xo_entry_t *entry);

static int atp_xo_alloc(atalk_conn_t *c, const ddp_header_t *ddp, const atp_packet_t *atp) {
    for (int i = 0; i < ATP_MAX_XO_CACHE; i++) {
        if (!c->xo_entries[i].in_use) {
            memset(&c->xo_entries[i], 0, sizeof(c->xo_entries[i]));
            c->xo_entries[i].in_use = true;
            c->xo_entries[i].tid = atp->tid;
            c->xo_entries[i].requester_node = ddp->llap.src;
            c->xo_entries[i].requester_socket = ddp->src_socket;
            c->xo_entries[i].responder_socket = ddp->dst_socket;
            c->xo_entries[i].trel_hint = (uint8_t)(atp->ctl & 0x07);
            c->xo_entries[i].span = atp->span;
            c->xo_entries[i].parent = atp->parent;
            // Start release timer immediately (Inside AppleTalk p. 9-17)
            atp_xo_schedule_release(c, &c->xo_entries[i]);
            LOG_ATP(10, "ATP: XO alloc slot=%d tid=0x%04X node=%u sock=%u->%u trel=%u", i, atp->tid, ddp->llap.src,
                    ddp->src_socket, ddp->dst_socket, atp->ctl & 0x07);
            return i;
        }
    }
    LOG_ATP(2, "ATP: XO cache full (tid=0x%04X node=%u sock=%u)", atp->tid, ddp->llap.src, ddp->src_socket);
    return -1;
}

static void atp_xo_free(atalk_conn_t *c, atp_xo_entry_t *entry) {
    if (!entry)
        return;
    uint16_t index = (uint16_t)(entry - c->xo_entries);
    LOG_ATP(10, "ATP: XO free slot=%u tid=0x%04X", index, entry->tid);
    // Cancel pending release timer event
    atalk_timer_cancel(&c->atp_release_timer, atp_encode_event_data(index, entry->release_generation));
    entry->in_use = false;
    entry->release_generation++;
    atalk_log_settle(c, entry->span); // released: what waited for it (a TRel's own end aside) goes
}

// Drop every outgoing request and every XO cache entry, and their timers.
// When the stack is only being detached from the link its clients are still
// up, so each outstanding request completes as ABORTED and they clean up.
// When the connection is unplugged they are already gone: requests are
// dropped without a callback.  The socket handlers are the network's and stay.
static void atp_reset(atalk_conn_t *c, bool teardown) {
    for (int i = 0; i < ATP_MAX_OUTGOING; i++) {
        atp_request_handle_t *req = &c->atp_requests[i];
        if (!req->in_use)
            continue;
        if (!teardown) {
            atp_request_complete(c, req, ATP_REQUEST_RESULT_ABORTED);
        } else {
            atalk_timer_cancel(&c->atp_retry_timer, atp_encode_event_data((uint16_t)i, req->timer_generation));
            req->timer_generation++;
            req->in_use = false;
        }
    }
    for (int i = 0; i < ATP_MAX_XO_CACHE; i++)
        if (c->xo_entries[i].in_use)
            atp_xo_free(c, &c->xo_entries[i]);
    atp_log_ends_flush(c);
}

static void atp_xo_store_packet(atp_xo_entry_t *entry, uint8_t seq, const uint8_t *bytes, int len) {
    if (!entry || seq >= ATP_MAX_RESPONSE_FRAGMENTS || len <= 0 || len > DDP_MAX_DATA_SIZE)
        return;
    atp_resp_packet_cache_t *slot = &entry->packets[seq];
    slot->valid = true;
    slot->seq = seq;
    slot->len = len;
    memcpy(slot->bytes, bytes, (size_t)len);
}

static void atp_xo_schedule_release(atalk_conn_t *c, atp_xo_entry_t *entry) {
    if (!entry)
        return;
    uint16_t index = (uint16_t)(entry - c->xo_entries);
    // Cancel any existing release event for this entry before scheduling a new one
    atalk_timer_cancel(&c->atp_release_timer, atp_encode_event_data(index, entry->release_generation));
    entry->release_generation++;
    uint32_t seconds = atp_trel_hint_seconds(entry->trel_hint);
    atalk_timer_arm(&c->atp_release_timer, atp_encode_event_data(index, entry->release_generation),
                    atp_seconds_to_ns(seconds));
}

static void atp_release_timeout_cb(void *source, uint64_t data) {
    atalk_conn_t *c = CONN_OF(source, atp_release_timer);
    uint16_t index;
    uint32_t generation;
    if (!atp_decode_event_data(data, &index, &generation))
        return;
    if (index >= ATP_MAX_XO_CACHE)
        return;
    atp_xo_entry_t *entry = &c->xo_entries[index];
    if (!entry->in_use || entry->release_generation != generation)
        return;
    LOG_ATP(3, "ATP: XO release timeout tid=0x%04X", entry->tid);
    atp_xo_free(c, entry);
}

// Retransmit cached XO response packets matching the bitmap
static void atp_xo_send_cached(atalk_conn_t *c, atp_xo_entry_t *entry, const ddp_header_t *ddp, uint8_t bitmap) {
    if (!entry || !entry->response_ready)
        return;
    LOG_ATP(6, "ATP: XO retransmit cached tid=0x%04X bitmap=0x%02X", entry->tid, bitmap);
    ddp_header_t reply;
    ddp_setup_reply(ddp, &reply);
    reply.type = DDP_ATP;
    uint32_t prev = atalk_log_set_parent(c, entry->span);
    if (bitmap == 0x00) {
        // bitmap=0x00: peer received all packets, resend the last (EOM) packet
        for (int i = ATP_MAX_RESPONSE_FRAGMENTS - 1; i >= 0; i--) {
            if (entry->packets[i].valid) {
                tx_log_t tx = {.atp = atp_log_on(), .retry = true, .span = entry->span};
                ddp_send(c, &reply, entry->packets[i].bytes, entry->packets[i].len, &tx);
                break;
            }
        }
    } else {
        // Normal: resend only the packets requested by the bitmap
        for (int i = 0; i < ATP_MAX_RESPONSE_FRAGMENTS; i++) {
            atp_resp_packet_cache_t *slot = &entry->packets[i];
            if (!slot->valid)
                continue;
            if (!(bitmap & (1u << slot->seq)))
                continue;
            tx_log_t tx = {.atp = atp_log_on(), .retry = true, .span = entry->span};
            ddp_send(c, &reply, slot->bytes, slot->len, &tx);
        }
    }
    atalk_log_set_parent(c, prev);
    atp_xo_schedule_release(c, entry);
}

// Outgoing response helpers -------------------------------------------------
int atp_responder_send_packets(const ddp_header_t *request_ddp, const atp_packet_t *request_atp,
                               const atp_response_packet_desc_t *packets, size_t packet_count) {
    // The connection the request came in on, while it is still on the cable
    // (a request held past an unplug answers nobody)
    atalk_conn_t *c = request_ddp && request_ddp->conn == g_net.plugged ? request_ddp->conn : NULL;
    if (!c || !request_ddp || !request_atp || !packets || packet_count == 0)
        return -1;
    if (packet_count > ATP_MAX_RESPONSE_FRAGMENTS)
        return -1;
    // All or nothing: check every packet before the first goes out, so a bad
    // one late in the burst cannot leave the guest half a response (and an
    // XO entry that never becomes ready).
    for (size_t i = 0; i < packet_count; i++) {
        if (packets[i].payload_len < 0 || packets[i].payload_len > (DDP_MAX_DATA_SIZE - 8))
            return -1;
    }

    ddp_header_t reply;
    ddp_setup_reply(request_ddp, &reply);
    reply.type = DDP_ATP;
    bool xo = (request_atp->ctl & ATP_CONTROL_XO) != 0;
    int xo_index = -1;
    if (xo) {
        xo_index =
            atp_xo_find(c, request_atp->tid, request_ddp->llap.src, request_ddp->src_socket, request_ddp->dst_socket);
        if (xo_index < 0)
            xo_index = atp_xo_alloc(c, request_ddp, request_atp);
    }

    for (size_t i = 0; i < packet_count; i++) {
        const atp_response_packet_desc_t *desc = &packets[i];
        uint8_t buffer[DDP_MAX_DATA_SIZE];
        // XO bit is only meaningful on TReq; do not set it on TResp
        uint8_t ctl = ATP_CONTROL_TRESP;
        if (desc->sts)
            ctl |= ATP_CONTROL_STS;
        bool is_last = (i == packet_count - 1);
        if (desc->eom || is_last)
            ctl |= ATP_CONTROL_EOM;
        int total =
            atp_encode_header(buffer, ctl, (uint8_t)i, request_atp->tid, desc->user ? desc->user : request_atp->user);
        if (desc->payload_len > 0 && desc->payload)
            memcpy(&buffer[total], desc->payload, (size_t)desc->payload_len);
        total += desc->payload_len;
        // Its tresp ends the transaction once its frame is through (tx_log_t)
        tx_log_t tx = {.atp = atp_log_on(), .span = request_atp->span};
        uint32_t prev = atalk_log_set_parent(c, request_atp->span);
        ddp_send(c, &reply, buffer, total, &tx);
        atalk_log_set_parent(c, prev);
        if (xo_index >= 0)
            atp_xo_store_packet(&c->xo_entries[xo_index], (uint8_t)i, buffer, total);
    }
    if (xo_index >= 0) {
        c->xo_entries[xo_index].response_ready = true;
        atp_xo_schedule_release(c, &c->xo_entries[xo_index]);
    }
    return (int)packet_count;
}

int atp_responder_send_simple(const ddp_header_t *request_ddp, const atp_packet_t *request_atp, const uint8_t user[4],
                              const uint8_t *payload, int payload_len, bool sts) {
    if (!request_atp)
        return -1;
    uint8_t fallback_user[4];
    if (!user)
        memcpy(fallback_user, request_atp->user, sizeof(fallback_user));
    atp_response_packet_desc_t desc = {
        .payload = payload, .payload_len = payload_len, .user = user ? user : fallback_user, .sts = sts, .eom = true};
    return atp_responder_send_packets(request_ddp, request_atp, &desc, 1);
}

static int parse_atp(const uint8_t *buf, int len, atp_packet_t *atp) {
    if (!buf || len < 8 || !atp)
        return -1;
    atp->ctl = buf[0];
    atp->bitmap = buf[1];
    atp->tid = RD_BE16(buf + 2);
    memcpy(atp->user, &buf[4], 4);
    atp->data = &buf[8];
    atp->data_len = len - 8;
    atp->span = 0;
    atp->parent = 0;
    return 0;
}

// Incoming response handling -----------------------------------------------
static atp_request_handle_t *atp_match_request(atalk_conn_t *c, const ddp_header_t *ddp, const atp_packet_t *atp) {
    for (int i = 0; i < ATP_MAX_OUTGOING; i++) {
        atp_request_handle_t *req = &c->atp_requests[i];
        if (!req->in_use)
            continue;
        if (req->tid != atp->tid)
            continue;
        if (req->src_socket != ddp->dst_socket)
            continue;
        if (req->dest.socket != ddp->src_socket || req->dest.node != ddp->llap.src || req->dest.net != ddp->src_net)
            continue;
        return req;
    }
    return NULL;
}

// The lowest requested sequence number at or after `seq` (8 when none)
static uint8_t atp_requested_from(const atp_request_handle_t *req, uint8_t seq) {
    while (seq < ATP_MAX_RESPONSE_FRAGMENTS && !(req->initial_bitmap & (1u << seq)))
        seq++;
    return seq;
}

static void atp_hand_up(atp_request_handle_t *req, uint8_t seq, bool eom, bool sts, const uint8_t user[4],
                        const uint8_t *data, int len) {
    if (!req->callbacks.on_response)
        return;
    atp_response_fragment_t fragment = {.seq = seq,
                                        .duplicate = false,
                                        .eom = eom,
                                        .sts = sts,
                                        .bitmap_remaining = req->pending_bitmap,
                                        .data = data,
                                        .data_len = len};
    memcpy(fragment.user, user, sizeof(fragment.user));
    req->callbacks.on_response(&fragment, req->cb_ctx);
}

// Hand a new response packet to the layer above in sequence order.  ATP
// retransmits by bitmap, so a lost packet arrives after its successors
// (Inside AppleTalk ch. 9); the layers above append what they are given, so
// a packet ahead of a missing one is held until the gap is filled.
static void atp_deliver_response(atalk_conn_t *c, atp_request_handle_t *req, uint8_t seq, const atp_packet_t *atp) {
    size_t index = (size_t)(req - c->atp_requests);
    bool eom = (atp->ctl & ATP_CONTROL_EOM) != 0;
    bool sts = (atp->ctl & ATP_CONTROL_STS) != 0;
    req->next_seq = atp_requested_from(req, req->next_seq);
    if (seq != req->next_seq) {
        atp_held_packet_t *h = &c->atp_held[index][seq];
        int len = atp->data_len < 0 ? 0 : atp->data_len;
        if (len > ATP_MAX_ATP_PAYLOAD)
            len = ATP_MAX_ATP_PAYLOAD;
        h->eom = eom;
        h->sts = sts;
        memcpy(h->user, atp->user, sizeof(h->user));
        h->len = len;
        if (len > 0)
            memcpy(h->data, atp->data, (size_t)len);
        req->held_mask |= (uint8_t)(1u << seq);
        return;
    }
    atp_hand_up(req, seq, eom, sts, atp->user, atp->data, atp->data_len);
    req->next_seq = atp_requested_from(req, (uint8_t)(seq + 1));
    while (req->in_use && req->next_seq < ATP_MAX_RESPONSE_FRAGMENTS && (req->held_mask & (1u << req->next_seq))) {
        uint8_t s = req->next_seq;
        req->held_mask &= (uint8_t) ~(1u << s);
        const atp_held_packet_t *h = &c->atp_held[index][s];
        atp_hand_up(req, s, h->eom, h->sts, h->user, h->data, h->len);
        req->next_seq = atp_requested_from(req, (uint8_t)(s + 1));
    }
}

static void atp_handle_response(atalk_conn_t *c, const ddp_header_t *ddp, const atp_packet_t *atp) {
    atp_request_handle_t *req = atp_match_request(c, ddp, atp);
    if (!req) {
        atalk_drop(c, ATALK_DROP_UNHANDLED, "ATP response tid %04X matches no request", (unsigned)atp->tid);
        return;
    }
    uint8_t seq = atp->bitmap & 0x07;
    uint8_t mask = (uint8_t)(1u << seq);
    bool duplicate = ((req->pending_bitmap & mask) == 0);
    if (!duplicate) {
        req->pending_bitmap &= (uint8_t)~mask;
        if (atp->ctl & ATP_CONTROL_EOM) {
            uint8_t higher = (uint8_t)(mask - 1u);
            req->pending_bitmap &= higher;
        }
        atp_deliver_response(c, req, seq, atp);
        if (!req->in_use)
            return; // the layer above ended the request from its callback
    }
    // STS asks for the outstanding packets again at once (Inside AppleTalk
    // ch. 9); the completion test below still applies, so an STS on the
    // last missing packet completes the request (atp_retry_request does
    // nothing when nothing is pending).
    if (atp->ctl & ATP_CONTROL_STS)
        atp_retry_request(c, req, false);
    if (req->pending_bitmap == 0) {
        atp_send_trel(c, req);
        atp_request_complete(c, req, ATP_REQUEST_RESULT_OK);
    } else if (!duplicate) {
        // Re-arm the retry timer on each valid response so it doesn't fire
        // while the Mac is still actively sending response packets.
        atp_arm_retry_timer(c, req);
    }
}

static void atp_handle_trel(atalk_conn_t *c, const ddp_header_t *ddp, const atp_packet_t *atp) {
    int idx = atp_xo_find(c, atp->tid, ddp->llap.src, ddp->src_socket, ddp->dst_socket);
    LOG_ATP(10, "ATP: TRel tid=0x%04X node=%u sock=%u xo_slot=%d", atp->tid, ddp->llap.src, ddp->src_socket, idx);
    if (idx >= 0)
        atp_xo_free(c, &c->xo_entries[idx]);
}

// Request dispatch ---------------------------------------------------------
static void atp_dispatch_registered_request(atalk_conn_t *c, const ddp_header_t *ddp, atp_packet_t *atp) {
    atp_handler_slot_t *slot = atp_find_handler_slot(&g_net, ddp->dst_socket);
    if (!slot) {
        atalk_drop(c, ATALK_DROP_UNHANDLED, "ATP request for socket %u", (unsigned)ddp->dst_socket);
        return;
    }
    bool xo = (atp->ctl & ATP_CONTROL_XO) != 0;
    if (xo) {
        int existing = atp_xo_find(c, atp->tid, ddp->llap.src, ddp->src_socket, ddp->dst_socket);
        if (existing >= 0) {
            atp_xo_send_cached(c, &c->xo_entries[existing], ddp, atp->bitmap);
            return;
        }
        if (atp_xo_alloc(c, ddp, atp) < 0)
            LOG_ATP(2, "ATP: XO cache full, duplicate protection degraded");
    }
    slot->handler.handle_request(ddp, atp, slot->ctx);
}

void atp_xo_forget(const ddp_header_t *request_ddp, const atp_packet_t *request_atp) {
    // The connection the request came in on, while it is still on the cable
    // (a request held past an unplug answers nobody)
    atalk_conn_t *c = request_ddp && request_ddp->conn == g_net.plugged ? request_ddp->conn : NULL;
    if (!c || !request_ddp || !request_atp || !(request_atp->ctl & ATP_CONTROL_XO))
        return;
    int idx = atp_xo_find(c, request_atp->tid, request_ddp->llap.src, request_ddp->src_socket, request_ddp->dst_socket);
    if (idx < 0 || c->xo_entries[idx].response_ready)
        return;
    LOG_ATP(6, "ATP: XO forget tid=0x%04X (declined by its handler)", request_atp->tid);
    atp_xo_free(c, &c->xo_entries[idx]);
}

// The span of the transaction an inbound ATP packet belongs to: an
// exactly-once request's entry (a retransmitted request repeats its span
// and its parent, sets *retry), or our request a response answers; 0 when
// none is known.  *parent: the span the transaction runs inside
static uint32_t atp_in_span(atalk_conn_t *c, const ddp_header_t *ddp, const atp_packet_t *atp, bool *retry,
                            uint32_t *parent) {
    uint8_t ctl_type = (uint8_t)(atp->ctl & 0xC0);
    *retry = false;
    *parent = 0;
    if (ctl_type == ATP_CONTROL_TRESP) {
        atp_request_handle_t *req = atp_match_request(c, ddp, atp);
        *parent = req ? req->parent : 0;
        return req ? req->span : 0;
    }
    int idx = atp_xo_find(c, atp->tid, ddp->llap.src, ddp->src_socket, ddp->dst_socket);
    if (idx < 0)
        return 0;
    *retry = ctl_type == ATP_CONTROL_TREQ;
    *parent = c->xo_entries[idx].parent;
    return c->xo_entries[idx].span;
}

// The parent of an inbound frame whose DDP datagram (short or extended
// header) starts at `d`: the ATP transaction it carries, as outbound frames
// name theirs.  A new request's span is taken now, so the frame, its
// datagram and the request share it.  0 for anything else, and 0 without a
// lookup while the ATP records are off: no transaction has a span then.
static uint32_t inbound_frame_parent(atalk_conn_t *c, const uint8_t *d, size_t len, bool extended) {
    c->log.in_pkt = c->log.pkt;
    c->log.in_span = 0;
    if (!atp_log_on())
        return 0;
    size_t hdr = extended ? DDP_EXTENDED_HEADER_SIZE : DDP_SHORT_HEADER_SIZE;
    if (len < hdr + 8)
        return 0; // no ATP header
    ddp_header_t ddp;
    memset(&ddp, 0, sizeof ddp);
    if (extended) {
        ddp.src_net = (uint16_t)((d[6] << 8) | d[7]);
        ddp.llap.dst = d[8];
        ddp.llap.src = d[9];
        ddp.dst_socket = d[10];
        ddp.src_socket = d[11];
        ddp.type = d[12];
    } else {
        // A LocalTalk frame's addresses are its LLAP header's, just before
        ddp.llap.dst = d[-3];
        ddp.llap.src = d[-2];
        ddp.dst_socket = d[2];
        ddp.src_socket = d[3];
        ddp.type = d[4];
    }
    atp_packet_t atp;
    if (ddp.type != DDP_ATP || parse_atp(d + hdr, (int)(len - hdr), &atp) != 0)
        return 0;
    bool retry;
    uint32_t parent;
    uint32_t span = atp_in_span(c, &ddp, &atp, &retry, &parent);
    if (!span && (atp.ctl & 0xC0) == ATP_CONTROL_TREQ && log_event_on(&atp_ev_treq))
        span = log_span_new();
    return c->log.in_span = span;
}

static void atp_in(atalk_conn_t *c, const ddp_header_t *ddp, const uint8_t *buf, int len) {
    atp_packet_t atp;
    if (parse_atp(buf, len, &atp) != 0) {
        atalk_drop(c, ATALK_DROP_MALFORMED, "ATP packet of %d bytes", len);
        return;
    }
    uint8_t ctl_type = (uint8_t)(atp.ctl & 0xC0);

    if (log_event_on(&atp_ev_treq) || log_event_on(&atp_ev_tresp) || log_event_on(&atp_ev_trel)) {
        bool retry = false;
        uint32_t parent = 0;
        uint32_t span = atp_in_span(c, ddp, &atp, &retry, &parent);
        if (ctl_type == ATP_CONTROL_TREQ && !retry) {
            // A new request takes the span its frame already named as
            // parent, and runs inside the span its handler will open for it
            if (!span && c->log.in_pkt == c->log.pkt)
                span = c->log.in_span;
            atp_handler_slot_t *slot = atp_find_handler_slot(&g_net, ddp->dst_socket);
            parent = slot && slot->handler.log_parent ? slot->handler.log_parent(ddp, &atp, slot->ctx) : c->log.parent;
            atp.parent = parent;
        } else if (ctl_type != ATP_CONTROL_TREQ) {
            parent = c->log.parent;
        }
        if (ctl_type == ATP_CONTROL_TREQ) {
            atp.span = log_atp(c, ATALK_DIR_IN, ddp->llap.src, ATALK_HOST_NODE, buf, len, span, parent, retry);
        } else {
            // A response or a release ends its transaction once its frame,
            // which reaches us at its start, is through
            atp_log_end_after(c, ATALK_DIR_IN, ddp->llap.src, ATALK_HOST_NODE, buf, c->log.pkt, span, parent, retry, 0,
                              c->log.wire_pkt == c->log.pkt ? c->log.wire_ns : 0.0);
        }
    }

    if (ctl_type == ATP_CONTROL_TREL) {
        atp_handle_trel(c, ddp, &atp);
        return;
    }
    if (ctl_type == ATP_CONTROL_TRESP) {
        atp_handle_response(c, ddp, &atp);
        return;
    }
    if (ctl_type != ATP_CONTROL_TREQ) {
        atalk_drop(c, ATALK_DROP_MALFORMED, "ATP control byte %02X", (unsigned)atp.ctl);
        return;
    }

    // The answer's end records (ASP's, AFP's) wait for the answer's frames
    uint32_t prev = atalk_log_answering(c, atp.span);
    atp_dispatch_registered_request(c, ddp, &atp);
    atalk_log_answered(c, prev);
}

void atp_log_one_way(const ddp_header_t *ddp, const atp_packet_t *atp) {
    // The connection the request came in on, while it is still on the cable
    atalk_conn_t *c = ddp && ddp->conn == g_net.plugged ? ddp->conn : NULL;
    if (!ddp || !atp || !atp->span || !log_event_on(&atp_ev_tclose))
        return;
    uint8_t hdr[8] = {atp->ctl, atp->bitmap, (uint8_t)(atp->tid >> 8), (uint8_t)atp->tid};
    memcpy(hdr + 4, atp->user, 4);
    atp_log_end_after(c, ATALK_DIR_IN, ddp->llap.src, ATALK_HOST_NODE, hdr, c->log.pkt, atp->span, atp->parent, false,
                      ATP_CLOSE_ONE_WAY + 1, c->log.wire_pkt == c->log.pkt ? c->log.wire_ns : 0.0);
}

// === The link as an object ====================================================

// The link's lifecycle: its block (the network's own state is the
// process's, never a machine's).
static void atalk_link_life_save(void *self, checkpoint_t *cp) {
    atalk_conn_checkpoint((const atalk_conn_t *)self, cp);
}
static void atalk_link_life_load(void *self, checkpoint_t *cp) {
    atalk_conn_load((atalk_conn_t *)self, cp);
}
static const object_life_t atalk_link_life = {.save = atalk_link_life_save, .load = atalk_link_life_load};

// Built by the engine (machine_build.h): the link, with its AppleTalk
// ImageWriter beside the network's LaserWriter on every machine with
// AppleTalk (#345); the machine connects it to its SCC (atalk_conn_set_scc).
static void atalk_link_children(const void *params, struct object_emit *e) {
    (void)params;
    object_emit_child(e, "printer", &iw_printer_class, &(iw_printer_params_t){.network = true});
}
static void *atalk_link_construct(struct object *self, const void *params, struct config *cfg) {
    (void)params;
    atalk_conn_t *c = atalk_conn_new(appletalk_network(), cfg->scheduler, NULL);
    if (c)
        atalk_conn_attach_object(c, object_parent(self));
    return c;
}
static void atalk_link_destroy(void *state, struct config *cfg) {
    (void)cfg;
    atalk_conn_delete(state);
}
static const object_build_ops_t atalk_link_build = {
    .children = atalk_link_children, .construct = atalk_link_construct, .destroy = atalk_link_destroy};

const class_desc_t atalk_link_class = {
    .build = &atalk_link_build,
    .name = "atalk_link",
    .role = "appletalk",
    .doc = "This machine's AppleTalk link: its end of the network cable, on the serial controller or Ethernet",
    .life = &atalk_link_life,
};

// The protocols' timers, named by their callers: host-side, none saved
static const event_decl_t atalk_peer_events[] = {
    {"*",  false},
    {NULL, false}
};

static const class_desc_t atalk_peer_class = {
    .events = atalk_peer_events,
    .name = "atalk_peer",
    .doc = "The network's end of this machine's cable: external, never saved (a restore is a server restart)",
};

// Attach the link as `appletalk` under `parent` (see the header).
struct object *atalk_conn_attach_object(atalk_conn_t *c, struct object *parent) {
    if (!c || !parent || c->object)
        return c ? c->object : NULL;
    c->object = object_claim(&atalk_link_class, c, "appletalk", parent);
    if (c->object) {
        c->peer_object = object_new(&atalk_peer_class, c, "peer");
        if (c->peer_object)
            object_attach(c->object, c->peer_object);
        // Every AppleTalk timer is the peer's: its events name it as their
        // source (they are unsaved; the name is for whoever lists the queue)
        for (int i = 0; c->peer_object && i < c->num_timers; i++)
            scheduler_set_source_object(c->scheduler, c->timers[i], c->peer_object);
    }
    return c->object;
}
