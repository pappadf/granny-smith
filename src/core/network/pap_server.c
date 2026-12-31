// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// pap_server.c
// The PAP server pieces both printers share -- see pap_server.h.

#include "pap_server.h"

#include <stddef.h>
#include <string.h>

void pap_status_prefix(uint8_t out[4], uint8_t socket, uint8_t quantum, uint16_t result) {
    out[0] = socket;
    out[1] = quantum;
    out[2] = (uint8_t)(result >> 8);
    out[3] = (uint8_t)result;
}

bool pap_open_answerable(bool advertised, const atp_packet_t *open) {
    return advertised && open && open->data && open->data_len >= 4;
}

uint8_t pap_open_quantum(const atp_packet_t *open) {
    uint8_t q = open->data[1];
    return (q == 0 || q > PAP_MAX_FLOW_QUANTUM) ? PAP_MAX_FLOW_QUANTUM : q;
}

uint16_t pap_take_seq(uint16_t *next) {
    uint16_t seq = (*next)++;
    if (*next == 0)
        *next = 1;
    return seq;
}

bool pap_request_is_session(bool active, uint8_t conn_id, const atalk_socket_addr_t *client, const ddp_header_t *ddp,
                            const atp_packet_t *atp) {
    return active && atp->user[0] == conn_id && ddp->llap.src == client->node && ddp->src_net == client->net;
}

atp_request_handle_t *pap_submit_senddata(struct atalk_conn *conn, const atalk_socket_addr_t *client,
                                          uint8_t src_socket, uint8_t conn_id, uint8_t quantum, uint16_t seq,
                                          int retry_limit, const atp_request_callbacks_t *cb, void *ctx) {
    // One response packet per unit of the flow quantum, at most eight
    uint8_t q = quantum ? quantum : PAP_MAX_FLOW_QUANTUM;
    if (q > PAP_MAX_FLOW_QUANTUM)
        q = PAP_MAX_FLOW_QUANTUM;
    uint8_t bitmap = q >= 8 ? 0xFF : (uint8_t)((1u << q) - 1u);
    atp_request_params_t params = {.dest = *client,
                                   .src_socket = src_socket,
                                   .bitmap = bitmap,
                                   .mode = ATP_TRANSACTION_XO,
                                   .trel_timer_hint = 2,
                                   .retry_timeout_ms = PAP_SENDDATA_RETRY_MS,
                                   .retry_limit = retry_limit};
    params.user[0] = conn_id;
    params.user[1] = PAP_FUNC_SENDDATA;
    params.user[2] = (uint8_t)(seq >> 8);
    params.user[3] = (uint8_t)seq;
    return atp_request_submit(conn, &params, cb, ctx);
}

atp_request_handle_t *pap_submit_close_conn(struct atalk_conn *conn, const atalk_socket_addr_t *client,
                                            uint8_t src_socket, uint8_t conn_id, const atp_request_callbacks_t *cb,
                                            void *ctx) {
    atp_request_params_t params = {.dest = *client,
                                   .src_socket = src_socket,
                                   .bitmap = 0x01,
                                   .mode = ATP_TRANSACTION_XO,
                                   .trel_timer_hint = 2,
                                   .retry_timeout_ms = 2000,
                                   .retry_limit = 5};
    params.user[0] = conn_id;
    params.user[1] = PAP_FUNC_CLOSE;
    return atp_request_submit(conn, &params, cb, ctx);
}

atp_request_handle_t *pap_submit_tickle(struct atalk_conn *conn, const atalk_socket_addr_t *client, uint8_t src_socket,
                                        uint8_t conn_id) {
    atp_request_params_t params = {.dest = *client,
                                   .src_socket = src_socket,
                                   .bitmap = 0x01,
                                   .mode = ATP_TRANSACTION_ALO,
                                   .retry_timeout_ms = PAP_TICKLE_MS,
                                   .retry_limit = -1};
    params.user[0] = conn_id;
    params.user[1] = PAP_FUNC_TICKLE;
    return atp_request_submit(conn, &params, NULL, NULL);
}

