// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// appletalk_printer.c
// Emulated LaserWriter printer service over AppleTalk PAP protocol.

#include "appletalk.h"
#include "appletalk_internal.h"
#include "byteq.h"
#include "common.h"
#include "gs_assert.h"
#include "laserwriter_job.h"
#include "log.h"
#include "pap_server.h"
#include "platform.h"
#include "scheduler.h"
#include "event/event.h"

#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

LOG_CLASS(atalk_printer);

#define PRINTER_STATUS_MAX     255
#define PRINTER_DEFAULT_OBJECT "Virtual LaserWriter"
#define PRINTER_STATUS_IDLE    "status: idle"
#define PRINTER_STATUS_OFFLINE "status: offline" // disabled: not advertised, takes no jobs
#define PRINTER_STATUS_BUSY    "status: print spooler processing job"
#define PRINTER_ENTITY_TYPE    "LaserWriter"
// PAP_SENDDATA_GAP_NS (pap_server.h) is the gap between a frame the printer
// has just sent (an OpenReply, a TRel, a reply to the workstation's read)
// and its next SendData.  A real printer takes far longer between reads;
// issuing the next request in the same instant as the release of the
// previous one reached the LaserWriter driver before its write completion
// had propagated, and it answered the new sequence number with the buffer it
// had already sent (Inside AppleTalk 2e, ch. 10, "Duplicate filtration": a
// new number means new data).
// Spool-only builds: after answering a query, the driver may send bare
// "%%EOF" writes while it decides what to do next; they are ignored while the
// printer waits for the job.  This many in a row means no job is coming, and
// the session is finished.  The bound only has to be past what a driver
// sends between a query and its job (one or two); its equality with
// PAP_MAX_FLOW_QUANTUM is a coincidence, not a relation.
#define PAP_QUERY_PLACEHOLDER_LIMIT 8

// The PostScript markers the spool-only printer answers queries by, found in
// a stream the workstation splits anywhere: one window of the last bytes
// seen, as long as the longest marker, serves all three.  Each had its own
// window and its own copy of the sliding code.
#define PAP_SCAN_WINDOW 32
enum { PAP_MARK_FLUSH = 1u << 0, PAP_MARK_PATCHPREP = 1u << 1, PAP_MARK_FONTLIST = 1u << 2 };

// With the interpreter linked (PLATEN=1) the capture is an optional copy of
// the PostScript beside the PDF; without it the capture is the only output.
#if GS_PLATEN
#define PRINTER_CAPTURE_DEFAULT false
#else
#define PRINTER_CAPTURE_DEFAULT true
#endif

// A job's captured PostScript is held in memory and handed to the platform
// (printer_sink_capture) when the job ends.  It went to a file under /tmp
// -- a path the core has no business naming, and one the browser cannot
// reach.  A job larger than this is aborted, not held.
#ifndef PRINTER_CAPTURE_MAX
#define PRINTER_CAPTURE_MAX (32u * 1024u * 1024u)
#endif

// Kinds of PostScript queries we synthesize replies for (builds without the
// interpreter; with PLATEN=1 a query is a job whose program prints its answer).
typedef enum { PAP_QUERY_NONE = 0, PAP_QUERY_PATCH_STATUS, PAP_QUERY_FONT_LIST } pap_query_mode_t;

// The printer's part of the network: its configuration and status, its
// counters, and a job a closed connection left finishing.
// atalk_printer_register makes it; the network owns it.
struct pap_printer {
    bool enabled;
    char object_name[ATALK_NBP_TEXT_CAP]; // UTF-8
    char status_text[PRINTER_STATUS_MAX + 1];
    uint8_t status_len;
    atalk_nbp_entry_t *nbp_entry;
    uint32_t job_counter;
    bool patch_installed; // True once the PatchPrep procset has been uploaded
    bool capture; // Capture each job's PostScript for the platform
    atalk_printer_stats_t stats;
#if GS_PLATEN
    // A job that outlives its connection.  The LaserWriter 7.0 driver closes
    // the connection the instant its last write (the one carrying EOF) is
    // acknowledged, without waiting for the printer; a LaserWriter has the
    // whole program by then and prints it.  With the interpreter in the
    // page's worker (the ring transport) its FINISHED arrives in host time,
    // long after that close at turbo speed, so the job must not go down with
    // the session: it stays with the bridge, its events go to
    // pap_platen_detached_event, and an OpenConn meanwhile is answered busy.
    // `detached_eof` says the close overtook an unacknowledged feed: the
    // EOF's FINISH goes out at its FED.  `detached_rx` is a last transaction
    // that was complete (it carried the EOF) but still waited for the job's
    // OPENED: it is fed, and finished, when OPENED comes.
    bool detached_job;
    bool detached_eof;
    bool detached_rx_pending;
    uint16_t detached_rx_seq;
    size_t detached_rx_len;
    uint8_t detached_rx[PAP_MAX_FLOW_QUANTUM * PAP_MAX_DATA_SIZE];
#endif
    // The connection whose session holds the printer, or held it last: the
    // one printer takes one workstation at a time, its job's events go to
    // that session, and disabling or restarting the printer ends it.  NULL
    // once that connection is unplugged.
    struct pap_link *client;
};

// Structure tracking a held PAP SendData request while we wait for data to emit.
typedef struct {
    bool in_use;
    ddp_header_t ddp;
    atp_packet_t atp;
} pap_status_credit_t;

// Structure representing the single active PAP session (LaserWriter handles one job at a time).
typedef struct {
    bool active;
    uint8_t conn_id;
    uint8_t client_socket;
    uint8_t client_flow_quantum;
    uint8_t server_flow_quantum;
    uint16_t next_send_seq;
    uint16_t inflight_seq;
    bool awaiting_data;
    bool eof_pending;
    bool blocked_for_reply;
    atalk_socket_addr_t client_addr;
    atp_request_handle_t *send_handle;
    atp_request_handle_t *tickle; // ours to the workstation, while connected
    byteq_t capture; // this job's PostScript, when capturing
    uint32_t job_id;
    size_t bytes_received;
    uint64_t last_activity_ns;
    char pending_reply[PRINTER_STATUS_MAX + 1];
    uint8_t pending_reply_len;
    bool pending_reply_ready;
    char scan[PAP_SCAN_WINDOW]; // the stream's last bytes, for pap_scan
    uint8_t scan_len;
    bool query_detected;
    bool query_waiting_job;
    uint8_t query_placeholder_eofs;
    bool expecting_patch; // Query requested a PatchPrep upload before the job
    bool patch_active; // Currently ingesting a PatchPrep payload
    pap_query_mode_t query_mode;
    bool font_query_detected;
    // The workstation's held reads, a ring.  Embedded rather than allocated:
    // a flow quantum bounds them at eight, a few hundred bytes in all.
    pap_status_credit_t pending_status_reads[PAP_MAX_FLOW_QUANTUM];
    uint8_t pending_status_head;
    uint8_t pending_status_count;
    // Interpreter output (PLATEN=1) waiting for the workstation's read
    // credits, and the end-of-job EOF that follows the last of it.
    byteq_t reply; // bounded by LASERWRITER_OUTPUT_MAX, as the output it drains
    bool reply_eof_pending;
    // One SendData transaction's data (PLATEN=1): the fragments are
    // gathered here and fed to the interpreter as one piece when the
    // transaction completes — at most one flow quantum (PAP_MAX_FLOW_QUANTUM
    // packets of PAP_MAX_DATA_SIZE), the FEED record's bound.
    uint8_t rx[PAP_MAX_FLOW_QUANTUM * PAP_MAX_DATA_SIZE];
    size_t rx_len;
    uint16_t rx_seq; // the SendData sequence the data answered
    bool rx_eof; // the transaction carried the driver's EOF
    bool rx_pending; // gathered data waits for the job's OPENED
} pap_session_t;

typedef struct {
    bool active;
    uint8_t conn_id;
    char text[PRINTER_STATUS_MAX + 1];
    bool payload_sent;
    atalk_socket_addr_t client_addr;
} pap_completion_stream_t;

// The network's, set by atalk_printer_register.
static pap_printer_t *g_printer;

// PAP's part of a machine's connection (atalk_conn_t): the session with that
// Mac, the completion its next status read is owed, and the timers that pace
// the session.
struct pap_link {
    struct atalk_conn *conn; // the connection the session is on
    pap_session_t session;
    pap_completion_stream_t completion;
    atalk_timer_t gap_timer; // the deferred SendData (pap_schedule_senddata)
    atalk_timer_t idle_timer; // the connection timer (pap_idle_cb)
};

// Forward declarations for helper routines.
static void pap_session_reset(pap_link_t *pap);
static void pap_printer_set_status_fmt(const char *fmt, ...)
#ifdef __GNUC__
    __attribute__((format(printf, 1, 2)))
#endif
    ;
static void pap_printer_set_status_idle(void);
static int pap_build_status_payload(uint8_t socket_id, uint8_t flow_quantum, uint16_t result_code, uint8_t *out,
                                    size_t out_max);
