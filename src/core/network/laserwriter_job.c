// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// laserwriter_job.c
// One interpreter job per EOF-delimited PAP job, on the network's printer,
// driven through the transport: begin issues OPEN, feed issues FEED, finish
// issues FINISH, and the transport's answers arrive later as callbacks that
// this module turns into the PAP layer's events.  The printer's identity
// (its id and counters), the status text and the document hand-off live
// here too.  See laserwriter_job.h.

#include "laserwriter_job.h"

#include "byteq.h"

#include "appletalk.h"
#include "appletalk_internal.h"
#include "laserwriter_transport.h"
#include "log.h"
#include "macroman.h"
#include "scheduler.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

LOG_USE_CLASS(atalk_printer);

#if GS_PLATEN

// A print job is a span (log.h), from its start to its end however it ends
LOG_EVENT_EX(lw_ev_job_begin, atalk_printer, 3, "job_begin", LOG_BEGIN, (.doc = "A print job started"),
             "job {job} started", F_U32(job))
LOG_EVENT_EX(lw_ev_job_end, atalk_printer, 3, "job_end", LOG_END,
             (.doc = "A print job ended: pages shown, bytes fed, and how it went"),
             "job {job} '{title}' ended: {pages} pages, {bytes} bytes ({outcome})", F_U32(job), F_U32(pages),
             F_U64(bytes), F_STR(title), F_STR(outcome))

#include "laserwriter_prelude.h"

// ============================================================================
// Constants and Macros
// ============================================================================

// Objects one job may execute before it is stopped.  The captured Finder
// job runs in under 10,000; a runaway `{ } loop` reaches this bound in ~7 s
// native (docs/notes/2026-09-16-efterscript-platen-bridge.md), which keeps a
// bad job from hanging a browser tab while leaving four orders of magnitude
// for real documents.
#define LASERWRITER_STEP_BUDGET 100000000ull

// Guest time between polls of the transport while a request is outstanding
// (the ring transport delivers from the poll; the direct one from its own
// event, and the poll is then a no-op).
#define LASERWRITER_POLL_NS 1000000ull

// How long an OPEN may stay unanswered: in the browser the interpreter
// module is fetched on the first print job, so a first open waits for the
// download.  Past this the job fails and the session aborts.  Host time:
// what it waits for is host work, and guest time runs many times faster at
// turbo speed (a few host seconds of downloading would have been enough).
#define LASERWRITER_OPEN_TIMEOUT_MS 120000.0
// A FEED or a FINISH answered by nobody -- a worker that stopped without
// saying so -- fails the job after this much host time, so a detached job
// cannot hold the printer busy for ever.  Generous: one feed is at most a
// flow quantum, and a page that runs out the step budget takes seconds.
#define LASERWRITER_REQUEST_TIMEOUT_MS 600000.0

// What a successful exitserver writes among the job's replies (platen's
// embedding guide): the one trace a job leaves of having made its changes
// permanent, counted for appletalk.printer.interpreter_permanent_jobs.
static const char k_exitserver_ack[] = "%%[exitserver: permanent state may be changed]%%";
#define LASERWRITER_ACK_LEN (sizeof(k_exitserver_ack) - 1)

// ============================================================================
// Type Definitions (Private)
// ============================================================================

// Where the %%Title: scanner is.
typedef enum { TITLE_SEARCHING = 0, TITLE_COLLECTING, TITLE_DONE } title_scan_state_t;

// Where the job is with the transport.
typedef enum {
    JOB_IDLE = 0, // no job
    JOB_OPENING, // OPEN issued, OPENED not yet in
    JOB_READY, // opened; nothing outstanding
    JOB_FEEDING, // FEED issued
    JOB_FINISHING // FINISH issued
} job_state_t;

// The single job (a LaserWriter serves one connection at a time).
typedef struct {
    job_state_t state;
    uint32_t job_id;
    uint32_t pages; // as of the last acknowledgement
    uint64_t bytes; // fed so far
    uint32_t span; // the job's log span (lw_ev_job_begin)
    bool ended_early; // a feed reported the job ended before its data did
    double deadline_ms; // host time by which the outstanding request must be answered
    uint32_t feed_seq; // the sequence of the FEED outstanding
    // A FAILED owed to the PAP layer, told from the next poll tick rather
    // than from inside the call that failed (laserwriter_job.h)
    bool fail_pending;
    char fail_why[96];
    char title[LASERWRITER_TITLE_MAX + 1]; // as the driver wrote it (MacRoman): the status text's
    char title_utf8[LASERWRITER_TITLE_MAX + 1]; // the same, for logs, the sink and the page
    title_scan_state_t title_state;
    uint8_t title_window_len; // bytes of the "%%Title:" pattern matched so far
    byteq_t output; // program output not yet read by the PAP layer
    size_t output_dropped; // bytes lost to LASERWRITER_OUTPUT_MAX
    uint32_t documents; // finished jobs handed to the sink
    uint32_t last_pages;
    char last_outcome[128];
    laserwriter_listener_t listener;
    void *listener_ctx;
    struct atalk_conn *conn; // whose clock the job runs on (laserwriter_job_begin)
    // The printer the jobs run on (laserwriter_job.h, "The printer")
    uint32_t printer_id; // 0 until its first job
    uint32_t printer_jobs; // jobs it has served
    uint32_t printer_permanent_jobs; // of those, jobs acknowledged by exitserver
    char ack_window[LASERWRITER_ACK_LEN]; // the last reply bytes, for the acknowledgement
    size_t ack_fill;
    bool ack_seen; // this job's replies carried it
    uint32_t printer_counter; // the last printer id handed out; ids never repeat
} laserwriter_state_t;

static laserwriter_state_t s_lw;

// ============================================================================
// Forward Declarations
// ============================================================================

static void lw_poll_cb(void *source, uint64_t data);

