// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// Unit tests for the mailbox (mailbox.c): a client writes REQ_EVAL records
// into the request ring and reads EVT_RESULT records from the event ring,
// in the same process, while mailbox_drain serves them through a stub
// evaluator that echoes what it was asked (or, for the result limit,
// through object_eval itself).  The rings are 4 KB (the suite Makefile
// overrides the sizes) so wraps and a held-back result are cheap to force.

#include "common.h"
#include "out.h"
#include "test_assert.h"
#include "io/io_leaf.h"
#include "io/io_worker.h"
#include "job/job.h"
#include "mailbox/mailbox.h"
#include "object/api.h"
#include "object/meta.h"
#include "object/object.h"
#include "storage/image.h"

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static uint8_t *g_region;
static mailbox_t g_m;
static volatile uint32_t *g_ctrl;
static mbx_ring_t g_req, g_evt; // the client's views
static int g_notified;
static int g_evals;
static char g_last_path[256];
static char g_last_args[256];

void platform_wake(volatile uint32_t *word) {
    (void)word;
    g_notified++;
}

// The page taking records while the core waits for room: platform_wait
// consumes the oldest event record (counted) when record_wait_takes is set
static bool g_wait_takes;
static int g_waits;
static uint32_t g_taken_seq[4096];
static int g_taken;
int platform_wait(volatile uint32_t *word, uint32_t expect, uint32_t timeout_ms) {
    (void)word, (void)expect, (void)timeout_ms;
    g_waits++;
    if (!g_wait_takes)
        return -1;
    for (;;) {
        uint32_t head = mbx_load(g_ctrl, GS_MBX_C_EVT_HEAD);
        mbx_rec_t rec;
        if (mbx_next(&g_evt, head, &rec) <= 0)
            return -1;
        if (rec.kind == MBX_R_PAD) {
            mbx_consume(&g_evt, &rec);
            continue;
        }
        const uint8_t *pl = mbx_rec_payload(&g_evt, &rec);
        if (g_taken < 4096)
            g_taken_seq[g_taken++] = RD_LE32(pl + 4 * GS_MBX_EVENT_WORDS);
        mbx_consume(&g_evt, &rec);
        return 0;
    }
}

// The stub leaf: answers {"path": <path>, "args": <args or null>}; a path
// starting with "fail" returns -1 with an error document; a path starting
// with "big:N" answers N bytes of 'x'.
static int stub_eval(const char *path, const char *args, char *out, size_t out_size) {
    g_evals++;
    snprintf(g_last_path, sizeof g_last_path, "%s", path);
    snprintf(g_last_args, sizeof g_last_args, "%s", args ? args : "(none)");
    if (strncmp(path, "fail", 4) == 0) {
        snprintf(out, out_size, "{\"error\":\"%s\"}", path);
        return -1;
    }
    if (strncmp(path, "big:", 4) == 0) {
        size_t n = (size_t)atoi(path + 4);
        if (n >= out_size)
            n = out_size - 1;
        memset(out, 'x', n);
        out[n] = '\0';
        return 0;
    }
    snprintf(out, out_size, "{\"path\":\"%s\",\"args\":%s}", path, args ? args : "null");
    return 0;
}

// Waiting on another thread: a loop polls its condition, and at the end of
// each pass that does not yet hold calls WAIT_TICK, which sleeps 100 us and
// fails the test, naming what it was waiting for, once a wall-clock
// deadline has passed.  The deadline is in seconds, not passes, so a
// loaded machine (a parallel suite run, a slow CI runner) does not turn a
// slow thread into a failure; a pass that holds at once never sleeps.
#define WAIT_SECONDS 30
static double now_seconds(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}
static double wait_deadline(void) {
    return now_seconds() + WAIT_SECONDS;
}
#define WAIT_TICK(deadline, what)                                                                                      \
    do {                                                                                                               \
        if (now_seconds() > (deadline)) {                                                                              \
            fprintf(stderr, "[FAIL] %s:%d: timed out after %d s waiting for %s\n", __FILE__, __LINE__, WAIT_SECONDS,   \
                    (what));                                                                                           \
            exit(1);                                                                                                   \
        }                                                                                                              \
        usleep(100);                                                                                                   \
    } while (0)

static void fresh(void) {
    job_layer_init(); // this thread plays the emulator thread
    free(g_region);
    size_t bytes = mailbox_region_bytes(GS_MBX_REQ_BYTES, GS_MBX_EVT_BYTES);
    g_region = (uint8_t *)malloc(bytes);
    mailbox_free(&g_m);
    g_ctrl = mailbox_init(&g_m, g_region, GS_MBX_REQ_BYTES, GS_MBX_EVT_BYTES, stub_eval);
    ASSERT_TRUE(g_ctrl != NULL);
    uint8_t *base = (uint8_t *)g_ctrl;
    mbx_ring_init(&g_req, g_ctrl, GS_MBX_C_REQ_HEAD, GS_MBX_C_REQ_TAIL, base + g_ctrl[GS_MBX_C_REQ_OFF],
                  g_ctrl[GS_MBX_C_REQ_SIZE]);
    mbx_ring_init(&g_evt, g_ctrl, GS_MBX_C_EVT_HEAD, GS_MBX_C_EVT_TAIL, base + g_ctrl[GS_MBX_C_EVT_OFF],
                  g_ctrl[GS_MBX_C_EVT_SIZE]);
    g_notified = 0;
    g_evals = 0;
}

// The client writes one REQ_EVAL and publishes it.  False when no room.
static bool post(uint32_t id, const char *path, const char *args) {
    uint32_t plen = (uint32_t)strlen(path), alen = args ? (uint32_t)strlen(args) : 0;
    uint32_t len = MBX_HDR_BYTES + 4u * GS_MBX_EVAL_WORDS + ((plen + 3u) & ~3u) + ((alen + 3u) & ~3u);
    uint32_t at = mbx_reserve(&g_req, GS_MBX_REQ_EVAL, len);
    if (at == UINT32_MAX)
        return false;
    uint8_t *p = mbx_payload(&g_req, at);
    WR_LE32(p + 4 * GS_MBX_EVAL_ID, id);
    WR_LE32(p + 4 * GS_MBX_EVAL_CLIENT, 1);
    WR_LE32(p + 4 * GS_MBX_EVAL_DEADLINE, 30000);
    WR_LE32(p + 4 * GS_MBX_EVAL_PATH_LEN, plen);
    WR_LE32(p + 4 * GS_MBX_EVAL_ARGS_LEN, alen);
    memcpy(p + 4 * GS_MBX_EVAL_WORDS, path, plen);
    if (alen)
        memcpy(p + 4 * GS_MBX_EVAL_WORDS + ((plen + 3u) & ~3u), args, alen);
    mbx_publish(&g_req);
    return true;
}

// The client reads the next EVT_RESULT (skipping PADs) into id/ok/json.
// Returns 1, 0 (none) or -1 (corrupt).
static int take(uint32_t *id, uint32_t *ok, char *json, size_t cap) {
    for (;;) {
        uint32_t head = mbx_load(g_ctrl, GS_MBX_C_EVT_HEAD);
        mbx_rec_t rec;
        int got = mbx_next(&g_evt, head, &rec);
        if (got <= 0)
            return got;
        if (rec.kind == MBX_R_PAD) {
            mbx_consume(&g_evt, &rec);
            continue;
        }
        ASSERT_EQ_INT(rec.kind, GS_MBX_EVT_RESULT);
        const uint8_t *p = mbx_rec_payload(&g_evt, &rec);
        *id = RD_LE32(p + 4 * GS_MBX_RESULT_ID);
        *ok = RD_LE32(p + 4 * GS_MBX_RESULT_OK);
        uint32_t n = RD_LE32(p + 4 * GS_MBX_RESULT_JSON_LEN);
        if (n >= cap)
            n = (uint32_t)cap - 1;
        memcpy(json, p + 4 * GS_MBX_RESULT_WORDS, n);
        json[n] = '\0';
        mbx_consume(&g_evt, &rec);
        return 1;
    }
}

// The client reads the next EVT_RESULT with its captured output.
static int take_out(uint32_t *id, uint32_t *ok, char *json, size_t cap, char *out, size_t out_cap) {
    for (;;) {
        uint32_t head = mbx_load(g_ctrl, GS_MBX_C_EVT_HEAD);
        mbx_rec_t rec;
        int got = mbx_next(&g_evt, head, &rec);
        if (got <= 0)
            return got;
        if (rec.kind == MBX_R_PAD) {
            mbx_consume(&g_evt, &rec);
            continue;
        }
        ASSERT_EQ_INT(rec.kind, GS_MBX_EVT_RESULT);
        const uint8_t *p = mbx_rec_payload(&g_evt, &rec);
        *id = RD_LE32(p + 4 * GS_MBX_RESULT_ID);
        *ok = RD_LE32(p + 4 * GS_MBX_RESULT_OK);
        uint32_t n = RD_LE32(p + 4 * GS_MBX_RESULT_JSON_LEN);
        uint32_t on = RD_LE32(p + 4 * GS_MBX_RESULT_OUT_LEN);
        if (n >= cap)
            n = (uint32_t)cap - 1;
        memcpy(json, p + 4 * GS_MBX_RESULT_WORDS, n);
        json[n] = '\0';
        if (on >= out_cap)
            on = (uint32_t)out_cap - 1;
        memcpy(out, p + 4 * GS_MBX_RESULT_WORDS + ((RD_LE32(p + 4 * GS_MBX_RESULT_JSON_LEN) + 3u) & ~3u), on);
        out[on] = '\0';
        mbx_consume(&g_evt, &rec);
        return 1;
    }
}

// The client reads the next record of any kind (skipping PADs): returns its
// kind (0: none), the payload copied into buf.
static uint32_t take_any(uint8_t *buf, size_t cap, uint32_t *len) {
    for (;;) {
        uint32_t head = mbx_load(g_ctrl, GS_MBX_C_EVT_HEAD);
        mbx_rec_t rec;
        int got = mbx_next(&g_evt, head, &rec);
        if (got <= 0)
            return 0;
        if (rec.kind == MBX_R_PAD) {
            mbx_consume(&g_evt, &rec);
            continue;
        }
        *len = rec.len - MBX_HDR_BYTES;
        memcpy(buf, mbx_rec_payload(&g_evt, &rec), *len < cap ? *len : cap);
        mbx_consume(&g_evt, &rec);
        return rec.kind;
    }
}