static void pap_session_finish(pap_link_t *pap, bool success, const char *reason, bool notify_client);
static void pap_session_abort(pap_link_t *pap, const char *reason);
#if GS_PLATEN
static bool pap_platen_detach_job(pap_link_t *pap, bool clean_close);
static void pap_platen_forget_detached(void);
static void pap_platen_detached_event(pap_link_t *pap, laserwriter_event_t event, const char *detail);
#endif
static void pap_capture_deliver(pap_session_t *sess, uint32_t job_id, bool complete);
static void pap_update_progress_status(pap_link_t *pap);
static void pap_session_record_activity(pap_link_t *pap);
#if !GS_PLATEN
static void pap_queue_postscript_reply(pap_link_t *pap, const char *text);
static unsigned pap_scan(pap_session_t *sess, const uint8_t *data, int len);
static bool pap_consume_query_eof(pap_link_t *pap, pap_session_t *sess);
static void pap_handle_patch_complete(pap_link_t *pap, pap_session_t *sess);
static bool pap_finalize_job(pap_link_t *pap, const char *reason);
static void pap_queue_font_list_reply(pap_link_t *pap);
static bool pap_fragment_is_placeholder_eof(const atp_response_fragment_t *fragment);
#endif
static void pap_status_queue_reset(pap_link_t *pap);
static bool pap_status_queue_enqueue(pap_link_t *pap, const ddp_header_t *ddp, const atp_packet_t *atp);
static pap_status_credit_t *pap_status_queue_head(pap_link_t *pap);
static void pap_status_queue_pop(pap_link_t *pap);
static void pap_status_queue_drain(pap_link_t *pap, const char *text, bool eof_on_last);
static bool pap_try_deliver_pending_reply(pap_link_t *pap);
#if GS_PLATEN
static void pap_reply_bytes_append(pap_link_t *pap, const uint8_t *data, size_t len);
static void pap_platen_pull_output(pap_link_t *pap);
static void pap_platen_ingest_fragment(pap_link_t *pap, pap_session_t *sess, const atp_response_fragment_t *fragment);
static void pap_platen_transaction_done(pap_link_t *pap, pap_session_t *sess, uint16_t seq);
static void pap_platen_flush_rx(pap_link_t *pap, pap_session_t *sess);
static void pap_platen_finalize_job(pap_link_t *pap);
static void pap_platen_event(laserwriter_event_t event, const char *detail, void *ctx);
#endif
static int pap_append_crlf(const char *text, char *out, size_t out_len);
static void pap_completion_set(pap_link_t *pap, uint8_t conn_id, const char *text, const atalk_socket_addr_t *addr);
static void pap_completion_clear(pap_link_t *pap);
static void pap_close_request_complete(atp_request_handle_t *handle, atp_request_result_t result, void *ctx);
static void pap_issue_close_conn(pap_link_t *pap, uint8_t conn_id, const atalk_socket_addr_t *addr);
static void pap_log_session_state(pap_link_t *pap, const char *tag);
static void pap_send_data_response(const ddp_header_t *ddp, atp_packet_t *atp, uint8_t conn_id, const uint8_t *payload,
                                   int len, bool set_eof);
static bool pap_issue_senddata_request(pap_link_t *pap);
static void pap_schedule_senddata(pap_link_t *pap);
static void pap_cancel_senddata(pap_link_t *pap);
static void pap_senddata_gap_cb(void *source, uint64_t data);
static void pap_handle_data_fragment(const atp_response_fragment_t *fragment, void *ctx);
static void pap_handle_data_complete(atp_request_handle_t *handle, atp_request_result_t result, void *ctx);
static void pap_handle_open(pap_link_t *pap, const ddp_header_t *ddp, atp_packet_t *atp);
static void pap_handle_send_status(const ddp_header_t *ddp, atp_packet_t *atp);
static void pap_handle_close_conn(pap_link_t *pap, const ddp_header_t *ddp, atp_packet_t *atp);
static void pap_handle_status_read(pap_link_t *pap, const ddp_header_t *ddp, atp_packet_t *atp);
static void pap_handle_tickle(pap_link_t *pap, const ddp_header_t *ddp, const atp_packet_t *atp);
static void pap_socket_request_handler(const ddp_header_t *ddp, atp_packet_t *request, void *ctx);
static const char *pap_func_name(uint8_t func);
static void pap_format_request_detail(char *dst, size_t dst_len, uint8_t func, const atp_packet_t *packet);

// -- Deferred SendData ------------------------------------------------------
// Every SendData the printer issues goes through here, so none leaves in the
// same instant as the frame that preceded it (see PAP_SENDDATA_GAP_NS).

static void pap_idle_cb(void *source, uint64_t data);

static void pap_senddata_gap_cb(void *source, uint64_t data) {
    (void)data;
    pap_link_t *pap = (pap_link_t *)((char *)source - offsetof(pap_link_t, gap_timer));
    pap_issue_senddata_request(pap);
}

static void pap_schedule_senddata(pap_link_t *pap) {
    scheduler_t *sched = atalk_scheduler(pap->conn);
    if (!sched) {
        pap_issue_senddata_request(pap);
        return;
    }
    atalk_timer_arm(&pap->gap_timer, 0, PAP_SENDDATA_GAP_NS);
}

static void pap_cancel_senddata(pap_link_t *pap) {
    atalk_timer_cancel_all(&pap->gap_timer);
}

// Forgets the query state machine -- all of it at a job's end; all but the
// PatchPrep expectation when a query's EOF is consumed (the upload it asked
// for comes next).  Four copies each reset their own subset of it.
static void pap_query_reset(pap_session_t *sess, bool keep_patch) {
    sess->query_detected = false;
    sess->query_waiting_job = false;
    sess->query_placeholder_eofs = 0;
    sess->query_mode = PAP_QUERY_NONE;
    sess->font_query_detected = false;
    sess->scan_len = 0;
    if (!keep_patch) {
        sess->expecting_patch = false;
        sess->patch_active = false;
    }
}

// Resets the active session, canceling pending ATP requests and dropping the capture.
static void pap_session_reset(pap_link_t *pap) {
    pap_cancel_senddata(pap);
    if (pap->session.send_handle) {
        atp_request_cancel(pap->session.send_handle);
        pap->session.send_handle = NULL;
    }
    if (pap->session.tickle) {
        atp_request_cancel(pap->session.tickle);
        pap->session.tickle = NULL;
    }
    byteq_free(&pap->session.capture);
    // A connection that goes away mid-job takes its interpreter with it --
    // unless the job was detached at a clean close (its data is complete)
#if GS_PLATEN
    if (!g_printer->detached_job)
#endif
        laserwriter_job_abort();
    byteq_free(&pap->session.reply);
    pap->session.reply_eof_pending = false;
    pap->session.rx_len = 0;
    pap->session.rx_seq = 0;
    pap->session.rx_eof = false;
    pap->session.rx_pending = false;
    pap->session.active = false;
    pap->session.awaiting_data = false;
    pap->session.eof_pending = false;
    pap->session.blocked_for_reply = false;
    pap->session.conn_id = 0;
    pap->session.client_socket = 0;
    pap->session.client_flow_quantum = 0;
    pap->session.server_flow_quantum = PAP_MAX_FLOW_QUANTUM;
    pap->session.next_send_seq = 1;
    pap->session.inflight_seq = 0;
    pap->session.client_addr.net = 0;
    pap->session.client_addr.node = 0;
    pap->session.client_addr.socket = 0;
    pap->session.job_id = 0;
    pap->session.bytes_received = 0;
    pap->session.last_activity_ns = 0;
    atalk_timer_cancel_all(&pap->idle_timer);
    pap->session.pending_reply[0] = '\0';
    pap->session.pending_reply_len = 0;
    pap->session.pending_reply_ready = false;
    pap_query_reset(&pap->session, false);
    pap_status_queue_reset(pap);
}

// Updates the status string with formatted text (truncated to the PAP maximum).
static void pap_printer_set_status_fmt(const char *fmt, ...) {
    char buffer[PRINTER_STATUS_MAX + 1];
    va_list ap;
    va_start(ap, fmt);
    int written = vsnprintf(buffer, sizeof(buffer), fmt, ap);
    va_end(ap);
    if (written < 0)
        return;
    if (written > PRINTER_STATUS_MAX)
        written = PRINTER_STATUS_MAX;
    buffer[written] = '\0';
    bool changed = strcmp(buffer, g_printer->status_text) != 0;
    memcpy(g_printer->status_text, buffer, (size_t)written + 1);
    g_printer->status_len = (uint8_t)written;
    // The page's status bar shows what the printer is doing: announced on
    // a change only (a job's status is re-set on every acknowledgement)
    if (changed)
        event_emit_text(GS_EVENT_NOTIFY, "printer_status", "status", g_printer->status_text);
}

// Sets the status string to the default idle message.
static void pap_printer_set_status_idle(void) {
    pap_printer_set_status_fmt("%s", PRINTER_STATUS_IDLE);
}

// Sets the status string to the disabled message, so a disabled printer is
// told apart from one that is ready with nothing to do.
static void pap_printer_set_status_offline(void) {
    pap_printer_set_status_fmt("%s", PRINTER_STATUS_OFFLINE);
}

// Sets the status string for the printer's state when no job runs: idle, or
// offline while disabled.
static void pap_printer_set_status_resting(void) {
    if (g_printer->enabled)
        pap_printer_set_status_idle();
    else
        pap_printer_set_status_offline();
}

// Builds the OpenConn/Status reply payload per PAP spec.
static int pap_build_status_payload(uint8_t socket_id, uint8_t flow_quantum, uint16_t result_code, uint8_t *out,
                                    size_t out_max) {
    if (!out || out_max < (size_t)(5 + g_printer->status_len))
        return -1;
    pap_status_prefix(out, socket_id, flow_quantum, result_code);
    out[4] = g_printer->status_len;
    if (g_printer->status_len > 0)
        memcpy(&out[5], g_printer->status_text, g_printer->status_len);
    return (int)(5 + g_printer->status_len);
}

// Records recent activity to keep the connection timer alive.
static void pap_session_record_activity(pap_link_t *pap) {
    if (!pap->session.active)
        return;
    pap->session.last_activity_ns = atalk_now_ns(pap->conn);
}

// Terminates the active session, optionally notifying the workstation beforehand.
static void pap_session_finish(pap_link_t *pap, bool success, const char *reason, bool notify_client) {
    if (!pap->session.active) {
        pap_session_reset(pap);
        return;
    }

    pap_log_session_state(pap, success ? "finish-success" : "finish-abort");

    uint32_t job_id = pap->session.job_id;
    uint8_t closing_conn = pap->session.conn_id;
    atalk_socket_addr_t closing_addr = pap->session.client_addr;
    size_t bytes = pap->session.bytes_received;

    LOG(success ? 2 : 1, "pap: job %u %s (%s)", job_id, success ? "complete" : "aborted", reason ? reason : "done");
    if (!success)
        g_printer->stats.aborts++;
    LOG(10, "pap: session finish: conn=%u bytes=%zu notify=%d", closing_conn, bytes, notify_client ? 1 : 0);
    pap_capture_deliver(&pap->session, job_id, success);

    const char *final_msg = PRINTER_STATUS_IDLE;

    if (notify_client && closing_conn && closing_addr.socket != 0)
        pap_issue_close_conn(pap, closing_conn, &closing_addr);

    pap_status_queue_drain(pap, final_msg, true);

    if (closing_conn)
        pap_completion_set(pap, closing_conn, final_msg, &pap->session.client_addr);

#if GS_PLATEN
    // A clean close after the EOF leaves the job to finish on its own
    bool detached = pap_platen_detach_job(pap, success);
#endif
    pap_session_reset(pap);
    if (!g_printer->enabled) {
        pap_printer_set_status_offline();
        return;
    }
#if GS_PLATEN
    if (detached) {
        pap_update_progress_status(pap);
        return;
    }
#endif
    pap_printer_set_status_fmt("%s", final_msg);
}

