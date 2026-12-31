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
#define PRINTER_ENTITY_TYPE    "LaserWriter"
// PAP_SENDDATA_GAP_NS (pap_server.h) is the gap between a frame the printer
// has just sent (an OpenReply, a TRel, a reply to the workstation's read)
// and its next SendData.  A real printer takes far longer between reads;
// issuing the next request in the same instant as the release of the
// previous one reached the LaserWriter driver before its write completion
// had propagated, and it answered the new sequence number with the buffer it
// had already sent (Inside AppleTalk 2e, ch. 10, "Duplicate filtration": a
// new number means new data).
// A job's captured PostScript is held in memory and handed to the platform
// (printer_sink_capture) when the job ends.  It went to a file under /tmp
// -- a path the core has no business naming, and one the browser cannot
// reach.  A job larger than this is aborted, not held.
#ifndef PRINTER_CAPTURE_MAX
#define PRINTER_CAPTURE_MAX (32u * 1024u * 1024u)
#endif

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
    bool capture; // Capture each job's PostScript for the platform
    atalk_printer_stats_t stats;
    // A job that outlives its connection.  The LaserWriter 7.0 driver closes
    // the connection the instant its last write (the one carrying EOF) is
    // acknowledged, without waiting for the printer; a LaserWriter has the
    // whole program by then and prints it.  With the interpreter in the
    // page's worker (the ring transport) its FINISHED arrives in host time,
    // long after that close at turbo speed, so the job must not go down with
    // the session: it stays with the bridge, its events go to
    // pap_job_detached_event, and an OpenConn meanwhile is answered busy.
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
    // The connection whose session holds the printer, or held it last: the
    // one printer takes one workstation at a time, its job's events go to
    // that session, and disabling or restarting the printer ends it.  NULL
    // once that connection is unplugged.
    struct pap_link *client;
};

// The LaserWriter's job on a PAP session (pap_session_t): what it has read
// and the output owed to the workstation.
typedef struct {
    bool eof_pending;
    byteq_t capture; // this job's PostScript, when capturing
    uint32_t job_id;
    size_t bytes_received;
    // The job's output (laserwriter_job_read_output) waiting for the
    // workstation's read credits, and the end-of-job EOF that follows the
    // last of it.
    byteq_t reply; // bounded by LASERWRITER_OUTPUT_MAX, as the output it drains
    bool reply_eof_pending;
    // One SendData transaction's data: the fragments are
    // gathered here and fed to the job as one piece when the
    // transaction completes — at most one flow quantum (PAP_MAX_FLOW_QUANTUM
    // packets of PAP_MAX_DATA_SIZE), the FEED record's bound.
    uint8_t rx[PAP_MAX_FLOW_QUANTUM * PAP_MAX_DATA_SIZE];
    size_t rx_len;
    uint16_t rx_seq; // the SendData sequence the data answered
    bool rx_eof; // the transaction carried the driver's EOF
    bool rx_pending; // gathered data waits for the job's OPENED
} lw_session_t;

typedef struct {
    bool active;
    uint8_t conn_id;
    char text[PRINTER_STATUS_MAX + 1];
    bool payload_sent;
    atalk_socket_addr_t client_addr;
} pap_completion_stream_t;

// The network's, set by atalk_printer_register.
static pap_printer_t *s_printer;

// PAP's part of a machine's connection (atalk_conn_t): the session with that
// Mac, the completion its next status read is owed, and the timers that pace
// the session.
struct pap_link {
    pap_session_t s; // the session, its connection and timers (pap_server.h)
    lw_session_t session;
    pap_completion_stream_t completion;
    // The connection the workstation held when the checkpoint this link was
    // restored from was saved; conn_id 0: none, or already closed.
    uint8_t stale_conn_id;
    atalk_socket_addr_t stale_client;
};

#define PAP_OF(session) ((pap_link_t *)(void *)((char *)(session) - offsetof(pap_link_t, s)))

// Forward declarations for helper routines.
static void lw_session_reset(pap_link_t *pap);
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
static bool pap_job_detach(pap_link_t *pap, bool clean_close);
static void pap_job_forget_detached(void);
static void pap_job_detached_event(pap_link_t *pap, laserwriter_event_t event, const char *detail);
static void pap_capture_deliver(lw_session_t *sess, uint32_t job_id, bool complete);
static void pap_update_progress_status(pap_link_t *pap);
static bool pap_status_queue_enqueue(pap_link_t *pap, const ddp_header_t *ddp, const atp_packet_t *atp);
static pap_held_read_t *pap_status_queue_head(pap_link_t *pap);
static void pap_status_queue_pop(pap_link_t *pap);
static void pap_status_queue_drain(pap_link_t *pap, const char *text, bool eof_on_last);
static bool pap_try_deliver_pending_reply(pap_link_t *pap);
static void pap_reply_bytes_append(pap_link_t *pap, const uint8_t *data, size_t len);
static void pap_job_pull_output(pap_link_t *pap);
static void pap_job_ingest_fragment(pap_link_t *pap, lw_session_t *sess, const atp_response_fragment_t *fragment);
static void pap_job_transaction_done(pap_link_t *pap, lw_session_t *sess, uint16_t seq);
static void pap_job_flush_rx(pap_link_t *pap, lw_session_t *sess);
static void pap_job_finalize(pap_link_t *pap);
static void pap_job_event(laserwriter_event_t event, const char *detail, void *ctx);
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