// A leaf that emits an event while it runs, the way debug.step emits
// mode_ended before its own result is written.
static uint32_t g_client_seen;
static int emitting_eval(const char *path, const char *args, char *out, size_t out_size) {
    g_client_seen = mailbox_current_client(&g_m);
    mailbox_emit(&g_m, GS_MBX_EVT_STATE, "{\"event\":\"mode_ended\"}");
    return stub_eval(path, args, out, out_size);
}

// The job glue (job.h): a task "runs" its script by recording its text; a
// few scripts are small state machines that make tree calls the way the
// engine does (job_task_call_begin / _end) and suspend when told to.  A
// mode is a flag per owner the test flips.
static char g_last_script[256];
static int g_scripts;
static uint32_t g_mode_owner; // 0: no mode running
static uint32_t g_mode_id;
static int g_stops;
struct job_task {
    char src[64];
    int step;
    uint32_t client_seen;
};
static bool task_waiting(job_task_t *t, int *rc);
static bool task_leaf_io(job_task_t *t, int *rc);
static job_form_t g_last_form;
job_task_t *job_glue_task_new(job_form_t form, const char *src) {
    g_last_form = form;
    job_task_t *t = (job_task_t *)calloc(1, sizeof(*t));
    snprintf(t->src, sizeof t->src, "%s", src);
    return t;
}
void job_glue_task_free(job_task_t *t) {
    free(t);
}
static void print_in_call(void) {
    out_puts("two\n"); // a leaf the task called, printing
}
bool job_glue_task_step(job_task_t *t, int *rc) {
    if (strcmp(t->src, "waiting") == 0)
        return task_waiting(t, rc);
    if (strcmp(t->src, "leaf_io") == 0)
        return task_leaf_io(t, rc);
    if (strcmp(t->src, "printing") == 0) {
        out_printf("one %s\n", "\"quoted\"");
        job_call_mark_t mark = job_task_call_begin(true);
        print_in_call();
        job_task_call_end(mark);
        *rc = 0;
        return true;
    }
    g_scripts++;
    snprintf(g_last_script, sizeof g_last_script, "%s", t->src);
    *rc = strncmp(t->src, "fail", 4) == 0 ? -1 : 0;
    return true;
}
bool job_glue_mode_waits(uint32_t client) {
    return g_mode_owner != 0 && g_mode_owner == client;
}
bool job_glue_unbounded_waits(uint32_t client) {
    (void)client;
    return true;
}
uint32_t job_glue_mode_id(void) {
    return g_mode_id;
}
bool job_glue_stop_mode(uint32_t client, uint32_t mode_id) {
    if (g_mode_id != mode_id)
        return false;
    return job_glue_stop_modes(client);
}
bool job_glue_stop_modes(uint32_t client) {
    g_stops++;
    if (g_mode_owner && (client == 0 || g_mode_owner == client)) {
        g_mode_owner = 0;
        return true;
    }
    return false;
}

// The client posts a REQ_SCRIPT / REQ_CANCEL / REQ_MODE_STOP.
static bool post_script(uint32_t id, const char *src) {
    uint32_t n = (uint32_t)strlen(src);
    uint32_t at = mbx_reserve(&g_req, GS_MBX_REQ_SCRIPT, MBX_HDR_BYTES + 4u * GS_MBX_SCRIPT_WORDS + ((n + 3u) & ~3u));
    if (at == UINT32_MAX)
        return false;
    uint8_t *p = mbx_payload(&g_req, at);
    WR_LE32(p + 4 * GS_MBX_SCRIPT_ID, id);
    WR_LE32(p + 4 * GS_MBX_SCRIPT_CLIENT, 2);
    WR_LE32(p + 4 * GS_MBX_SCRIPT_DEADLINE, 0);
    WR_LE32(p + 4 * GS_MBX_SCRIPT_SRC_LEN, n);
    memcpy(p + 4 * GS_MBX_SCRIPT_WORDS, src, n);
    mbx_publish(&g_req);
    return true;
}
static void post_ctl(uint32_t kind, uint32_t id, uint32_t client, uint32_t arg) {
    uint32_t at = mbx_reserve(&g_req, kind, MBX_HDR_BYTES + 4u * GS_MBX_CTL_WORDS);
    ASSERT_TRUE(at != UINT32_MAX);
    uint8_t *p = mbx_payload(&g_req, at);
    WR_LE32(p + 4 * GS_MBX_CTL_ID, id);
    WR_LE32(p + 4 * GS_MBX_CTL_CLIENT, client);
    WR_LE32(p + 4 * GS_MBX_CTL_ARG, arg);
    mbx_publish(&g_req);
}

// A leaf that answers later: it defers, and the test completes it.
static uint32_t g_defer_token;
static int deferring_eval(const char *path, const char *args, char *out, size_t out_size) {
    (void)args;
    if (strncmp(path, "defer", 5) == 0) {
        g_defer_token = mailbox_result_defer();
        snprintf(out, out_size, "true");
        return 0;
    }
    return stub_eval(path, args, out, out_size);
}

static double fake_now_us(void) {
    static double t = 0;
    t += 100.0; // every call is 100 us later
    return t;
}

TEST(the_control_block_is_laid_out_and_versioned) {
    fresh();
    ASSERT_EQ_INT(g_ctrl[GS_MBX_C_MAGIC], GS_MAILBOX_MAGIC);
    ASSERT_EQ_INT(g_ctrl[GS_MBX_C_VERSION], GS_MAILBOX_VERSION);
    ASSERT_EQ_INT(g_ctrl[GS_MBX_C_REQ_SIZE], 4096);
    ASSERT_EQ_INT(g_ctrl[GS_MBX_C_EVT_SIZE], 4096);
    ASSERT_EQ_INT(g_ctrl[GS_MBX_C_EVT_OFF], GS_MBX_CTRL_WORDS * 4 + 4096);
    ASSERT_EQ_INT(g_ctrl[GS_MBX_C_STATUS], GS_MBX_STATUS_ATTACHED);
    ASSERT_EQ_INT(g_ctrl[GS_MBX_C_READY], 0);
    ASSERT_TRUE(((uintptr_t)g_ctrl & 63u) == 0);
    mailbox_set_ready(&g_m);
    ASSERT_EQ_INT(g_ctrl[GS_MBX_C_READY], 1);
    ASSERT_EQ_INT(g_notified, 1);
    mailbox_heartbeat(&g_m);
    mailbox_heartbeat(&g_m);
    ASSERT_EQ_INT(g_ctrl[GS_MBX_C_HEARTBEAT], 2);
}

TEST(a_request_is_served_and_its_id_comes_back) {
    fresh();
    ASSERT_TRUE(!mailbox_has_requests(&g_m));
    ASSERT_TRUE(post(17, "machine.cpu.pc", NULL));
    ASSERT_TRUE(mailbox_has_requests(&g_m));
    ASSERT_EQ_INT(mailbox_drain(&g_m, 0, NULL), 1);
    ASSERT_EQ_INT(g_evals, 1);
    ASSERT_TRUE(strcmp(g_last_path, "machine.cpu.pc") == 0);
    ASSERT_TRUE(strcmp(g_last_args, "(none)") == 0);
    uint32_t id, ok;
    char json[512];
    ASSERT_EQ_INT(take(&id, &ok, json, sizeof json), 1);
    ASSERT_EQ_INT(id, 17);
    ASSERT_EQ_INT(ok, 1);
    ASSERT_TRUE(strcmp(json, "{\"path\":\"machine.cpu.pc\",\"args\":null}") == 0);
    ASSERT_EQ_INT(take(&id, &ok, json, sizeof json), 0);
    ASSERT_EQ_INT(g_ctrl[GS_MBX_C_STAT_REQUESTS], 1);
    ASSERT_EQ_INT(g_ctrl[GS_MBX_C_STAT_EVENTS], 1);
    ASSERT_EQ_INT(g_ctrl[GS_MBX_C_REQ_TAIL], g_ctrl[GS_MBX_C_REQ_HEAD]);
}

TEST(arguments_travel_and_failure_is_ok_zero) {
    fresh();
    ASSERT_TRUE(post(1, "files.list_dir", "[\"/opfs\"]"));
    ASSERT_TRUE(post(2, "fail.this", "{\"k\":1}"));
    ASSERT_EQ_INT(mailbox_drain(&g_m, 0, NULL), 2);
    uint32_t id, ok;
    char json[512];
    ASSERT_EQ_INT(take(&id, &ok, json, sizeof json), 1);
    ASSERT_EQ_INT(id, 1);
    ASSERT_EQ_INT(ok, 1);
    ASSERT_TRUE(strcmp(json, "{\"path\":\"files.list_dir\",\"args\":[\"/opfs\"]}") == 0);
    ASSERT_EQ_INT(take(&id, &ok, json, sizeof json), 1);
    ASSERT_EQ_INT(id, 2);
    ASSERT_EQ_INT(ok, 0);
    ASSERT_TRUE(strcmp(json, "{\"error\":\"fail.this\"}") == 0);
}

