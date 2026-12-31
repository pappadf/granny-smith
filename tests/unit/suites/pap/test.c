// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// The PAP server's capture: a job's PostScript is handed to the platform
// sink, whole, and never written anywhere by the core.  See Makefile.

#include "appletalk.h"
#include "appletalk_internal.h"
#include "laserwriter_job.h"
#include "test_assert.h"

#include "stub_event_type.h"
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

// --- stubs: ATP, NBP, the clock ------------------------------------------------

// A scheduler to hand out, so the printer registers its timers; they run
// through the stubs below, never through it.
static int g_scheduler_dummy;
struct scheduler *atalk_scheduler(const struct atalk_conn *conn) {
    (void)conn;
    return (struct scheduler *)&g_scheduler_dummy;
}
static uint64_t g_now_ns; // the guest clock, moved by the test
uint64_t atalk_now_ns(const struct atalk_conn *conn) {
    (void)conn;
    return g_now_ns;
}

// Timers fire when the test moves the clock (advance), as they fall due.
#define MAX_ARMED 8
static struct {
    atalk_timer_t *t;
    uint64_t data;
    uint64_t due;
} g_armed[MAX_ARMED];
static int g_n_armed;
void atalk_timer_init(struct atalk_conn *conn, atalk_timer_t *t, const char *event_name, atalk_timer_fn cb) {
    (void)conn;
    t->ev = stub_event_type(t, event_name, cb);
}
// The peer's handles of the process-level printer timers: one set here.
static atalk_timer_t g_peer_timers[ATALK_PEER_TIMERS];
atalk_timer_t *atalk_peer_timer(struct atalk_conn *conn, atalk_peer_timer_t which) {
    (void)conn;
    return &g_peer_timers[which];
}
void atalk_timer_arm(atalk_timer_t *t, uint64_t data, uint64_t delay_ns) {
    int i = 0;
    while (i < g_n_armed && !(g_armed[i].t == t && g_armed[i].data == data))
        i++;
    if (i == g_n_armed) {
        ASSERT_TRUE(g_n_armed < MAX_ARMED);
        g_n_armed++;
    }
    g_armed[i].t = t;
    g_armed[i].data = data;
    g_armed[i].due = g_now_ns + delay_ns;
}
void atalk_timer_cancel(atalk_timer_t *t, uint64_t data) {
    for (int i = 0; i < g_n_armed; i++)
        if (g_armed[i].t == t && g_armed[i].data == data)
            g_armed[i--] = g_armed[--g_n_armed];
}
void atalk_timer_cancel_all(atalk_timer_t *t) {
    for (int i = 0; i < g_n_armed; i++)
        if (g_armed[i].t == t)
            g_armed[i--] = g_armed[--g_n_armed];
}
// Move the clock on by `ns`, running each timer at its due time, earliest
// first, as a scheduler does: one a callback arms runs too if it falls due
// before the end.  (The job's events come a moment after its requests, so a
// SendData can follow an event within one step.)
static void advance(uint64_t ns) {
    uint64_t end = g_now_ns + ns;
    for (;;) {
        int k = -1;
        for (int i = 0; i < g_n_armed; i++)
            if (g_armed[i].due <= end && (k < 0 || g_armed[i].due < g_armed[k].due))
                k = i;
        if (k < 0)
            break;
        if (g_armed[k].due > g_now_ns)
            g_now_ns = g_armed[k].due;
        atalk_timer_t *t = g_armed[k].t;
        uint64_t data = g_armed[k].data;
        g_armed[k] = g_armed[--g_n_armed];
        stub_ev_callback(t->ev)(t, data);
    }
    g_now_ns = end;
}
void atp_unregister_socket_handler(struct atalk_network *net, uint8_t socket) {
    (void)net;
    (void)socket;
}

static const atp_socket_handler_t *g_pap;
static void *g_pap_ctx;
int atp_register_socket_handler(struct atalk_network *net, uint8_t s, const atp_socket_handler_t *h, void *c) {
    (void)net;
    (void)s;
    g_pap = h;
    g_pap_ctx = c;
    return 0;
}