static void pap_schedule_senddata(pap_link_t *pap) {
    scheduler_t *sched = atalk_scheduler(pap->s.conn);
    if (!sched) {
        pap_issue_senddata_request(pap);
        return;
    }
    pap_session_schedule_read(&pap->s, PAP_SENDDATA_GAP_NS);
}

// Resets the active session, canceling pending ATP requests and dropping the capture.
static void lw_session_reset(pap_link_t *pap) {
    pap_session_reset(&pap->s); // its timers, SendData, Tickle and held reads
    byteq_free(&pap->session.capture);
    // A connection that goes away mid-job takes its interpreter with it --
    // unless the job was detached at a clean close (its data is complete)
    if (!s_printer->detached_job)
        laserwriter_job_abort();
    byteq_free(&pap->session.reply);
    pap->session.reply_eof_pending = false;
    pap->session.rx_len = 0;
    pap->session.rx_seq = 0;
    pap->session.rx_eof = false;
    pap->session.rx_pending = false;
    pap->session.eof_pending = false;
    pap->session.job_id = 0;
    pap->session.bytes_received = 0;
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
    bool changed = strcmp(buffer, s_printer->status_text) != 0;
    memcpy(s_printer->status_text, buffer, (size_t)written + 1);
    s_printer->status_len = (uint8_t)written;
    // The page's status bar shows what the printer is doing: announced on
    // a change only (a job's status is re-set on every acknowledgement)
    if (changed)
        event_emit_text(GS_EVENT_NOTIFY, "printer_status", "status", s_printer->status_text);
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
    if (s_printer->enabled)
        pap_printer_set_status_idle();
    else
        pap_printer_set_status_offline();
}

// Builds the OpenConn/Status reply payload per PAP spec.
static int pap_build_status_payload(uint8_t socket_id, uint8_t flow_quantum, uint16_t result_code, uint8_t *out,
                                    size_t out_max) {
    if (!out || out_max < (size_t)(5 + s_printer->status_len))
        return -EINVAL;
    pap_status_prefix(out, socket_id, flow_quantum, result_code);
    out[4] = s_printer->status_len;
    if (s_printer->status_len > 0)
        memcpy(&out[5], s_printer->status_text, s_printer->status_len);
    return (int)(5 + s_printer->status_len);
}

// Terminates the active session, optionally notifying the workstation beforehand.
static void pap_session_finish(pap_link_t *pap, bool success, const char *reason, bool notify_client) {
    if (!pap->s.active) {
        lw_session_reset(pap);
        return;
    }

    pap_log_session_state(pap, success ? "finish-success" : "finish-abort");

    uint32_t job_id = pap->session.job_id;
    uint8_t closing_conn = pap->s.conn_id;
    atalk_socket_addr_t closing_addr = pap->s.client;
    size_t bytes = pap->session.bytes_received;

    LOG(success ? 2 : 1, "pap: job %u %s (%s)", job_id, success ? "complete" : "aborted", reason ? reason : "done");
    if (!success)
        s_printer->stats.aborts++;
    LOG(10, "pap: session finish: conn=%u bytes=%zu notify=%d", closing_conn, bytes, notify_client ? 1 : 0);
    pap_capture_deliver(&pap->session, job_id, success);

    const char *final_msg = PRINTER_STATUS_IDLE;

    if (notify_client && closing_conn && closing_addr.socket != 0)
        pap_issue_close_conn(pap, closing_conn, &closing_addr);

    pap_status_queue_drain(pap, final_msg, true);

    if (closing_conn)
        pap_completion_set(pap, closing_conn, final_msg, &pap->s.client);

    // A clean close after the EOF leaves the job to finish on its own
    bool detached = pap_job_detach(pap, success);
    lw_session_reset(pap);
    if (!s_printer->enabled) {
        pap_printer_set_status_offline();
        return;
    }
    if (detached) {
        pap_update_progress_status(pap);
        return;
    }
    pap_printer_set_status_fmt("%s", final_msg);
}