TEST(many_requests_are_served_in_one_drain_in_order) {
    fresh();
    int posted = 0;
    for (uint32_t i = 0; i < 200; i++) {
        char path[32];
        snprintf(path, sizeof path, "p%u", i);
        if (!post(100 + i, path, NULL))
            break;
        posted++;
    }
    ASSERT_TRUE(posted > 40); // 4 KB of 32-byte records: the ring is full
    // The answers (~60 bytes each) do not all fit the 4 KB event ring at
    // once, so the drain serves as many as fit, holds the next, and the
    // client's reads let the rest through -- in order throughout.
    uint32_t id, ok;
    char json[512];
    int served = 0;
    int drains = 0;
    while (served < posted) {
        int n = mailbox_drain(&g_m, 0, NULL);
        ASSERT_TRUE(n > 0);
        drains++;
        for (int k = 0; k < n; k++) {
            int got = take(&id, &ok, json, sizeof json);
            ASSERT_EQ_INT(got, 1);
            ASSERT_EQ_INT(id, 100 + (uint32_t)served);
            served++;
        }
    }
    ASSERT_TRUE(drains > 1);
    ASSERT_EQ_INT(take(&id, &ok, json, sizeof json), 0);
    ASSERT_EQ_INT(g_evals, posted);
    // The request ring is empty again and the client can post a full round more.
    for (uint32_t i = 0; i < (uint32_t)posted; i++)
        ASSERT_TRUE(post(500 + i, "q", NULL));
}

TEST(the_budget_ends_a_drain_between_leaves_not_inside_one) {
    fresh();
    for (uint32_t i = 0; i < 10; i++)
        ASSERT_TRUE(post(i, "p", NULL));
    // fake_now_us advances 100 us per call; the drain calls it once at the
    // start and once after each leaf: a 250 us budget serves three.
    int n = mailbox_drain(&g_m, 250.0, fake_now_us);
    ASSERT_EQ_INT(n, 3);
    ASSERT_TRUE(mailbox_has_requests(&g_m));
    n = mailbox_drain(&g_m, 0, NULL); // no budget: the rest
    ASSERT_EQ_INT(n, 7);
    ASSERT_TRUE(g_ctrl[GS_MBX_C_STAT_DRAIN_US] > 0);
}

TEST(a_result_with_no_room_is_held_and_delivered_when_the_client_reads) {
    fresh();
    // Two 1,800-byte answers fill the 4 KB event ring; the third is held.
    ASSERT_TRUE(post(1, "big:1800", NULL));
    ASSERT_TRUE(post(2, "big:1800", NULL));
    ASSERT_TRUE(post(3, "big:1800", NULL));
    ASSERT_TRUE(post(4, "small", NULL));
    ASSERT_EQ_INT(mailbox_drain(&g_m, 0, NULL), 2);
    ASSERT_TRUE(g_m.held);
    ASSERT_EQ_INT(g_ctrl[GS_MBX_C_STAT_STALLS], 1);
    ASSERT_EQ_INT(g_evals, 3); // the third leaf ran; only its delivery waits
    // Nothing more is served until the held answer goes out.
    ASSERT_EQ_INT(mailbox_drain(&g_m, 0, NULL), 0);
    ASSERT_EQ_INT(g_evals, 3);
    // The client reads one answer (1,824 bytes freed).  The held answer
    // needs a 448-byte PAD to the ring's end plus 1,824 at the start: it
    // fits exactly and fills the ring, so the fourth is served but held.
    uint32_t id, ok;
    char json[2048];
    ASSERT_EQ_INT(take(&id, &ok, json, sizeof json), 1);
    ASSERT_EQ_INT(id, 1);
    ASSERT_EQ_INT((int)strlen(json), 1800);
    ASSERT_EQ_INT(mailbox_drain(&g_m, 0, NULL), 1);
    ASSERT_TRUE(g_m.held);
    ASSERT_EQ_INT(g_evals, 4);
    // Reading the second frees room for the fourth.
    ASSERT_EQ_INT(take(&id, &ok, json, sizeof json), 1);
    ASSERT_EQ_INT(id, 2);
    ASSERT_EQ_INT(mailbox_drain(&g_m, 0, NULL), 1);
    ASSERT_TRUE(!g_m.held);
    ASSERT_EQ_INT(take(&id, &ok, json, sizeof json), 1);
    ASSERT_EQ_INT(id, 3);
    ASSERT_EQ_INT((int)strlen(json), 1800);
    ASSERT_EQ_INT(take(&id, &ok, json, sizeof json), 1);
    ASSERT_EQ_INT(id, 4);
    ASSERT_EQ_INT(ok, 1);
    ASSERT_EQ_INT(take(&id, &ok, json, sizeof json), 0);
}

TEST(a_malformed_request_is_answered_not_dropped) {
    fresh();
    // A REQ_EVAL whose path_len exceeds the record.
    uint32_t at = mbx_reserve(&g_req, GS_MBX_REQ_EVAL, MBX_HDR_BYTES + 4u * GS_MBX_EVAL_WORDS + 8);
    uint8_t *p = mbx_payload(&g_req, at);
    WR_LE32(p + 4 * GS_MBX_EVAL_ID, 9);
    WR_LE32(p + 4 * GS_MBX_EVAL_CLIENT, 1);
    WR_LE32(p + 4 * GS_MBX_EVAL_DEADLINE, 0);
    WR_LE32(p + 4 * GS_MBX_EVAL_PATH_LEN, 500);
    WR_LE32(p + 4 * GS_MBX_EVAL_ARGS_LEN, 0);
    mbx_publish(&g_req);
    // And a kind this build does not serve, with an id.
    at = mbx_reserve(&g_req, 9u, MBX_HDR_BYTES + 4);
    WR_LE32(mbx_payload(&g_req, at), 10);
    mbx_publish(&g_req);
    ASSERT_EQ_INT(mailbox_drain(&g_m, 0, NULL), 2);
    ASSERT_EQ_INT(g_evals, 0);
    uint32_t id, ok;
    char json[512];
    ASSERT_EQ_INT(take(&id, &ok, json, sizeof json), 1);
    ASSERT_EQ_INT(id, 9);
    ASSERT_EQ_INT(ok, 0);
    ASSERT_TRUE(strstr(json, "lengths exceed") != NULL);
    ASSERT_EQ_INT(take(&id, &ok, json, sizeof json), 1);
    ASSERT_EQ_INT(id, 10);
    ASSERT_TRUE(strstr(json, "unsupported request kind 9") != NULL);
    ASSERT_EQ_INT(g_ctrl[GS_MBX_C_STAT_BAD], 2);
}

TEST(corrupt_framing_marks_the_mailbox_lost) {
    fresh();
    ASSERT_TRUE(post(1, "p", NULL));
    // Break the record's len.
    WR_LE32(g_req.buf + 4, 12);
    ASSERT_EQ_INT(mailbox_drain(&g_m, 0, NULL), 0);
    ASSERT_EQ_INT(g_ctrl[GS_MBX_C_STATUS], GS_MBX_STATUS_LOST);
    ASSERT_TRUE(g_notified >= 1);
    // Lost is for good: a later good request is not served.
    ASSERT_TRUE(post(2, "p", NULL));
    ASSERT_EQ_INT(mailbox_drain(&g_m, 0, NULL), 0);
    ASSERT_EQ_INT(g_evals, 0);
}

TEST(both_rings_wrap_across_thousands_of_round_trips) {
    fresh();
    uint32_t next = 1;
    uint32_t id, ok;
    char json[512];
    for (int round = 0; round < 3000; round++) {
        char path[48];
        snprintf(path, sizeof path, "path.number.%u", next);
        char args[48];
        snprintf(args, sizeof args, "[%u,\"%s\"]", next, (next & 1) ? "odd" : "even");
        ASSERT_TRUE(post(next, path, args));
        ASSERT_EQ_INT(mailbox_drain(&g_m, 0, NULL), 1);
        ASSERT_EQ_INT(take(&id, &ok, json, sizeof json), 1);
        ASSERT_EQ_INT(id, next);
        char want[160];
        snprintf(want, sizeof want, "{\"path\":\"%s\",\"args\":%s}", path, args);
        ASSERT_TRUE(strcmp(json, want) == 0);
        next++;
    }
    ASSERT_TRUE(g_req.wr > 4096u * 8u); // both rings wrapped many times
    ASSERT_TRUE(g_evt.rd > 4096u * 8u);
}

TEST(an_event_is_published_at_once_and_ordered_before_the_result) {
    fresh();
    ASSERT_EQ_INT(mailbox_current_client(&g_m), 0);
    // Emitted from the tick (no request in flight): visible without a drain.
    ASSERT_TRUE(mailbox_emit(&g_m, GS_MBX_EVT_NOTIFY, "{\"event\":\"floppy\"}"));
    ASSERT_EQ_INT(g_notified, 1);
    uint8_t buf[256];
    uint32_t len;
    ASSERT_EQ_INT(take_any(buf, sizeof buf, &len), GS_MBX_EVT_NOTIFY);
    ASSERT_EQ_INT(RD_LE32(buf + 4 * GS_MBX_EVENT_JSON_LEN), 18);
    ASSERT_TRUE(memcmp(buf + 4 * GS_MBX_EVENT_WORDS, "{\"event\":\"floppy\"}", 18) == 0);
    // Emitted inside a leaf: the event precedes that leaf's result, and the
    // leaf saw the requesting client.
    g_m.eval = emitting_eval;
    ASSERT_TRUE(post(5, "debug.step", NULL));
    ASSERT_EQ_INT(mailbox_drain(&g_m, 0, NULL), 1);
    ASSERT_EQ_INT(g_client_seen, 1);
    ASSERT_EQ_INT(mailbox_current_client(&g_m), 0);
    ASSERT_EQ_INT(take_any(buf, sizeof buf, &len), GS_MBX_EVT_STATE);
    ASSERT_EQ_INT(take_any(buf, sizeof buf, &len), GS_MBX_EVT_RESULT);
    ASSERT_EQ_INT(RD_LE32(buf + 4 * GS_MBX_RESULT_ID), 5);
    ASSERT_EQ_INT(take_any(buf, sizeof buf, &len), 0);
    ASSERT_EQ_INT(g_ctrl[GS_MBX_C_STAT_EVENTS], 3);
}

TEST(an_event_with_no_room_is_dropped_and_counted_never_blocking) {
    fresh();
    char big[2000];
    memset(big, 'e', sizeof big - 1);
    big[sizeof big - 1] = '\0';
    int written = 0;
    while (mailbox_emit(&g_m, GS_MBX_EVT_LOG, big))
        written++;
    ASSERT_TRUE(written >= 1);
    ASSERT_EQ_INT(g_ctrl[GS_MBX_C_STAT_DROPPED], 1);
    ASSERT_EQ_INT((int)g_ctrl[GS_MBX_C_STAT_EVENTS], written);
    // The client reads one; the next emit fits again.
    uint8_t buf[8];
    uint32_t len;
    ASSERT_EQ_INT(take_any(buf, sizeof buf, &len), GS_MBX_EVT_LOG);
    ASSERT_TRUE(mailbox_emit(&g_m, GS_MBX_EVT_LOG, big));
}