// === The session ================================================================

#define SESSION_OF(source, member) ((pap_session_t *)(void *)((char *)(source) - offsetof(pap_session_t, member)))

void pap_session_init(pap_session_t *s, struct atalk_conn *conn, uint8_t socket, const pap_session_ops_t *ops) {
    memset(s, 0, sizeof(*s));
    s->ops = ops;
    s->conn = conn;
    s->socket = socket;
    s->quantum = PAP_MAX_FLOW_QUANTUM;
    s->next_seq = 1;
}

static void gap_cb(void *source, uint64_t data) {
    (void)data;
    pap_session_read(SESSION_OF(source, gap_timer));
}

// The connection timer: a workstation silent for PAP_SESSION_TIMEOUT_NS is
// gone.  Re-armed for what is left of the interval, so a workstation that
// vanished does not hold the printer for ever.
static void idle_cb(void *source, uint64_t data) {
    (void)data;
    pap_session_t *s = SESSION_OF(source, idle_timer);
    if (!s->active)
        return;
    uint64_t idle = atalk_now_ns(s->conn) - s->last_activity_ns;
    if (idle >= PAP_SESSION_TIMEOUT_NS) {
        s->ops->fail(s, PAP_SESSION_TIMEOUT);
        return;
    }
    atalk_timer_arm(&s->idle_timer, 0, PAP_SESSION_TIMEOUT_NS - idle);
}

void pap_session_register_timers(pap_session_t *s, struct atalk_conn *conn, const char *gap_name,
                                 const char *idle_name) {
    atalk_timer_init(conn, &s->gap_timer, gap_name, &gap_cb);
    atalk_timer_init(conn, &s->idle_timer, idle_name, &idle_cb);
}

void pap_session_reset(pap_session_t *s) {
    atalk_timer_cancel_all(&s->gap_timer);
    atalk_timer_cancel_all(&s->idle_timer);
    if (s->send)
        atp_request_cancel(s->send);
    if (s->tickle)
        atp_request_cancel(s->tickle);
    s->send = s->tickle = NULL;
    s->active = false;
    s->conn_id = 0;
    memset(&s->client, 0, sizeof(s->client));
    s->client_quantum = 0;
    s->quantum = PAP_MAX_FLOW_QUANTUM;
    s->next_seq = 1;
    s->inflight_seq = 0;
    s->awaiting = false;
    s->last_activity_ns = 0;
    memset(s->held, 0, sizeof(s->held));
    s->held_head = s->held_count = 0;
}

void pap_session_open(pap_session_t *s, const ddp_header_t *ddp, const atp_packet_t *open) {
    pap_session_reset(s);
    s->active = true;
    s->conn = ddp->conn;
    s->conn_id = open->user[0];
    s->client.net = ddp->src_net;
    s->client.node = ddp->llap.src;
    s->client.socket = open->data[0];
    s->client_quantum = pap_open_quantum(open);
    s->last_activity_ns = atalk_now_ns(s->conn);
    atalk_timer_arm(&s->idle_timer, 0, PAP_SESSION_TIMEOUT_NS);
}

void pap_session_start_tickle(pap_session_t *s) {
    s->tickle = pap_submit_tickle(s->conn, &s->client, s->socket, s->conn_id);
}

void pap_session_touch(pap_session_t *s) {
    if (s->active)
        s->last_activity_ns = atalk_now_ns(s->conn);
}

bool pap_session_owns(const pap_session_t *s, const ddp_header_t *ddp, const atp_packet_t *atp) {
    return pap_request_is_session(s->active, s->conn_id, &s->client, ddp, atp);
}

void pap_session_schedule_read(pap_session_t *s, uint64_t delay_ns) {
    atalk_timer_arm(&s->gap_timer, 0, delay_ns);
}