// ============================================================================
// Static Helpers
// ============================================================================

// True while the transport owes an answer.
static bool lw_outstanding(void) {
    return s_lw.state == JOB_OPENING || s_lw.state == JOB_FEEDING || s_lw.state == JOB_FINISHING;
}

// Host milliseconds (monotonic): the clock the interpreter's work runs on.
static double lw_host_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

// Tells the PAP layer.
static void lw_notify(laserwriter_event_t event, const char *detail) {
    if (s_lw.listener)
        s_lw.listener(event, detail ? detail : "", s_lw.listener_ctx);
}

// Arms the transport poll tick for one period; re-armed from the tick
// while a request is outstanding.
static void lw_poll_arm(void) {
    atalk_timer_arm(atalk_peer_timer(s_lw.conn, ATALK_PEER_LW_POLL), 0, LASERWRITER_POLL_NS);
}

// Cancels the poll tick.
static void lw_poll_disarm(void) {
    atalk_timer_cancel_all(atalk_peer_timer(s_lw.conn, ATALK_PEER_LW_POLL));
}

// The current printer's id, taking a new one when there is none (the
// transport creates the interpreter on the first open for it).
static uint32_t lw_printer_id(void) {
    if (s_lw.printer_id == 0) {
        if (++s_lw.printer_counter == 0)
            s_lw.printer_counter = 1;
        s_lw.printer_id = s_lw.printer_counter;
        s_lw.printer_jobs = 0;
        s_lw.printer_permanent_jobs = 0;
        LOG(2, "laserwriter: printer %u in service", (unsigned)s_lw.printer_id);
    }
    return s_lw.printer_id;
}

// Watches the reply stream for exitserver's acknowledgement; the line may
// span replies.  Counted once per job.
static void lw_scan_ack(const uint8_t *bytes, size_t len) {
    for (size_t i = 0; i < len && !s_lw.ack_seen; i++) {
        if (s_lw.ack_fill == LASERWRITER_ACK_LEN) {
            memmove(s_lw.ack_window, s_lw.ack_window + 1, LASERWRITER_ACK_LEN - 1);
            s_lw.ack_fill--;
        }
        s_lw.ack_window[s_lw.ack_fill++] = (char)bytes[i];
        if (s_lw.ack_fill == LASERWRITER_ACK_LEN &&
            memcmp(s_lw.ack_window, k_exitserver_ack, LASERWRITER_ACK_LEN) == 0) {
            s_lw.ack_seen = true;
            s_lw.printer_permanent_jobs++;
            LOG(2, "laserwriter: job %u made its changes permanent (exitserver) on printer %u", (unsigned)s_lw.job_id,
                (unsigned)s_lw.printer_id);
        }
    }
}

// Appends `len` bytes to the unread-output buffer, dropping past the cap.
static void lw_output_append(const uint8_t *bytes, size_t len) {
    if (bytes && len && !byteq_append(&s_lw.output, bytes, len, LASERWRITER_OUTPUT_MAX))
        s_lw.output_dropped += len;
}

// Queues what a feed or a finish produced: the reply channel first, then
// the error reports, as the library ordered them.
static void lw_take_output(const uint8_t *reply, size_t reply_len, const uint8_t *errors, size_t errors_len) {
    if (reply_len) {
        LOG(3, "laserwriter: job %u reply %zu bytes", (unsigned)s_lw.job_id, reply_len);
        lw_scan_ack(reply, reply_len);
    }
    lw_output_append(reply, reply_len);
    if (errors_len) {
        LOG(2, "laserwriter: job %u error report: %.*s", (unsigned)s_lw.job_id,
            (int)(errors_len > 200 ? 200 : errors_len), errors);
        lw_output_append(errors, errors_len);
    }
}

// Scans fed bytes for the driver's "%%Title: <name>" line and keeps the
// name; the pattern and the line may each span feeds.
static void lw_scan_title(const uint8_t *data, size_t len) {
    static const char pattern[] = "%%Title:";
    const size_t pattern_len = sizeof(pattern) - 1;
    if (s_lw.title_state == TITLE_DONE)
        return; // found in an earlier feed
    for (size_t i = 0; i < len && s_lw.title_state != TITLE_DONE; i++) {
        char c = (char)data[i];
        if (s_lw.title_state == TITLE_SEARCHING) {
            // Byte-at-a-time prefix match; a mismatch restarts on the same byte
            if (c == pattern[s_lw.title_window_len]) {
                if (++s_lw.title_window_len == pattern_len)
                    s_lw.title_state = TITLE_COLLECTING;
            } else {
                s_lw.title_window_len = (c == pattern[0]) ? 1 : 0;
            }
            continue;
        }
        if (c == '\r' || c == '\n') {
            s_lw.title_state = TITLE_DONE;
            break;
        }
        size_t n = strlen(s_lw.title);
        // Leading blanks and the driver's optional quoting are not part of the name
        if (n == 0 && (c == ' ' || c == '\t' || c == '(' || c == '"'))
            continue;
        if (n < LASERWRITER_TITLE_MAX) {
            s_lw.title[n] = c;
            s_lw.title[n + 1] = '\0';
        }
    }
    if (s_lw.title_state == TITLE_DONE) {
        // Strip a closing quote or parenthesis and trailing blanks
        size_t n = strlen(s_lw.title);
        while (n > 0 && (s_lw.title[n - 1] == ' ' || s_lw.title[n - 1] == ')' || s_lw.title[n - 1] == '"'))
            s_lw.title[--n] = '\0';
        // The driver writes the comment in MacRoman: converted once, for
        // everything that is not the Mac (the log, the sink, the page)
        macroman_to_utf8((const uint8_t *)s_lw.title, n, s_lw.title_utf8, sizeof(s_lw.title_utf8));
        LOG(2, "laserwriter: job %u title '%s'", (unsigned)s_lw.job_id, s_lw.title_utf8);
    }
}