TEST(a_flood_of_log_events_leaves_half_the_ring_for_other_events) {
    fresh();
    char big[2000];
    memset(big, 'e', sizeof big - 1);
    big[sizeof big - 1] = '\0';
    while (mailbox_emit(&g_m, GS_MBX_EVT_LOG, big))
        ;
    ASSERT_EQ_INT(g_ctrl[GS_MBX_C_STAT_DROPPED], 1);
    // The log lines stopped at half the ring: state events still fit.
    int others = 0;
    while (mailbox_emit(&g_m, GS_MBX_EVT_STATE, big))
        others++;
    ASSERT_TRUE(others >= 1);
}

// Log print lines dropped for want of room are counted and said: the next
// line that fits is preceded by a print line naming how many were dropped,
// and the tick's flush says it when no more lines come.
TEST(dropped_print_lines_are_announced_with_their_count) {
    fresh();
    char line[400];
    memcpy(line, "{\"event\":\"print\",\"line\":\"", 25);
    memset(line + 25, 'p', sizeof line - 28);
    memcpy(line + sizeof line - 3, "\"}", 3);
    static uint8_t buf[4096];
    uint32_t len;
    int lines = 0, dropped = 0, markers = 0, last_was_marker = 0;
#define TAKE_ALL()                                                                                                     \
    while (take_any(buf, sizeof buf, &len)) {                                                                          \
        buf[len < sizeof buf ? len : sizeof buf - 1] = 0;                                                              \
        const char *j = (const char *)buf + 4 * GS_MBX_EVENT_WORDS;                                                    \
        const char *mk = strstr(j, "\"line\":\"[");                                                                    \
        if (mk) {                                                                                                      \
            int n = atoi(mk + 9);                                                                                      \
            ASSERT_TRUE(n > 0);                                                                                        \
            ASSERT_TRUE(strstr(j, n == 1 ? " log line dropped" : " log lines dropped") != NULL);                       \
            dropped += n;                                                                                              \
            markers++;                                                                                                 \
            last_was_marker = 1;                                                                                       \
        } else {                                                                                                       \
            ASSERT_TRUE(memcmp(j, line, 40) == 0);                                                                     \
            lines++;                                                                                                   \
            last_was_marker = 0;                                                                                       \
        }                                                                                                              \
    }
    // A flood the page does not read: lines past half the ring are dropped
    int sent = 0;
    for (int i = 0; i < 200; i++)
        sent += mailbox_emit_print(&g_m, line) ? 1 : 0;
    ASSERT_TRUE(sent < 200);
    // The marker is owed until the page makes room
    TAKE_ALL();
    // The flush says what the end of the flood dropped
    ASSERT_TRUE(mailbox_flush_print_drops(&g_m));
    TAKE_ALL();
    ASSERT_TRUE(last_was_marker);
    ASSERT_TRUE(markers >= 1);
    ASSERT_EQ_INT(lines, sent);
    ASSERT_EQ_INT(lines + dropped, 200);
    // Nothing more owed; the next line goes straight through
    ASSERT_TRUE(mailbox_flush_print_drops(&g_m));
    ASSERT_EQ_INT(take_any(buf, sizeof buf, &len), 0);
    ASSERT_TRUE(mailbox_emit_print(&g_m, line));
    TAKE_ALL();
    ASSERT_TRUE(!last_was_marker);
#undef TAKE_ALL
}

// Log records (EVT_LREC) are never dropped: when the ring is full the core
// waits for the page to take some, and every record arrives, in order.
TEST(a_full_ring_makes_log_records_wait_never_drop) {
    fresh();
    g_wait_takes = true;
    g_waits = 0;
    g_taken = 0;
    uint8_t msg[1000];
    memset(msg, 'r', sizeof msg);
    const int total = 400; // several rings' worth
    for (int i = 0; i < total; i++) {
        WR_LE32(msg, (uint32_t)i);
        ASSERT_TRUE(mailbox_emit_record(&g_m, msg, sizeof msg));
    }
    g_wait_takes = false;
    ASSERT_TRUE(g_waits > 0);
    ASSERT_EQ_INT(g_ctrl[GS_MBX_C_STAT_DROPPED], 0);
    // What the waits took, then what is left, is every record in order.
    int next = 0;
    for (int i = 0; i < g_taken; i++)
        ASSERT_EQ_INT((int)g_taken_seq[i], next++);
    uint8_t buf[1100];
    uint32_t len;
    uint32_t kind;
    while ((kind = take_any(buf, sizeof buf, &len)) != 0) {
        ASSERT_EQ_INT(kind, GS_MBX_EVT_LREC);
        ASSERT_EQ_INT((int)RD_LE32(buf + 4 * GS_MBX_EVENT_JSON_LEN), (int)sizeof msg);
        ASSERT_EQ_INT((int)RD_LE32(buf + 4 * GS_MBX_EVENT_WORDS), next++);
    }
    ASSERT_EQ_INT(next, total);
}

// With nobody attached a record is dropped and counted, not waited for.
TEST(a_log_record_with_no_page_attached_is_dropped) {
    fresh();
    mbx_store(g_ctrl, GS_MBX_C_STATUS, GS_MBX_STATUS_LOST);
    uint8_t msg[16] = {0};
    ASSERT_TRUE(!mailbox_emit_record(&g_m, msg, sizeof msg));
    ASSERT_EQ_INT(g_ctrl[GS_MBX_C_STAT_DROPPED], 1);
}

// A drain steps the active job once; finished jobs are answered with the
// prompt, or an error.
static void drain_until_results(int want) {
    double deadline = wait_deadline();
    while (g_scripts < want) {
        mailbox_drain(&g_m, 0, NULL);
        WAIT_TICK(deadline, "the jobs to run");
    }
    mailbox_drain(&g_m, 0, NULL);
}

TEST(a_script_runs_as_a_job_and_answers_the_prompt) {
    fresh();
    g_scripts = 0;
    ASSERT_TRUE(post_script(21, "echo hi"));
    ASSERT_TRUE(post_script(22, "fail me"));
    drain_until_results(2);
    ASSERT_EQ_INT(g_scripts, 2);
    ASSERT_TRUE(strcmp(g_last_script, "fail me") == 0);
    uint32_t id, ok;
    char json[512];
    ASSERT_EQ_INT(take(&id, &ok, json, sizeof json), 1);
    ASSERT_EQ_INT(id, 21);
    ASSERT_EQ_INT(ok, 1);
    // The answer is the prompt: the stub leaf answered "shell.prompt".
    ASSERT_TRUE(strstr(json, "shell.prompt") != NULL);
    ASSERT_EQ_INT(take(&id, &ok, json, sizeof json), 1);
    ASSERT_EQ_INT(id, 22);
    ASSERT_EQ_INT(ok, 0);
    ASSERT_TRUE(strstr(json, "command failed") != NULL);
}

TEST(cancel_and_mode_stop_are_answered_and_stop_only_the_owner) {
    fresh();
    g_stops = 0;
    g_mode_owner = 2;
    // A stop by another owner leaves the mode alone; the owner's stops it.
    post_ctl(GS_MBX_REQ_MODE_STOP, 31, 1, 1);
    post_ctl(GS_MBX_REQ_MODE_STOP, 32, 1, 2);
    // Cancelling a job that does not exist answers false.
    post_ctl(GS_MBX_REQ_CANCEL, 33, 2, 99);
    ASSERT_EQ_INT(mailbox_drain(&g_m, 0, NULL), 3);
    uint32_t id, ok;
    char json[64];
    ASSERT_EQ_INT(take(&id, &ok, json, sizeof json), 1);
    ASSERT_EQ_INT(id, 31);
    ASSERT_TRUE(strcmp(json, "false") == 0);
    ASSERT_EQ_INT(take(&id, &ok, json, sizeof json), 1);
    ASSERT_EQ_INT(id, 32);
    ASSERT_TRUE(strcmp(json, "true") == 0);
    ASSERT_EQ_INT(g_mode_owner, 0);
    ASSERT_EQ_INT(take(&id, &ok, json, sizeof json), 1);
    ASSERT_EQ_INT(id, 33);
    ASSERT_TRUE(strcmp(json, "false") == 0);
}

// A task's tree call that starts a mode suspends the task until the mode
// ends, the call made as the job's client; a cancel stops the mode and the
// task unwinds when it resumes.
static int g_calls_served;
static int g_job_phase;
static bool task_waiting(job_task_t *t, int *rc) {
    if (t->step++ == 0) {
        g_job_phase = 1;
        job_call_mark_t mark = job_task_call_begin(true);
        // "scheduler.run": the leaf opens a mode owned by the caller.
        g_calls_served++;
        t->client_seen = mailbox_current_client(&g_m);
        g_mode_id++;
        g_mode_owner = t->client_seen;
        if (job_task_call_end(mark))
            return false; // suspended until the mode ends
    }
    g_job_phase = t->client_seen == 2 ? 2 : -1;
    *rc = job_current_cancelled() ? -1 : 0;
    return true;
}

