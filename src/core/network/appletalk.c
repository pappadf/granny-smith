// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// appletalk.c
// The AppleTalk stack's lower layers: the data links (LLAP on LocalTalk,
// ELAP and AARP on EtherTalk) and DDP, the stack's logging and spans, and the
// network's and each connection's lifecycle.  ATP is appletalk_atp.c, NBP
// appletalk_nbp.c, the object model appletalk_object.c.

// ============================================================================
// Includes
// ============================================================================

#define ATALK_STACK_PRIVATE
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

atalk_network_t g_net;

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
// The open LaserWriter connection is named, not kept: the restored connection
// has no session for it, and closes it when the guest next uses it, so the
// guest does not wait on a printer that knows nothing of the job.
typedef struct {
    bool enabled;
    uint8_t next_sess_id;
    uint16_t next_sess_ref;
    uint32_t next_tid; // ATP TID cursor (atalk_conn.next_tid)
    atalk_socket_addr_t pap_client; // the workstation's end of the open PAP connection
    uint8_t pap_conn_id; // 0: none open
    uint8_t reserved[3]; // zero; keeps stats 8-byte aligned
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
// Logging: DDP and the stack's own business log as the `appletalk` class;
// the link layer (LLAP, ELAP, AARP), ATP and NBP through their own objects'
// gates (appletalk.llap, appletalk.atp, appletalk.nbp), so one protocol can
// be turned up alone.
LOG_CLASS(appletalk);
LOG_GATE(atalk_llap);
LOG_GATE(atalk_atp);
LOG_GATE(atalk_nbp);
#define LOG_LLAP(level, fmt, ...) LOG_CLASS_OBJ(atalk_llap, atalk_llap_object(), (level), fmt, ##__VA_ARGS__)

// === Events =====================================================================
//
// Each layer logs what it knows of a frame as it handles it; every event of
// one frame carries the same `pkt`, so a view can show them as one row.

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
bool atp_log_on(void) {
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
uint32_t log_atp(atalk_conn_t *c, int dir, unsigned src, unsigned dst, const uint8_t *buf, int len, uint32_t span,
                 uint32_t parent, bool retry) {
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
void atalk_log_settle(atalk_conn_t *c, uint32_t atp_span) {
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
void atp_log_end_after(atalk_conn_t *c, int dir, unsigned src, unsigned dst, const uint8_t *hdr, uint32_t pkt,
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
void atp_log_end_cb(void *source, uint64_t data) {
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
void atp_log_ends_flush(atalk_conn_t *c) {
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
void log_nbp(atalk_conn_t *c, int dir, unsigned src, unsigned dst, const uint8_t *buf, size_t len) {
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

void llap_rts_reset(atalk_conn_t *c) {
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

// Returns 0 on success, a negative errno if `len` exceeds the LLAP payload max (caller bug).
// We refuse to transmit truncated frames rather than silently emit a corrupted
// one — the peer would see a malformed LLAP and discard it anyway, but in
// our local trace it would look like a successful send.
// `tx`: what a datagram logs above the link once its frame goes out (NULL:
// a control frame)
static int llap_send(atalk_conn_t *c, const llap_header_t *llap, const uint8_t *data, size_t len, const tx_log_t *tx) {
    if (!c->enabled)
        return -EINVAL; // the stack is detached from the link
    if (c->scc && !scc_sdlc_ready(c->scc)) {
        // Nothing is listening yet: the guest has not put the SCC into SDLC
        // mode, so its AppleTalk driver is not loaded.  Replies never reach
        // here (they answer a frame the guest just sent), but traffic we
        // originate can, and it must not be forced onto a dead link.
        LOG_LLAP(4, "LLAP tx: dropped, the guest's AppleTalk driver is not up");
        c->stats.tx_dropped++;
        return -EINVAL;
    }
    if (len > LLAP_DATA_MAX_SIZE) {
        LOG_LLAP(1, "LLAP tx: refused oversize frame (%zu > %d)", len, LLAP_DATA_MAX_SIZE);
        c->stats.tx_dropped++;
        return -EINVAL;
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
            return -ENOSPC;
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

void atalk_drop(atalk_conn_t *c, atalk_drop_t kind, const char *fmt, ...) {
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
void ddp_setup_reply(const ddp_header_t *request, ddp_header_t *reply) {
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
void ddp_header_to(const atalk_conn_t *c, ddp_header_t *ddp, const atalk_socket_addr_t *dest, uint8_t src_socket,
                   uint8_t type, int payload_len) {
    memset(ddp, 0, sizeof(*ddp));
    ddp->llap.dst = dest->node;
    ddp->llap.src = ATALK_HOST_NODE;
    ddp->llap.type = LLAP_DDP_SHORT;
    ddp->len = (uint16_t)(payload_len + DDP_SHORT_HEADER_SIZE);
    ddp->dst_net = dest->net; // on the wire only in an extended header (EtherTalk)
    ddp->port = c ? c->ddp_port : ATALK_PORT_LOCALTALK;
    if (ddp->port == ATALK_PORT_ETHER) {
        ddp->llap.type = LLAP_DDP_EXTENDED;
        // A node on "this network" (0) has a real network number there, and a
        // guest does not take a request addressed to it by 0
        if (ddp->dst_net == 0 && dest->node != 0xFF)
            ddp->dst_net = c->ether.net;
    }
    ddp->dst_socket = dest->socket;
    ddp->src_socket = src_socket;
    ddp->type = type;
}

// Write the 8-byte ATP header {ctl, bitmap or sequence, TID, user bytes}
// into `out`; returns its size
int atp_encode_header(uint8_t out[8], uint8_t ctl, uint8_t bitmap_or_seq, uint16_t tid, const uint8_t user[4]) {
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
        atalk_printer_link_set_stale(c->pap, saved.pap_conn_id, &saved.pap_client);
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
    out.pap_conn_id = atalk_printer_link_connection(c->pap, &out.pap_client);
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

// Send a DDP packet to the Mac via LocalTalk
// Returns 0 once the frame is on the link, a negative errno if it could not be sent (the
// stack is detached, the guest's driver is not up, or the payload will not
// fit a DDP packet).  Callers that originate traffic report that upwards.
// `log` is what the datagram logs above the link (an ATP packet's
// transaction), logged as its frame goes out; NULL: nothing.
int ddp_send(atalk_conn_t *c, const ddp_header_t *header, const uint8_t *data, int size, const tx_log_t *log) {
    tx_log_t tx = log ? *log : (tx_log_t){0};
    // A datagram with no data is legal (DDP carries 0-586 bytes)
    if (!header || size < 0 || size > DDP_MAX_DATA_SIZE || (size > 0 && !data))
        return -EINVAL;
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
        return -EINVAL;
    if (!atalk_conn_live(c))
        return -EINVAL; // no machine on the cable, or it is detached from the link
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
        // Echo Reply, so a pinging client sees a reply rather than its own
        // request coming back.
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
        return -EINVAL;
    }
    uint8_t frame[ELAP_MAX_FRAME];
    if (len < 0 || ELAP_HEADER_SIZE + len > (int)sizeof(frame)) {
        c->stats.tx_dropped++;
        return -EINVAL;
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
        return -EINVAL;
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