// Convenience helper to abort the session with an error message.
static void pap_session_abort(pap_link_t *pap, const char *reason) {
    pap_session_finish(pap, false, reason, true);
}

// Hand what was captured to the platform, and start the next job empty.
static void pap_capture_deliver(pap_session_t *sess, uint32_t job_id, bool complete) {
    if (byteq_len(&sess->capture)) {
        printer_capture_t cap = {.log_gate = &log_gate_atalk_printer,
                                 .printer = "LaserWriter",
                                 .slug = NULL, // as the LaserWriter's documents: no prefix
                                 .job_id = job_id,
                                 .ext = "ps",
                                 .data = byteq_data(&sess->capture),
                                 .len = byteq_len(&sess->capture),
                                 .complete = complete};
        LOG(3, "pap: job %u captured (%zu bytes)", (unsigned)job_id, cap.len);
        g_printer->stats.captures++;
        g_printer->stats.last_capture = cap.len;
        printer_sink_capture(&cap);
    }
    byteq_clear(&sess->capture);
}

// Capture the fragment, or abort a job grown past what is held.
static bool pap_capture_fragment(pap_link_t *pap, pap_session_t *sess, const uint8_t *data, size_t len) {
    if (byteq_append(&sess->capture, data, len, PRINTER_CAPTURE_MAX))
        return true;
    byteq_clear(&sess->capture); // nothing of a job too large is handed over
    pap_session_abort(pap, "job too large");
    return false;
}

// Updates the status string with the current job progress.
static void pap_update_progress_status(pap_link_t *pap) {
#if GS_PLATEN
    if (!pap->session.active && !g_printer->detached_job)
        return;
#else
    if (!pap->session.active)
        return;
#endif
#if GS_PLATEN
    // Composed from the interpreter's facts: the job name and pages shown so far
    char text[PRINTER_STATUS_MAX + 1];
    laserwriter_job_status(text, sizeof(text));
    pap_printer_set_status_fmt("%s", text);
#else
    pap_printer_set_status_fmt("%s", PRINTER_STATUS_BUSY);
#endif
}

// The connection timer: a session idle for PAP_SESSION_TIMEOUT_NS is aborted.
// It fires on the guest clock, armed when the connection opens and re-armed
// for what is left of the interval -- the timeout was checked only when the
// next PAP packet arrived, so a workstation that vanished held the printer
// for ever.
static void pap_idle_cb(void *source, uint64_t data) {
    (void)data;
    pap_link_t *pap = (pap_link_t *)((char *)source - offsetof(pap_link_t, idle_timer));
    if (!pap->session.active)
        return;
    uint64_t idle = atalk_now_ns(pap->conn) - pap->session.last_activity_ns;
    if (idle >= PAP_SESSION_TIMEOUT_NS) {
        LOG(1, "pap: connection timeout for job %u", pap->session.job_id);
        pap_session_abort(pap, "connection timeout");
        return;
    }
    atalk_timer_arm(&pap->idle_timer, 0, PAP_SESSION_TIMEOUT_NS - idle);
}

#if !GS_PLATEN

// Queues a short reply string (e.g., PostScript '=' output) for delivery over the status channel.
static void pap_queue_postscript_reply(pap_link_t *pap, const char *text) {
    if (!text || !pap->session.active)
        return;
    size_t len = strlen(text);
    if (len > PRINTER_STATUS_MAX)
        len = PRINTER_STATUS_MAX;
    memcpy(pap->session.pending_reply, text, len);
    pap->session.pending_reply[len] = '\0';
    pap->session.pending_reply_len = (uint8_t)len;
    pap->session.pending_reply_ready = true;
    pap->session.blocked_for_reply = true;
    LOG(2, "pap: queued synthetic PostScript reply '%s'", pap->session.pending_reply);
    pap_log_session_state(pap, "queue-reply");
    pap_try_deliver_pending_reply(pap);
}

// Queues a newline-delimited list of built-in fonts for font queries.
static void pap_queue_font_list_reply(pap_link_t *pap) {
    static const char *k_font_names[] = {"Courier",
                                         "Courier-Bold",
                                         "Courier-Oblique",
                                         "Courier-BoldOblique",
                                         "Helvetica",
                                         "Helvetica-Bold",
                                         "Helvetica-Oblique",
                                         "Helvetica-BoldOblique",
                                         "Times-Roman",
                                         "Times-Bold",
                                         "Times-Italic",
                                         "Times-BoldItalic",
                                         "Symbol",
                                         "*"};
    char buffer[PRINTER_STATUS_MAX + 1];
    size_t offset = 0;
    size_t total = sizeof(k_font_names) / sizeof(k_font_names[0]);
    for (size_t i = 0; i < total; i++) {
        const char *name = k_font_names[i];
        size_t name_len = strlen(name);
        if (name_len == 0)
            continue;
        if (offset + name_len >= sizeof(buffer))
            break;
        memcpy(&buffer[offset], name, name_len);
        offset += name_len;
        if (i + 1 < total && offset + 1 < sizeof(buffer))
            buffer[offset++] = '\n';
    }
    if (offset >= sizeof(buffer))
        offset = sizeof(buffer) - 1;
    buffer[offset] = '\0';
    LOG(2, "pap: queued synthetic font list reply (%zu bytes)", offset);
    pap_queue_postscript_reply(pap, buffer);
}

static const struct {
    const char *text;
    unsigned mark;
} k_pap_marks[] = {
    {"= flush",               PAP_MARK_FLUSH    },
    {"PatchPrep",             PAP_MARK_PATCHPREP},
    {"%%?BeginFontListQuery", PAP_MARK_FONTLIST },
};

// Feeds bytes through the window; returns the markers that end in them.
static unsigned pap_scan(pap_session_t *sess, const uint8_t *data, int len) {
    unsigned found = 0;
    for (int i = 0; data && i < len; i++) {
        if (sess->scan_len == sizeof(sess->scan)) {
            memmove(sess->scan, sess->scan + 1, sizeof(sess->scan) - 1);
            sess->scan_len--;
        }
        sess->scan[sess->scan_len++] = (char)data[i];
        for (size_t k = 0; k < sizeof(k_pap_marks) / sizeof(k_pap_marks[0]); k++) {
            size_t n = strlen(k_pap_marks[k].text);
            if (sess->scan_len >= n && memcmp(sess->scan + sess->scan_len - n, k_pap_marks[k].text, n) == 0)
                found |= k_pap_marks[k].mark;
        }
    }
    return found;
}

// Consumes the EOF from the query handshake so the workstation can submit the real job.
static bool pap_consume_query_eof(pap_link_t *pap, pap_session_t *sess) {
    if (!sess || !sess->query_waiting_job)
        return false;
    LOG(2, "pap: query handshake complete, awaiting real job");
    pap_query_reset(sess, true);
    sess->eof_pending = false;
    sess->bytes_received = 0;
    byteq_clear(&sess->capture); // the real job replaces the query
    if (sess->active && !sess->blocked_for_reply)
        pap_schedule_senddata(pap);
    return true;
}

// Handles the completion of a PatchPrep upload without terminating the session.
static void pap_handle_patch_complete(pap_link_t *pap, pap_session_t *sess) {
    if (!sess)
        return;
    LOG(2, "pap: PatchPrep upload complete; retaining session for job");
    sess->eof_pending = false;
    sess->bytes_received = 0;
    pap_query_reset(sess, false);
    g_printer->patch_installed = true;
    // LaserWriter returns "1" after PatchPrep installs so the Mac skips re-sending it
    pap_queue_postscript_reply(pap, "1");
    byteq_clear(&sess->capture); // the real job replaces the PatchPrep upload
    if (sess->active && !sess->blocked_for_reply)
        pap_schedule_senddata(pap);
}

// Hands over the capture, reports completion, and primes the session for another job.
static bool pap_finalize_job(pap_link_t *pap, const char *reason) {
    pap_session_t *sess = &pap->session;
    if (!sess->active)
        return false;

    uint32_t completed_job = sess->job_id;
    LOG(2, "pap: job %u complete (%s)", completed_job, reason ? reason : "done");
    g_printer->stats.jobs++;
    pap_capture_deliver(sess, completed_job, true);

    pap_printer_set_status_idle();
    pap_status_queue_drain(pap, PRINTER_STATUS_IDLE, false);

    sess->pending_reply_ready = false;
    sess->blocked_for_reply = false;
    sess->pending_reply[0] = '\0';
    sess->eof_pending = false;
    sess->bytes_received = 0;
    pap_query_reset(sess, false);

    sess->job_id = ++g_printer->job_counter;
    LOG(4, "pap: prepared for next job %u", sess->job_id);
    return true;
}

// Returns true when the fragment payload is just a "%%EOF" marker (optionally CR/LF).
// Only asked while the printer waits for the job after a query, and only of
// an EOF-flagged write of five or six bytes: a real document's closing
// %%EOF comes after its body, whose first byte ends the wait.
static bool pap_fragment_is_placeholder_eof(const atp_response_fragment_t *fragment) {
    if (!fragment || fragment->data_len < 5 || fragment->data_len > 6)
        return false;
    const uint8_t *d = fragment->data;
    if (!d)
        return false;
    if (d[0] != '%' || d[1] != '%' || d[2] != 'E' || d[3] != 'O' || d[4] != 'F')
        return false;
    if (fragment->data_len == 6 && d[5] != '\r' && d[5] != '\n')
        return false;
    return true;
}

#endif // !GS_PLATEN

// Clears all queued SendData credits for the active session.
static void pap_status_queue_reset(pap_link_t *pap) {
    memset(pap->session.pending_status_reads, 0, sizeof(pap->session.pending_status_reads));
    pap->session.pending_status_head = 0;
    pap->session.pending_status_count = 0;
}