TEST(a_job_that_starts_a_mode_waits_for_it_and_a_cancel_ends_both) {
    fresh();
    g_calls_served = 0;
    g_job_phase = 0;
    g_mode_owner = 0;
    ASSERT_TRUE(post_script(41, "waiting"));
    ASSERT_EQ_INT(mailbox_drain(&g_m, 0, NULL), 0); // started; it waits
    ASSERT_EQ_INT(g_calls_served, 1);
    ASSERT_EQ_INT(g_mode_owner, 2);
    // The mode runs: the job stays suspended, no result.
    ASSERT_EQ_INT(mailbox_drain(&g_m, 0, NULL), 0);
    ASSERT_EQ_INT(g_job_phase, 1);
    // The mode ends: the next drain resumes the job, which finishes.
    g_mode_owner = 0;
    ASSERT_EQ_INT(mailbox_drain(&g_m, 0, NULL), 1);
    uint32_t id = 0, ok = 0;
    char json[256];
    ASSERT_EQ_INT(take(&id, &ok, json, sizeof json), 1);
    ASSERT_EQ_INT(id, 41);
    ASSERT_EQ_INT(ok, 1);
    ASSERT_EQ_INT(g_job_phase, 2);
    // Cancel a job waiting on its mode: the mode stops, the job unwinds as
    // cancelled.
    g_stops = 0;
    ASSERT_TRUE(post_script(42, "waiting"));
    mailbox_drain(&g_m, 0, NULL);
    ASSERT_EQ_INT(g_mode_owner, 2);
    post_ctl(GS_MBX_REQ_CANCEL, 43, 2, 42);
    mailbox_drain(&g_m, 0, NULL);
    mailbox_drain(&g_m, 0, NULL);
    ASSERT_EQ_INT(g_mode_owner, 0);
    ASSERT_EQ_INT(g_stops, 1);
    uint32_t id2 = 0, ok2 = 0;
    char json2[256];
    ASSERT_EQ_INT(take(&id, &ok, json, sizeof json), 1);
    ASSERT_EQ_INT(take(&id2, &ok2, json2, sizeof json2), 1);
    const char *job_json = id == 42 ? json : json2;
    uint32_t job_ok = id == 42 ? ok : ok2;
    ASSERT_TRUE((id == 42 && id2 == 43) || (id == 43 && id2 == 42));
    ASSERT_EQ_INT(job_ok, 0);
    ASSERT_TRUE(strstr(job_json, "cancelled") != NULL);
    // A queued job cancelled before it starts finishes at once and stops
    // nothing.
    g_stops = 0;
    ASSERT_TRUE(post_script(44, "waiting"));
    post_ctl(GS_MBX_REQ_CANCEL, 45, 2, 44);
    mailbox_drain(&g_m, 0, NULL);
    mailbox_drain(&g_m, 0, NULL);
    ASSERT_EQ_INT(take(&id, &ok, json, sizeof json), 1);
    ASSERT_EQ_INT(take(&id2, &ok2, json2, sizeof json2), 1);
    ASSERT_TRUE((id == 44 && id2 == 45) || (id == 45 && id2 == 44));
    ASSERT_TRUE(strstr(id == 44 ? json : json2, "cancelled") != NULL);
    ASSERT_EQ_INT(g_stops, 0);
}

// A request's leaf whose work is a script (shell.run): the request is
// answered when the job ends, and called from a script or a template the
// leaf runs the script itself.
static const char *g_script_of_request;
static job_form_t g_form_of_request;
static int g_ran_on_the_stack;
static void script_leaf(void) {
    if (!job_defer_request(g_form_of_request, g_script_of_request, "the script failed"))
        g_ran_on_the_stack++;
}
static int script_eval(const char *path, const char *args, char *out, size_t out_size) {
    if (strcmp(path, "script") == 0) {
        script_leaf();
        snprintf(out, out_size, "\"provisional\"");
        return 0;
    }
    if (strcmp(path, "templated") == 0) {
        // the engine calls the leaf from a chunk this request runs now
        job_call_mark_t mark = job_task_call_begin(false);
        script_leaf();
        job_task_call_end(mark);
        snprintf(out, out_size, "\"templated\"");
        return 0;
    }
    return stub_eval(path, args, out, out_size);
}

TEST(a_requests_script_runs_as_a_job_and_answers_when_it_ends) {
    fresh();
    g_m.eval = script_eval;
    g_mode_owner = 0;
    g_ran_on_the_stack = 0;
    g_calls_served = 0;
    g_script_of_request = "waiting";
    g_form_of_request = JOB_FORM_LINE;
    uint32_t id, ok;
    char json[256];
    // The run it starts is the requesting client's; no answer while it runs.
    ASSERT_TRUE(post(71, "script", NULL));
    ASSERT_TRUE(post(72, "plain", NULL));
    mailbox_drain(&g_m, 0, NULL);
    ASSERT_EQ_INT(g_calls_served, 1);
    ASSERT_EQ_INT(g_mode_owner, 1);
    ASSERT_EQ_INT(take(&id, &ok, json, sizeof json), 1);
    ASSERT_EQ_INT(id, 72); // other requests are served meanwhile
    mailbox_drain(&g_m, 0, NULL);
    ASSERT_EQ_INT(take(&id, &ok, json, sizeof json), 0);
    g_mode_owner = 0;
    mailbox_drain(&g_m, 0, NULL);
    ASSERT_EQ_INT(take(&id, &ok, json, sizeof json), 1);
    ASSERT_EQ_INT(id, 71);
    ASSERT_EQ_INT(ok, 1);
    ASSERT_TRUE(strstr(json, "shell.prompt") != NULL); // a line's answer is the prompt
    ASSERT_EQ_INT(take(&id, &ok, json, sizeof json), 0); // once
    // The other forms answer null, and the job knows its form.
    g_script_of_request = "echo hi";
    g_form_of_request = JOB_FORM_CHUNK;
    ASSERT_TRUE(post(73, "script", NULL));
    mailbox_drain(&g_m, 0, NULL);
    mailbox_drain(&g_m, 0, NULL);
    ASSERT_EQ_INT(g_last_form, JOB_FORM_CHUNK);
    ASSERT_EQ_INT(take(&id, &ok, json, sizeof json), 1);
    ASSERT_EQ_INT(id, 73);
    ASSERT_EQ_INT(ok, 1);
    ASSERT_TRUE(strcmp(json, "null") == 0);
    // A failure is the leaf's own error; a cancel by request id reaches it.
    g_script_of_request = "fail me";
    ASSERT_TRUE(post(74, "script", NULL));
    mailbox_drain(&g_m, 0, NULL);
    mailbox_drain(&g_m, 0, NULL);
    ASSERT_EQ_INT(take(&id, &ok, json, sizeof json), 1);
    ASSERT_EQ_INT(id, 74);
    ASSERT_EQ_INT(ok, 0);
    ASSERT_TRUE(strcmp(json, "{\"error\":\"the script failed\"}") == 0);
    g_script_of_request = "waiting";
    ASSERT_TRUE(post(75, "script", NULL));
    mailbox_drain(&g_m, 0, NULL);
    ASSERT_EQ_INT(g_mode_owner, 1);
    post_ctl(GS_MBX_REQ_CANCEL, 76, 1, 75);
    mailbox_drain(&g_m, 0, NULL);
    mailbox_drain(&g_m, 0, NULL);
    ASSERT_EQ_INT(g_mode_owner, 0);
    ASSERT_EQ_INT(take(&id, &ok, json, sizeof json), 1);
    ASSERT_EQ_INT(id, 76);
    ASSERT_EQ_INT(take(&id, &ok, json, sizeof json), 1);
    ASSERT_EQ_INT(id, 75);
    ASSERT_EQ_INT(ok, 0);
    ASSERT_TRUE(strstr(json, "cancelled") != NULL);
    // Called from a template the request evaluates, it runs there and then
    // and the request keeps its own answer.
    ASSERT_EQ_INT(g_ran_on_the_stack, 0);
    ASSERT_TRUE(post(77, "templated", NULL));
    mailbox_drain(&g_m, 0, NULL);
    ASSERT_EQ_INT(g_ran_on_the_stack, 1);
    ASSERT_EQ_INT(take(&id, &ok, json, sizeof json), 1);
    ASSERT_EQ_INT(id, 77);
    ASSERT_TRUE(strstr(json, "templated") != NULL);
}

TEST(the_in_process_client_posts_and_reads_like_the_page) {
    fresh();
    mailbox_client_t c;
    mailbox_client_init(&c, &g_m);
    uint32_t id1 = mailbox_client_script(&c, 3, "echo one", 8);
    ASSERT_TRUE(id1 != 0);
    // The job is queued and run by the same drain.
    ASSERT_EQ_INT(mailbox_drain(&g_m, 0, NULL), 1);
    uint8_t buf[256];
    uint32_t len;
    ASSERT_EQ_INT(mailbox_client_take(&c, buf, sizeof buf, &len), GS_MBX_EVT_RESULT);
    ASSERT_EQ_INT(RD_LE32(buf + 4 * GS_MBX_RESULT_ID), id1);
    ASSERT_EQ_INT(RD_LE32(buf + 4 * GS_MBX_RESULT_OK), 1);
    uint32_t id2 = mailbox_client_mode_stop(&c, 3, 0);
    uint32_t id3 = mailbox_client_cancel(&c, 3, id1);
    ASSERT_TRUE(id2 && id3 && id1 != id2 && id2 != id3);
    ASSERT_EQ_INT(mailbox_drain(&g_m, 0, NULL), 2);
    ASSERT_EQ_INT(mailbox_client_take(&c, buf, sizeof buf, &len), GS_MBX_EVT_RESULT);
    ASSERT_EQ_INT(RD_LE32(buf + 4 * GS_MBX_RESULT_ID), id2);
    ASSERT_EQ_INT(mailbox_client_take(&c, buf, sizeof buf, &len), GS_MBX_EVT_RESULT);
    ASSERT_EQ_INT(RD_LE32(buf + 4 * GS_MBX_RESULT_ID), id3);
    ASSERT_EQ_INT(mailbox_client_take(&c, buf, sizeof buf, &len), 0);
    // Too large a source is refused before the ring.
    ASSERT_EQ_INT(mailbox_client_script(&c, 3, "x", GS_MBX_SCRIPT_MAX + 1), 0);
}