// The last request the printer put out (its SendData), to answer.
static atp_request_callbacks_t g_req_cb;
static void *g_req_ctx;
static int g_req_handle;
static int g_close_requests;
static int g_tickles;
static int g_tickle_retry_limit;
static int g_senddata_retry_limit;
atp_request_handle_t *atp_request_submit(struct atalk_conn *conn, const atp_request_params_t *p,
                                         const atp_request_callbacks_t *cb, void *ctx) {
    (void)conn;
    if (p->user[1] == PAP_FUNC_CLOSE)
        g_close_requests++;
    else if (p->user[1] == PAP_FUNC_TICKLE) {
        g_tickles++;
        g_tickle_retry_limit = p->retry_limit;
    } else {
        g_senddata_retry_limit = p->retry_limit;
        g_req_cb = *cb;
        g_req_ctx = ctx;
    }
    return (atp_request_handle_t *)&g_req_handle;
}
void atp_request_cancel(atp_request_handle_t *h) {
    (void)h;
}
// What the printer last answered a workstation's read with, and how many
// reads it has answered.
static int g_replies;
static bool g_last_eof; // the last read's answer carried EOF
static char g_last_reply[256];
static void record_reply(const uint8_t *pl, int len) {
    int n = len < (int)sizeof g_last_reply - 1 ? len : (int)sizeof g_last_reply - 1;
    if (n < 0 || !pl)
        n = 0;
    memcpy(g_last_reply, pl ? pl : (const uint8_t *)"", (size_t)n);
    g_last_reply[n] = '\0';
}
int atp_responder_send_packets(const ddp_header_t *d, const atp_packet_t *a, const atp_response_packet_desc_t *p,
                               size_t n) {
    (void)d;
    (void)a;
    g_replies++;
    if (n) {
        record_reply(p[0].payload, p[0].payload_len);
        g_last_eof = p[0].user && p[0].user[2] != 0;
    }
    return 0;
}
// Requests a handler declined, leaving them for their retry: their XO
// entries are dropped so the retry is not taken for a duplicate.
static int g_xo_forgets;
static uint16_t g_xo_forgot_tid;
void atp_xo_forget(const ddp_header_t *d, const atp_packet_t *a) {
    (void)d;
    g_xo_forgets++;
    g_xo_forgot_tid = a->tid;
}
static int g_close_replies;
int atp_responder_send_simple(const ddp_header_t *d, const atp_packet_t *a, const uint8_t user[4], const uint8_t *pl,
                              int len, bool sts) {
    (void)d;
    (void)a;
    if (user[1] == PAP_FUNC_CLOSE_REPLY)
        g_close_replies++;
    else {
        g_replies++;
        record_reply(pl, len);
    }
    (void)sts;
    return 0;
}
// The name rule, as appletalk.c applies it, for ASCII names: required, at
// most 32 characters.
int atalk_nbp_name_check(const char *what, const char *name, char *err, size_t err_len) {
    if (!name || !*name || strlen(name) > ATALK_NBP_NAME_MAX) {
        snprintf(err, err_len, "%s refused", what);
        return -1;
    }
    return 0;
}
static int g_nbp_entry;
static char g_nbp_name[ATALK_NBP_TEXT_CAP]; // what is advertised; "Taken" is refused
int atalk_nbp_publish(atalk_nbp_entry_t **e, const atalk_nbp_service_desc_t *d) {
    if (!e || !d || strcmp(d->object, "Taken") == 0)
        return -1;
    *e = (atalk_nbp_entry_t *)&g_nbp_entry;
    snprintf(g_nbp_name, sizeof g_nbp_name, "%s", d->object);
    return 0;
}
void atalk_nbp_withdraw(atalk_nbp_entry_t **e) {
    if (e)
        *e = NULL;
    g_nbp_name[0] = '\0';
}

// --- the platform's capture sink -------------------------------------------------

static int g_captures;
static uint8_t g_captured[256];
static size_t g_captured_len;
static bool g_captured_complete;
void printer_sink_capture(const printer_capture_t *cap) {
    g_captures++;
    g_captured_len = cap->len < sizeof(g_captured) ? cap->len : sizeof(g_captured);
    memcpy(g_captured, cap->data, g_captured_len);
    g_captured_complete = cap->complete;
    ASSERT_EQ_INT(0, strcmp(cap->ext, "ps"));
}