// Forgets the job's per-job fields; output stays readable.
static void lw_release(void) {
    // A job that failed before OPENED never logged its begin: no end either
    if (s_lw.span)
        log_event_end(&lw_ev_job_end, atalk_printer_object(), s_lw.span, (unsigned)s_lw.job_id, (unsigned)s_lw.pages,
                      (unsigned long long)s_lw.bytes, (const char *)s_lw.title_utf8, (const char *)s_lw.last_outcome);
    s_lw.span = 0;
    s_lw.bytes = 0;
    lw_poll_disarm();
    s_lw.state = JOB_IDLE;
    s_lw.pages = 0;
    s_lw.ended_early = false;
    s_lw.title[0] = '\0';
    s_lw.title_utf8[0] = '\0';
    s_lw.title_state = TITLE_SEARCHING;
    s_lw.title_window_len = 0;
}

// The job is unusable: drop it, and tell the PAP layer why from the next
// poll tick -- never from inside a begin, feed or finish call, which may be
// what failed (laserwriter_job.h).
static void lw_fail(const char *why) {
    uint32_t job_id = s_lw.job_id;
    LOG(1, "laserwriter: job %u failed: %s", (unsigned)job_id, why);
    laserwriter_transport_abandon(job_id);
    snprintf(s_lw.last_outcome, sizeof(s_lw.last_outcome), "failed: %s", why);
    lw_release();
    s_lw.fail_pending = true;
    snprintf(s_lw.fail_why, sizeof(s_lw.fail_why), "%s", why);
    lw_poll_arm();
}

// True when a transport answer names the job we hold.
static bool lw_is_ours(uint32_t job_id, const char *what) {
    if (s_lw.state != JOB_IDLE && job_id == s_lw.job_id)
        return true;
    LOG(3, "laserwriter: %s for job %u ignored (holding job %u)", what, (unsigned)job_id,
        s_lw.state == JOB_IDLE ? 0u : (unsigned)s_lw.job_id);
    return false;
}

// The poll tick: drains the transport, checks the open deadline, and stays
// armed while an answer is owed.
static void lw_poll_cb(void *source, uint64_t data) {
    (void)source;
    (void)data;
    if (s_lw.fail_pending) {
        s_lw.fail_pending = false;
        lw_notify(LASERWRITER_EVENT_FAILED, s_lw.fail_why);
        return; // the job is gone; nothing is outstanding
    }
    laserwriter_transport_poll();
    if (s_lw.fail_pending) {
        lw_poll_arm(); // told on the next tick
        return;
    }
    if (lw_outstanding() && lw_host_ms() >= s_lw.deadline_ms) {
        lw_fail(s_lw.state == JOB_OPENING ? "the interpreter did not start" : "the interpreter stopped answering");
        return;
    }
    if (lw_outstanding())
        lw_poll_arm();
}

// ============================================================================
// Transport callbacks
// ============================================================================

// OPENED: the job takes data.
static void lw_on_opened(uint32_t job_id, bool printer_restarted, void *ctx) {
    (void)ctx;
    if (!lw_is_ours(job_id, "OPENED") || s_lw.state != JOB_OPENING)
        return;
    if (printer_restarted) {
        // A device restart: what earlier jobs downloaded is gone
        LOG(1, "laserwriter: printer %u was wedged by an earlier job; restarted (downloads lost)",
            (unsigned)s_lw.printer_id);
        s_lw.printer_jobs = 0;
        s_lw.printer_permanent_jobs = 0;
    }
    s_lw.printer_jobs++;
    s_lw.state = JOB_READY;
    s_lw.bytes = 0;
    s_lw.span = log_event(&lw_ev_job_begin, atalk_printer_object(), (unsigned)job_id);
    LOG(2, "laserwriter: job %u started on printer %u (%s)", (unsigned)job_id, (unsigned)s_lw.printer_id,
        laserwriter_transport_name());
    lw_notify(LASERWRITER_EVENT_OPENED, NULL);
}

// OPEN_FAILED: the configuration was refused or the interpreter is gone.
static void lw_on_open_failed(uint32_t job_id, const char *error, void *ctx) {
    (void)ctx;
    if (!lw_is_ours(job_id, "OPEN_FAILED"))
        return;
    lw_fail(error && *error ? error : "the interpreter refused the job");
}

// FED: the feed ran; its output is queued and the next read may go out.
static void lw_on_fed(uint32_t job_id, uint32_t sequence, laserwriter_feed_status_t status, uint32_t pages,
                      const uint8_t *reply, size_t reply_len, const uint8_t *errors, size_t errors_len, bool truncated,
                      void *ctx) {
    (void)ctx;
    if (!lw_is_ours(job_id, "FED") || s_lw.state != JOB_FEEDING)
        return;
    if (sequence != s_lw.feed_seq) {
        // One feed is outstanding at a time, so this is a sequencing fault
        LOG(1, "laserwriter: job %u: FED answers feed %u, %u is outstanding", (unsigned)job_id, (unsigned)sequence,
            (unsigned)s_lw.feed_seq);
        lw_fail("the interpreter answered another feed");
        return;
    }
    if (status == LASERWRITER_FEED_FAILED) {
        lw_fail("feed failed");
        return;
    }
    if (truncated)
        LOG(1, "laserwriter: job %u: output truncated by the transport", (unsigned)job_id);
    if (status == LASERWRITER_FEED_ENDED && !s_lw.ended_early) {
        LOG(3, "laserwriter: job %u ended before its data did; later data is discarded", (unsigned)job_id);
        s_lw.ended_early = true;
    }
    s_lw.pages = pages;
    s_lw.state = JOB_READY;
    lw_take_output(reply, reply_len, errors, errors_len);
    lw_notify(LASERWRITER_EVENT_FED, NULL);
}