TEST(a_deferred_leaf_answers_when_completed_not_when_served) {
    fresh();
    g_m.eval = deferring_eval;
    g_defer_token = 0;
    ASSERT_TRUE(post(51, "defer", NULL));
    ASSERT_TRUE(post(52, "plain", NULL));
    // The drain served both; only the plain one has an answer now, and the
    // request ring is consumed for both.
    ASSERT_EQ_INT(mailbox_drain(&g_m, 0, NULL), 1);
    ASSERT_TRUE(g_defer_token != 0);
    ASSERT_EQ_INT(g_ctrl[GS_MBX_C_REQ_TAIL], g_ctrl[GS_MBX_C_REQ_HEAD]);
    uint32_t id, ok;
    char json[512];
    ASSERT_EQ_INT(take(&id, &ok, json, sizeof json), 1);
    ASSERT_EQ_INT(id, 52);
    ASSERT_EQ_INT(take(&id, &ok, json, sizeof json), 0);
    // Completion writes the deferred answer, published at once.
    g_notified = 0;
    mailbox_result_complete_error(g_defer_token, "disk \"full\"");
    ASSERT_EQ_INT(g_notified, 1);
    ASSERT_EQ_INT(take(&id, &ok, json, sizeof json), 1);
    ASSERT_EQ_INT(id, 51);
    ASSERT_EQ_INT(ok, 0);
    ASSERT_TRUE(strcmp(json, "{\"error\":\"disk \\\"full\\\"\"}") == 0);
    // Outside any request there is nothing to defer.
    ASSERT_EQ_INT(mailbox_result_defer(), 0);
    // An unknown token is ignored.
    mailbox_result_complete_ok(12345);
    ASSERT_EQ_INT(take(&id, &ok, json, sizeof json), 0);
}

// A deferred result's limit is a drain's: GS_MBX_RESULT_MAX - 1 bytes is the
// largest, held whole when the ring has no room; one byte more is an error
// naming its size, never a result cut to fit.
TEST(a_deferred_result_at_the_limit_is_kept_and_one_over_is_an_error) {
    fresh();
    g_m.eval = deferring_eval;
    uint32_t id, ok;
    char json[512];
    char *big = malloc(GS_MBX_RESULT_MAX + 1);
    ASSERT_TRUE(big != NULL);

    // Exactly the limit: too large for this test's ring, so it waits -- all
    // of it -- in its own defers row (never in the drain's held slot, which
    // another answer may own).
    g_defer_token = 0;
    ASSERT_TRUE(post(61, "defer", NULL));
    ASSERT_EQ_INT(mailbox_drain(&g_m, 0, NULL), 0);
    memset(big, 'x', GS_MBX_RESULT_MAX - 1);
    big[GS_MBX_RESULT_MAX - 1] = '\0';
    mailbox_result_complete(g_defer_token, true, big);
    ASSERT_TRUE(!g_m.held);
    ASSERT_EQ_INT(g_m.n_defers, 1);
    ASSERT_TRUE(g_m.defers[0].done && g_m.defers[0].done_ok);
    ASSERT_EQ_INT((int)strlen(g_m.defers[0].done_json), GS_MBX_RESULT_MAX - 1);
    ASSERT_TRUE(memcmp(g_m.defers[0].done_json, big, GS_MBX_RESULT_MAX - 1) == 0);

    // One byte over: an error that names the size, delivered at once.
    fresh();
    g_m.eval = deferring_eval;
    g_defer_token = 0;
    ASSERT_TRUE(post(62, "defer", NULL));
    ASSERT_EQ_INT(mailbox_drain(&g_m, 0, NULL), 0);
    memset(big, 'x', GS_MBX_RESULT_MAX);
    big[GS_MBX_RESULT_MAX] = '\0';
    mailbox_result_complete(g_defer_token, true, big);
    ASSERT_TRUE(!g_m.held);
    ASSERT_EQ_INT(take(&id, &ok, json, sizeof json), 1);
    ASSERT_EQ_INT(id, 62);
    ASSERT_EQ_INT(ok, 0);
    char want[160];
    snprintf(want, sizeof want, "{\"error\":\"result is %u bytes, over the %u-byte result limit\"}",
             (unsigned)GS_MBX_RESULT_MAX, (unsigned)GS_MBX_RESULT_MAX);
    ASSERT_TRUE(strcmp(json, want) == 0);
    free(big);
}

// A leaf that prints while it runs (out.h): the text travels with its
// answer when the platform captures output, else to stdout.
static int printing_eval(const char *path, const char *args, char *out, size_t out_size) {
    out_printf("hello %s\n", path);
    out_puts("second line\n");
    return stub_eval(path, args, out, out_size);
}

TEST(what_a_leaf_prints_travels_with_its_answer_when_captured) {
    fresh();
    g_m.eval = printing_eval;
    mailbox_set_capture_output(&g_m, true);
    ASSERT_TRUE(post(61, "p", NULL));
    ASSERT_EQ_INT(mailbox_drain(&g_m, 0, NULL), 1);
    uint32_t id, ok;
    char json[128], out[128];
    ASSERT_EQ_INT(take_out(&id, &ok, json, sizeof json, out, sizeof out), 1);
    ASSERT_EQ_INT(id, 61);
    ASSERT_TRUE(strcmp(out, "hello p\nsecond line\n") == 0);
    ASSERT_TRUE(strstr(json, "\"path\":\"p\"") != NULL);
    // Not captured: the answer carries no output (the text went to fd 1).
    mailbox_set_capture_output(&g_m, false);
    ASSERT_TRUE(post(62, "q", NULL));
    ASSERT_EQ_INT(mailbox_drain(&g_m, 0, NULL), 1);
    ASSERT_EQ_INT(take_out(&id, &ok, json, sizeof json, out, sizeof out), 1);
    ASSERT_EQ_INT(id, 62);
    ASSERT_TRUE(out[0] == '\0');
}

TEST(progress_of_a_deferred_leaf_reaches_the_client_as_evt_progress) {
    fresh();
    g_m.eval = deferring_eval;
    g_defer_token = 0;
    ASSERT_TRUE(post(71, "defer", NULL));
    ASSERT_EQ_INT(mailbox_drain(&g_m, 0, NULL), 0);
    ASSERT_TRUE(g_defer_token != 0);
    ASSERT_EQ_INT(mailbox_result_request_id(g_defer_token), 71);
    mailbox_result_progress(g_defer_token, 5, 10);
    uint8_t buf[256];
    uint32_t len;
    ASSERT_EQ_INT(take_any(buf, sizeof buf, &len), GS_MBX_EVT_PROGRESS);
    uint32_t n = RD_LE32(buf + 4 * GS_MBX_EVENT_JSON_LEN);
    buf[4 * GS_MBX_EVENT_WORDS + n] = '\0';
    ASSERT_TRUE(strcmp((char *)buf + 4 * GS_MBX_EVENT_WORDS, "{\"id\":71,\"done\":5,\"total\":10}") == 0);
    mailbox_result_complete_ok(g_defer_token);
    uint32_t id, ok;
    char json[64];
    ASSERT_EQ_INT(take(&id, &ok, json, sizeof json), 1);
    ASSERT_EQ_INT(id, 71);
    // A token nobody holds names no request and reports nowhere.
    ASSERT_EQ_INT(mailbox_result_request_id(g_defer_token), 0);
    mailbox_result_progress(g_defer_token, 1, 1);
    ASSERT_EQ_INT(take_any(buf, sizeof buf, &len), 0);
}

TEST(a_transfer_buffer_ack_goes_to_its_job_until_the_job_releases_it) {
    fresh();
    uint32_t h = mailbox_transfer_publish(42);
    ASSERT_TRUE(h != 0);
    // Every ack of a published buffer is the job's (answered true: the job
    // refills and publishes again under the same handle); once the job
    // releases it, the handle names nothing.
    post_ctl(GS_MBX_REQ_ACK_BUF, 81, 1, h);
    post_ctl(GS_MBX_REQ_ACK_BUF, 82, 1, h);
    ASSERT_EQ_INT(mailbox_drain(&g_m, 0, NULL), 2);
    uint32_t id, ok;
    char json[64];
    ASSERT_EQ_INT(take(&id, &ok, json, sizeof json), 1);
    ASSERT_EQ_INT(id, 81);
    ASSERT_TRUE(strcmp(json, "true") == 0);
    ASSERT_EQ_INT(take(&id, &ok, json, sizeof json), 1);
    ASSERT_EQ_INT(id, 82);
    ASSERT_TRUE(strcmp(json, "true") == 0);
    mailbox_transfer_release(h);
    post_ctl(GS_MBX_REQ_ACK_BUF, 83, 1, h);
    ASSERT_EQ_INT(mailbox_drain(&g_m, 0, NULL), 1);
    ASSERT_EQ_INT(take(&id, &ok, json, sizeof json), 1);
    ASSERT_EQ_INT(id, 83);
    ASSERT_TRUE(strcmp(json, "false") == 0);
    // The table is bounded; publishing past it fails, releasing makes room.
    uint32_t hs[GS_MBX_TRANSFER_MAX];
    for (int i = 0; i < GS_MBX_TRANSFER_MAX; i++) {
        hs[i] = mailbox_transfer_publish(42);
        ASSERT_TRUE(hs[i] != 0);
    }
    ASSERT_EQ_INT(mailbox_transfer_publish(42), 0);
    for (int i = 0; i < GS_MBX_TRANSFER_MAX; i++)
        mailbox_transfer_release(hs[i]);
}

// A toy object for object_eval: `blob.text` is a string of g_blob_len 'x's,
// so a result can be made as large as a test wants.
static size_t g_blob_len;

// Read `blob.text`.
static value_t blob_get_text(struct object *self, const member_t *m) {
    (void)self;
    (void)m;
    char *text = (char *)malloc(g_blob_len + 1);
    memset(text, 'x', g_blob_len);
    text[g_blob_len] = '\0';
    value_t v = val_str(text);
    free(text);
    return v;
}

static const member_t blob_members[] = {
    {.kind = MK_ATTR, .name = "text", .doc = "text", .attr = {.type = VK_STRING, .get = blob_get_text}},
};
static const class_desc_t blob_class = {.name = "blob", .members = blob_members, .n_members = 1};