// Stores a SendData request so we can answer it when data becomes available.
static bool pap_status_queue_enqueue(pap_link_t *pap, const ddp_header_t *ddp, const atp_packet_t *atp) {
    if (!ddp || !atp)
        return false;
    if (pap->session.pending_status_count >= PAP_MAX_FLOW_QUANTUM)
        return false;
    uint8_t idx =
        (uint8_t)((pap->session.pending_status_head + pap->session.pending_status_count) % PAP_MAX_FLOW_QUANTUM);
    pap_status_credit_t *slot = &pap->session.pending_status_reads[idx];
    slot->in_use = true;
    slot->ddp = *ddp;
    slot->atp = atp_packet_header_only(atp);
    pap->session.pending_status_count++;
    pap_log_session_state(pap, "queue-status");
    return true;
}

// Returns the oldest queued SendData credit, or NULL when none exist.
static pap_status_credit_t *pap_status_queue_head(pap_link_t *pap) {
    if (pap->session.pending_status_count == 0)
        return NULL;
    return &pap->session.pending_status_reads[pap->session.pending_status_head];
}

// Removes the oldest queued SendData credit from the list.
static void pap_status_queue_pop(pap_link_t *pap) {
    if (pap->session.pending_status_count == 0)
        return;
    pap_status_credit_t *slot = &pap->session.pending_status_reads[pap->session.pending_status_head];
    memset(slot, 0, sizeof(*slot));
    pap->session.pending_status_head = (uint8_t)((pap->session.pending_status_head + 1) % PAP_MAX_FLOW_QUANTUM);
    pap->session.pending_status_count--;
}

// Copies a status or reply string into `out` with the CRLF a PAP read's
// text ends in; returns the bytes to send (0 for an empty string).
static int pap_append_crlf(const char *text, char *out, size_t out_len) {
    if (!out || out_len == 0)
        return 0;
    if (!text || !*text) {
        out[0] = '\0';
        return 0;
    }
    int len = snprintf(out, out_len, "%s\r\n", text);
    if (len < 0)
        len = 0;
    // snprintf returns what it would have written; cut short, the buffer holds
    // one byte less and a NUL -- which the old clamp sent as payload.
    if ((size_t)len >= out_len)
        len = (int)out_len - 1;
    return len;
}

#if GS_PLATEN

// Queues interpreter output for the workstation's read credits.  It drains
// the job's output queue, and is bounded as that is; it grew without bound.
static void pap_reply_bytes_append(pap_link_t *pap, const uint8_t *data, size_t len) {
    if (data && len && !byteq_append(&pap->session.reply, data, len, LASERWRITER_OUTPUT_MAX))
        LOG(1, "pap: dropping %zu reply bytes (past %u, or out of memory)", len, LASERWRITER_OUTPUT_MAX);
}

// Moves everything the interpreter wrote since the last pull into the
// reply queue and tries to send it on the queued credits.
static void pap_platen_pull_output(pap_link_t *pap) {
    uint8_t chunk[PAP_MAX_DATA_SIZE];
    size_t n;
    bool any = false;
    while ((n = laserwriter_job_read_output(chunk, sizeof(chunk))) > 0) {
        pap_reply_bytes_append(pap, chunk, n);
        any = true;
    }
    if (any) {
        LOG(2, "pap: interpreter output queued (%zu bytes pending, %u credits)", byteq_len(&pap->session.reply),
            (unsigned)pap->session.pending_status_count);
        pap_try_deliver_pending_reply(pap);
    }
}

// Sends queued interpreter output on the pending SendData credits, at most
// one PAP data unit per credit, with EOF on the unit that ends a finished
// job's output (an empty one when nothing is left to say).
static bool pap_try_deliver_pending_reply(pap_link_t *pap) {
    bool sent = false;
    while (byteq_len(&pap->session.reply) > 0 || pap->session.reply_eof_pending) {
        pap_status_credit_t *credit = pap_status_queue_head(pap);
        if (!credit)
            break;
        size_t n = byteq_len(&pap->session.reply);
        if (n > PAP_MAX_DATA_SIZE)
            n = PAP_MAX_DATA_SIZE;
        bool last = n == byteq_len(&pap->session.reply);
        bool eof = last && pap->session.reply_eof_pending;
        LOG(2, "PAP -> Mac StatusData conn=%u bytes=%zu eof=%d source=interpreter", (unsigned)credit->atp.user[0], n,
            eof ? 1 : 0);
        pap_send_data_response(&credit->ddp, &credit->atp, credit->atp.user[0], byteq_data(&pap->session.reply), (int)n,
                               eof);
        pap_status_queue_pop(pap);
        byteq_consume(&pap->session.reply, n);
        if (eof)
            pap->session.reply_eof_pending = false;
        sent = true;
    }
    if (!sent)
        return false;
    // The next SendData is issued by the interpreter's events (OPENED,
    // FED, FINISHED), never by a delivery: a read must not go out while a
    // feed is unacknowledged.
    pap_log_session_state(pap, "deliver-reply");
    return true;
}

#else // !GS_PLATEN

// Sends a stored reply string out on the oldest pending SendData credit.
static bool pap_try_deliver_pending_reply(pap_link_t *pap) {
    if (!pap->session.pending_reply_ready)
        return false;
    pap_status_credit_t *credit = pap_status_queue_head(pap);
    if (!credit)
        return false;
    char line[PRINTER_STATUS_MAX + 3];
    int len = pap_append_crlf(pap->session.pending_reply, line, sizeof(line));
    LOG(2, "PAP -> Mac StatusData conn=%u bytes=%d source=postscript-reply", (unsigned)credit->atp.user[0], len);
    pap_send_data_response(&credit->ddp, &credit->atp, credit->atp.user[0], (len > 0) ? (const uint8_t *)line : NULL,
                           len, false);
    pap_status_queue_pop(pap);
    pap->session.pending_reply_ready = false;
    pap->session.blocked_for_reply = false;
    pap_log_session_state(pap, "deliver-reply");
    if (pap->session.active && !pap->session.awaiting_data)
        pap_schedule_senddata(pap);
    return true;
}

#endif // GS_PLATEN

// Flushes queued SendData credits with a specific text (or EOF) before teardown.
static void pap_status_queue_drain(pap_link_t *pap, const char *text, bool eof_on_last) {
    uint8_t queued = pap->session.pending_status_count;
    LOG(4, "pap: draining %u status credits (eof_on_last=%d) text='%s'", (unsigned)queued, eof_on_last ? 1 : 0,
        text ? text : "<empty>");
    char line[PRINTER_STATUS_MAX + 3];
    int len = pap_append_crlf(text, line, sizeof(line));
    while (true) {
        pap_status_credit_t *credit = pap_status_queue_head(pap);
        if (!credit)
            break;
        LOG(2, "PAP -> Mac StatusData conn=%u bytes=%d source=drain", (unsigned)credit->atp.user[0], len);
        pap_send_data_response(&credit->ddp, &credit->atp, credit->atp.user[0],
                               (len > 0) ? (const uint8_t *)line : NULL, len,
                               eof_on_last && (pap->session.pending_status_count == 1));
        pap_status_queue_pop(pap);
    }
}

// Logs the result of a CloseConn ATP request.  The connection id travels in
// the context pointer itself: an allocated one leaked whenever an unplug
// dropped the request without completing it.
static void pap_close_request_complete(atp_request_handle_t *handle, atp_request_result_t result, void *ctx) {
    (void)handle;
    LOG(3, "pap: CloseConn complete conn=%u result=%d", (unsigned)(uintptr_t)ctx, (int)result);
}

// Sends a CloseConn request to prompt the workstation to tear down the session.
static void pap_issue_close_conn(pap_link_t *pap, uint8_t conn_id, const atalk_socket_addr_t *addr) {
    if (!addr || addr->socket == 0 || conn_id == 0)
        return;
    static const atp_request_callbacks_t callbacks = {.on_complete = pap_close_request_complete};
    atp_request_handle_t *handle =
        pap_submit_close_conn(pap->conn, addr, ATALK_HOST_PAP_SOCKET, conn_id, &callbacks, (void *)(uintptr_t)conn_id);
    if (!handle) {
        LOG(1, "pap: failed to submit CloseConn request for conn=%u", (unsigned)conn_id);
        return;
    }
    LOG(2, "pap: issued CloseConn conn=%u dstSock=%u", (unsigned)conn_id, (unsigned)addr->socket);
}

static void pap_completion_set(pap_link_t *pap, uint8_t conn_id, const char *text, const atalk_socket_addr_t *addr) {
    if (!text || conn_id == 0)
        return;
    size_t len = strlen(text);
    if (len > PRINTER_STATUS_MAX)
        len = PRINTER_STATUS_MAX;
    memcpy(pap->completion.text, text, len);
    pap->completion.text[len] = '\0';
    pap->completion.conn_id = conn_id;
    pap->completion.payload_sent = false;
    if (addr)
        pap->completion.client_addr = *addr;
    else
        memset(&pap->completion.client_addr, 0, sizeof(pap->completion.client_addr));
    pap->completion.active = true;
    LOG(2, "pap: queued completion reply for conn=%u", conn_id);
}

static void pap_completion_clear(pap_link_t *pap) {
    memset(&pap->completion, 0, sizeof(pap->completion));
}

// Emits a snapshot of the current session state to aid ATP/PAP debugging.
static void pap_log_session_state(pap_link_t *pap, const char *tag) {
    if (!pap->session.active)
        return;
    LOG(5,
        "pap: state[%s] conn=%u job=%u awaiting=%d blocked=%d pendingCredits=%u inflightSeq=%u eofPending=%d "
        "replyReady=%d bytes=%zu",
        tag ? tag : "-", (unsigned)pap->session.conn_id, (unsigned)pap->session.job_id,
        pap->session.awaiting_data ? 1 : 0, pap->session.blocked_for_reply ? 1 : 0,
        (unsigned)pap->session.pending_status_count, (unsigned)pap->session.inflight_seq,
        pap->session.eof_pending ? 1 : 0, pap->session.pending_reply_ready ? 1 : 0, pap->session.bytes_received);
}