// --- driving a job -------------------------------------------------------------

// A PAP request from `node` on connection `conn`, ATP transaction `tid`.
static void request_tid(uint8_t node, uint8_t conn, uint8_t func, const uint8_t *data, int len, uint16_t tid) {
    ddp_header_t ddp = {0};
    ddp.llap.src = node;
    ddp.src_socket = 200;
    ddp.type = DDP_TYPE_ATP;
    atp_packet_t atp = {0};
    atp.user[0] = conn;
    atp.user[1] = func;
    atp.data = data;
    atp.data_len = len;
    atp.bitmap = 1;
    atp.tid = tid;
    atp.ctl = 0x40 | 0x20; // TReq, XO: as PAP sends every request
    g_pap->handle_request(&ddp, &atp, g_pap_ctx);
}

// The same, as transaction 0.
static void request(uint8_t node, uint8_t conn, uint8_t func, const uint8_t *data, int len) {
    request_tid(node, conn, func, data, len, 0);
}

static void open_conn(uint8_t conn) {
    uint8_t open_data[4] = {200, 8, 0, 0}; // workstation socket, flow quantum
    request(10, conn, PAP_FUNC_OPEN, open_data, 4);
    advance(20000000); // the printer's first SendData follows the OpenReply after a gap
}

// One SendData transaction answered with `n` fragments, the last with EOF.
static void answer_now(const char *const *parts, int n, bool eof) {
    ASSERT_TRUE(g_req_cb.on_response != NULL);
    for (int i = 0; i < n; i++) {
        atp_response_fragment_t f = {0};
        f.seq = (uint8_t)i;
        f.eom = (i == n - 1);
        f.user[2] = (eof && i == n - 1) ? 1 : 0;
        f.data = (const uint8_t *)parts[i];
        f.data_len = (int)strlen(parts[i]);
        g_req_cb.on_response(&f, g_req_ctx);
    }
    g_req_cb.on_complete((atp_request_handle_t *)&g_req_handle, ATP_REQUEST_RESULT_OK, g_req_ctx);
}

// The same, and the time for the printer to take it in.
static void answer(const char *const *parts, int n, bool eof) {
    answer_now(parts, n, eof);
    advance(20000000);
}

// The test machine's connection's PAP link.
static pap_link_t *g_link;
// The network's side (appletalk.c): every request is on the one connection,
// whose PAP part is g_link.
pap_link_t *atalk_conn_pap(const struct atalk_conn *conn) {
    (void)conn;
    return g_link;
}

static void setup(void) {
    g_captures = 0;
    g_captured_len = 0;
    g_close_requests = 0;
    g_tickles = 0;
    g_close_replies = 0;
    g_replies = 0;
    g_xo_forgets = 0;
    memset(&g_req_cb, 0, sizeof(g_req_cb));
    // The last test's machine goes, and a new one takes the cable.
    atalk_printer_link_unplug(g_link);
    atalk_printer_link_free(g_link);
    g_link = atalk_printer_link_new(NULL);
    ASSERT_TRUE(g_link != NULL);
    g_n_armed = 0;
    static bool registered; // the printer is the network's: made once
    if (!registered) {
        ASSERT_TRUE(atalk_printer_register(NULL) != NULL);
        registered = true;
    }
    atalk_printer_register_timers(NULL, g_link);
    ASSERT_TRUE(g_pap != NULL);
}