// FINISHED: the document is counted and handed to the sink; the job is over.
static void lw_on_finished(uint32_t job_id, const laserwriter_finish_result_t *res, void *ctx) {
    (void)ctx;
    if (!lw_is_ours(job_id, "FINISHED") || s_lw.state != JOB_FINISHING)
        return;
    lw_take_output(res->reply, res->reply_len, res->errors, res->errors_len);
    if (s_lw.output_dropped) {
        LOG(1, "laserwriter: job %u: %zu output bytes dropped (unread output over %u bytes)", (unsigned)job_id,
            s_lw.output_dropped, LASERWRITER_OUTPUT_MAX);
        s_lw.output_dropped = 0;
    }
    const char *error_name = res->error_name ? res->error_name : "";
    const char *offending = res->offending ? res->offending : "";
    bool budget_exceeded = res->outcome == LASERWRITER_OUTCOME_BUDGET;
    printer_document_t doc = {.log_gate = &log_gate_atalk_printer,
                              .printer = "LaserWriter",
                              .slug = NULL, // its files carry no printer prefix
                              .job_id = job_id,
                              .title = s_lw.title_utf8,
                              .pdf = res->pdf,
                              .pdf_len = res->pdf_len,
                              .pages = res->pages,
                              .ok = res->outcome == LASERWRITER_OUTCOME_OK,
                              .detail = ""};
    s_lw.last_pages = doc.pages;
    s_lw.pages = doc.pages;
    if (res->outcome == LASERWRITER_OUTCOME_FAILED) {
        // The document could not be closed or the worker is gone: the job
        // failed (FAILED, not FINISHED -- PAP must not count it as printed)
        char why[96];
        snprintf(why, sizeof why, "the finish failed%s%s", error_name[0] ? ": " : "", error_name);
        lw_fail(why);
        return;
    } else if (budget_exceeded) {
        LOG(1, "laserwriter: job %u '%s' stopped by the execution budget after %u pages", (unsigned)job_id,
            s_lw.title_utf8, (unsigned)doc.pages);
        snprintf(s_lw.last_outcome, sizeof(s_lw.last_outcome), "budget");
    } else if (!doc.ok) {
        LOG(1, "laserwriter: job %u '%s' error: %s in %s (%u pages kept)", (unsigned)job_id, s_lw.title_utf8,
            error_name, offending, (unsigned)doc.pages);
        snprintf(s_lw.last_outcome, sizeof(s_lw.last_outcome), "error: %s in %s", error_name, offending);
    } else {
        LOG(2, "laserwriter: job %u '%s' complete: %u pages, %zu bytes", (unsigned)job_id, s_lw.title_utf8,
            (unsigned)doc.pages, doc.pdf_len);
        snprintf(s_lw.last_outcome, sizeof(s_lw.last_outcome), "ok");
    }
    // A job that shows no page and ends cleanly is a query or a placeholder:
    // a LaserWriter prints nothing for it.  An error keeps its document.
    // The ring transport has no bytes here (the worker posted the PDF to
    // the page); the count still moves.
    if (doc.pages > 0 || !doc.ok) {
        s_lw.documents++;
        if (doc.pdf) {
            // What went wrong, for the sink's report: last_outcome's words
            char detail[sizeof(s_lw.last_outcome) + 16];
            if (budget_exceeded)
                snprintf(detail, sizeof detail, "execution budget spent");
            else
                snprintf(detail, sizeof detail, "%s", doc.ok ? "" : s_lw.last_outcome);
            doc.detail = detail;
            printer_sink_document(&doc);
        }
    }
    lw_release();
    lw_notify(LASERWRITER_EVENT_FINISHED, NULL);
}

// ============================================================================
// Operations (Public API)
// ============================================================================

bool laserwriter_job_available(void) {
    return true;
}

void laserwriter_job_register_timers(struct atalk_conn *conn) {
    atalk_timer_init(conn, atalk_peer_timer(conn, ATALK_PEER_LW_POLL), "laserwriter.transport_poll", &lw_poll_cb);
    laserwriter_transport_register_timers(conn);
}

void laserwriter_job_set_listener(laserwriter_listener_t fn, void *ctx) {
    static const laserwriter_transport_callbacks_t callbacks = {
        .on_opened = lw_on_opened,
        .on_open_failed = lw_on_open_failed,
        .on_fed = lw_on_fed,
        .on_finished = lw_on_finished,
    };
    s_lw.listener = fn;
    s_lw.listener_ctx = ctx;
    laserwriter_transport_set_callbacks(&callbacks, NULL);
}

struct atalk_conn *laserwriter_job_conn(void) {
    return s_lw.conn;
}

void laserwriter_job_unplug(struct atalk_conn *conn) {
    if (s_lw.conn == conn) {
        lw_poll_disarm();
        s_lw.conn = NULL;
    }
}

bool laserwriter_job_begin(struct atalk_conn *conn, uint32_t job_id) {
    if (s_lw.state != JOB_IDLE)
        laserwriter_job_abort();
    s_lw.conn = conn;
    // The three identity values are the ones systemdict must agree with
    static const laserwriter_identity_t identity[] = {
        {"product",  "(" LASERWRITER_PRODUCT ")"},
        {"version",  "(" LASERWRITER_VERSION ")"},
        {"revision", LASERWRITER_REVISION       },
    };
    laserwriter_job_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.identity = identity;
    cfg.identity_len = sizeof(identity) / sizeof(identity[0]);
    cfg.prelude = laserwriter_prelude_ps;
    cfg.prelude_len = sizeof(laserwriter_prelude_ps);
    cfg.compress = true;
    cfg.embed_all_fonts = false; // the driver downloads what it needs; resident faces stay references
    cfg.step_budget = LASERWRITER_STEP_BUDGET;
    s_lw.fail_pending = false; // an old job's failure is no news to a new one
    s_lw.job_id = job_id;
    s_lw.title[0] = '\0';
    s_lw.title_utf8[0] = '\0';
    s_lw.title_state = TITLE_SEARCHING;
    s_lw.title_window_len = 0;
    s_lw.pages = 0;
    s_lw.ended_early = false;
    s_lw.ack_fill = 0;
    s_lw.ack_seen = false;
    if (!laserwriter_transport_open(lw_printer_id(), job_id, &cfg)) {
        LOG(1, "laserwriter: job %u: the transport refused the open", (unsigned)job_id);
        s_lw.job_id = 0;
        return false;
    }
    s_lw.state = JOB_OPENING;
    s_lw.deadline_ms = lw_host_ms() + LASERWRITER_OPEN_TIMEOUT_MS;
    lw_poll_arm();
    LOG(2, "laserwriter: job %u opening", (unsigned)job_id);
    return true;
}

