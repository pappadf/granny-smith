// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// appletalk_imagewriter.c
// The ImageWriter II's LocalTalk Option card: a PAP server for the machine's
// virtual ImageWriter (iw_printer.h) while it is connected to LocalTalk.
//
// The card registers `<name>:ImageWriter@*` on NBP, accepts one connection
// at a time, pulls the job with SendData and feeds the data -- the same
// ImageWriter byte stream a serial port carries -- to the printer; the
// workstation's EOF ends the job.  It answers SendStatus and OpenConn with a
// binary statusBits word where the LaserWriter sends a status string (Apple
// Technical Note NW20, "PAP Status Buffer").  Nothing here interprets
// PostScript or answers queries, so it is a separate, small server beside
// the LaserWriter's (appletalk_printer.c), on its own socket: both printers
// can be on the network at once, as in an office.
//
// Sources: Inside AppleTalk, 2nd ed., ch. 10 (PAP); Technical Note NW20.

#include "appletalk.h"
#include "appletalk_internal.h"
#include "iw_printer.h"
#include "log.h"
#include "pap_server.h"

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

LOG_USE_CLASS(imagewriter);

#define IW_PAP_OBJECT_DEFAULT "Virtual ImageWriter"
#define IW_PAP_TYPE           "ImageWriter"
// SendData is retried without end (PAP_SENDDATA_RETRY_FOREVER): the
// workstation holds it while its driver waits on an alert (the "select" light
// is off, out of paper) for as long as the user takes.  Our own Tickle is
// pap_submit_tickle's.
// The workstation's read credits held until the job ends
#define IW_PAP_MAX_CREDITS 8

// statusBits (NW20): sheet feeder installed, paper out, deselected, paper
// jam (what a printer with a sheet feeder reports for running out of paper).
// Bit 11 is what AppleTalk ImageWriter 2.7 reads as "The 'select' light is
// off" (its CHECKSTATUS maps bit 13 to ALRT -8178, 12 to -8177, 11 to -8175
// and 10 to -8176).
#define IW_STATUS_SHEET_FEEDER (1u << 14)
#define IW_STATUS_PAPER_OUT    (1u << 13)
#define IW_STATUS_DESELECTED   (1u << 11)
#define IW_STATUS_PAPER_JAM    (1u << 10)

// A held SendData from the workstation (its read of our output)
typedef struct {
    ddp_header_t ddp;
    atp_packet_t atp;
} iw_credit_t;

// The connection (one at a time)
typedef struct {
    bool active;
    struct atalk_conn *conn; // the connection the session is on
    uint8_t conn_id;
    atalk_socket_addr_t client;
    uint8_t quantum; // packets per SendData
    uint16_t next_seq;
    bool awaiting; // a SendData is outstanding
    bool eof; // the transaction in flight carried the EOF
    atp_request_handle_t *send;
    atp_request_handle_t *tickle; // our Tickle to the workstation
    uint64_t last_activity_ns;
    iw_credit_t credits[IW_PAP_MAX_CREDITS];
    uint8_t n_credits;
} iw_session_t;

static struct {
    bool registered; // the socket handler is installed
    bool published; // the NBP entry is up
    char object[ATALK_NBP_TEXT_CAP]; // UTF-8; at most 32 MacRoman characters
    atalk_nbp_entry_t *nbp;
    iw_link_t *links; // every connection's (atalk_imagewriter_link_new)
} g_iw = {.object = IW_PAP_OBJECT_DEFAULT};

// The ImageWriter's part of a machine's connection (atalk_conn_t): the
// session with that Mac's workstation and the timers that pace it.
struct iw_link {
    struct atalk_conn *conn;
    iw_session_t s;
    atalk_timer_t gap_timer; // the deferred SendData
    atalk_timer_t idle_timer; // the connection timer (idle_cb)
    iw_link_t *next; // in g_iw.links
};

static void iw_pap_close(iw_link_t *iw, bool notify);

// The status word the printer would report now
static uint16_t status_bits(const iw_printer_t *p) {
    uint16_t bits = 0;
    if (!p)
        return 0;
    bool feeder = iw_printer_sheet_feeder(p);
    if (feeder)
        bits |= IW_STATUS_SHEET_FEEDER;
    if (iw_printer_paper_out(p))
        bits |= feeder ? IW_STATUS_PAPER_JAM : IW_STATUS_PAPER_OUT;
    else if (!iw_printer_selected(p))
        bits |= IW_STATUS_DESELECTED; // the front-panel Select switch is off
    return bits;
}