// Three fragments of a job reach the sink as exactly those bytes, marked
// complete -- and nothing is spooled under /tmp.
TEST(a_job_reaches_the_capture_sink_whole) {
    setup();
    atalk_printer_stats_t before = *atalk_printer_get_stats();
    unlink("/tmp/laserwriter-job-00001.ps");
    open_conn(5);
    const char *parts[] = {"%!PS\n", "1 2 add pop\n", "showpage\n"};
    answer(parts, 3, true);
    ASSERT_EQ_INT(1, g_captures);
    ASSERT_EQ_INT(26, (int)g_captured_len);
    ASSERT_EQ_INT(0, memcmp(g_captured, "%!PS\n1 2 add pop\nshowpage\n", 26));
    ASSERT_TRUE(g_captured_complete);
    const atalk_printer_stats_t *after = atalk_printer_get_stats();
    ASSERT_EQ_INT(1, (int)(after->jobs - before.jobs));
    ASSERT_EQ_INT(26, (int)(after->bytes - before.bytes));
    ASSERT_EQ_INT(1, (int)(after->captures - before.captures));
    ASSERT_EQ_INT(26, (int)after->last_capture);
    ASSERT_EQ_INT(0, (int)(after->aborts - before.aborts));
    // The printer tickles the workstation from the open on, without end, and
    // its SendData is retried without end too (Inside AppleTalk 10-9): the
    // connection timer, not a retry count, ends a session.
    ASSERT_EQ_INT(1, g_tickles);
    ASSERT_EQ_INT(-1, g_tickle_retry_limit);
    ASSERT_EQ_INT(-1, g_senddata_retry_limit);
    struct stat st;
    ASSERT_TRUE(stat("/tmp/laserwriter-job-00001.ps", &st) != 0);
}

// A job past PRINTER_CAPTURE_MAX (64 here) is aborted, and none of it is
// handed over.
TEST(a_job_too_large_is_aborted) {
    setup();
    uint64_t aborts = atalk_printer_get_stats()->aborts;
    open_conn(6);
    const char *parts[] = {"0123456789012345678901234567890123456789", "0123456789012345678901234"}; // 65 bytes
    answer(parts, 2, false);
    ASSERT_EQ_INT(0, g_captures);
    ASSERT_EQ_INT(1, g_close_requests); // the workstation is told the job is over
    ASSERT_TRUE(strstr(atalk_printer_get_status(), "idle") != NULL);
    ASSERT_EQ_INT(1, (int)(atalk_printer_get_stats()->aborts - aborts));
}

// A CloseConn ends the job only when it is the session's: its connection id
// from the node that opened it.  Any id ended the active job.  A
// foreign one is still answered with a CloseReply.
TEST(a_foreign_closeconn_does_not_end_the_job) {
    setup();
    open_conn(5); // from node 10
    request(99, 77, PAP_FUNC_CLOSE, NULL, 0); // another id, another node
    request(99, 5, PAP_FUNC_CLOSE, NULL, 0); // the session's id, another node
    ASSERT_EQ_INT(2, g_close_replies);
    ASSERT_TRUE(strstr(atalk_printer_get_status(), "processing") != NULL);
    request(10, 5, PAP_FUNC_CLOSE, NULL, 0); // the session's own
    ASSERT_EQ_INT(3, g_close_replies);
    ASSERT_TRUE(strstr(atalk_printer_get_status(), "idle") != NULL);
}

// A workstation that goes quiet loses its connection after 120 s of guest
// time, whether or not anything else arrives.  The timeout was checked only
// when the next PAP packet came in, so a vanished client held the printer.
TEST(an_idle_connection_times_out_on_its_own) {
    setup();
    open_conn(7);
    advance(119ull * 1000000000ull);
    ASSERT_TRUE(strstr(atalk_printer_get_status(), "processing") != NULL);
    ASSERT_EQ_INT(0, g_close_requests);
    advance(2ull * 1000000000ull);
    ASSERT_TRUE(strstr(atalk_printer_get_status(), "idle") != NULL);
    ASSERT_EQ_INT(1, g_close_requests); // the workstation is told
}

// A printer rename that cannot be published leaves the printer named, and
// advertised, as it was; a name longer than NBP allows is refused, not cut
// short (the name was stored first, and enable truncated what set_name
// rejects).
TEST(a_printer_rename_that_cannot_be_published_changes_nothing) {
    setup();
    char err[128];
    ASSERT_EQ_INT(0, atalk_printer_set_name("Before", err, sizeof err));
    ASSERT_EQ_INT(0, strcmp(g_nbp_name, "Before"));
    ASSERT_TRUE(atalk_printer_set_name("Taken", err, sizeof err) != 0);
    ASSERT_EQ_INT(0, strcmp(atalk_printer_get_name(), "Before"));
    ASSERT_EQ_INT(0, strcmp(g_nbp_name, "Before"));
    ASSERT_TRUE(atalk_printer_enable("A name of forty characters, past NBP's 32") != 0);
    ASSERT_EQ_INT(0, strcmp(atalk_printer_get_name(), "Before"));
}

