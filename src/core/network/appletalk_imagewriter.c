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

#include <errno.h>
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

// statusBits (NW20): sheet feeder installed, paper out, deselected, paper
// jam (what a printer with a sheet feeder reports for running out of paper).
// Bit 11 is what AppleTalk ImageWriter 2.7 reads as "The 'select' light is
// off" (its CHECKSTATUS maps bit 13 to ALRT -8178, 12 to -8177, 11 to -8175
// and 10 to -8176).
#define IW_STATUS_COLOR_RIBBON (1u << 15)
#define IW_STATUS_SHEET_FEEDER (1u << 14)
#define IW_STATUS_PAPER_OUT    (1u << 13)
#define IW_STATUS_DESELECTED   (1u << 11)
#define IW_STATUS_PAPER_JAM    (1u << 10)

static struct {
    bool registered; // the socket handler is installed
    bool published; // the NBP entry is up
    char object[ATALK_NBP_TEXT_CAP]; // UTF-8; at most 32 MacRoman characters
    atalk_nbp_entry_t *nbp;
    iw_link_t *links; // every connection's (atalk_imagewriter_link_new)
} s_iw = {.object = IW_PAP_OBJECT_DEFAULT};

// The ImageWriter's part of a machine's connection (atalk_conn_t): the
// session with that Mac's workstation (one at a time), its timers with it.
struct iw_link {
    pap_session_t s;
    bool eof; // the SendData in flight carried the EOF
    iw_link_t *next; // in s_iw.links
};

#define IW_OF(session) ((iw_link_t *)(void *)((char *)(session) - offsetof(iw_link_t, s)))

static void iw_pap_close(iw_link_t *iw, bool notify);

// The status word the printer would report now
static uint16_t status_bits(const iw_printer_t *p) {
    uint16_t bits = 0;
    if (!p)
        return 0;
    if (iw_printer_color_ribbon(p))
        bits |= IW_STATUS_COLOR_RIBBON; // or the driver prints in black only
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

static void session_reset(iw_link_t *iw) {
    pap_session_reset(&iw->s);
    iw->eof = false;
}

// The printer must take data: selected, with paper; otherwise wait
static bool may_read(pap_session_t *s) {
    iw_printer_t *p = iw_printer_localtalk();
    if (!p || !iw_printer_selected(p) || iw_printer_paper_out(p)) {
        pap_session_schedule_read(s, PAP_SENDDATA_GAP_NS * 10);
        return false;
    }
    return true;
}

static void on_fail(pap_session_t *s, pap_session_failure_t why) {
    LOG(1, "imagewriter pap: %s",
        why == PAP_SESSION_TIMEOUT ? "connection timeout" : "SendData could not be submitted");
    iw_pap_close(IW_OF(s), true);
}

// One Data packet: its bytes go to the printer as they come.
static void on_data(pap_session_t *s, const atp_response_fragment_t *f) {
    if (f->duplicate)
        return;
    iw_printer_t *p = iw_printer_localtalk();
    if (p && f->data && f->data_len > 0)
        iw_printer_feed(p, f->data, (size_t)f->data_len);
    if (f->user[2])
        IW_OF(s)->eof = true;
}

// A SendData transaction ended: the EOF ends the job, else read on.
static void on_read_done(pap_session_t *s, atp_request_result_t result, uint16_t seq) {
    (void)seq;
    iw_link_t *iw = IW_OF(s);
    if (!s->active)
        return;
    if (result == ATP_REQUEST_RESULT_TIMEOUT) {
        LOG(1, "imagewriter pap: SendData timed out");
        iw_pap_close(iw, true);
        return;
    }
    if (result != ATP_REQUEST_RESULT_OK)
        return;
    if (iw->eof) {
        iw->eof = false;
        LOG(2, "imagewriter pap: EOF, job complete");
        iw_printer_end_network_job(iw_printer_localtalk(), false);
        pap_session_release_reads(s);
        // The workstation closes the connection, or sends the next job
    }
    pap_session_schedule_read(s, PAP_SENDDATA_GAP_NS);
}

static const pap_session_ops_t k_iw_ops = {
    .data = on_data, .read_done = on_read_done, .fail = on_fail, .may_read = may_read};

// End the connection (optionally telling the workstation); a job cut off
// ends with what arrived, and the next job starts on a new page.
static void iw_pap_close(iw_link_t *iw, bool notify) {
    if (!iw->s.active) {
        session_reset(iw);
        return;
    }
    if (notify && iw->s.client.socket)
        pap_session_close_conn(&iw->s, NULL, NULL);
    pap_session_release_reads(&iw->s);
    iw_printer_end_network_job(iw_printer_localtalk(), true);
    session_reset(iw);
}

// An OpenConn: silent while withdrawn or malformed, busy while a job runs
// (pap_open_answerable), else the connection.  The Tickle runs while
// connected: without it the workstation's connection timer runs out while
// its driver waits on an alert (the select light, paper), and its next write
// fails with "The AppleTalk network is not responding".
static void handle_open(iw_link_t *iw, const ddp_header_t *ddp, atp_packet_t *atp) {
    uint8_t conn_id = atp->user[0];
    uint16_t result = PAP_RESULT_OK;
    iw_printer_t *p = iw_printer_localtalk();
    if (!pap_open_answerable(p && s_iw.published, atp)) {
        LOG(2, "imagewriter pap: OpenConn conn=%u while withdrawn or malformed: no answer", (unsigned)conn_id);
        return;
    }
    if (iw->s.active || iw_printer_busy(p)) {
        result = PAP_RESULT_BUSY;
    } else {
        session_reset(iw);
        pap_session_open(&iw->s, ddp, atp);
        pap_session_start_tickle(&iw->s);
    }
    uint8_t payload[7];
    int len = status_payload(result, payload);
    uint8_t user[4] = {conn_id, PAP_FUNC_OPEN_REPLY, 0, 0};
    LOG(2, "imagewriter pap: OpenConn conn=%u -> %s", (unsigned)conn_id, result == PAP_RESULT_OK ? "ok" : "busy");
    atp_responder_send_simple(ddp, atp, user, payload, len, false);
    if (result == PAP_RESULT_OK)
        pap_session_schedule_read(&iw->s, PAP_SENDDATA_GAP_NS);
}

static void handle_status(const ddp_header_t *ddp, atp_packet_t *atp) {
    uint8_t payload[7];
    int len = status_payload(PAP_RESULT_OK, payload);
    payload[0] = payload[1] = payload[2] = payload[3] = 0; // unused in a Status (NW20)
    uint8_t user[4] = {0, PAP_FUNC_STATUS, 0, 0};
    atp_responder_send_simple(ddp, atp, user, payload, len, false);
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
        if (pap_session_owns(&iw->s, ddp, atp))
            pap_session_touch(&iw->s);
        break;
    case PAP_FUNC_CLOSE: {
        uint8_t user[4] = {atp->user[0], PAP_FUNC_CLOSE_REPLY, 0, 0};
        atp_responder_send_simple(ddp, atp, user, NULL, 0, false);
        if (pap_session_owns(&iw->s, ddp, atp)) {
            LOG(2, "imagewriter pap: closed by the workstation");
            iw_pap_close(iw, false);
        }
        break;
    }
    case PAP_FUNC_SENDDATA:
        // The workstation reads our output: the card sends none, so the read
        // is held and answered with EOF when the job ends
        if (!pap_session_owns(&iw->s, ddp, atp) || !pap_session_hold_read(&iw->s, ddp, atp)) {
            uint8_t user[4] = {atp->user[0], PAP_FUNC_DATA, 1, 0};
            atp_responder_send_simple(ddp, atp, user, NULL, 0, false);
        }
        break;
    default:
        break;
    }
}