// Returns a readable label for a PAP function code or NULL when unknown.
// The spec's names (Inside AppleTalk, PAP).  SendData runs both ways: the
// printer sends it to read the job, and the workstation sends it to read
// the printer's output (query answers, the job's status text); the trace
// used to call the second "StatusRead", a name the spec does not have.
static const char *pap_func_name(uint8_t func) {
    switch (func) {
    case PAP_FUNC_OPEN:
        return "OpenConn";
    case PAP_FUNC_SEND_STATUS:
        return "SendStatus";
    case PAP_FUNC_CLOSE:
        return "CloseConn";
    case PAP_FUNC_SENDDATA:
        return "SendData";
    case PAP_FUNC_TICKLE:
        return "Tickle";
    case PAP_FUNC_OPEN_REPLY:
        return "OpenConnReply";
    case PAP_FUNC_CLOSE_REPLY:
        return "CloseConnReply";
    case PAP_FUNC_STATUS:
        return "Status";
    case PAP_FUNC_DATA:
        return "Data";
    default:
        return NULL;
    }
}

// Builds a short suffix with request-specific PAP fields for tracing.
static void pap_format_request_detail(char *dst, size_t dst_len, uint8_t func, const atp_packet_t *packet) {
    if (!dst || dst_len == 0) {
        return;
    }
    dst[0] = '\0';
    if (!packet)
        return;
    switch (func) {
    case PAP_FUNC_OPEN:
        if (packet->data_len >= 2) {
            uint8_t client_sock = packet->data[0];
            uint8_t flow = packet->data[1] ? packet->data[1] : PAP_MAX_FLOW_QUANTUM;
            if (packet->data_len >= 4) {
                uint8_t status_sock = packet->data[2];
                uint8_t status_interval = packet->data[3];
                snprintf(dst, dst_len, "; clientSock=%u flowQuantum=%u statusSock=%u statusInterval=%u",
                         (unsigned)client_sock, (unsigned)flow, (unsigned)status_sock, (unsigned)status_interval);
            } else {
                snprintf(dst, dst_len, "; clientSock=%u flowQuantum=%u", (unsigned)client_sock, (unsigned)flow);
            }
        }
        break;
    default:
        break;
    }
}

static void pap_send_data_response(const ddp_header_t *ddp, atp_packet_t *atp, uint8_t conn_id, const uint8_t *payload,
                                   int len, bool set_eof) {
    uint8_t user[4] = {conn_id, PAP_FUNC_DATA, set_eof ? 1 : 0, 0};
    atp_response_packet_desc_t desc = {
        .payload = payload, .payload_len = (len > 0) ? len : 0, .user = user, .sts = false, .eom = true};
    atp_responder_send_packets(ddp, atp, &desc, 1);
}

// Issues a PAP SendData request (PAPRead) to pull PostScript from the workstation.
static bool pap_issue_senddata_request(pap_link_t *pap) {
    if (!pap->session.active) {
        LOG(6, "pap: skipping SendData issue (session inactive)");
        return false;
    }
    if (pap->session.awaiting_data) {
        LOG(6, "pap: skipping SendData issue (awaiting response for seq=%u)", (unsigned)pap->session.inflight_seq);
        return false;
    }
    if (pap->session.blocked_for_reply) {
        LOG(6, "pap: skipping SendData issue (blocked_for_reply pendingCredits=%u)",
            (unsigned)pap->session.pending_status_count);
        return false;
    }

    uint16_t seq = pap_take_seq(&pap->session.next_send_seq);
    atp_request_callbacks_t callbacks = {.on_response = pap_handle_data_fragment,
                                         .on_complete = pap_handle_data_complete};
    pap->session.send_handle =
        pap_submit_senddata(pap->conn, &pap->session.client_addr, ATALK_HOST_PAP_SOCKET, pap->session.conn_id,
                            pap->session.server_flow_quantum, seq, PAP_SENDDATA_RETRY_FOREVER, &callbacks, pap);
    if (!pap->session.send_handle) {
        LOG(1, "pap: failed to submit SendData request");
        pap_session_abort(pap, "senddata submit");
        return false;
    }

    pap->session.awaiting_data = true;
    pap->session.inflight_seq = seq;
    pap_session_record_activity(pap);
    LOG(2, "pap: SendData conn=%u seq=%u quantum=%u pendingCredits=%u", pap->session.conn_id, seq,
        (unsigned)pap->session.server_flow_quantum, (unsigned)pap->session.pending_status_count);
    pap_log_session_state(pap, "senddata-issue");
    return true;
}

// ATP response callback that captures (and, with the interpreter, feeds) each data fragment.
// `ctx` is the session's link.
static void pap_handle_data_fragment(const atp_response_fragment_t *fragment, void *ctx) {
    pap_link_t *pap = ctx;
    pap_session_t *sess = pap ? &pap->session : NULL;
    if (!sess || !sess->active || !fragment)
        return;
    pap_session_record_activity(pap);
    LOG(5, "pap: fragment seq=%u len=%d dup=%d eom=%d sts=%d bitmapRemaining=0x%02X", (unsigned)fragment->seq,
        fragment->data_len, fragment->duplicate ? 1 : 0, fragment->eom ? 1 : 0, fragment->sts ? 1 : 0,
        (unsigned)fragment->bitmap_remaining);
    if (fragment->data && fragment->data_len > 0 && LOG_ENABLED(10)) {
        // Show first 32 bytes of fragment content at level 10 (built only then)
        char preview[100];
        int plen = fragment->data_len > 32 ? 32 : fragment->data_len;
        int ppos = 0;
        for (int i = 0; i < plen && ppos < (int)sizeof(preview) - 4; i++) {
            uint8_t ch = fragment->data[i];
            if (ch >= 0x20 && ch < 0x7F)
                preview[ppos++] = (char)ch;
            else
                preview[ppos++] = '.';
        }
        preview[ppos] = '\0';
        LOG(10, "pap: fragment content[%d]: '%s'%s", fragment->data_len, preview, fragment->data_len > 32 ? "..." : "");
    }
    if (fragment->duplicate)
        return;
#if GS_PLATEN
    // Every byte goes to the interpreter as it arrived; no query heuristics
    pap_platen_ingest_fragment(pap, sess, fragment);
#else
    bool placeholder_eof = false;
    if (sess->query_waiting_job && fragment->user[2])
        placeholder_eof = pap_fragment_is_placeholder_eof(fragment);

    unsigned marks = pap_scan(sess, fragment->data, fragment->data_len);
    bool patch_token = (marks & PAP_MARK_PATCHPREP) != 0;
    bool font_query_token = (marks & PAP_MARK_FONTLIST) != 0;
    if (patch_token && sess->query_detected && sess->query_waiting_job && !sess->expecting_patch &&
        !g_printer->patch_installed) {
        sess->expecting_patch = true;
        LOG(2, "pap: PatchPrep query detected; expecting upload");
    }
    if (font_query_token && !sess->font_query_detected) {
        sess->font_query_detected = true;
        sess->query_mode = PAP_QUERY_FONT_LIST;
        LOG(2, "pap: detected PostScript font list query prolog");
    }

    if (placeholder_eof) {
        sess->query_placeholder_eofs++;
        LOG(3, "pap: ignoring placeholder EOF while waiting for job (count=%u)",
            (unsigned)sess->query_placeholder_eofs);
        if (sess->query_placeholder_eofs >= PAP_QUERY_PLACEHOLDER_LIMIT) {
            LOG(1, "pap: placeholder EOF limit reached; finishing session");
            sess->query_waiting_job = false;
            sess->query_placeholder_eofs = 0;
            sess->eof_pending = true;
        }
    } else if (fragment->data_len > 0) {
        // Without the interpreter the capture is the job's only output: always kept
        if (!pap_capture_fragment(pap, sess, fragment->data, (size_t)fragment->data_len))
            return;
        sess->bytes_received += (size_t)fragment->data_len;
        g_printer->stats.bytes += (uint64_t)fragment->data_len;
        pap_update_progress_status(pap);
        bool flush_sequence = (marks & PAP_MARK_FLUSH) != 0;
        if (!sess->query_detected && flush_sequence) {
            sess->query_detected = true;
            sess->query_waiting_job = true;
            sess->query_placeholder_eofs = 0;
            if (sess->font_query_detected) {
                sess->query_mode = PAP_QUERY_FONT_LIST;
                LOG(2, "pap: detected font list query; sending built-in names");
                pap_queue_font_list_reply(pap);
            } else {
                sess->query_mode = PAP_QUERY_PATCH_STATUS;
                const char *patch_reply = g_printer->patch_installed ? "1" : "0";
                LOG(2, "pap: detected query flush sequence; reply=%s (patch_installed=%d)", patch_reply,
                    g_printer->patch_installed ? 1 : 0);
                pap_queue_postscript_reply(pap, patch_reply);
            }
        } else if (sess->query_waiting_job && sess->query_mode != PAP_QUERY_FONT_LIST) {
            sess->query_waiting_job = false;
            sess->query_placeholder_eofs = 0;
            sess->query_mode = PAP_QUERY_NONE;
            if (sess->expecting_patch && !sess->patch_active) {
                sess->patch_active = true;
                LOG(2, "pap: PatchPrep payload upload in progress");
            } else {
                LOG(2, "pap: real job payload detected after query");
            }
        }
    }
    if (fragment->user[2] && !placeholder_eof)
        sess->eof_pending = true;
#endif // GS_PLATEN
}

// ATP completion callback that advances to the next SendData or finalizes the job.
// `ctx` is the session's link.
static void pap_handle_data_complete(atp_request_handle_t *handle, atp_request_result_t result, void *ctx) {
    pap_link_t *pap = ctx;
    pap_session_t *sess = pap ? &pap->session : NULL;
    if (!sess)
        return;
    if (sess->send_handle == handle)
        sess->send_handle = NULL;
    sess->awaiting_data = false;
    uint16_t completed_seq = sess->inflight_seq;
    sess->inflight_seq = 0;
    pap_session_record_activity(pap);
    LOG(4, "pap: SendData complete seq=%u result=%d eof_pending=%d blocked=%d pendingCredits=%u",
        (unsigned)completed_seq, (int)result, sess->eof_pending ? 1 : 0, sess->blocked_for_reply ? 1 : 0,
        (unsigned)sess->pending_status_count);
    pap_log_session_state(pap, "senddata-complete");

    switch (result) {
    case ATP_REQUEST_RESULT_OK:
#if GS_PLATEN
        // The transaction's data goes to the interpreter as one piece; the
        // next read waits for its acknowledgement (or for OPENED)
        pap_platen_transaction_done(pap, sess, completed_seq);
#else
        if (sess->eof_pending) {
            if (pap_consume_query_eof(pap, sess))
                break;
            if (sess->patch_active) {
                pap_handle_patch_complete(pap, sess);
                break;
            }
            if (pap_finalize_job(pap, "EOF received") && sess->active && !sess->blocked_for_reply)
                pap_schedule_senddata(pap);
            break;
        }
        if (sess->active && !sess->blocked_for_reply) {
            pap_schedule_senddata(pap);
        }
#endif // GS_PLATEN
        break;
    case ATP_REQUEST_RESULT_TIMEOUT:
        LOG(1, "pap: SendData timeout (seq=%u)", (unsigned)completed_seq);
        pap_session_abort(pap, "senddata timeout");
        break;
    case ATP_REQUEST_RESULT_ABORTED:
        LOG(2, "pap: SendData aborted");
        break;
    }
}

