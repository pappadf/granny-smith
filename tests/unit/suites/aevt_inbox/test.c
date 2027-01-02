// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// The Apple-event endpoint's tables (docs/internals/core/network/ppc_appleevents.md §4):
// the inbox a guest's events land in, and the event table a script's sends
// fill.  See Makefile.

#include "appletalk_aevt.h"
#include "object.h"
#include "stub_ppc.h"
#include "test_assert.h"

#include <stdio.h>
#include <string.h>

// The endpoint is the network's, set up once; each test plugs in a fresh
// connection, whose inbox, events and counters start empty.
static aevt_link_t *g_link;

// The network's side of the connection (appletalk.c): one connection, plugged
// in, whose Apple-event part is g_link and on which every session runs.
static int g_conn_dummy;
struct atalk_conn *atalk_plugged_conn(void) {
    return (struct atalk_conn *)(void *)&g_conn_dummy;
}
struct aevt_link *atalk_conn_aevt(const struct atalk_conn *conn) {
    return conn ? g_link : NULL;
}
struct ppc_link *atalk_conn_ppc(const struct atalk_conn *conn) {
    (void)conn;
    return NULL;
}
struct atalk_conn *atalk_ppc_session_conn(const ppc_session_t *s) {
    return s ? atalk_plugged_conn() : NULL;
}

static void setup(void) {
    static bool installed;
    if (!installed) {
        atalk_aevt_init();
        atalk_aevt_install_objects(object_root());
        installed = true;
    }
    atalk_aevt_link_unplug(g_link);
    atalk_aevt_link_free(g_link);
    g_link = atalk_aevt_link_new(NULL);
    stub_ppc_reset();
}

static uint64_t u64_at(const char *path) {
    value_t v = node_get(object_resolve(object_root(), path));
    uint64_t n = val_as_u64(&v, NULL);
    value_free(&v);
    return n;
}

// aevt.send(target, event), called as a script calls it.
static value_t send(const char *target, const char *event) {
    node_t n = object_resolve(object_root(), "aevt.send");
    value_t args[2] = {val_str(target), val_str(event)};
    value_t r = node_call(n, 2, args);
    value_free(&args[0]);
    value_free(&args[1]);
    return r;
}

// An event from the guest: misc/dosc with no parameters.
static void deliver(uint32_t return_id) {
    atalk_aevt_deliver(stub_ppc_session(), "guest", "misc", "dosc", return_id, false, NULL, 0);
}

// A full inbox still answers.  It returned before the reply, so the guest's
// AESend waited out its own timeout, and nothing counted the event.
// The reply goes to the session the event came in on, not to one looked up
// again by an id narrowed to 16 bits: this session's is 0x12345.
TEST(a_full_inbox_still_answers) {
    setup();
    for (uint32_t i = 0; i < 33; i++)
        deliver(100 + i);
    ASSERT_EQ_INT(32, (int)u64_at("aevt.inbox.count"));
    ASSERT_EQ_INT(33, (int)u64_at("aevt.stats.received"));
    ASSERT_EQ_INT(1, (int)u64_at("aevt.stats.dropped"));
    ASSERT_EQ_INT(33, stub_ppc_blocks); // every one answered
    ASSERT_EQ_INT(33, (int)u64_at("aevt.stats.auto_replies"));
    ASSERT_TRUE(stub_ppc_last_block_session == stub_ppc_session());
}

// inbox.clear() makes room: the next event is kept again.
TEST(clearing_the_inbox_makes_room) {
    setup();
    for (uint32_t i = 0; i < 32; i++)
        deliver(200 + i);
    value_t r = node_call(object_resolve(object_root(), "aevt.inbox.clear"), 0, NULL);
    ASSERT_TRUE(!val_is_error(&r));
    value_free(&r);
    ASSERT_EQ_INT(0, (int)u64_at("aevt.inbox.count"));
    deliver(300);
    ASSERT_EQ_INT(1, (int)u64_at("aevt.inbox.count"));
    ASSERT_EQ_INT(0, (int)u64_at("aevt.stats.dropped"));
}