// The ATP data of an OpenConnReply / Status: socket, flow quantum, result,
// then from offset 4 the status data -- a length byte of 2 and the
// statusBits word, big-endian.  (The layout the AppleTalk ImageWriter
// driver reads: with bit 13 set it reports the printer out of paper.)
static int status_payload(uint16_t result, uint8_t out[7]) {
    uint16_t bits = status_bits(iw_printer_localtalk());
    pap_status_prefix(out, ATALK_HOST_IW_PAP_SOCKET, PAP_MAX_FLOW_QUANTUM, result);
    out[4] = 2;
    out[5] = (uint8_t)(bits >> 8);
    out[6] = (uint8_t)bits;
    return 7;
}

// Answer every held read with an empty EOF: the job is over.
static void release_credits(iw_link_t *iw) {
    for (int i = 0; i < iw->s.n_credits; i++) {
        uint8_t user[4] = {iw->s.conn_id, PAP_FUNC_DATA, 1, 0};
        atp_response_packet_desc_t desc = {.payload = NULL, .payload_len = 0, .user = user, .sts = false, .eom = true};
        atp_responder_send_packets(&iw->s.credits[i].ddp, &iw->s.credits[i].atp, &desc, 1);
    }
    iw->s.n_credits = 0;
}

static void session_reset(iw_link_t *iw) {
    atalk_timer_cancel_all(&iw->gap_timer);
    atalk_timer_cancel_all(&iw->idle_timer);
    if (iw->s.send)
        atp_request_cancel(iw->s.send);
    if (iw->s.tickle)
        atp_request_cancel(iw->s.tickle);
    memset(&iw->s, 0, sizeof(iw->s));
}

static void on_fragment(const atp_response_fragment_t *f, void *ctx);
static void on_complete(atp_request_handle_t *h, atp_request_result_t result, void *ctx);

// Pull the next flow quantum of data from the workstation.
static void issue_senddata(iw_link_t *iw) {
    if (!iw->s.active || iw->s.awaiting)
        return;
    // The printer must take data: selected, with paper; otherwise wait
    iw_printer_t *p = iw_printer_localtalk();
    if (!p || !iw_printer_selected(p) || iw_printer_paper_out(p)) {
        atalk_timer_arm(&iw->gap_timer, 0, PAP_SENDDATA_GAP_NS * 10);
        return;
    }
    uint16_t seq = pap_take_seq(&iw->s.next_seq);
    atp_request_callbacks_t cb = {.on_response = on_fragment, .on_complete = on_complete};
    iw->s.send = pap_submit_senddata(iw->s.conn, &iw->s.client, ATALK_HOST_IW_PAP_SOCKET, iw->s.conn_id, iw->s.quantum,
                                     seq, PAP_SENDDATA_RETRY_FOREVER, &cb, iw);
    if (!iw->s.send) {
        LOG(1, "imagewriter pap: SendData could not be submitted");
        iw_pap_close(iw, true);
        return;
    }
    iw->s.awaiting = true;
    iw->s.last_activity_ns = atalk_now_ns(iw->s.conn);
}

static void gap_cb(void *source, uint64_t data) {
    (void)data;
    iw_link_t *iw = (iw_link_t *)((char *)source - offsetof(iw_link_t, gap_timer));
    issue_senddata(iw);
}

// The connection timer: a workstation silent for two minutes is gone.
static void idle_cb(void *source, uint64_t data) {
    (void)data;
    iw_link_t *iw = (iw_link_t *)((char *)source - offsetof(iw_link_t, idle_timer));
    if (!iw->s.active)
        return;
    uint64_t idle = atalk_now_ns(iw->s.conn) - iw->s.last_activity_ns;
    if (idle >= PAP_SESSION_TIMEOUT_NS) {
        LOG(1, "imagewriter pap: connection timeout");
        iw_pap_close(iw, true);
        return;
    }
    atalk_timer_arm(&iw->idle_timer, 0, PAP_SESSION_TIMEOUT_NS - idle);
}

// One Data packet: its bytes go to the printer as they come.
// `ctx` is the session's link.
static void on_fragment(const atp_response_fragment_t *f, void *ctx) {
    iw_link_t *iw = ctx;
    if (!iw->s.active || !f || f->duplicate)
        return;
    iw->s.last_activity_ns = atalk_now_ns(iw->s.conn);
    iw_printer_t *p = iw_printer_localtalk();
    if (p && f->data && f->data_len > 0)
        iw_printer_feed(p, f->data, (size_t)f->data_len);
    if (f->user[2])
        iw->s.eof = true;
}