// Convenience helper to abort the session with an error message.
static void pap_session_abort(pap_link_t *pap, const char *reason) {
    pap_session_finish(pap, false, reason, true);
}

// Hand what was captured to the platform, and start the next job empty.
static void pap_capture_deliver(lw_session_t *sess, uint32_t job_id, bool complete) {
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
        s_printer->stats.captures++;
        s_printer->stats.last_capture = cap.len;
        printer_sink_capture(&cap);
    }
    byteq_clear(&sess->capture);
}

// Capture the fragment, or abort a job grown past what is held.
static bool pap_capture_fragment(pap_link_t *pap, lw_session_t *sess, const uint8_t *data, size_t len) {
    if (byteq_append(&sess->capture, data, len, PRINTER_CAPTURE_MAX))
        return true;
    byteq_clear(&sess->capture); // nothing of a job too large is handed over
    pap_session_abort(pap, "job too large");
    return false;
}

// Updates the status string with the current job progress.
static void pap_update_progress_status(pap_link_t *pap) {
    if (!pap->s.active && !s_printer->detached_job)
        return;
    // Composed by the job: with the interpreter, the job name and pages
    // shown so far; without it, the spooler's busy line
    char text[PRINTER_STATUS_MAX + 1];
    laserwriter_job_status(text, sizeof(text));
    pap_printer_set_status_fmt("%s", text);
}

// The session cannot go on: the connection timer ran out (a session idle
// for PAP_SESSION_TIMEOUT_NS of guest time; pap_server.c), or a SendData
// could not be submitted.  Either way the job is aborted.
static void pap_session_fail(pap_session_t *s, pap_session_failure_t why) {
    pap_link_t *pap = PAP_OF(s);
    if (why == PAP_SESSION_TIMEOUT) {
        LOG(1, "pap: connection timeout for job %u", pap->session.job_id);
        pap_session_abort(pap, "connection timeout");
    } else {
        LOG(1, "pap: failed to submit SendData request");
        pap_session_abort(pap, "senddata submit");
    }
}

// Clears all queued SendData credits for the active session.
// Stores a SendData request so we can answer it when data becomes available.
static bool pap_status_queue_enqueue(pap_link_t *pap, const ddp_header_t *ddp, const atp_packet_t *atp) {
    if (!ddp || !atp || !pap_session_hold_read(&pap->s, ddp, atp))
        return false;
    pap_log_session_state(pap, "queue-status");
    return true;
}

// Returns the oldest queued SendData credit, or NULL when none exist.
static pap_held_read_t *pap_status_queue_head(pap_link_t *pap) {
    return pap_session_held_read(&pap->s);
}