// A query split across two fragments, its closing comment cut in two, is
// still found, and answered on the workstation's next read with the PatchPrep
// state ("0": not installed).  The query is framed as the LaserWriter 7
// driver frames its PatchPrep query, as DSC frames any (%%?Begin...Query ...
// %%?End...Query: <default>): the spool-only printer finds it by that.
TEST(a_query_split_across_fragments_is_answered) {
    setup();
    open_conn(8);
    const char *parts[] = {"%%?BeginProcSetQuery: md\n(0) = flush\n%%?EndProcSet", "Query: 0\n"};
    answer(parts, 2, false);
    g_last_reply[0] = '\0';
    request(10, 8, PAP_FUNC_SENDDATA, NULL, 0); // the workstation reads
    ASSERT_TRUE(g_last_reply[0] == '0');
}

// More SendData reads outstanding than the flow quantum has credits for: the
// one past it is left unanswered for its retry, and its XO entry dropped
// (atp_xo_forget), or the retry would be swallowed as a duplicate until the
// entry's release timer.  Once a credit drains, the retry is queued.
TEST(a_senddata_past_the_flow_quantum_is_left_for_its_retry) {
    setup();
    open_conn(10);
    g_replies = 0; // the OpenReply
    for (uint16_t tid = 1; tid <= PAP_MAX_FLOW_QUANTUM; tid++)
        request_tid(10, 10, PAP_FUNC_SENDDATA, NULL, 0, tid); // each takes a credit
    ASSERT_EQ_INT(0, g_xo_forgets);
    ASSERT_EQ_INT(0, g_replies); // nothing to say yet: all held
    uint16_t extra = PAP_MAX_FLOW_QUANTUM + 1;
    request_tid(10, 10, PAP_FUNC_SENDDATA, NULL, 0, extra);
    ASSERT_EQ_INT(1, g_xo_forgets);
    ASSERT_EQ_INT((int)extra, (int)g_xo_forgot_tid);
    ASSERT_EQ_INT(0, g_replies); // declined, not answered
    request_tid(10, 10, PAP_FUNC_SENDDATA, NULL, 0, extra); // its retry: still no credit
    ASSERT_EQ_INT(2, g_xo_forgets);

    // A query's answer goes out on the oldest credit, freeing one ...
    const char *parts[] = {"%%?BeginProcSetQuery: md\n(0) = flush\n%%?EndProcSetQuery: 0\n"};
    answer(parts, 1, false);
    ASSERT_EQ_INT(1, g_replies);
    // ... which the next retry takes
    request_tid(10, 10, PAP_FUNC_SENDDATA, NULL, 0, extra);
    ASSERT_EQ_INT(2, g_xo_forgets);
}

// An old driver's read is at-least-once: it repeats the request, same
// transaction, until it is answered.  That is one read, with one answer.
TEST(a_repeated_senddata_is_one_credit) {
    setup();
    open_conn(12);
    g_replies = 0; // the OpenReply
    for (int i = 0; i < PAP_MAX_FLOW_QUANTUM + 2; i++)
        request_tid(10, 12, PAP_FUNC_SENDDATA, NULL, 0, 1);
    ASSERT_EQ_INT(0, g_xo_forgets);
    const char *parts[] = {"%%?BeginProcSetQuery: md\n(0) = flush\n%%?EndProcSetQuery: 0\n"};
    answer(parts, 1, false);
    ASSERT_EQ_INT(1, g_replies);
    answer(parts, 1, false);
    ASSERT_EQ_INT(1, g_replies); // the second answer waits for the next read
    request_tid(10, 12, PAP_FUNC_SENDDATA, NULL, 0, 2);
    ASSERT_EQ_INT(2, g_replies);
}