// The event table holds 256 sends a run.  The next is an error the script
// sees (raised; gs.try turns it into a fallback).
TEST(a_full_event_table_is_a_script_error) {
    setup();
    for (int i = 0; i < 256; i++) {
        value_t v = send("nowhere", "aevt/oapp{}");
        ASSERT_TRUE(!val_is_error(&v));
        value_free(&v);
    }
    value_t full = send("nowhere", "aevt/oapp{}");
    ASSERT_TRUE(val_is_error(&full));
    ASSERT_TRUE(strstr(val_as_str(&full), "limit 256") != NULL);
    value_free(&full);
}

static const char *str_at(const char *path, char *buf, size_t cap) {
    value_t v = node_get(object_resolve(object_root(), path));
    const char *t = "";
    if (v.kind == VK_ENUM && v.enm.idx >= 0 && (size_t)v.enm.idx < v.enm.n_table)
        t = v.enm.table[v.enm.idx];
    else if (v.kind == VK_STRING && val_as_str(&v))
        t = val_as_str(&v);
    snprintf(buf, cap, "%s", t);
    value_free(&v);
    return buf;
}

// send_raw parks the bytes until the session opens, then writes them (it
// sent only to a session already open, which a new one never is).
TEST(send_raw_is_sent_once_the_session_opens) {
    setup();
    node_t n = object_resolve(object_root(), "aevt.send_raw");
    static const uint8_t stream[] = {'a', 'e', 'v', 't'};
    value_t args[4] = {val_str("Finder"), val_bytes(stream, sizeof stream), val_str("aevt"), val_str("oapp")};
    value_t r = node_call(n, 4, args);
    for (int i = 0; i < 4; i++)
        value_free(&args[i]);
    ASSERT_TRUE(!val_is_error(&r));
    value_free(&r);
    char buf[32];
    ASSERT_TRUE(strcmp(str_at("aevt.events[0].state", buf, sizeof buf), "queued") == 0);
    ASSERT_EQ_INT(0, stub_ppc_blocks);
    stub_ppc_dial_ready();
    ASSERT_EQ_INT(1, stub_ppc_blocks);
    ASSERT_TRUE(stub_ppc_last_block_session == stub_ppc_dial());
    ASSERT_TRUE(strcmp(str_at("aevt.events[0].state", buf, sizeof buf), "sent") == 0);
}

// A reply is the event's only on its own session: a guest's event with the
// same return ID on another session goes to the inbox.
TEST(a_reply_must_arrive_on_the_events_session) {
    setup();
    value_t r = send("Finder", "aevt/oapp{}");
    ASSERT_TRUE(!val_is_error(&r));
    value_free(&r);
    stub_ppc_dial_ready();
    uint32_t rid = (uint32_t)u64_at("aevt.events[0].return_id");
    deliver(rid); // on the other session
    char buf[32];
    ASSERT_TRUE(strcmp(str_at("aevt.events[0].state", buf, sizeof buf), "sent") == 0);
    ASSERT_EQ_INT(1, (int)u64_at("aevt.inbox.count"));
    atalk_aevt_deliver(stub_ppc_dial(), "Finder", "aevt", "ansr", rid, true, NULL, 0);
    ASSERT_TRUE(strcmp(str_at("aevt.events[0].state", buf, sizeof buf), "replied") == 0);
}

// A no_reply event's session is closed once the guest has acknowledged the
// event; it stayed open, and eight of them used every session slot.
TEST(a_no_reply_event_gives_its_session_back) {
    setup();
    node_t n = object_resolve(object_root(), "aevt.send");
    value_t args[5] = {val_str("Finder"), val_str("aevt/oapp{}"), val_none(), val_none(), val_str("no_reply")};
    value_t r = node_call(n, 5, args);
    for (int i = 0; i < 5; i++)
        value_free(&args[i]);
    ASSERT_TRUE(!val_is_error(&r));
    value_free(&r);
    stub_ppc_dial_ready();
    ASSERT_EQ_INT(0, stub_ppc_closes);
    stub_ppc_dial_sent();
    ASSERT_EQ_INT(1, stub_ppc_closes);
    // A mode that is neither "wait" nor "no_reply" is refused.
    value_t bad[5] = {val_str("Finder"), val_str("aevt/oapp{}"), val_none(), val_none(), val_str("noreply")};
    r = node_call(n, 5, bad);
    for (int i = 0; i < 5; i++)
        value_free(&bad[i]);
    ASSERT_TRUE(val_is_error(&r));
    value_free(&r);
}