bool laserwriter_job_active(void) {
    return s_lw.state != JOB_IDLE;
}

bool laserwriter_job_ready(void) {
    return s_lw.state == JOB_READY;
}

bool laserwriter_job_finishing(void) {
    return s_lw.state == JOB_FINISHING;
}

bool laserwriter_job_feed(uint32_t sequence, const uint8_t *data, size_t len) {
    if (s_lw.state != JOB_READY) {
        LOG(1, "laserwriter: job %u: feed while not ready (state %d)", (unsigned)s_lw.job_id, (int)s_lw.state);
        return false;
    }
    if (data && len)
        lw_scan_title(data, len);
    s_lw.bytes += len;
    if (!laserwriter_transport_feed(s_lw.job_id, sequence, data, len)) {
        lw_fail("the transport refused the feed");
        return false;
    }
    s_lw.state = JOB_FEEDING;
    s_lw.feed_seq = sequence;
    s_lw.deadline_ms = lw_host_ms() + LASERWRITER_REQUEST_TIMEOUT_MS;
    lw_poll_arm();
    return true;
}

size_t laserwriter_job_read_output(uint8_t *buf, size_t cap) {
    return buf ? byteq_read(&s_lw.output, buf, cap) : 0;
}

void laserwriter_job_discard_output(void) {
    byteq_clear(&s_lw.output);
    s_lw.output_dropped = 0;
}

bool laserwriter_job_finish(void) {
    if (s_lw.state != JOB_READY) {
        LOG(1, "laserwriter: job %u: finish while not ready (state %d)", (unsigned)s_lw.job_id, (int)s_lw.state);
        return false;
    }
    if (!laserwriter_transport_finish(s_lw.job_id, s_lw.title_utf8)) {
        lw_fail("the transport refused the finish");
        return false;
    }
    s_lw.state = JOB_FINISHING;
    s_lw.deadline_ms = lw_host_ms() + LASERWRITER_REQUEST_TIMEOUT_MS;
    lw_poll_arm();
    return true;
}

void laserwriter_job_abort(void) {
    if (s_lw.state == JOB_IDLE)
        return;
    LOG(2, "laserwriter: job %u '%s' abandoned mid-job", (unsigned)s_lw.job_id, s_lw.title_utf8);
    snprintf(s_lw.last_outcome, sizeof(s_lw.last_outcome), "abandoned");
    laserwriter_transport_abandon(s_lw.job_id);
    lw_release();
    // Output of an abandoned job has no reader
    byteq_clear(&s_lw.output);
    s_lw.output_dropped = 0;
}

void laserwriter_job_status(char *out, size_t cap) {
    if (!out || cap == 0)
        return;
    if (s_lw.state == JOB_IDLE) {
        snprintf(out, cap, "status: idle");
        return;
    }
    if (s_lw.state == JOB_OPENING) {
        snprintf(out, cap, "status: starting up");
        return;
    }
    uint32_t pages = s_lw.pages;
    const char *state = pages > 0 ? "printing" : "busy";
    if (s_lw.title[0])
        snprintf(out, cap, "status: %s; source: AppleTalk; job: %s", state, s_lw.title);
    else
        snprintf(out, cap, "status: %s; source: AppleTalk", state);
    if (pages > 0) {
        size_t n = strlen(out);
        if (n < cap)
            snprintf(out + n, cap - n, "; page: %u", (unsigned)pages);
    }
}

uint32_t laserwriter_job_pages(void) {
    return s_lw.state == JOB_IDLE ? 0 : s_lw.pages;
}

uint32_t laserwriter_job_documents(void) {
    return s_lw.documents;
}

uint32_t laserwriter_job_last_pages(void) {
    return s_lw.last_pages;
}

const char *laserwriter_job_last_outcome(void) {
    return s_lw.last_outcome;
}

// ============================================================================
// The printer
// ============================================================================

void laserwriter_printer_retire(void) {
    laserwriter_job_abort();
    if (s_lw.printer_id) {
        LOG(2, "laserwriter: printer %u retired after %u jobs", (unsigned)s_lw.printer_id, (unsigned)s_lw.printer_jobs);
        laserwriter_transport_printer_free(s_lw.printer_id);
    }
    s_lw.printer_id = 0;
    s_lw.printer_jobs = 0;
    s_lw.printer_permanent_jobs = 0;
}

uint32_t laserwriter_printer_jobs(void) {
    return s_lw.printer_jobs;
}

uint32_t laserwriter_printer_permanent_jobs(void) {
    return s_lw.printer_permanent_jobs;
}

#else // !GS_PLATEN