TEST(an_eval_over_the_result_limit_is_an_error_naming_its_size_and_the_limit) {
    fresh();
    g_m.eval = object_eval;
    object_root_reset();
    struct object *blob = object_new(&blob_class, NULL, "blob");
    object_attach(object_root(), blob);
    uint32_t id, ok;
    char json[256];
    // Within the limit: the result itself.
    g_blob_len = 8;
    ASSERT_TRUE(post(91, "blob.text", NULL));
    ASSERT_EQ_INT(mailbox_drain(&g_m, 0, NULL), 1);
    ASSERT_EQ_INT(take(&id, &ok, json, sizeof json), 1);
    ASSERT_EQ_INT(id, 91);
    ASSERT_EQ_INT(ok, 1);
    ASSERT_TRUE(strcmp(json, "\"xxxxxxxx\"") == 0);
    // One byte over (the JSON adds two quotes): an error, never a cut or
    // rerouted document.
    g_blob_len = GS_MBX_RESULT_MAX - 1;
    ASSERT_TRUE(post(92, "blob.text", NULL));
    ASSERT_EQ_INT(mailbox_drain(&g_m, 0, NULL), 1);
    ASSERT_EQ_INT(take(&id, &ok, json, sizeof json), 1);
    ASSERT_EQ_INT(id, 92);
    ASSERT_EQ_INT(ok, 0);
    char want[160];
    snprintf(want, sizeof want, "{\"error\":\"result of 'blob.text' is %u bytes, over the %u-byte result limit\"}",
             (unsigned)(GS_MBX_RESULT_MAX + 1), (unsigned)GS_MBX_RESULT_MAX);
    ASSERT_TRUE(strcmp(json, want) == 0);
    // Any number of oversized results hold nothing: every transfer buffer
    // a download needs is still there afterwards.
    g_blob_len = 4u * GS_MBX_RESULT_MAX;
    for (uint32_t i = 0; i < 4u * GS_MBX_TRANSFER_MAX; i++) {
        ASSERT_TRUE(post(100 + i, "blob.text", NULL));
        ASSERT_EQ_INT(mailbox_drain(&g_m, 0, NULL), 1);
        ASSERT_EQ_INT(take(&id, &ok, json, sizeof json), 1);
        ASSERT_EQ_INT(id, 100 + i);
        ASSERT_EQ_INT(ok, 0);
    }
    uint32_t hs[GS_MBX_TRANSFER_MAX];
    for (int i = 0; i < GS_MBX_TRANSFER_MAX; i++) {
        hs[i] = mailbox_transfer_publish(42);
        ASSERT_TRUE(hs[i] != 0);
    }
    for (int i = 0; i < GS_MBX_TRANSFER_MAX; i++)
        mailbox_transfer_release(hs[i]);
    object_detach(blob);
    object_delete(blob);
    object_root_reset();
}

// An I/O job that runs until cancelled, on a real worker thread.  It is
// always cancelled; the bound, twice the test's own wait, only keeps a
// broken cancel from leaving the worker spinning after the test has failed.
static int waiting_work(void *ud, char *err, size_t cap) {
    (void)ud;
    double start = now_seconds();
    double limit = 2.0 * WAIT_SECONDS;
    for (double t = 0; t < limit; t = now_seconds() - start) {
        if (io_cancelled()) {
            snprintf(err, cap, "cancelled");
            return -ECANCELED;
        }
        io_progress((uint64_t)(t * 1000), (uint64_t)(limit * 1000));
        usleep(100);
    }
    return 0;
}
static void waiting_done(bool ok, double ms, const char *error, void *ud) {
    (void)ms;
    uint32_t token = *(uint32_t *)ud;
    if (ok)
        mailbox_result_complete_ok(token);
    else
        mailbox_result_complete_error(token, error);
}
static uint32_t g_io_token;
static int io_eval(const char *path, const char *args, char *out, size_t out_size) {
    (void)args;
    if (strcmp(path, "io") == 0) {
        g_io_token = mailbox_result_defer();
        uint32_t id = io_submit_work(waiting_work, NULL, waiting_done, &g_io_token);
        ASSERT_TRUE(id != 0);
        mailbox_result_bind_io(g_io_token, id);
        snprintf(out, out_size, "true");
        return 0;
    }
    return stub_eval(path, args, out, out_size);
}

// An I/O leaf whose answer is a map (files.udif_finish's stats, an import's
// outcome): the deferred result carries the map, formatted as object_eval
// formats one -- never `true` in its place.
static int leaf_work(io_leaf_t *j) {
    (void)j;
    return 0;
}
static value_t leaf_answer(io_leaf_t *j) {
    (void)j;
    value_map_builder_t *b = val_map_new();
    val_map_put(b, "blocks", val_uint(4, 7));
    val_map_put(b, "name", val_str("disk.img"));
    return val_map_finish(b);
}
static int leaf_eval(const char *path, const char *args, char *out, size_t out_size) {
    if (strcmp(path, "leaf") == 0) {
        io_leaf_t *j = io_leaf_new(NULL, NULL);
        j->work = leaf_work;
        j->answer = leaf_answer;
        value_t provisional = io_leaf_dispatch(j);
        value_free(&provisional);
        snprintf(out, out_size, "true");
        return 0;
    }
    return stub_eval(path, args, out, out_size);
}

TEST(an_io_leaf_answering_a_map_delivers_the_map) {
    fresh();
    g_m.eval = leaf_eval;
    ASSERT_TRUE(post(81, "leaf", NULL));
    mailbox_drain(&g_m, 0, NULL);
    uint32_t id = 0, ok = 0;
    char json[512];
    ASSERT_EQ_INT(take(&id, &ok, json, sizeof json), 1);
    ASSERT_EQ_INT(id, 81);
    ASSERT_EQ_INT(ok, 1);
    ASSERT_TRUE(strcmp(json, "true") != 0);
    ASSERT_TRUE(json[0] == '{');
    ASSERT_TRUE(strstr(json, "\"blocks\"") != NULL);
    ASSERT_TRUE(strstr(json, "disk.img") != NULL);
}

// An I/O leaf whose work fails with a reason: the reason is the failure,
// as is, whether the leaf deferred and the worker ran it, deferred with no
// worker, or could not defer and worked there and then.  The last two once
// lost it to "failed" (the work's reason was copied onto itself) and the
// last added the leaf's name, so the same failure printed different errors
// by the path it took.
#define LEAF_REASON "cannot create '/no/dir/out': No such file or directory"
static int failing_work(io_leaf_t *j) {
    snprintf(j->err, sizeof j->err, "%s", LEAF_REASON);
    return -ENOENT;
}
static int silent_failing_work(io_leaf_t *j) {
    (void)j;
    return -EIO; // gives no reason
}
static value_t dispatch_failing(int (*work)(io_leaf_t *)) {
    io_leaf_t *j = io_leaf_new(NULL, NULL);
    j->work = work;
    return io_leaf_dispatch(j);
}
static int failing_leaf_eval(const char *path, const char *args, char *out, size_t out_size) {
    if (strcmp(path, "leaf_fail") == 0) {
        value_t provisional = dispatch_failing(failing_work);
        value_free(&provisional);
        snprintf(out, out_size, "true");
        return 0;
    }
    return stub_eval(path, args, out, out_size);
}
static const char failing_leaf_json[] = "{\"error\":\"" LEAF_REASON "\"}";

TEST(a_failing_io_leaf_says_why_with_or_without_a_deferral) {
    fresh();
    // Nothing being served: no deferral, the work runs now.
    value_t v = dispatch_failing(failing_work);
    ASSERT_EQ_INT(v.kind, VK_ERROR);
    ASSERT_TRUE(strcmp(v.s, LEAF_REASON) == 0);
    value_free(&v);
    v = dispatch_failing(silent_failing_work);
    ASSERT_EQ_INT(v.kind, VK_ERROR);
    ASSERT_TRUE(strcmp(v.s, "failed") == 0);
    value_free(&v);
    // A request's deferral with no worker: answered at once, with the reason.
    g_m.eval = failing_leaf_eval;
    ASSERT_TRUE(post(85, "leaf_fail", NULL));
    mailbox_drain(&g_m, 0, NULL);
    uint32_t id = 0, ok = 1;
    char json[512];
    ASSERT_EQ_INT(take(&id, &ok, json, sizeof json), 1);
    ASSERT_EQ_INT(id, 85);
    ASSERT_EQ_INT(ok, 0);
    ASSERT_TRUE(strcmp(json, failing_leaf_json) == 0);
}

TEST(a_failing_io_leaf_on_the_worker_says_why) {
    fresh();
    ASSERT_TRUE(io_worker_start(0));
    g_m.eval = failing_leaf_eval;
    ASSERT_TRUE(post(86, "leaf_fail", NULL));
    ASSERT_EQ_INT(mailbox_drain(&g_m, 0, NULL), 0); // deferred to the worker
    uint32_t id = 0, ok = 1;
    char json[512];
    double deadline = wait_deadline();
    while (take(&id, &ok, json, sizeof json) == 0) {
        mailbox_drain(&g_m, 0, NULL);
        WAIT_TICK(deadline, "request 86's answer from the worker");
    }
    ASSERT_EQ_INT(id, 86);
    ASSERT_EQ_INT(ok, 0);
    ASSERT_TRUE(strcmp(json, failing_leaf_json) == 0);
}