// Call a method with no arguments; whether it succeeded.
static bool call0(const char *path) {
    value_t r = node_call(object_resolve(object_root(), path), 0, NULL);
    bool ok = !val_is_error(&r);
    value_free(&r);
    return ok;
}

// A forgotten event gives its place back: a connection can send more than the
// table holds, and a full table takes another once one is forgotten.
TEST(a_forgotten_event_makes_room) {
    setup();
    for (int i = 0; i < 300; i++) {
        value_t v = send("nowhere", "aevt/oapp{}"); // fails at once
        ASSERT_TRUE(!val_is_error(&v));
        value_free(&v);
        char path[48];
        snprintf(path, sizeof path, "aevt.events[%d].forget", i % 256);
        ASSERT_TRUE(call0(path)); // the slots are used in turn, round the table
    }
    ASSERT_EQ_INT(0, (int)u64_at("aevt.events.count"));
    for (int i = 0; i < 256; i++) {
        value_t v = send("nowhere", "aevt/oapp{}");
        value_free(&v);
    }
    ASSERT_EQ_INT(256, (int)u64_at("aevt.events.count"));
    ASSERT_TRUE(call0("aevt.events[7].forget"));
    ASSERT_TRUE(!call0("aevt.events[7].forget")); // gone
    uint32_t newest = (uint32_t)u64_at("aevt.events[43].return_id");
    value_t v = send("nowhere", "aevt/oapp{}");
    ASSERT_TRUE(!val_is_error(&v));
    value_free(&v);
    ASSERT_EQ_INT((int)newest + 1, (int)u64_at("aevt.events[7].return_id"));
}

// Only a finished event can be forgotten: not one waiting for its session or
// its reply, nor a no_reply one the guest has not acknowledged, whose session
// nothing else would close.
TEST(an_unfinished_event_is_not_forgotten) {
    setup();
    value_t r = send("Finder", "aevt/oapp{}");
    value_free(&r);
    ASSERT_TRUE(!call0("aevt.events[0].forget")); // queued
    stub_ppc_dial_ready();
    ASSERT_TRUE(!call0("aevt.events[0].forget")); // sent
    atalk_aevt_deliver(stub_ppc_dial(), "Finder", "aevt", "ansr", (uint32_t)u64_at("aevt.events[0].return_id"), true,
                       NULL, 0);
    ASSERT_TRUE(call0("aevt.events[0].forget"));
    value_t args[5] = {val_str("Finder"), val_str("aevt/oapp{}"), val_none(), val_none(), val_str("no_reply")};
    r = node_call(object_resolve(object_root(), "aevt.send"), 5, args);
    for (int i = 0; i < 5; i++)
        value_free(&args[i]);
    value_free(&r);
    stub_ppc_dial_ready();
    ASSERT_TRUE(!call0("aevt.events[1].forget")); // written, not acknowledged
    stub_ppc_dial_sent();
    ASSERT_TRUE(call0("aevt.events[1].forget"));
}

// The machine named at send time reaches the session layer.
TEST(send_passes_the_machine_on) {
    setup();
    value_t args[6] = {val_str("Finder"), val_str("aevt/oapp{}"), val_none(), val_none(), val_none(), val_str("two")};
    value_t r = node_call(object_resolve(object_root(), "aevt.send"), 6, args);
    for (int i = 0; i < 6; i++)
        value_free(&args[i]);
    ASSERT_TRUE(!val_is_error(&r));
    value_free(&r);
    ASSERT_TRUE(strcmp(stub_ppc_open_machine, "two") == 0);
    char buf[32];
    ASSERT_TRUE(strcmp(str_at("aevt.events[0].machine", buf, sizeof buf), "two") == 0);
}

int main(void) {
    RUN(a_full_inbox_still_answers);
    RUN(clearing_the_inbox_makes_room);
    RUN(a_full_event_table_is_a_script_error);
    RUN(send_raw_is_sent_once_the_session_opens);
    RUN(a_reply_must_arrive_on_the_events_session);
    RUN(a_no_reply_event_gives_its_session_back);
    RUN(a_forgotten_event_makes_room);
    RUN(an_unfinished_event_is_not_forgotten);
    RUN(send_passes_the_machine_on);
    printf("aevt_inbox: all tests passed\n");
    return 0;
}