// ============================================================================
// The spool-only printer (builds without the interpreter)
// ============================================================================
//
// Without the interpreter the printer is a spooler: it cannot run a job's
// program, so it answers the driver's queries itself, from the comments
// that frame them (DSC 3.0: %%?Begin...Query ... %%?End...Query: <default>),
// and the job's PostScript, captured by the PAP layer, is the job's only
// output.  It keeps the interpreter's contract (laserwriter_job.h): begin,
// feed and finish are answered by OPENED, FED and FINISHED a moment later
// from the poll tick, never from inside the call; a query's answer is the
// job's output, readable at the FED of the feed that completed the query;
// and the PAP layer ends the job's output with EOF at FINISHED, as it does
// for the interpreter.  So one PAP path serves both builds.
//
// The answers:
//   - a font list query: the resident fonts, one per line, then "*";
//   - a font query: "/<name>:Yes" or ":No" per font asked for, then "*";
//   - a procset query: "1" when a job on this printer made the procset
//     permanent (exitserver), else "0" -- the LaserWriter driver's PatchPrep
//     query for (AppleDict md) reads them as "installed" and "absent";
//   - any other query: its default, the value its %%?End comment names --
//     what DSC asks of a spooler (LaserWriter 8 asks whether it talks to
//     one, and is told "spooler").
// An exitserver section (%%BeginExitServer ... %%EndExitServer) is
// acknowledged as a LaserWriter does, and the procsets the job defines stay
// installed until the printer is retired.

// Guest time between a request and its event: a worker's turnaround, as
// the direct transport's (LASERWRITER_DIRECT_DELAY_NS).
#define SPOOL_EVENT_NS       1000000ull

// Longest line the scanner keeps; DSC comments are far shorter.  A longer
// line is a program line, and only its start is looked at.
#define SPOOL_LINE_MAX       256

// Procsets the printer keeps installed, and the longest name kept.
#define SPOOL_PROCSETS_MAX   4
#define SPOOL_PROCSET_NAME   96

// What a LaserWriter writes when exitserver succeeds (the interpreter's
// k_exitserver_ack, with the newline `=` gives it).
#define SPOOL_EXITSERVER_ACK "%%[exitserver: permanent state may be changed]%%\n"

// The status text while a job is held.
#define SPOOL_STATUS_BUSY    "status: print spooler processing job"

// The fonts a LaserWriter has resident.
static const char *const k_spool_fonts[] = {
    "Courier",     "Courier-Bold",   "Courier-Oblique",   "Courier-BoldOblique",
    "Helvetica",   "Helvetica-Bold", "Helvetica-Oblique", "Helvetica-BoldOblique",
    "Times-Roman", "Times-Bold",     "Times-Italic",      "Times-BoldItalic",
    "Symbol"};

// Where the job is (the interpreter's job_state_t, without a transport).
typedef enum { SPOOL_IDLE = 0, SPOOL_OPENING, SPOOL_READY, SPOOL_FEEDING, SPOOL_FINISHING } spool_state_t;

// The query being read.
typedef enum { SQ_NONE = 0, SQ_GENERIC, SQ_FONT_LIST, SQ_FONT, SQ_PROCSET } spool_query_t;

typedef struct {
    spool_state_t state;
    uint32_t job_id;
    struct atalk_conn *conn; // whose clock the events run on
    laserwriter_listener_t listener;
    void *listener_ctx;
    byteq_t output; // answers not yet read by the PAP layer
    // The line scanner: the line being read, and the query it is in
    char line[SPOOL_LINE_MAX];
    size_t line_len;
    spool_query_t query;
    byteq_t answer; // the open query's answer, given at its %%?End
    char query_procset[SPOOL_PROCSET_NAME];
    // What the job is
    bool in_exitserver; // between %%BeginExitServer and %%EndExitServer
    bool exitserver; // the job made its changes permanent
    char job_procsets[SPOOL_PROCSETS_MAX][SPOOL_PROCSET_NAME];
    unsigned job_procset_count;
    bool header_seen; // a "%!" header line
    bool header_document; // ... that names a document (not a query or an exitserver job)
    bool content_seen; // program text outside any query
    uint32_t pages; // %%Page: comments
    // The printer: procsets made permanent, and the counters
    char procsets[SPOOL_PROCSETS_MAX][SPOOL_PROCSET_NAME];
    unsigned procset_count;
    uint32_t documents;
    uint32_t last_pages;
    char last_outcome[32];
} spool_state_data_t;

static spool_state_data_t s_spool;

// Tells the PAP layer.
static void spool_notify(laserwriter_event_t event) {
    if (s_spool.listener)
        s_spool.listener(event, "", s_spool.listener_ctx);
}

// The next event goes out from the poll tick, a moment from now.
static void spool_arm(void) {
    atalk_timer_arm(atalk_peer_timer(s_spool.conn, ATALK_PEER_LW_POLL), 0, SPOOL_EVENT_NS);
}

static void spool_disarm(void) {
    atalk_timer_cancel_all(atalk_peer_timer(s_spool.conn, ATALK_PEER_LW_POLL));
}

// Queues `len` bytes of output, dropping past the cap as the interpreter's does.
static void spool_output(const char *text, size_t len) {
    if (len && !byteq_append(&s_spool.output, (const uint8_t *)text, len, LASERWRITER_OUTPUT_MAX))
        LOG(1, "laserwriter: job %u: dropping %zu reply bytes", (unsigned)s_spool.job_id, len);
}

// Adds text to the open query's answer.
static void spool_answer(const char *text) {
    byteq_append(&s_spool.answer, (const uint8_t *)text, strlen(text), LASERWRITER_OUTPUT_MAX);
}

// True when line `l` begins with `prefix`.
static bool spool_starts(const char *l, const char *prefix) {
    return strncmp(l, prefix, strlen(prefix)) == 0;
}

// The text after a comment's first colon, without leading blanks ("" when none).
static const char *spool_value(const char *l) {
    const char *v = strchr(l, ':');
    if (!v)
        return "";
    v++;
    while (*v == ' ' || *v == '\t')
        v++;
    return v;
}