// Removes the oldest queued SendData credit from the list.
static void pap_status_queue_pop(pap_link_t *pap) {
    pap_session_pop_read(&pap->s);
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

// Queues the job's output for the workstation's read credits.  It drains
// the job's output queue, and is bounded as that is; it grew without bound.
static void pap_reply_bytes_append(pap_link_t *pap, const uint8_t *data, size_t len) {
    if (data && len && !byteq_append(&pap->session.reply, data, len, LASERWRITER_OUTPUT_MAX))
        LOG(1, "pap: dropping %zu reply bytes (past %u, or out of memory)", len, LASERWRITER_OUTPUT_MAX);
}

// Moves everything the job wrote since the last pull into the
// reply queue and tries to send it on the queued credits.
static void pap_job_pull_output(pap_link_t *pap) {
    uint8_t chunk[PAP_MAX_DATA_SIZE];
    size_t n;
    bool any = false;
    while ((n = laserwriter_job_read_output(chunk, sizeof(chunk))) > 0) {
        pap_reply_bytes_append(pap, chunk, n);
        any = true;
    }
    if (any) {
        LOG(2, "pap: interpreter output queued (%zu bytes pending, %u credits)", byteq_len(&pap->session.reply),
            (unsigned)pap->s.held_count);
        pap_try_deliver_pending_reply(pap);
    }
}

// What the prelude's flush writes to the output (laserwriter_prelude.ps)
static const uint8_t PAP_FLUSH_MARK[] = {0, 'F', 'L', 'U', 'S', 'H', 0};

// The bytes of `q` up to its first flush mark, and whether there is one.
static size_t pap_reply_message(const byteq_t *q, bool *marked) {
    const uint8_t *data = byteq_data(q);
    size_t len = byteq_len(q);
    *marked = true;
    for (size_t i = 0; i + sizeof(PAP_FLUSH_MARK) <= len; i++)
        if (memcmp(data + i, PAP_FLUSH_MARK, sizeof(PAP_FLUSH_MARK)) == 0)
            return i;
    *marked = false;
    return len;
}

// Sends the job's queued output on the pending SendData credits, at most
// one PAP data unit per credit and one flushed message per unit, as the
// printer sends its buffer when the program flushes, with EOF on the unit that
// ends a finished job's output (an empty one when nothing is left to say).
static bool pap_try_deliver_pending_reply(pap_link_t *pap) {
    bool sent = false;
    while (byteq_len(&pap->session.reply) > 0 || pap->session.reply_eof_pending) {
        pap_held_read_t *credit = pap_status_queue_head(pap);
        if (!credit)
            break;
        bool marked;
        size_t n = pap_reply_message(&pap->session.reply, &marked);
        if (n == 0 && marked) { // nothing written since the flush before
            byteq_consume(&pap->session.reply, sizeof(PAP_FLUSH_MARK));
            continue;
        }
        if (n > PAP_MAX_DATA_SIZE) {
            n = PAP_MAX_DATA_SIZE;
            marked = false;
        }
        size_t used = n + (marked ? sizeof(PAP_FLUSH_MARK) : 0);
        bool last = used == byteq_len(&pap->session.reply);
        bool eof = last && pap->session.reply_eof_pending;
        LOG(2, "PAP -> Mac StatusData conn=%u bytes=%zu eof=%d source=interpreter", (unsigned)credit->atp.user[0], n,
            eof ? 1 : 0);
        pap_send_data_response(&credit->ddp, &credit->atp, credit->atp.user[0], byteq_data(&pap->session.reply), (int)n,
                               eof);
        pap_status_queue_pop(pap);
        byteq_consume(&pap->session.reply, used);
        if (eof)
            pap->session.reply_eof_pending = false;
        sent = true;
    }
    if (!sent)
        return false;
    // The next SendData is issued by the job's events (OPENED,
    // FED, FINISHED), never by a delivery: a read must not go out while a
    // feed is unacknowledged.
    pap_log_session_state(pap, "deliver-reply");
    return true;
}

// Flushes queued SendData credits with a specific text (or EOF) before teardown.
static void pap_status_queue_drain(pap_link_t *pap, const char *text, bool eof_on_last) {
    uint8_t queued = pap->s.held_count;
    LOG(4, "pap: draining %u status credits (eof_on_last=%d) text='%s'", (unsigned)queued, eof_on_last ? 1 : 0,
        text ? text : "<empty>");
    char line[PRINTER_STATUS_MAX + 3];
    int len = pap_append_crlf(text, line, sizeof(line));
    while (true) {
        pap_held_read_t *credit = pap_status_queue_head(pap);
        if (!credit)
            break;
        LOG(2, "PAP -> Mac StatusData conn=%u bytes=%d source=drain", (unsigned)credit->atp.user[0], len);
        pap_send_data_response(&credit->ddp, &credit->atp, credit->atp.user[0],
                               (len > 0) ? (const uint8_t *)line : NULL, len, eof_on_last && (pap->s.held_count == 1));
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
    atp_request_handle_t *handle = pap_submit_close_conn(pap->s.conn, addr, ATALK_HOST_PAP_SOCKET, conn_id, &callbacks,
                                                         (void *)(uintptr_t)conn_id);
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
    if (!pap->s.active)
        return;
    LOG(5,
        "pap: state[%s] conn=%u job=%u awaiting=%d pendingCredits=%u inflightSeq=%u eofPending=%d "
        "replyBytes=%zu bytes=%zu",
        tag ? tag : "-", (unsigned)pap->s.conn_id, (unsigned)pap->session.job_id, pap->s.awaiting ? 1 : 0,
        (unsigned)pap->s.held_count, (unsigned)pap->s.inflight_seq, pap->session.eof_pending ? 1 : 0,
        byteq_len(&pap->session.reply), pap->session.bytes_received);
}

// Returns a readable label for a PAP function code or NULL when unknown.
// The spec's names (Inside AppleTalk, PAP).  SendData runs both ways: the
// printer sends it to read the job, and the workstation sends it to read
// the printer's output (query answers, the job's status text).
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
    if (!pap->s.active) {
        LOG(6, "pap: skipping SendData issue (session inactive)");
        return false;
    }
    if (pap->s.awaiting) {
        LOG(6, "pap: skipping SendData issue (awaiting response for seq=%u)", (unsigned)pap->s.inflight_seq);
        return false;
    }
    return pap_session_read(&pap->s);
}

static void pap_read_sent(pap_session_t *s, uint16_t seq) {
    pap_link_t *pap = PAP_OF(s);
    LOG(2, "pap: SendData conn=%u seq=%u quantum=%u pendingCredits=%u", pap->s.conn_id, seq, (unsigned)pap->s.quantum,
        (unsigned)pap->s.held_count);
    pap_log_session_state(pap, "senddata-issue");
}

// One Data packet of a SendData response: captured (on request) and gathered for the job.
static void pap_handle_data_fragment(pap_session_t *s, const atp_response_fragment_t *fragment) {
    pap_link_t *pap = PAP_OF(s);
    lw_session_t *sess = &pap->session;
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
    // Every byte goes to the job as it arrived
    pap_job_ingest_fragment(pap, sess, fragment);
}

// A SendData transaction ended: read on, or finalize the job.
static void pap_handle_data_complete(pap_session_t *s, atp_request_result_t result, uint16_t completed_seq) {
    pap_link_t *pap = PAP_OF(s);
    lw_session_t *sess = &pap->session;
    LOG(4, "pap: SendData complete seq=%u result=%d eof_pending=%d pendingCredits=%u", (unsigned)completed_seq,
        (int)result, sess->eof_pending ? 1 : 0, (unsigned)pap->s.held_count);
    pap_log_session_state(pap, "senddata-complete");

    switch (result) {
    case ATP_REQUEST_RESULT_OK:
        // The transaction's data goes to the job as one piece; the next
        // read waits for its acknowledgement (or for OPENED)
        pap_job_transaction_done(pap, sess, completed_seq);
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

static const pap_session_ops_t k_lw_ops = {.data = pap_handle_data_fragment,
                                           .read_done = pap_handle_data_complete,
                                           .fail = pap_session_fail,
                                           .read_sent = pap_read_sent};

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

    if (!pap_open_answerable(s_printer->enabled, atp)) {
        LOG(2, "pap: OpenConn conn=%u %s: no answer", (unsigned)conn_id,
            s_printer->enabled ? "malformed (4 bytes of data expected)" : "while disabled");
        return;
    }
    if (pap->s.active || (s_printer->client && s_printer->client->s.active)) {
        // One workstation at a time, whichever connection it is on
        result = PAP_RESULT_BUSY;
    } else if (laserwriter_job_active()) {
        // The previous job still finishes after its close: the printer is busy
        LOG(2, "pap: OpenConn conn=%u while the last job finishes: busy", (unsigned)conn_id);
        result = PAP_RESULT_BUSY;
    } else {
        lw_session_reset(pap);
        pap_session_open(&pap->s, ddp, atp);
        pap->session.job_id = ++s_printer->job_counter;
        pap->session.bytes_received = 0;
        s_printer->client = pap;
        if (!laserwriter_job_begin(pap->s.conn, pap->session.job_id)) {
            // No job: busy is the only honest answer
            result = PAP_RESULT_BUSY;
            lw_session_reset(pap);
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
        (unsigned)s_printer->status_len);
    atp_responder_send_simple(ddp, atp, user, payload_len ? payload : NULL, payload_len, false);

    if (accepted) {
        // Each end tickles the other from the moment the connection opens
        // (Inside AppleTalk 10-9): while the printer waits on its
        // interpreter it sends nothing new, and the workstation's connection
        // timer would expire mid-job.
        pap_session_start_tickle(&pap->s);
        LOG(10, "pap: session opened conn=%u job=%u clientSock=%u clientFlow=%u clientAddr=%u.%u.%u", conn_id,
            pap->session.job_id, pap->s.client.socket, pap->s.client_quantum, pap->s.client.net, pap->s.client.node,
            pap->s.client.socket);
        // The OpenReply went out at once; the first SendData follows the
        // job's OPENED (pap_job_event)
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
    LOG(2, "PAP -> Mac SendStatus reply statusLen=%u", (unsigned)s_printer->status_len);
    atp_responder_send_simple(ddp, atp, user, payload_len ? payload : NULL, payload_len, false);
}

// True when a request belongs to the active session (pap_server.h) -- by
// connection id alone, a CloseConn with any id ended the active job, and any
// Tickle kept it alive.
static bool lw_request_is_session(pap_link_t *pap, const ddp_header_t *ddp, const atp_packet_t *atp) {
    return pap_request_is_session(pap->s.active, pap->s.conn_id, &pap->s.client, ddp, atp);
}

// A request on the connection a checkpoint was saved with
// (atalk_printer_link_set_stale): this printer never saw its job, and the
// workstation would tickle it, and wait for its next read, for ever.  Close
// it, and its driver reports the connection lost.  Done on the workstation's
// own request, not at the load, because that shows its driver is up and
// which port it is on.
static void pap_close_stale(pap_link_t *pap, const ddp_header_t *ddp, const atp_packet_t *atp) {
    if (!pap_request_is_session(pap->stale_conn_id != 0, pap->stale_conn_id, &pap->stale_client, ddp, atp))
        return;
    LOG(2, "pap: conn=%u was open when the checkpoint was saved; closing it", (unsigned)pap->stale_conn_id);
    uint8_t conn_id = pap->stale_conn_id;
    pap->stale_conn_id = 0;
    pap_issue_close_conn(pap, conn_id, &pap->stale_client);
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
        pap_session_touch(&pap->s);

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
                (unsigned)pap->s.held_count);
            // A credit waits for the job's own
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
        pap_session_touch(&pap->s);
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
    if (func == PAP_FUNC_SENDDATA || func == PAP_FUNC_TICKLE)
        pap_close_stale(pap, ddp, request);
    switch (func) {
    case PAP_FUNC_OPEN:
        pap->stale_conn_id = 0; // the workstation has moved on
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

// Captures (on request) and gathers one data fragment for the job;
// the transaction's data is fed as one piece when it completes.
static void pap_job_ingest_fragment(pap_link_t *pap, lw_session_t *sess, const atp_response_fragment_t *fragment) {
    if (fragment->data_len > 0 && fragment->data) {
        s_printer->stats.bytes += (uint64_t)fragment->data_len;
        if (s_printer->capture && !pap_capture_fragment(pap, sess, fragment->data, (size_t)fragment->data_len))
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

// A SendData transaction completed: its data (and EOF) go to the job
// (laserwriter_job.h).  The first job on a connection was opened at OpenConn; a
// later one opens here, on its first data, and the data waits for OPENED.
// An empty transaction without EOF is a zero-length write: read again.
static void pap_job_transaction_done(pap_link_t *pap, lw_session_t *sess, uint16_t seq) {
    sess->rx_seq = seq;
    if (sess->rx_len == 0 && !sess->rx_eof) {
        pap_schedule_senddata(pap);
        return;
    }
    if (!laserwriter_job_active()) {
        if (!laserwriter_job_begin(pap->s.conn, sess->job_id)) {
            pap_session_abort(pap, "interpreter refused the job");
            return;
        }
        pap_update_progress_status(pap);
        sess->rx_pending = true;
        return;
    }
    pap_job_flush_rx(pap, sess);
}

// Hands the gathered transaction to the job: a FEED for its data
// (the EOF, if any, becomes a FINISH after the acknowledgement), or a FINISH
// at once for a bare EOF.
static void pap_job_flush_rx(pap_link_t *pap, lw_session_t *sess) {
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
static void pap_job_finalize(pap_link_t *pap) {
    lw_session_t *sess = &pap->session;
    if (!pap->s.active)
        return;
    uint32_t completed_job = sess->job_id;
    LOG(2, "pap: job %u complete (%s)", completed_job, laserwriter_job_last_outcome());
    s_printer->stats.jobs++;
    pap_capture_deliver(sess, completed_job, true);
    pap_job_pull_output(pap);
    // A LaserWriter closes its side of the job with EOF once its output is out
    sess->reply_eof_pending = true;
    sess->eof_pending = false;
    sess->rx_len = 0;
    sess->rx_eof = false;
    sess->rx_pending = false;
    sess->bytes_received = 0;
    pap_printer_set_status_idle();
    pap_try_deliver_pending_reply(pap);
    sess->job_id = ++s_printer->job_counter;
    LOG(4, "pap: prepared for next job %u", sess->job_id);
    // The connection stays for the next job: read it
    pap_schedule_senddata(pap);
}

// The job's events (laserwriter_job.h), from the scheduler (never from inside a call
// into the bridge).  This is where every SendData after the first
// OpenConn is decided: after OPENED, after each FED, after FINISHED.
static void pap_job_event(laserwriter_event_t event, const char *detail, void *ctx) {
    (void)ctx;
    pap_link_t *pap = s_printer->client;
    if (!pap)
        return; // its connection is gone, and the printer restarted with it
    lw_session_t *sess = &pap->session;
    if (!pap->s.active) {
        pap_job_detached_event(pap, event, detail);
        return;
    }
    switch (event) {
    case LASERWRITER_EVENT_OPENED:
        pap_update_progress_status(pap);
        // Data gathered before the job opened (a later job on the
        // connection) goes first; otherwise ask the driver for some
        if (sess->rx_pending)
            pap_job_flush_rx(pap, sess);
        else
            pap_schedule_senddata(pap);
        break;
    case LASERWRITER_EVENT_FED:
        pap_update_progress_status(pap);
        // The feed's reply goes out on the held credits (the rest wait for
        // more output); then the driver's EOF ends the job or the next
        // read goes out
        pap_job_pull_output(pap);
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
        pap_job_finalize(pap);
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
static bool pap_job_detach(pap_link_t *pap, bool clean_close) {
    if (!clean_close || !laserwriter_job_active())
        return false;
    lw_session_t *sess = &pap->session;
    bool finishing = laserwriter_job_finishing();
    // A later job's whole data -- one transaction with the EOF -- waiting
    // for OPENED is a complete job too
    bool waiting = sess->rx_pending && sess->rx_eof;
    if (!finishing && !sess->eof_pending && !waiting)
        return false;
    s_printer->detached_job = true;
    s_printer->detached_eof = !finishing && !waiting; // the FED that comes issues the FINISH
    s_printer->detached_rx_pending = waiting;
    if (waiting) {
        s_printer->detached_rx_seq = sess->rx_seq;
        s_printer->detached_rx_len = sess->rx_len;
        if (sess->rx_len)
            memcpy(s_printer->detached_rx, sess->rx, sess->rx_len);
    }
    LOG(2, "pap: job %u finishes after the close (%s)", sess->job_id,
        finishing ? "finish outstanding"
        : waiting ? "its data waits for the job to open"
                  : "EOF behind the last feed");
    return true;
}

// The detached job is over (or is to be dropped with the printer).
static void pap_job_forget_detached(void) {
    s_printer->detached_job = false;
    s_printer->detached_eof = false;
    s_printer->detached_rx_pending = false;
    s_printer->detached_rx_len = 0;
}

// The job's events once its connection is gone: the FED
// that the close overtook issues the FINISH; FINISHED counts the job (the
// document went to the sink already) and drops its output, which has no
// reader; the printer returns to idle.
static void pap_job_detached_event(pap_link_t *pap, laserwriter_event_t event, const char *detail) {
    if (!s_printer->detached_job)
        return;
    switch (event) {
    case LASERWRITER_EVENT_OPENED:
        // A job that detached with its data still waiting: feed it, and
        // finish at its FED -- or at once for a bare EOF
        if (s_printer->detached_rx_pending) {
            s_printer->detached_rx_pending = false;
            pap_update_progress_status(pap);
            if (s_printer->detached_rx_len) {
                s_printer->detached_eof = true;
                laserwriter_job_feed(s_printer->detached_rx_seq, s_printer->detached_rx, s_printer->detached_rx_len);
            } else {
                laserwriter_job_finish(); // a refusal raises FAILED, handled below
            }
        }
        break;
    case LASERWRITER_EVENT_FED:
        pap_update_progress_status(pap);
        if (s_printer->detached_eof) {
            s_printer->detached_eof = false;
            LOG(2, "pap: detached job EOF; finishing");
            // A refusal raises FAILED, handled below
            laserwriter_job_finish();
        }
        break;
    case LASERWRITER_EVENT_FINISHED:
        LOG(2, "pap: detached job complete (%s)", laserwriter_job_last_outcome());
        s_printer->stats.jobs++;
        laserwriter_job_discard_output();
        pap_job_forget_detached();
        pap_printer_set_status_idle();
        break;
    case LASERWRITER_EVENT_FAILED:
        LOG(1, "pap: detached job failed: %s", detail);
        s_printer->stats.aborts++; // a job that did not run to its end
        laserwriter_job_discard_output();
        pap_job_forget_detached();
        pap_printer_set_status_fmt("%s; error: %s", PRINTER_STATUS_IDLE, detail);
        break;
    }
}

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
    // With the interpreter the capture is an optional copy of the PostScript
    // beside the PDF; without it the capture is the job's only output
    printer->capture = !laserwriter_job_available();
    s_printer = printer;
    // The job answers later, through events
    laserwriter_job_set_listener(pap_job_event, NULL);
    static const atp_socket_handler_t handler = {.handle_request = pap_socket_request_handler};
    atp_register_socket_handler(net, ATALK_HOST_PAP_SOCKET, &handler, NULL);
    if (atalk_printer_enable(NULL) != 0)
        LOG(1, "pap: failed to auto-enable printer");
    return printer;
}

// A link with no session: what a session reset leaves (pap_session_reset).
static void pap_link_init(pap_link_t *link, struct atalk_conn *conn) {
    memset(link, 0, sizeof(*link));
    pap_session_init(&link->s, conn, ATALK_HOST_PAP_SOCKET, &k_lw_ops);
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
    GS_ASSERT(!s_printer || link != s_printer->client);
    free(link);
}

// A machine's connection is being built: its scheduler will run the
// printer's timers once it is plugged in (atalk_timer_t; host-side, never
// saved).
void atalk_printer_register_timers(struct atalk_conn *conn, pap_link_t *link) {
    pap_session_register_timers(&link->s, conn, "pap.senddata_gap", "pap.idle");
    laserwriter_job_register_timers(conn);
}

// Replace the printer: the job a closed connection left finishing goes,
// its output with it, and the next job starts on a new printer.
static void pap_job_new_printer(void) {
    pap_job_forget_detached();
    laserwriter_job_discard_output();
    laserwriter_printer_retire();
}

// A machine's connection leaves the cable.  Its session goes, and the
// printer restarts as the machine goes, so no job crosses from one machine to
// the next: any job in flight goes, and so does what earlier jobs made
// permanent.  Its name, advertisement and capture setting stay: they are the
// host's configuration.  A printer another machine holds is left alone.
void atalk_printer_link_unplug(pap_link_t *pap) {
    if (!s_printer || !pap)
        return;
    lw_session_reset(pap); // cancels its ATP request, drops the capture, aborts the job
    memset(&pap->completion, 0, sizeof(pap->completion));
    if (s_printer->client && s_printer->client != pap)
        return; // the printer is another machine's
    laserwriter_job_unplug(pap->s.conn); // the job's clock goes with the machine
    s_printer->client = NULL;
    pap_job_new_printer();
    pap_printer_set_status_resting();
}

uint8_t atalk_printer_link_connection(const pap_link_t *pap, atalk_socket_addr_t *client) {
    memset(client, 0, sizeof(*client));
    if (!pap)
        return 0;
    // One a restored link has not closed yet is still open to the workstation
    if (!pap->s.active) {
        *client = pap->stale_client;
        return pap->stale_conn_id;
    }
    *client = pap->s.client;
    return pap->s.conn_id;
}

void atalk_printer_link_set_stale(pap_link_t *pap, uint8_t conn_id, const atalk_socket_addr_t *client) {
    if (!pap)
        return;
    pap->stale_conn_id = conn_id;
    pap->stale_client = *client;
}

void atalk_printer_link_down(pap_link_t *pap) {
    if (!s_printer || !pap || !pap->s.active)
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
    const char *name = (object_name && *object_name) ? object_name : s_printer->object_name;
    // Enabling an enabled printer under its own name changes nothing: it
    // re-registered the name and published "status: idle" mid-job.
    if (s_printer->enabled && s_printer->nbp_entry && !strcmp(name, s_printer->object_name))
        return 0;
    char why[160];
    if (atalk_nbp_rename(&s_printer->nbp_entry, "printer name", name, PRINTER_ENTITY_TYPE, ATALK_HOST_PAP_SOCKET, true,
                         why, sizeof(why)) != 0) {
        LOG(1, "atalk: %s", why);
        return -EINVAL;
    }
    if (name != s_printer->object_name)
        snprintf(s_printer->object_name, sizeof(s_printer->object_name), "%s", name);

    s_printer->enabled = true;
    pap_printer_set_status_idle();
    LOG(1, "atalk: printer enabled as '%s'", s_printer->object_name);
    return 0;
}

// Disables the LaserWriter advertisement and aborts any active job.
int atalk_printer_disable(void) {
    atalk_nbp_withdraw(&s_printer->nbp_entry);
    s_printer->enabled = false;
    pap_job_forget_detached(); // a job finishing after its close goes too
    if (s_printer->client)
        pap_session_abort(s_printer->client, "printer disabled");
    pap_printer_set_status_offline();
    LOG(1, "atalk: printer disabled");
    return 0;
}

// === Object-model surface ============================================
//
// `appletalk.printer` exposes `enabled` and `name` as writable attributes:
// state is an attribute, methods are verbs.

bool atalk_printer_get_enabled(void) {
    return s_printer->enabled;
}

// The advertised NBP name.  Unlike the enablement flag, the name survives a
// disable so the tree can show what will be published when it is turned back
// on — and so setting `name` while disabled is not silently lost.
const char *atalk_printer_get_name(void) {
    return s_printer->object_name;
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
    if (atalk_nbp_rename(&s_printer->nbp_entry, "printer name", name, PRINTER_ENTITY_TYPE, ATALK_HOST_PAP_SOCKET,
                         s_printer->enabled, err, err_len) != 0)
        return -EINVAL;
    snprintf(s_printer->object_name, sizeof(s_printer->object_name), "%s", name);
    return 0;
}

const char *atalk_printer_get_status(void) {
    return s_printer->status_text;
}

bool atalk_printer_has_interpreter(void) {
    return laserwriter_job_available();
}

const atalk_printer_stats_t *atalk_printer_get_stats(void) {
    return &s_printer->stats;
}

bool atalk_printer_get_capture(void) {
    return s_printer->capture;
}

// Takes effect at the next data: a job already captured in part keeps its part.
void atalk_printer_set_capture(bool enabled) {
    s_printer->capture = enabled;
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
    if (!laserwriter_job_available()) {
        if (err && err_len)
            snprintf(err, err_len, "this build has no PostScript interpreter (PLATEN=0)");
        return -EINVAL;
    }
    if (s_printer->client && s_printer->client->s.active)
        pap_session_abort(s_printer->client, "the printer was restarted");
    pap_job_new_printer();
    pap_printer_set_status_resting();
    LOG(2, "pap: printer restarted");
    return 0;
}