// Without the interpreter there is no printer to power-cycle: restart says
// so, and a session in progress is left alone.
TEST(restart_without_an_interpreter_is_refused) {
    setup();
    open_conn(9);
    char err[128] = "";
    ASSERT_TRUE(atalk_printer_restart(err, sizeof err) != 0);
    ASSERT_TRUE(strstr(err, "no PostScript interpreter") != NULL);
    ASSERT_EQ_INT(0, (int)atalk_printer_interpreter_jobs());
    ASSERT_EQ_INT(0, (int)atalk_printer_interpreter_permanent_jobs());
}

// A query is a job: its answer goes out on the workstation's read, and the
// EOF that ends the job (the driver's "%%EOF" placeholder write) is answered
// with EOF on the next read, as a LaserWriter ends a job's output.  The
// spool-only printer never set it, and the LaserWriter driver waited for it
// for ever.
TEST(a_query_job_ends_with_eof_on_the_read) {
    setup();
    atalk_printer_stats_t before = *atalk_printer_get_stats();
    uint32_t documents = atalk_printer_documents();
    open_conn(11);
    const char *query[] = {"%%?BeginProcSetQuery: md\n(0) = flush\n%%?EndProcSetQuery: 0\n"};
    answer(query, 1, false);
    request_tid(10, 11, PAP_FUNC_SENDDATA, NULL, 0, 1);
    ASSERT_TRUE(g_last_reply[0] == '0');
    ASSERT_TRUE(!g_last_eof); // the job goes on
    const char *placeholder[] = {"%%EOF"};
    answer(placeholder, 1, true);
    request_tid(10, 11, PAP_FUNC_SENDDATA, NULL, 0, 2);
    ASSERT_TRUE(g_last_eof);
    ASSERT_EQ_INT(0, (int)strlen(g_last_reply));
    const atalk_printer_stats_t *after = atalk_printer_get_stats();
    ASSERT_EQ_INT(1, (int)(after->jobs - before.jobs));
    ASSERT_EQ_INT(0, (int)(after->aborts - before.aborts));
    ASSERT_EQ_INT(0, (int)(atalk_printer_documents() - documents)); // a query prints nothing
}

// The driver closes the connection the instant its last write is
// acknowledged.  The job has all its data by then and still finishes: it is
// counted, its PostScript handed over whole, and it is the printer's
// document.  Here the close comes while the last feed is unanswered, so the
// job finishes detached, as with the interpreter (on the wire the
// spool-only path lost such a job: appletalk-print-spool).
TEST(a_close_right_after_the_last_write_still_finishes_the_job) {
    setup();
    atalk_printer_stats_t before = *atalk_printer_get_stats();
    uint32_t documents = atalk_printer_documents();
    open_conn(12);
    const char *parts[] = {"%!PS-Adobe-3.0\n", "%%Page: 1 1\n", "showpage\n%%EOF\n"};
    answer_now(parts, 3, true);
    request(10, 12, PAP_FUNC_CLOSE, NULL, 0);
    advance(20000000);
    const atalk_printer_stats_t *after = atalk_printer_get_stats();
    ASSERT_EQ_INT(1, (int)(after->jobs - before.jobs));
    ASSERT_EQ_INT(0, (int)(after->aborts - before.aborts));
    ASSERT_EQ_INT(1, g_captures);
    ASSERT_TRUE(g_captured_complete);
    ASSERT_EQ_INT(1, (int)(atalk_printer_documents() - documents));
    ASSERT_EQ_INT(1, (int)atalk_printer_last_pages());
    ASSERT_TRUE(strstr(atalk_printer_get_status(), "idle") != NULL);
}

int main(void) {
    RUN(a_job_reaches_the_capture_sink_whole);
    RUN(a_job_too_large_is_aborted);
    RUN(a_foreign_closeconn_does_not_end_the_job);
    RUN(an_idle_connection_times_out_on_its_own);
    RUN(a_printer_rename_that_cannot_be_published_changes_nothing);
    RUN(a_query_split_across_fragments_is_answered);
    RUN(a_senddata_past_the_flow_quantum_is_left_for_its_retry);
    RUN(a_repeated_senddata_is_one_credit);
    RUN(restart_without_an_interpreter_is_refused);
    RUN(a_query_job_ends_with_eof_on_the_read);
    RUN(a_close_right_after_the_last_write_still_finishes_the_job);
    printf("pap: all tests passed\n");
    return 0;
}