void atalk_imagewriter_register(atalk_network_t *net) {
    if (s_iw.registered)
        return;
    static const atp_socket_handler_t handler = {.handle_request = handle_request};
    atp_register_socket_handler(net, ATALK_HOST_IW_PAP_SOCKET, &handler, NULL);
    s_iw.registered = true;
}

iw_link_t *atalk_imagewriter_link_new(struct atalk_conn *conn) {
    iw_link_t *iw = calloc(1, sizeof(*iw));
    if (!iw)
        return NULL;
    pap_session_init(&iw->s, conn, ATALK_HOST_IW_PAP_SOCKET, &k_iw_ops);
    iw->next = s_iw.links;
    s_iw.links = iw;
    return iw;
}

void atalk_imagewriter_link_free(iw_link_t *iw) {
    if (!iw)
        return;
    for (iw_link_t **pp = &s_iw.links; *pp; pp = &(*pp)->next) {
        if (*pp == iw) {
            *pp = iw->next;
            break;
        }
    }
    free(iw);
}

void atalk_imagewriter_register_timers(struct atalk_conn *conn, iw_link_t *iw) {
    pap_session_register_timers(&iw->s, conn, "iwpap.senddata_gap", "iwpap.idle");
}

void atalk_imagewriter_link_unplug(iw_link_t *iw) {
    if (!iw)
        return;
    // The workstation is gone; so is its connection.  The printer (a part of
    // the machine) ends the job with what arrived.
    session_reset(iw);
}

int atalk_imagewriter_publish(bool on) {
    if (on == s_iw.published)
        return 0;
    if (!on) {
        for (iw_link_t *iw = s_iw.links; iw; iw = iw->next)
            iw_pap_close(iw, true);
        atalk_nbp_withdraw(&s_iw.nbp);
        s_iw.published = false;
        LOG(2, "imagewriter pap: withdrawn");
        return 0;
    }
    if (!appletalk_network())
        return -EINVAL;
    atalk_imagewriter_register(appletalk_network());
    if (atalk_nbp_publish_host(&s_iw.nbp, s_iw.object, IW_PAP_TYPE, ATALK_HOST_IW_PAP_SOCKET) != 0) {
        LOG(1, "imagewriter pap: cannot publish '%s'", s_iw.object);
        return -EINVAL;
    }
    s_iw.published = true;
    LOG(2, "imagewriter pap: published as '%s:%s@*'", s_iw.object, IW_PAP_TYPE);
    return 0;
}

const char *atalk_imagewriter_name(void) {
    return s_iw.object;
}

int atalk_imagewriter_set_name(const char *name, char *err, size_t err_len) {
    // NBP's rule, and re-published under the new name first; on failure the
    // old one stays
    if (atalk_nbp_rename(&s_iw.nbp, "printer name", name, IW_PAP_TYPE, ATALK_HOST_IW_PAP_SOCKET, s_iw.published, err,
                         err_len) != 0)
        return -EINVAL;
    snprintf(s_iw.object, sizeof(s_iw.object), "%s", name);
    return 0;
}