// A SendData transaction ended: the EOF ends the job, else read on.
// `ctx` is the session's link.
static void on_complete(atp_request_handle_t *h, atp_request_result_t result, void *ctx) {
    iw_link_t *iw = ctx;
    if (iw->s.send == h)
        iw->s.send = NULL;
    iw->s.awaiting = false;
    if (!iw->s.active)
        return;
    if (result == ATP_REQUEST_RESULT_TIMEOUT) {
        LOG(1, "imagewriter pap: SendData timed out");
        iw_pap_close(iw, true);
        return;
    }
    if (result != ATP_REQUEST_RESULT_OK)
        return;
    if (iw->s.eof) {
        iw->s.eof = false;
        LOG(2, "imagewriter pap: EOF, job complete");
        iw_printer_end_network_job(iw_printer_localtalk(), false);
        release_credits(iw);
        // The workstation closes the connection, or sends the next job
    }
    atalk_timer_arm(&iw->gap_timer, 0, PAP_SENDDATA_GAP_NS);
}

// End the connection (optionally telling the workstation); a job cut off
// ends with what arrived, and the next job starts on a new page.
static void iw_pap_close(iw_link_t *iw, bool notify) {
    if (!iw->s.active) {
        session_reset(iw);
        return;
    }
    if (notify && iw->s.client.socket)
        pap_submit_close_conn(iw->s.conn, &iw->s.client, ATALK_HOST_IW_PAP_SOCKET, iw->s.conn_id, NULL, NULL);
    release_credits(iw);
    iw_printer_end_network_job(iw_printer_localtalk(), true);
    session_reset(iw);
}

// Tickle the workstation every PAP_TICKLE_MS while connected: without it
// the workstation's connection timer runs out while its driver waits on an
// alert (the select light, paper), and its next write fails with "The
// AppleTalk network is not responding".
static void tickle_start(iw_link_t *iw) {
    iw->s.tickle = pap_submit_tickle(iw->s.conn, &iw->s.client, ATALK_HOST_IW_PAP_SOCKET, iw->s.conn_id);
}

// An OpenConn: silent while withdrawn or malformed, busy while a job runs
// (pap_open_answerable), else the connection.
static void handle_open(iw_link_t *iw, const ddp_header_t *ddp, atp_packet_t *atp) {
    uint8_t conn_id = atp->user[0];
    uint16_t result = PAP_RESULT_OK;
    iw_printer_t *p = iw_printer_localtalk();
    if (!pap_open_answerable(p && g_iw.published, atp)) {
        LOG(2, "imagewriter pap: OpenConn conn=%u while withdrawn or malformed: no answer", (unsigned)conn_id);
        return;
    }
    if (iw->s.active || iw_printer_busy(p)) {
        result = PAP_RESULT_BUSY;
    } else {
        session_reset(iw);
        iw->s.active = true;
        iw->s.conn = ddp->conn;
        iw->s.conn_id = conn_id;
        iw->s.client.net = ddp->src_net;
        iw->s.client.node = ddp->llap.src;
        iw->s.client.socket = atp->data[0];
        iw->s.quantum = PAP_MAX_FLOW_QUANTUM;
        iw->s.next_seq = 1;
        iw->s.last_activity_ns = atalk_now_ns(iw->s.conn);
        atalk_timer_arm(&iw->idle_timer, 0, PAP_SESSION_TIMEOUT_NS);
        tickle_start(iw);
    }
    uint8_t payload[7];
    int len = status_payload(result, payload);
    uint8_t user[4] = {conn_id, PAP_FUNC_OPEN_REPLY, 0, 0};
    LOG(2, "imagewriter pap: OpenConn conn=%u -> %s", (unsigned)conn_id, result == PAP_RESULT_OK ? "ok" : "busy");
    atp_responder_send_simple(ddp, atp, user, payload, len, false);
    if (result == PAP_RESULT_OK)
        atalk_timer_arm(&iw->gap_timer, 0, PAP_SENDDATA_GAP_NS);
}

static void handle_status(const ddp_header_t *ddp, atp_packet_t *atp) {
    uint8_t payload[7];
    int len = status_payload(PAP_RESULT_OK, payload);
    payload[0] = payload[1] = payload[2] = payload[3] = 0; // unused in a Status (NW20)
    uint8_t user[4] = {0, PAP_FUNC_STATUS, 0, 0};
    atp_responder_send_simple(ddp, atp, user, payload, len, false);
}

static bool is_session(iw_link_t *iw, const ddp_header_t *ddp, const atp_packet_t *atp) {
    return pap_request_is_session(iw->s.active, iw->s.conn_id, &iw->s.client, ddp, atp);
}