// Handles incoming PAP OpenConn requests.  Busy is said only when the
// printer is: a disabled printer stays silent and a malformed request is
// dropped (pap_open_answerable), so the workstation's open times out with an
// error instead of waiting forever on a printer that will never take the job.
static void pap_handle_open(pap_link_t *pap, const ddp_header_t *ddp, atp_packet_t *atp) {
    if (!ddp || !atp)
        return;
    uint8_t conn_id = atp->user[0];
    uint16_t result = PAP_RESULT_OK;
    bool accepted = false;

    if (!pap_open_answerable(g_printer->enabled, atp)) {
        LOG(2, "pap: OpenConn conn=%u %s: no answer", (unsigned)conn_id,
            g_printer->enabled ? "malformed (4 bytes of data expected)" : "while disabled");
        return;
    }
    if (pap->session.active || (g_printer->client && g_printer->client->session.active)) {
        // One workstation at a time, whichever connection it is on
        result = PAP_RESULT_BUSY;
    } else if (laserwriter_job_active()) {
        // The previous job still finishes after its close: the printer is busy
        LOG(2, "pap: OpenConn conn=%u while the last job finishes: busy", (unsigned)conn_id);
        result = PAP_RESULT_BUSY;
    } else {
        pap_session_reset(pap);
        pap->session.active = true;
        pap->session.conn_id = conn_id;
        pap->session.client_socket = atp->data[0];
        pap->session.client_flow_quantum = pap_open_quantum(atp);
        pap->session.server_flow_quantum = PAP_MAX_FLOW_QUANTUM;
        pap->session.client_addr.net = ddp->src_net;
        pap->session.client_addr.node = ddp->llap.src;
        pap->session.client_addr.socket = pap->session.client_socket;
        pap->session.job_id = ++g_printer->job_counter;
        pap->session.next_send_seq = 1;
        pap->session.bytes_received = 0;
        pap->session.last_activity_ns = atalk_now_ns(pap->conn);
        atalk_timer_arm(&pap->idle_timer, 0, PAP_SESSION_TIMEOUT_NS);
        g_printer->client = pap;
        if (laserwriter_job_available() && !laserwriter_job_begin(pap->conn, pap->session.job_id)) {
            // No interpreter, no job: busy is the only honest answer
            result = PAP_RESULT_BUSY;
            pap_session_reset(pap);
        } else {
            accepted = true;
            pap_update_progress_status(pap);
        }
    }

    uint8_t payload[5 + PRINTER_STATUS_MAX];
    int payload_len =
        pap_build_status_payload(ATALK_HOST_PAP_SOCKET, PAP_MAX_FLOW_QUANTUM, result, payload, sizeof(payload));
    if (payload_len < 0)
        payload_len = 0;
    uint8_t user[4] = {conn_id, PAP_FUNC_OPEN_REPLY, 0, 0};
    LOG(2, "PAP -> Mac OpenReply conn=%u result=0x%04X statusLen=%u", conn_id, (unsigned)result,
        (unsigned)g_printer->status_len);
    atp_responder_send_simple(ddp, atp, user, payload_len ? payload : NULL, payload_len, false);

    if (accepted) {
        // Each end tickles the other from the moment the connection opens
        // (Inside AppleTalk 10-9): while the printer waits on its
        // interpreter it sends nothing new, and the workstation's connection
        // timer would expire mid-job.
        pap->session.tickle =
            pap_submit_tickle(pap->conn, &pap->session.client_addr, ATALK_HOST_PAP_SOCKET, pap->session.conn_id);
        LOG(10, "pap: session opened conn=%u job=%u clientSock=%u clientFlow=%u clientAddr=%u.%u.%u", conn_id,
            pap->session.job_id, pap->session.client_socket, pap->session.client_flow_quantum,
            pap->session.client_addr.net, pap->session.client_addr.node, pap->session.client_addr.socket);
        // With the interpreter the OpenReply went out at once ("starting
        // up"); the first SendData follows its OPENED (pap_platen_event)
        if (!laserwriter_job_available())
            pap_schedule_senddata(pap);
    }
}

// Handles PAP SendStatus requests (ConnID must be zero per spec).
static void pap_handle_send_status(const ddp_header_t *ddp, atp_packet_t *atp) {
    uint8_t payload[5 + PRINTER_STATUS_MAX];
    int payload_len =
        pap_build_status_payload(ATALK_HOST_PAP_SOCKET, PAP_MAX_FLOW_QUANTUM, PAP_RESULT_OK, payload, sizeof(payload));
    if (payload_len < 0)
        payload_len = 0;
    uint8_t user[4] = {0, PAP_FUNC_STATUS, 0, 0};
    LOG(2, "PAP -> Mac SendStatus reply statusLen=%u", (unsigned)g_printer->status_len);
    atp_responder_send_simple(ddp, atp, user, payload_len ? payload : NULL, payload_len, false);
}

// True when a request belongs to the active session (pap_server.h) -- by
// connection id alone, a CloseConn with any id ended the active job, and any
// Tickle kept it alive.
static bool lw_request_is_session(pap_link_t *pap, const ddp_header_t *ddp, const atp_packet_t *atp) {
    return pap_request_is_session(pap->session.active, pap->session.conn_id, &pap->session.client_addr, ddp, atp);
}

// Handles PAP CloseConn requests: always acknowledged, and the job ends when
// the request is its session's.
static void pap_handle_close_conn(pap_link_t *pap, const ddp_header_t *ddp, atp_packet_t *atp) {
    uint8_t user[4] = {atp->user[0], PAP_FUNC_CLOSE_REPLY, 0, 0};
    LOG(2, "PAP -> Mac CloseReply conn=%u", (unsigned)atp->user[0]);
    atp_responder_send_simple(ddp, atp, user, NULL, 0, false);
    if (lw_request_is_session(pap, ddp, atp))
        pap_session_finish(pap, true, "client closed", false);
    else
        LOG(2, "pap: CloseConn conn=%u from node %u is not the session's", (unsigned)atp->user[0],
            (unsigned)ddp->llap.src);
}

// Handles PAP SendData requests issued by the workstation to read status text.
static void pap_handle_status_read(pap_link_t *pap, const ddp_header_t *ddp, atp_packet_t *atp) {
    uint8_t conn_id = atp->user[0];
    bool same_conn = lw_request_is_session(pap, ddp, atp);
    if (same_conn)
        pap_session_record_activity(pap);

    uint16_t seq = RD_BE16(atp->user + 2);
    bool completion_match = (!same_conn && pap->completion.active && conn_id == pap->completion.conn_id &&
                             ddp->llap.src == pap->completion.client_addr.node);

    if (same_conn) {
        if (!pap_status_queue_enqueue(pap, ddp, atp)) {
            // More reads outstanding than a flow quantum allows.  It is left
            // unanswered: the workstation's ATP retransmits it, by when a
            // credit may have drained.  An empty non-EOF reply made it ask
            // again at once, and hit the same overflow, without end.  Its XO
            // entry goes too, or the retry would be taken for a duplicate and
            // dropped until the entry's release timer (30 s or more).
            atp_xo_forget(ddp, atp);
            LOG(1, "pap: status credit overflow conn=%u seq=%u: left for its retry", (unsigned)conn_id, (unsigned)seq);
        } else {
            LOG(3, "pap: queued SendData credit conn=%u seq=%u depth=%u", (unsigned)conn_id, (unsigned)seq,
                (unsigned)pap->session.pending_status_count);
            // With the interpreter a credit waits for the program's own
            // output, as a LaserWriter's does: the read channel carries
            // replies and EOF, never status (that is SendStatus's job).
            // Answering it with a status line made LaserWriter 8 take the
            // line for the answer to its opening query.
            pap_try_deliver_pending_reply(pap);
        }
        return;
    }

    // When no session/completion is associated with this conn, immediately signal EOF with an empty reply.
    // A read mid-job carries the session's connection id and never lands
    // here; this one's connection is gone, and EOF ends its read rather than
    // leaving the workstation to retry it forever.
    if (!completion_match) {
        LOG(3, "pap: answering stale SendData conn=%u with empty EOF", (unsigned)conn_id);
        pap_send_data_response(ddp, atp, conn_id, NULL, 0, true);
        return;
    }

    if (completion_match) {
        if (!pap->completion.payload_sent) {
            char line[PRINTER_STATUS_MAX + 3];
            int len = pap_append_crlf(pap->completion.text, line, sizeof(line));
            LOG(2, "PAP -> Mac StatusData conn=%u bytes=%d source=completion", (unsigned)conn_id, len);
            pap_send_data_response(ddp, atp, conn_id, (len > 0) ? (const uint8_t *)line : NULL, len, true);
            pap->completion.payload_sent = true;
            pap_completion_clear(pap);
        } else {
            LOG(2, "pap: answering duplicate completion SendData conn=%u with empty EOF", (unsigned)conn_id);
            pap_send_data_response(ddp, atp, conn_id, NULL, 0, true);
        }
        return;
    }
}

// Handles PAP tickle packets to keep the session alive -- its own, only.
static void pap_handle_tickle(pap_link_t *pap, const ddp_header_t *ddp, const atp_packet_t *atp) {
    if (lw_request_is_session(pap, ddp, atp))
        pap_session_record_activity(pap);
}