// A task's call of an I/O leaf (the leaf on the emulator thread, its work on
// the worker): the task suspends while the work runs and resumes with what
// the work produced -- a count it read, or its reason for failing -- not the
// provisional value the leaf returned at once.
static int counting_work(io_leaf_t *j) {
    j->size = 42; // what the work found out
    return 0;
}
static value_t counting_answer(io_leaf_t *j) {
    return val_uint(4, (uint32_t)j->size);
}
static value_t call_counting_leaf(void) {
    io_leaf_t *j = io_leaf_new(NULL, NULL);
    j->work = counting_work;
    j->answer = counting_answer;
    return io_leaf_dispatch(j);
}
static int g_leaf_io_verdict; // 0 running, 1 as expected, -n the step that differed
static bool task_leaf_io(job_task_t *t, int *rc) {
    char err[256] = "";
    value_t answer = {0};
    switch (t->step++) {
    case 0: {
        job_call_mark_t mark = job_task_call_begin(true);
        value_t provisional = call_counting_leaf();
        bool suspend = job_task_call_end(mark);
        if (provisional.kind != VK_UINT || provisional.u != 0 || !suspend)
            g_leaf_io_verdict = -1; // the leaf answered at once, before its work
        value_free(&provisional);
        if (suspend)
            return false;
        break;
    }
    case 1: {
        if (job_call_take_failure(err, sizeof err))
            g_leaf_io_verdict = -2;
        else if (!job_call_take_answer(&answer) || answer.kind != VK_UINT || answer.u != 42)
            g_leaf_io_verdict = -3;
        value_free(&answer);
        job_call_mark_t mark = job_task_call_begin(true);
        value_t provisional = dispatch_failing(failing_work);
        value_free(&provisional);
        if (job_task_call_end(mark))
            return false;
        break;
    }
    case 2:
        if (!job_call_take_failure(err, sizeof err) || strcmp(err, LEAF_REASON) != 0)
            g_leaf_io_verdict = -4;
        else if (job_call_take_answer(&answer))
            g_leaf_io_verdict = -5; // a failure has no answer
        else if (g_leaf_io_verdict == 0)
            g_leaf_io_verdict = 1;
        break;
    }
    *rc = 0;
    return true;
}

TEST(a_scripts_io_leaf_call_ends_with_the_works_answer_or_reason) {
    fresh();
    ASSERT_TRUE(io_worker_start(0));
    g_leaf_io_verdict = 0;
    ASSERT_TRUE(post_script(111, "leaf_io"));
    uint32_t id = 0, ok = 0;
    char json[256];
    double deadline = wait_deadline();
    while (take(&id, &ok, json, sizeof json) == 0) {
        mailbox_drain(&g_m, 0, NULL);
        WAIT_TICK(deadline, "job 111's result");
    }
    ASSERT_EQ_INT(id, 111);
    ASSERT_EQ_INT(ok, 1);
    ASSERT_EQ_INT(g_leaf_io_verdict, 1);
}

// The image layer io_leaf.c links against; the leaf above uses none of it.
bool image_path_is_open_writable(const char *path) {
    (void)path;
    return false;
}
image_export_t *image_export_begin(image_t *image, const char *dest_path, char *err, size_t err_cap) {
    (void)image, (void)dest_path, (void)err, (void)err_cap;
    return NULL;
}
int image_export_run(image_export_t *e, char *err, size_t err_cap) {
    (void)e, (void)err, (void)err_cap;
    return -1;
}
void image_export_end(image_export_t *e) {
    (void)e;
}
int image_export_set_codec(image_export_t *e, const char *codec, char *err, size_t err_cap) {
    (void)e, (void)codec, (void)err, (void)err_cap;
    return 0;
}

TEST(cancelling_a_request_cancels_the_io_job_answering_it) {
    fresh();
    ASSERT_TRUE(io_worker_start(0));
    g_m.eval = io_eval;
    ASSERT_TRUE(post(91, "io", NULL));
    ASSERT_EQ_INT(mailbox_drain(&g_m, 0, NULL), 0); // deferred
    usleep(5000);
    // The client gives up on it: the cancel is answered true and the job
    // ends as cancelled, which is the request's answer.
    post_ctl(GS_MBX_REQ_CANCEL, 92, 1, 91);
    mailbox_drain(&g_m, 0, NULL);
    uint32_t id = 0, ok = 1;
    char json[128];
    bool saw_cancel_answer = false, saw_job_answer = false;
    double deadline = wait_deadline();
    while (!(saw_cancel_answer && saw_job_answer)) {
        uint8_t buf[256];
        uint32_t len, kind;
        while ((kind = take_any(buf, sizeof buf, &len)) != 0) {
            if (kind != GS_MBX_EVT_RESULT)
                continue; // progress along the way
            id = RD_LE32(buf + 4 * GS_MBX_RESULT_ID);
            ok = RD_LE32(buf + 4 * GS_MBX_RESULT_OK);
            uint32_t n = RD_LE32(buf + 4 * GS_MBX_RESULT_JSON_LEN);
            memcpy(json, buf + 4 * GS_MBX_RESULT_WORDS, n);
            json[n] = '\0';
            if (id == 92) {
                saw_cancel_answer = true;
                ASSERT_TRUE(strcmp(json, "true") == 0);
            } else if (id == 91) {
                saw_job_answer = true;
                ASSERT_EQ_INT(ok, 0);
                ASSERT_TRUE(strstr(json, "cancelled") != NULL);
            }
        }
        if (saw_cancel_answer && saw_job_answer)
            break;
        mailbox_drain(&g_m, 0, NULL);
        WAIT_TICK(deadline,
                  saw_cancel_answer ? "request 91's answer after its cancel" : "the cancel's answer (request 92)");
    }
}

// A job that prints: its text arrives as EVT_LOG output records, in
// order, before its result.
TEST(a_jobs_output_arrives_as_output_records_before_its_result) {
    fresh();
    ASSERT_TRUE(post_script(101, "printing"));
    uint32_t id = 0, ok = 0;
    char json[256];
    char outputs[512] = "";
    int results = 0;
    double deadline = wait_deadline();
    while (!results) {
        mailbox_drain(&g_m, 0, NULL);
        uint8_t buf[512];
        uint32_t len, kind;
        while ((kind = take_any(buf, sizeof buf, &len)) != 0) {
            if (kind == GS_MBX_EVT_LOG) {
                uint32_t n = RD_LE32(buf + 4 * GS_MBX_EVENT_JSON_LEN);
                buf[4 * GS_MBX_EVENT_WORDS + n] = '\0';
                strncat(outputs, (char *)buf + 4 * GS_MBX_EVENT_WORDS, sizeof outputs - strlen(outputs) - 1);
                strncat(outputs, "|", sizeof outputs - strlen(outputs) - 1);
                ASSERT_EQ_INT(results, 0); // output before the result
            } else if (kind == GS_MBX_EVT_RESULT) {
                id = RD_LE32(buf + 4 * GS_MBX_RESULT_ID);
                ok = RD_LE32(buf + 4 * GS_MBX_RESULT_OK);
                uint32_t n = RD_LE32(buf + 4 * GS_MBX_RESULT_JSON_LEN);
                memcpy(json, buf + 4 * GS_MBX_RESULT_WORDS, n);
                json[n] = '\0';
                results++;
            }
        }
        if (!results)
            WAIT_TICK(deadline, "job 101's result");
    }
    ASSERT_EQ_INT(results, 1);
    ASSERT_EQ_INT(id, 101);
    ASSERT_EQ_INT(ok, 1);
    // The task's own text and what the leaf it called printed, in order.
    ASSERT_TRUE(
        strstr(outputs, "{\"event\":\"output\",\"id\":101,\"client\":2,\"text\":\"one \\\"quoted\\\"\\ntwo\\n\"}") !=
        NULL);
}

// Jobs run one at a time, in the order they were posted, and are answered
// in that order.
TEST(jobs_are_answered_in_the_order_they_ran) {
    fresh();
    g_scripts = 0;
    ASSERT_TRUE(post_script(201, "echo first"));
    ASSERT_TRUE(post_script(202, "echo second"));
    drain_until_results(2);
    uint32_t id, ok;
    char json[512];
    ASSERT_EQ_INT(take(&id, &ok, json, sizeof json), 1);
    ASSERT_EQ_INT(id, 201);
    ASSERT_EQ_INT(take(&id, &ok, json, sizeof json), 1);
    ASSERT_EQ_INT(id, 202);
}

int main(void) {
    RUN(the_control_block_is_laid_out_and_versioned);
    RUN(a_request_is_served_and_its_id_comes_back);
    RUN(arguments_travel_and_failure_is_ok_zero);
    RUN(many_requests_are_served_in_one_drain_in_order);
    RUN(the_budget_ends_a_drain_between_leaves_not_inside_one);
    RUN(a_result_with_no_room_is_held_and_delivered_when_the_client_reads);
    RUN(a_malformed_request_is_answered_not_dropped);
    RUN(corrupt_framing_marks_the_mailbox_lost);
    RUN(both_rings_wrap_across_thousands_of_round_trips);
    RUN(an_event_is_published_at_once_and_ordered_before_the_result);
    RUN(an_event_with_no_room_is_dropped_and_counted_never_blocking);
    RUN(a_flood_of_log_events_leaves_half_the_ring_for_other_events);
    RUN(dropped_print_lines_are_announced_with_their_count);
    RUN(a_full_ring_makes_log_records_wait_never_drop);
    RUN(a_log_record_with_no_page_attached_is_dropped);
    RUN(a_script_runs_as_a_job_and_answers_the_prompt);
    RUN(cancel_and_mode_stop_are_answered_and_stop_only_the_owner);
    RUN(a_requests_script_runs_as_a_job_and_answers_when_it_ends);
    RUN(the_in_process_client_posts_and_reads_like_the_page);
    RUN(a_deferred_leaf_answers_when_completed_not_when_served);
    RUN(a_deferred_result_at_the_limit_is_kept_and_one_over_is_an_error);
    RUN(a_job_that_starts_a_mode_waits_for_it_and_a_cancel_ends_both);
    RUN(what_a_leaf_prints_travels_with_its_answer_when_captured);
    RUN(progress_of_a_deferred_leaf_reaches_the_client_as_evt_progress);
    RUN(a_transfer_buffer_ack_goes_to_its_job_until_the_job_releases_it);
    RUN(an_eval_over_the_result_limit_is_an_error_naming_its_size_and_the_limit);
    RUN(an_io_leaf_answering_a_map_delivers_the_map);
    RUN(a_failing_io_leaf_says_why_with_or_without_a_deferral);
    RUN(cancelling_a_request_cancels_the_io_job_answering_it);
    RUN(a_failing_io_leaf_on_the_worker_says_why);
    RUN(a_scripts_io_leaf_call_ends_with_the_works_answer_or_reason);
    RUN(a_jobs_output_arrives_as_output_records_before_its_result);
    RUN(jobs_are_answered_in_the_order_they_ran);
    return 0;
}