static void handle_request(const ddp_header_t *ddp, atp_packet_t *atp, void *ctx) {
    (void)ctx;
    if (!ddp || !atp)
        return;
    // The session with the Mac the request came from
    iw_link_t *iw = atalk_conn_iw(ddp->conn);
    if (!iw)
        return;
    switch (atp->user[1]) {
    case PAP_FUNC_OPEN:
        handle_open(iw, ddp, atp);
        break;
    case PAP_FUNC_SEND_STATUS:
        handle_status(ddp, atp);
        break;
    case PAP_FUNC_TICKLE:
        if (is_session(iw, ddp, atp))
            iw->s.last_activity_ns = atalk_now_ns(iw->s.conn);
        break;
    case PAP_FUNC_CLOSE: {
        uint8_t user[4] = {atp->user[0], PAP_FUNC_CLOSE_REPLY, 0, 0};
        atp_responder_send_simple(ddp, atp, user, NULL, 0, false);
        if (is_session(iw, ddp, atp)) {
            LOG(2, "imagewriter pap: closed by the workstation");
            iw_pap_close(iw, false);
        }
        break;
    }
    case PAP_FUNC_SENDDATA:
        // The workstation reads our output: the card sends none, so the read
        // is held and answered with EOF when the job ends
        if (is_session(iw, ddp, atp) && iw->s.n_credits < IW_PAP_MAX_CREDITS) {
            iw->s.credits[iw->s.n_credits].ddp = *ddp;
            iw->s.credits[iw->s.n_credits].atp = atp_packet_header_only(atp);
            iw->s.n_credits++;
        } else {
            uint8_t user[4] = {atp->user[0], PAP_FUNC_DATA, 1, 0};
            atp_responder_send_simple(ddp, atp, user, NULL, 0, false);
        }
        break;
    default:
        break;
    }
}

void atalk_imagewriter_register(atalk_network_t *net) {
    if (g_iw.registered)
        return;
    static const atp_socket_handler_t handler = {.handle_request = handle_request};
    atp_register_socket_handler(net, ATALK_HOST_IW_PAP_SOCKET, &handler, NULL);
    g_iw.registered = true;
}

iw_link_t *atalk_imagewriter_link_new(struct atalk_conn *conn) {
    iw_link_t *iw = calloc(1, sizeof(*iw));
    if (!iw)
        return NULL;
    iw->conn = conn;
    iw->next = g_iw.links;
    g_iw.links = iw;
    return iw;
}

void atalk_imagewriter_link_free(iw_link_t *iw) {
    if (!iw)
        return;
    for (iw_link_t **pp = &g_iw.links; *pp; pp = &(*pp)->next) {
        if (*pp == iw) {
            *pp = iw->next;
            break;
        }
    }
    free(iw);
}

void atalk_imagewriter_register_timers(struct atalk_conn *conn, iw_link_t *iw) {
    atalk_timer_init(conn, &iw->gap_timer, "iwpap.senddata_gap", &gap_cb);
    atalk_timer_init(conn, &iw->idle_timer, "iwpap.idle", &idle_cb);
}

void atalk_imagewriter_link_unplug(iw_link_t *iw) {
    if (!iw)
        return;
    // The workstation is gone; so is its connection.  The printer (a part of
    // the machine) ends the job with what arrived.
    session_reset(iw);
}

int atalk_imagewriter_publish(bool on) {
    if (on == g_iw.published)
        return 0;
    if (!on) {
        for (iw_link_t *iw = g_iw.links; iw; iw = iw->next)
            iw_pap_close(iw, true);
        atalk_nbp_withdraw(&g_iw.nbp);
        g_iw.published = false;
        LOG(2, "imagewriter pap: withdrawn");
        return 0;
    }
    if (!appletalk_network())
        return -1;
    atalk_imagewriter_register(appletalk_network());
    if (atalk_nbp_publish_host(&g_iw.nbp, g_iw.object, IW_PAP_TYPE, ATALK_HOST_IW_PAP_SOCKET) != 0) {
        LOG(1, "imagewriter pap: cannot publish '%s'", g_iw.object);
        return -1;
    }
    g_iw.published = true;
    LOG(2, "imagewriter pap: published as '%s:%s@*'", g_iw.object, IW_PAP_TYPE);
    return 0;
}

const char *atalk_imagewriter_name(void) {
    return g_iw.object;
}

int atalk_imagewriter_set_name(const char *name, char *err, size_t err_len) {
    // NBP's rule, and re-published under the new name first; on failure the
    // old one stays
    if (atalk_nbp_rename(&g_iw.nbp, "printer name", name, IW_PAP_TYPE, ATALK_HOST_IW_PAP_SOCKET, g_iw.published, err,
                         err_len) != 0)
        return -1;
    snprintf(g_iw.object, sizeof(g_iw.object), "%s", name);
    return 0;
}