// True when `name` is resident.
static bool spool_font_resident(const char *name, size_t len) {
    for (size_t i = 0; i < sizeof(k_spool_fonts) / sizeof(k_spool_fonts[0]); i++)
        if (strlen(k_spool_fonts[i]) == len && memcmp(k_spool_fonts[i], name, len) == 0)
            return true;
    return false;
}

// A font query's names (its %%?BeginFontQuery: line and %%+ continuations):
// "/<name>:Yes" or ":No" for each.
static void spool_font_names(const char *names) {
    const char *p = names;
    while (*p) {
        while (*p == ' ' || *p == '\t')
            p++;
        const char *start = p;
        while (*p && *p != ' ' && *p != '\t')
            p++;
        size_t len = (size_t)(p - start);
        if (len == 0)
            continue;
        char line[SPOOL_LINE_MAX + 8];
        snprintf(line, sizeof line, "/%.*s:%s\n", (int)len, start, spool_font_resident(start, len) ? "Yes" : "No");
        spool_answer(line);
    }
}

// True when a job on this printer installed procset `name`.
static bool spool_procset_installed(const char *name) {
    for (unsigned i = 0; i < s_spool.procset_count; i++)
        if (strcmp(s_spool.procsets[i], name) == 0)
            return true;
    return false;
}

// A query's %%?End comment: its answer becomes the job's output.
static void spool_end_query(const char *l) {
    switch (s_spool.query) {
    case SQ_FONT_LIST:
        for (size_t i = 0; i < sizeof(k_spool_fonts) / sizeof(k_spool_fonts[0]); i++) {
            spool_answer(k_spool_fonts[i]);
            spool_answer("\n");
        }
        spool_answer("*\n");
        break;
    case SQ_FONT:
        spool_answer("*\n");
        break;
    case SQ_PROCSET:
        spool_answer(spool_procset_installed(s_spool.query_procset) ? "1\n" : "0\n");
        break;
    case SQ_GENERIC:
        spool_answer(spool_value(l));
        spool_answer("\n");
        break;
    case SQ_NONE:
        return;
    }
    size_t n = byteq_len(&s_spool.answer);
    LOG(2, "laserwriter: job %u: query answered (%zu bytes, no interpreter)", (unsigned)s_spool.job_id, n);
    spool_output((const char *)byteq_data(&s_spool.answer), n);
    byteq_clear(&s_spool.answer);
    s_spool.query = SQ_NONE;
}

// One whole line of the job.
static void spool_line(const char *l) {
    if (spool_starts(l, "%%?Begin")) {
        byteq_clear(&s_spool.answer);
        if (spool_starts(l, "%%?BeginFontListQuery"))
            s_spool.query = SQ_FONT_LIST;
        else if (spool_starts(l, "%%?BeginFontQuery")) {
            s_spool.query = SQ_FONT;
            spool_font_names(spool_value(l));
        } else if (spool_starts(l, "%%?BeginProcSetQuery")) {
            s_spool.query = SQ_PROCSET;
            snprintf(s_spool.query_procset, sizeof s_spool.query_procset, "%s", spool_value(l));
        } else
            s_spool.query = SQ_GENERIC;
        return;
    }
    if (spool_starts(l, "%%?End")) {
        spool_end_query(l);
        return;
    }
    if (s_spool.query == SQ_FONT && spool_starts(l, "%%+")) {
        spool_font_names(l + 3);
        return;
    }
    if (s_spool.query != SQ_NONE)
        return; // the query's own program
    if (spool_starts(l, "%%BeginExitServer")) {
        s_spool.in_exitserver = true;
    } else if (spool_starts(l, "%%EndExitServer")) {
        if (s_spool.in_exitserver && !s_spool.exitserver) {
            s_spool.exitserver = true;
            spool_output(SPOOL_EXITSERVER_ACK, strlen(SPOOL_EXITSERVER_ACK));
        }
        s_spool.in_exitserver = false;
    } else if (spool_starts(l, "%%BeginProcSet:")) {
        if (s_spool.job_procset_count < SPOOL_PROCSETS_MAX)
            snprintf(s_spool.job_procsets[s_spool.job_procset_count++], SPOOL_PROCSET_NAME, "%s", spool_value(l));
    } else if (spool_starts(l, "%%Page:")) {
        s_spool.pages++;
    } else if (spool_starts(l, "%!")) {
        // DSC: the header's keyword names what the file is; queries and
        // exitserver jobs print nothing
        const char *kw = strchr(l, ' ');
        bool special = kw && (spool_starts(kw + 1, "Query") || spool_starts(kw + 1, "ExitServer"));
        s_spool.header_seen = true;
        if (!special)
            s_spool.header_document = true;
    } else if (l[0] != '%' && l[0] != '\0' && !s_spool.in_exitserver) {
        s_spool.content_seen = true;
    }
}

// Ends the line being read.
static void spool_end_line(void) {
    s_spool.line[s_spool.line_len] = '\0';
    spool_line(s_spool.line);
    s_spool.line_len = 0;
}

// Reads the job's bytes line by line (CR, LF or both end a line).
static void spool_scan(const uint8_t *data, size_t len) {
    for (size_t i = 0; i < len; i++) {
        char c = (char)data[i];
        if (c == '\r' || c == '\n') {
            spool_end_line();
            continue;
        }
        if (s_spool.line_len < SPOOL_LINE_MAX - 1)
            s_spool.line[s_spool.line_len++] = c;
    }
}

// Forgets the job's scan; the output stays readable.
static void spool_release(void) {
    spool_disarm();
    s_spool.state = SPOOL_IDLE;
    s_spool.line_len = 0;
    s_spool.query = SQ_NONE;
    byteq_clear(&s_spool.answer);
    s_spool.in_exitserver = false;
    s_spool.exitserver = false;
    s_spool.job_procset_count = 0;
    s_spool.header_seen = false;
    s_spool.header_document = false;
    s_spool.content_seen = false;
    s_spool.pages = 0;
}