// Central ATP socket handler for PAP requests arriving on ATALK_HOST_PAP_SOCKET.
static void pap_socket_request_handler(const ddp_header_t *ddp, atp_packet_t *request, void *ctx) {
    (void)ctx;
    if (!ddp || !request)
        return;
    // The session with the Mac the request came from
    pap_link_t *pap = atalk_conn_pap(ddp->conn);
    if (!pap)
        return;

    uint8_t func = request->user[1];
    char detail[96];
    pap_format_request_detail(detail, sizeof(detail), func, request);
    const char *func_name = pap_func_name(func);
    if (func_name) {
        LOG(2, "PAP <- Mac %s: conn=%u tid=0x%04X bitmap=0x%02X len=%d%s", func_name, (unsigned)request->user[0],
            request->tid, request->bitmap, request->data_len, detail);
    } else {
        LOG(2, "PAP <- Mac func=%u: conn=%u tid=0x%04X bitmap=0x%02X len=%d%s", func, (unsigned)request->user[0],
            request->tid, request->bitmap, request->data_len, detail);
    }

    if (request->data_len > 0)
        log_hex(log_local_gate(), NULL, 10, "PAP <- Mac data", request->data, (size_t)request->data_len, 16);

    LOG_INDENT(4);
    switch (func) {
    case PAP_FUNC_OPEN:
        pap_handle_open(pap, ddp, request);
        break;
    case PAP_FUNC_SEND_STATUS:
        pap_handle_send_status(ddp, request);
        break;
    case PAP_FUNC_CLOSE:
        pap_handle_close_conn(pap, ddp, request);
        break;
    case PAP_FUNC_SENDDATA:
        pap_handle_status_read(pap, ddp, request);
        break;
    case PAP_FUNC_TICKLE:
        pap_handle_tickle(pap, ddp, request);
        break;
    default:
        LOG(3, "pap: unhandled function %u", func);
        break;
    }
    LOG_INDENT(-4);
}

#if GS_PLATEN

// Captures (on request) and gathers one data fragment for the interpreter;
// the transaction's data is fed as one piece when it completes.
static void pap_platen_ingest_fragment(pap_link_t *pap, pap_session_t *sess, const atp_response_fragment_t *fragment) {
    if (fragment->data_len > 0 && fragment->data) {
        g_printer->stats.bytes += (uint64_t)fragment->data_len;
        if (g_printer->capture && !pap_capture_fragment(pap, sess, fragment->data, (size_t)fragment->data_len))
            return;
        size_t room = sizeof(sess->rx) - sess->rx_len;
        size_t n = (size_t)fragment->data_len;
        if (n > room) {
            // Cannot happen within one flow quantum; a misbehaving peer loses the excess
            LOG(1, "pap: transaction data exceeds one flow quantum (%zu bytes dropped)", n - room);
            n = room;
        }
        memcpy(sess->rx + sess->rx_len, fragment->data, n);
        sess->rx_len += n;
    }
    if (fragment->user[2])
        sess->rx_eof = true;
}

// A SendData transaction completed: its data (and EOF) go to the
// interpreter.  The first job on a connection was opened at OpenConn; a
// later one opens here, on its first data, and the data waits for OPENED.
// An empty transaction without EOF is a zero-length write: read again.
static void pap_platen_transaction_done(pap_link_t *pap, pap_session_t *sess, uint16_t seq) {
    sess->rx_seq = seq;
    if (sess->rx_len == 0 && !sess->rx_eof) {
        pap_schedule_senddata(pap);
        return;
    }
    if (!laserwriter_job_active()) {
        if (!laserwriter_job_begin(pap->conn, sess->job_id)) {
            pap_session_abort(pap, "interpreter refused the job");
            return;
        }
        pap_update_progress_status(pap);
        sess->rx_pending = true;
        return;
    }
    pap_platen_flush_rx(pap, sess);
}

// Hands the gathered transaction to the interpreter: a FEED for its data
// (the EOF, if any, becomes a FINISH after the acknowledgement), or a FINISH
// at once for a bare EOF.
static void pap_platen_flush_rx(pap_link_t *pap, pap_session_t *sess) {
    sess->rx_pending = false;
    if (sess->rx_len > 0) {
        sess->bytes_received += sess->rx_len;
        sess->eof_pending = sess->rx_eof;
        size_t len = sess->rx_len;
        sess->rx_len = 0;
        sess->rx_eof = false;
        // A transport refusal raises the FAILED event (from the next poll),
        // which aborts the session; a refusal with the job still alive is a
        // sequencing fault
        if (!laserwriter_job_feed(sess->rx_seq, sess->rx, len) && laserwriter_job_active())
            pap_session_abort(pap, "interpreter out of step");
        return;
    }
    if (sess->rx_eof) {
        sess->rx_eof = false;
        sess->eof_pending = false;
        LOG(2, "pap: job %u EOF after %zu bytes", sess->job_id, sess->bytes_received);
        if (!laserwriter_job_finish() && laserwriter_job_active())
            pap_session_abort(pap, "interpreter out of step");
    }
}

// Ends the job at FINISHED: the document went to the platform sink already;
// the output is followed by EOF on the read channel, the session is primed
// for the next job, and a read goes out for it.
static void pap_platen_finalize_job(pap_link_t *pap) {
    pap_session_t *sess = &pap->session;
    if (!sess->active)
        return;
    uint32_t completed_job = sess->job_id;
    LOG(2, "pap: job %u complete (%s)", completed_job, laserwriter_job_last_outcome());
    g_printer->stats.jobs++;
    pap_capture_deliver(sess, completed_job, true);
    pap_platen_pull_output(pap);
    // A LaserWriter closes its side of the job with EOF once its output is out
    sess->reply_eof_pending = true;
    sess->eof_pending = false;
    sess->rx_len = 0;
    sess->rx_eof = false;
    sess->rx_pending = false;
    sess->bytes_received = 0;
    pap_printer_set_status_idle();
    pap_try_deliver_pending_reply(pap);
    sess->job_id = ++g_printer->job_counter;
    LOG(4, "pap: prepared for next job %u", sess->job_id);
    // The connection stays for the next job: read it
    pap_schedule_senddata(pap);
}

// The interpreter's events, from the scheduler (never from inside a call
// into the bridge).  This is where every SendData after the first
// OpenConn is decided: after OPENED, after each FED, after FINISHED.
static void pap_platen_event(laserwriter_event_t event, const char *detail, void *ctx) {
    (void)ctx;
    pap_link_t *pap = g_printer->client;
    if (!pap)
        return; // its connection is gone, and the printer restarted with it
    pap_session_t *sess = &pap->session;
    if (!sess->active) {
        pap_platen_detached_event(pap, event, detail);
        return;
    }
    switch (event) {
    case LASERWRITER_EVENT_OPENED:
        pap_update_progress_status(pap);
        // Data gathered before the job opened (a later job on the
        // connection) goes first; otherwise ask the driver for some
        if (sess->rx_pending)
            pap_platen_flush_rx(pap, sess);
        else
            pap_schedule_senddata(pap);
        break;
    case LASERWRITER_EVENT_FED:
        pap_update_progress_status(pap);
        // The feed's reply goes out on the held credits (the rest wait for
        // more output); then the driver's EOF ends the job or the next
        // read goes out
        pap_platen_pull_output(pap);
        if (sess->eof_pending) {
            sess->eof_pending = false;
            LOG(2, "pap: job %u EOF after %zu bytes", sess->job_id, sess->bytes_received);
            if (!laserwriter_job_finish() && laserwriter_job_active())
                pap_session_abort(pap, "interpreter out of step");
        } else {
            pap_schedule_senddata(pap);
        }
        break;
    case LASERWRITER_EVENT_FINISHED:
        pap_platen_finalize_job(pap);
        break;
    case LASERWRITER_EVENT_FAILED:
        // The session ends; the error stays in the status string until the
        // next job replaces it
        pap_session_abort(pap, detail);
        pap_printer_set_status_fmt("%s; error: %s", PRINTER_STATUS_IDLE, detail);
        break;
    }
}

// At a session's end: keeps the job when the close was clean and its data
// complete (the EOF handed over: FINISH outstanding, or a feed outstanding
// with the EOF behind it).  True when the job stays.  An incomplete job
// (the driver cancelled, the connection failed) is abandoned as before.
static bool pap_platen_detach_job(pap_link_t *pap, bool clean_close) {
    if (!clean_close || !laserwriter_job_active())
        return false;
    pap_session_t *sess = &pap->session;
    bool finishing = laserwriter_job_finishing();
    // A later job's whole data -- one transaction with the EOF -- waiting
    // for OPENED is a complete job too
    bool waiting = sess->rx_pending && sess->rx_eof;
    if (!finishing && !sess->eof_pending && !waiting)
        return false;
    g_printer->detached_job = true;
    g_printer->detached_eof = !finishing && !waiting; // the FED that comes issues the FINISH
    g_printer->detached_rx_pending = waiting;
    if (waiting) {
        g_printer->detached_rx_seq = sess->rx_seq;
        g_printer->detached_rx_len = sess->rx_len;
        if (sess->rx_len)
            memcpy(g_printer->detached_rx, sess->rx, sess->rx_len);
    }
    LOG(2, "pap: job %u finishes after the close (%s)", sess->job_id,
        finishing ? "finish outstanding"
        : waiting ? "its data waits for the job to open"
                  : "EOF behind the last feed");
    return true;
}

// The detached job is over (or is to be dropped with the printer).
static void pap_platen_forget_detached(void) {
    g_printer->detached_job = false;
    g_printer->detached_eof = false;
    g_printer->detached_rx_pending = false;
    g_printer->detached_rx_len = 0;
}

