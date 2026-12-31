// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// appletalk_atp.c
// ATP, the AppleTalk Transaction Protocol: the transactions ASP and PAP run
// over, with their retries, exactly-once cache and the log's transaction spans.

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

LOG_USE_CLASS(appletalk);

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
void atp_timers_init(atalk_conn_t *c) {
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
        return -EINVAL;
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
    return -ENOSPC;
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
    ddp_header_to(c, &ddp, &req->dest, req->src_socket, DDP_TYPE_ATP, (int)sizeof(buffer));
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
    ddp_header_to(c, &ddp, &req->dest, req->src_socket, DDP_TYPE_ATP, total);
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

// What atp_xo_find returns when no XO cache entry (found, or free).
#define ATP_XO_NONE (-1)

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
    return ATP_XO_NONE;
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
    return ATP_XO_NONE;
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
void atp_reset(atalk_conn_t *c, bool teardown) {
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
    reply.type = DDP_TYPE_ATP;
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
        return -EINVAL;
    if (packet_count > ATP_MAX_RESPONSE_FRAGMENTS)
        return -EINVAL;
    // All or nothing: check every packet before the first goes out, so a bad
    // one late in the burst cannot leave the guest half a response (and an
    // XO entry that never becomes ready).
    for (size_t i = 0; i < packet_count; i++) {
        if (packets[i].payload_len < 0 || packets[i].payload_len > (DDP_MAX_DATA_SIZE - 8))
            return -EINVAL;
    }

    ddp_header_t reply;
    ddp_setup_reply(request_ddp, &reply);
    reply.type = DDP_TYPE_ATP;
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
        return -EINVAL;
    uint8_t fallback_user[4];
    if (!user)
        memcpy(fallback_user, request_atp->user, sizeof(fallback_user));
    atp_response_packet_desc_t desc = {
        .payload = payload, .payload_len = payload_len, .user = user ? user : fallback_user, .sts = sts, .eom = true};
    return atp_responder_send_packets(request_ddp, request_atp, &desc, 1);
}

static int parse_atp(const uint8_t *buf, int len, atp_packet_t *atp) {
    if (!buf || len < 8 || !atp)
        return -EINVAL;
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
        if (req->dest.socket != ddp->src_socket || req->dest.node != ddp->llap.src)
            continue;
        // A request to network 0 ("this network") is answered from the
        // network's real number on EtherTalk
        if (req->dest.net != 0 && req->dest.net != ddp->src_net)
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
uint32_t inbound_frame_parent(atalk_conn_t *c, const uint8_t *d, size_t len, bool extended) {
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
    if (ddp.type != DDP_TYPE_ATP || parse_atp(d + hdr, (int)(len - hdr), &atp) != 0)
        return 0;
    bool retry;
    uint32_t parent;
    uint32_t span = atp_in_span(c, &ddp, &atp, &retry, &parent);
    if (!span && (atp.ctl & 0xC0) == ATP_CONTROL_TREQ && log_event_on(&atp_ev_treq))
        span = log_span_new();
    return c->log.in_span = span;
}

void atp_in(atalk_conn_t *c, const ddp_header_t *ddp, const uint8_t *buf, int len) {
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