// The poll tick: the outstanding request's event.
static void spool_poll_cb(void *source, uint64_t data) {
    (void)source;
    (void)data;
    switch (s_spool.state) {
    case SPOOL_OPENING:
        s_spool.state = SPOOL_READY;
        LOG(2, "laserwriter: job %u started (spool only)", (unsigned)s_spool.job_id);
        spool_notify(LASERWRITER_EVENT_OPENED);
        break;
    case SPOOL_FEEDING:
        s_spool.state = SPOOL_READY;
        spool_notify(LASERWRITER_EVENT_FED);
        break;
    case SPOOL_FINISHING: {
        if (s_spool.line_len)
            spool_end_line(); // a last line without its newline
        bool document = s_spool.header_document || (!s_spool.header_seen && s_spool.content_seen);
        if (s_spool.exitserver) {
            // What the job defined stays with the printer
            for (unsigned i = 0; i < s_spool.job_procset_count && s_spool.procset_count < SPOOL_PROCSETS_MAX; i++)
                if (!spool_procset_installed(s_spool.job_procsets[i]))
                    snprintf(s_spool.procsets[s_spool.procset_count++], SPOOL_PROCSET_NAME, "%s",
                             s_spool.job_procsets[i]);
            document = false;
        }
        if (document) {
            s_spool.documents++;
            s_spool.last_pages = s_spool.pages;
        }
        snprintf(s_spool.last_outcome, sizeof s_spool.last_outcome, "ok");
        LOG(2, "laserwriter: job %u complete (spool only: %s, %u pages)", (unsigned)s_spool.job_id,
            document ? "a document" : "no document", (unsigned)s_spool.pages);
        spool_release();
        spool_notify(LASERWRITER_EVENT_FINISHED);
        break;
    }
    case SPOOL_IDLE:
    case SPOOL_READY:
        break;
    }
}

bool laserwriter_job_available(void) {
    return false; // no interpreter: the spooler answers
}

void laserwriter_job_register_timers(struct atalk_conn *conn) {
    atalk_timer_init(conn, atalk_peer_timer(conn, ATALK_PEER_LW_POLL), "laserwriter.transport_poll", &spool_poll_cb);
}

void laserwriter_job_set_listener(laserwriter_listener_t fn, void *ctx) {
    s_spool.listener = fn;
    s_spool.listener_ctx = ctx;
}

bool laserwriter_job_begin(struct atalk_conn *conn, uint32_t job_id) {
    if (s_spool.state != SPOOL_IDLE)
        laserwriter_job_abort();
    spool_release();
    s_spool.conn = conn;
    s_spool.job_id = job_id;
    s_spool.state = SPOOL_OPENING;
    spool_arm();
    return true;
}

struct atalk_conn *laserwriter_job_conn(void) {
    return s_spool.conn;
}

void laserwriter_job_unplug(struct atalk_conn *conn) {
    if (s_spool.conn == conn) {
        spool_disarm();
        s_spool.conn = NULL;
    }
}

bool laserwriter_job_active(void) {
    return s_spool.state != SPOOL_IDLE;
}

bool laserwriter_job_ready(void) {
    return s_spool.state == SPOOL_READY;
}

bool laserwriter_job_finishing(void) {
    return s_spool.state == SPOOL_FINISHING;
}

bool laserwriter_job_feed(uint32_t sequence, const uint8_t *data, size_t len) {
    (void)sequence;
    if (s_spool.state != SPOOL_READY) {
        LOG(1, "laserwriter: job %u: feed while not ready (state %d)", (unsigned)s_spool.job_id, (int)s_spool.state);
        return false;
    }
    if (data && len)
        spool_scan(data, len);
    s_spool.state = SPOOL_FEEDING;
    spool_arm();
    return true;
}

size_t laserwriter_job_read_output(uint8_t *buf, size_t cap) {
    return buf ? byteq_read(&s_spool.output, buf, cap) : 0;
}

void laserwriter_job_discard_output(void) {
    byteq_clear(&s_spool.output);
}

bool laserwriter_job_finish(void) {
    if (s_spool.state != SPOOL_READY) {
        LOG(1, "laserwriter: job %u: finish while not ready (state %d)", (unsigned)s_spool.job_id, (int)s_spool.state);
        return false;
    }
    s_spool.state = SPOOL_FINISHING;
    spool_arm();
    return true;
}

void laserwriter_job_abort(void) {
    if (s_spool.state == SPOOL_IDLE)
        return;
    LOG(2, "laserwriter: job %u abandoned mid-job", (unsigned)s_spool.job_id);
    snprintf(s_spool.last_outcome, sizeof s_spool.last_outcome, "abandoned");
    spool_release();
    byteq_clear(&s_spool.output); // no reader
}

void laserwriter_job_status(char *out, size_t cap) {
    if (out && cap)
        snprintf(out, cap, "%s", s_spool.state == SPOOL_IDLE ? "status: idle" : SPOOL_STATUS_BUSY);
}

uint32_t laserwriter_job_pages(void) {
    return 0; // nothing is shown
}

uint32_t laserwriter_job_documents(void) {
    return s_spool.documents;
}

uint32_t laserwriter_job_last_pages(void) {
    return s_spool.last_pages;
}

const char *laserwriter_job_last_outcome(void) {
    return s_spool.last_outcome;
}

// A new printer: nothing stays installed.
void laserwriter_printer_retire(void) {
    laserwriter_job_abort();
    s_spool.procset_count = 0;
}

// The interpreter's counters: a spooler has none.
uint32_t laserwriter_printer_jobs(void) {
    return 0;
}

uint32_t laserwriter_printer_permanent_jobs(void) {
    return 0;
}

#endif // GS_PLATEN