// The interpreter's events for a job whose connection is gone: the FED
// that the close overtook issues the FINISH; FINISHED counts the job (the
// document went to the sink already) and drops its output, which has no
// reader; the printer returns to idle.
static void pap_platen_detached_event(pap_link_t *pap, laserwriter_event_t event, const char *detail) {
    if (!g_printer->detached_job)
        return;
    switch (event) {
    case LASERWRITER_EVENT_OPENED:
        // A job that detached with its data still waiting: feed it, and
        // finish at its FED -- or at once for a bare EOF
        if (g_printer->detached_rx_pending) {
            g_printer->detached_rx_pending = false;
            pap_update_progress_status(pap);
            if (g_printer->detached_rx_len) {
                g_printer->detached_eof = true;
                laserwriter_job_feed(g_printer->detached_rx_seq, g_printer->detached_rx, g_printer->detached_rx_len);
            } else {
                laserwriter_job_finish(); // a refusal raises FAILED, handled below
            }
        }
        break;
    case LASERWRITER_EVENT_FED:
        pap_update_progress_status(pap);
        if (g_printer->detached_eof) {
            g_printer->detached_eof = false;
            LOG(2, "pap: detached job EOF; finishing");
            // A refusal raises FAILED, handled below
            laserwriter_job_finish();
        }
        break;
    case LASERWRITER_EVENT_FINISHED:
        LOG(2, "pap: detached job complete (%s)", laserwriter_job_last_outcome());
        g_printer->stats.jobs++;
        laserwriter_job_discard_output();
        pap_platen_forget_detached();
        pap_printer_set_status_idle();
        break;
    case LASERWRITER_EVENT_FAILED:
        LOG(1, "pap: detached job failed: %s", detail);
        g_printer->stats.aborts++; // a job that did not run to its end
        laserwriter_job_discard_output();
        pap_platen_forget_detached();
        pap_printer_set_status_fmt("%s; error: %s", PRINTER_STATUS_IDLE, detail);
        break;
    }
}

#endif // GS_PLATEN

// Registers the printer PAP socket handler and enables the LaserWriter
// advertisement: once, when the network comes up.  A printer is enabled by
// default; from then on its configuration is what a script sets.
pap_printer_t *atalk_printer_register(atalk_network_t *net) {
    pap_printer_t *printer = calloc(1, sizeof(*printer));
    if (!printer)
        return NULL;
    snprintf(printer->object_name, sizeof(printer->object_name), "%s", PRINTER_DEFAULT_OBJECT);
    printer->status_len =
        (uint8_t)snprintf(printer->status_text, sizeof(printer->status_text), "%s", PRINTER_STATUS_IDLE);
    printer->capture = PRINTER_CAPTURE_DEFAULT;
    g_printer = printer;
#if GS_PLATEN
    // The interpreter answers later, through events
    laserwriter_job_set_listener(pap_platen_event, NULL);
#endif
    static const atp_socket_handler_t handler = {.handle_request = pap_socket_request_handler};
    atp_register_socket_handler(net, ATALK_HOST_PAP_SOCKET, &handler, NULL);
    if (atalk_printer_enable(NULL) != 0)
        LOG(1, "pap: failed to auto-enable printer");
    return printer;
}

// A link with no session: what a session reset leaves (pap_session_reset).
static void pap_link_init(pap_link_t *link, struct atalk_conn *conn) {
    memset(link, 0, sizeof(*link));
    link->conn = conn;
    link->session.server_flow_quantum = PAP_MAX_FLOW_QUANTUM;
    link->session.next_send_seq = 1;
}

pap_link_t *atalk_printer_link_new(struct atalk_conn *conn) {
    pap_link_t *link = malloc(sizeof(*link));
    if (link)
        pap_link_init(link, conn);
    return link;
}

// The link is off the cable by now: unplugging reset its session, and a link
// never plugged in has none.
void atalk_printer_link_free(pap_link_t *link) {
    GS_ASSERT(!g_printer || link != g_printer->client);
    free(link);
}

// A machine's connection is being built: its scheduler will run the
// printer's timers once it is plugged in (atalk_timer_t; host-side, never
// saved).
void atalk_printer_register_timers(struct atalk_conn *conn, pap_link_t *link) {
    atalk_timer_init(conn, &link->gap_timer, "pap.senddata_gap", &pap_senddata_gap_cb);
    atalk_timer_init(conn, &link->idle_timer, "pap.idle", &pap_idle_cb);
    laserwriter_job_register_timers(conn);
}

#if GS_PLATEN
// Replace the interpreter: the job a closed connection left finishing goes,
// its output with it, and the next job starts on a new printer.
static void pap_platen_new_printer(void) {
    pap_platen_forget_detached();
    laserwriter_job_discard_output();
    laserwriter_printer_retire();
}
#endif

// A machine's connection leaves the cable.  Its session goes, and the
// printer restarts as the machine goes, so no job crosses from one machine to
// the next: any job in flight goes, and so does what earlier jobs made
// permanent.  Its name, advertisement and capture setting stay: they are the
// host's configuration.  A printer another machine holds is left alone.
void atalk_printer_link_unplug(pap_link_t *pap) {
    if (!g_printer || !pap)
        return;
    pap_session_reset(pap); // cancels its ATP request, drops the capture, aborts the job
    memset(&pap->completion, 0, sizeof(pap->completion));
    if (g_printer->client && g_printer->client != pap)
        return; // the printer is another machine's
    laserwriter_job_unplug(pap->conn); // the job's clock goes with the machine
    g_printer->client = NULL;
#if GS_PLATEN
    pap_platen_new_printer();
#endif
    pap_printer_set_status_resting();
}

void atalk_printer_link_down(pap_link_t *pap) {
    if (!g_printer || !pap || !pap->session.active)
        return;
    // Ended as any other mid-job end is: counted as an abort, logged, and a
    // partial capture handed to the sink (marked incomplete) -- with PLATEN=0
    // the capture is the job's only output.  The workstation is not told:
    // the link it would be told over is gone.
    pap_session_finish(pap, false, "the stack was detached from the link", false);
    memset(&pap->completion, 0, sizeof(pap->completion));
    pap_printer_set_status_resting();
}

// Enables (or renames) the emulated LaserWriter and registers its NBP entry.
// The name is published before it is stored, so a failure -- a name another
// entity holds -- leaves the printer advertised, and named, as it was; and
// one too long is refused, as set_name refuses it, not cut short.
int atalk_printer_enable(const char *object_name) {
    const char *name = (object_name && *object_name) ? object_name : g_printer->object_name;
    // Enabling an enabled printer under its own name changes nothing: it
    // re-registered the name and published "status: idle" mid-job.
    if (g_printer->enabled && g_printer->nbp_entry && !strcmp(name, g_printer->object_name))
        return 0;
    char why[160];
    if (atalk_nbp_rename(&g_printer->nbp_entry, "printer name", name, PRINTER_ENTITY_TYPE, ATALK_HOST_PAP_SOCKET, true,
                         why, sizeof(why)) != 0) {
        LOG(1, "atalk: %s", why);
        return -1;
    }
    if (name != g_printer->object_name)
        snprintf(g_printer->object_name, sizeof(g_printer->object_name), "%s", name);

    g_printer->enabled = true;
    pap_printer_set_status_idle();
    LOG(1, "atalk: printer enabled as '%s'", g_printer->object_name);
    return 0;
}

// Disables the LaserWriter advertisement and aborts any active job.
int atalk_printer_disable(void) {
    atalk_nbp_withdraw(&g_printer->nbp_entry);
    g_printer->enabled = false;
#if GS_PLATEN
    pap_platen_forget_detached(); // a job finishing after its close goes too
#endif
    if (g_printer->client)
        pap_session_abort(g_printer->client, "printer disabled");
    pap_printer_set_status_offline();
    LOG(1, "atalk: printer disabled");
    return 0;
}

// === Object-model surface ============================================
//
// `appletalk.printer` exposes `enabled` and `name` as writable attributes:
// state is an attribute, methods are verbs.

bool atalk_printer_get_enabled(void) {
    return g_printer->enabled;
}

// The advertised NBP name.  Unlike the enablement flag, the name survives a
// disable so the tree can show what will be published when it is turned back
// on — and so setting `name` while disabled is not silently lost.
const char *atalk_printer_get_name(void) {
    return g_printer->object_name;
}

int atalk_printer_set_enabled(bool enabled, char *err, size_t err_len) {
    if (err && err_len)
        err[0] = '\0';
    int rc = enabled ? atalk_printer_enable(NULL) : atalk_printer_disable();
    if (rc != 0 && err && err_len)
        snprintf(err, err_len, "cannot %s the LaserWriter advertisement", enabled ? "publish" : "withdraw");
    return rc;
}

int atalk_printer_set_name(const char *name, char *err, size_t err_len) {
    if (err && err_len)
        err[0] = '\0';
    // Renamed in place while advertised, or recorded for the next enable
    if (atalk_nbp_rename(&g_printer->nbp_entry, "printer name", name, PRINTER_ENTITY_TYPE, ATALK_HOST_PAP_SOCKET,
                         g_printer->enabled, err, err_len) != 0)
        return -1;
    snprintf(g_printer->object_name, sizeof(g_printer->object_name), "%s", name);
    return 0;
}

const char *atalk_printer_get_status(void) {
    return g_printer->status_text;
}

bool atalk_printer_has_interpreter(void) {
    return laserwriter_job_available();
}

const atalk_printer_stats_t *atalk_printer_get_stats(void) {
    return &g_printer->stats;
}

bool atalk_printer_get_capture(void) {
    return g_printer->capture;
}

// Takes effect at the next data: a job already captured in part keeps its part.
void atalk_printer_set_capture(bool enabled) {
    g_printer->capture = enabled;
}

uint32_t atalk_printer_documents(void) {
    return laserwriter_job_documents();
}

uint32_t atalk_printer_last_pages(void) {
    return laserwriter_job_last_pages();
}

const char *atalk_printer_last_outcome(void) {
    return laserwriter_job_last_outcome();
}

uint32_t atalk_printer_interpreter_jobs(void) {
    return laserwriter_printer_jobs();
}

uint32_t atalk_printer_interpreter_permanent_jobs(void) {
    return laserwriter_printer_permanent_jobs();
}

// The printer's power switch: the workstation's connection drops, as it
// would when a LaserWriter is switched off mid-job, and the interpreter is
// replaced.  The machine, the advertisement and the configuration stay.
int atalk_printer_restart(char *err, size_t err_len) {
#if GS_PLATEN
    (void)err;
    (void)err_len;
    if (g_printer->client && g_printer->client->session.active)
        pap_session_abort(g_printer->client, "the printer was restarted");
    pap_platen_new_printer();
    pap_printer_set_status_resting();
    LOG(2, "pap: printer restarted");
    return 0;
#else
    if (err && err_len)
        snprintf(err, err_len, "this build has no PostScript interpreter (PLATEN=0)");
    return -1;
#endif
}