void pap_session_cancel_read(pap_session_t *s) {
    atalk_timer_cancel_all(&s->gap_timer);
}

// One Data packet of the outstanding SendData.  `ctx` is the session.
static void on_fragment(const atp_response_fragment_t *f, void *ctx) {
    pap_session_t *s = ctx;
    if (!s->active || !f)
        return;
    pap_session_touch(s);
    s->ops->data(s, f);
}

// The SendData transaction ended.  `ctx` is the session.
static void on_complete(atp_request_handle_t *h, atp_request_result_t result, void *ctx) {
    pap_session_t *s = ctx;
    if (s->send == h)
        s->send = NULL;
    s->awaiting = false;
    uint16_t seq = s->inflight_seq;
    s->inflight_seq = 0;
    pap_session_touch(s);
    s->ops->read_done(s, result, seq);
}

bool pap_session_read(pap_session_t *s) {
    if (!s->active || s->awaiting)
        return false;
    if (s->ops->may_read && !s->ops->may_read(s))
        return false;
    uint16_t seq = pap_take_seq(&s->next_seq);
    atp_request_callbacks_t cb = {.on_response = on_fragment, .on_complete = on_complete};
    s->send = pap_submit_senddata(s->conn, &s->client, s->socket, s->conn_id, s->quantum, seq,
                                  PAP_SENDDATA_RETRY_FOREVER, &cb, s);
    if (!s->send) {
        s->ops->fail(s, PAP_SESSION_SUBMIT_FAILED);
        return false;
    }
    s->awaiting = true;
    s->inflight_seq = seq;
    pap_session_touch(s);
    if (s->ops->read_sent)
        s->ops->read_sent(s, seq);
    return true;
}

void pap_session_close_conn(pap_session_t *s, const atp_request_callbacks_t *cb, void *ctx) {
    pap_submit_close_conn(s->conn, &s->client, s->socket, s->conn_id, cb, ctx);
}

bool pap_session_hold_read(pap_session_t *s, const ddp_header_t *ddp, const atp_packet_t *atp) {
    // A workstation whose reads are at-least-once repeats one until it is
    // answered; it takes one answer
    for (uint8_t i = 0; i < s->held_count; i++) {
        const pap_held_read_t *h = &s->held[(s->held_head + i) % PAP_MAX_FLOW_QUANTUM];
        if (h->atp.tid == atp->tid && h->ddp.llap.src == ddp->llap.src && h->ddp.src_socket == ddp->src_socket)
            return true;
    }
    if (s->held_count >= PAP_MAX_FLOW_QUANTUM)
        return false;
    pap_held_read_t *slot = &s->held[(s->held_head + s->held_count) % PAP_MAX_FLOW_QUANTUM];
    slot->ddp = *ddp;
    slot->atp = atp_packet_header_only(atp);
    s->held_count++;
    return true;
}

pap_held_read_t *pap_session_held_read(pap_session_t *s) {
    return s->held_count ? &s->held[s->held_head] : NULL;
}

void pap_session_pop_read(pap_session_t *s) {
    if (!s->held_count)
        return;
    memset(&s->held[s->held_head], 0, sizeof(s->held[0]));
    s->held_head = (uint8_t)((s->held_head + 1) % PAP_MAX_FLOW_QUANTUM);
    s->held_count--;
}

void pap_session_release_reads(pap_session_t *s) {
    for (pap_held_read_t *r; (r = pap_session_held_read(s)) != NULL; pap_session_pop_read(s)) {
        uint8_t user[4] = {s->conn_id, PAP_FUNC_DATA, 1, 0};
        atp_response_packet_desc_t desc = {.payload = NULL, .payload_len = 0, .user = user, .sts = false, .eom = true};
        atp_responder_send_packets(&r->ddp, &r->atp, &desc, 1);
    }
}
