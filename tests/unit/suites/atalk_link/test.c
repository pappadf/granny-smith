// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// atalk_link: the real LLAP, DDP, NBP, ATP and ASP (appletalk.c) driven
// frame by frame from the guest's side of the wire.
//
// Before this suite the link and transport layers had no unit coverage at
// all: appletalk.c could not be linked into a suite (a stub of its entry
// point sat in the shared harness), and it calls into every layer above it.
// The network integration tests exercise it through real Mac clients; this
// suite is where a malformed frame, a lost CTS or a machine plugged in and
// out can be staged exactly.

#include "appletalk.h"
#include "appletalk_asp.h"
#include "appletalk_internal.h"
#include "ether_common.h"
#include "link_harness.h"
#include "stub_upper.h"
#include "test_assert.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

// Attach or detach the plugged-in connection from the link.
static void set_enabled(bool enabled) {
    char err[128];
    ASSERT_EQ_INT(0, atalk_set_enabled(enabled, err, sizeof err));
}

// Constructing a machine's connection installs the network's receiver on the
// machine's SCC, and deleting it takes it off again (link_delete checks).
TEST(boot_installs_the_frame_sink_and_delete_removes_it) {
    link_boot();
    ASSERT_TRUE(link_sink_installed());
    ASSERT_EQ_INT(HOST_NODE, (int)atalk_node_id());
    link_delete();
    ASSERT_TRUE(!link_sink_installed());
}

// Dynamic node assignment: a guest probing for an address sends ENQ; if the
// address is ours we must ACK so the guest picks another (Inside AppleTalk
// ch. 1).  An ENQ for any other node is none of our business.
TEST(enq_for_our_node_is_acked_and_others_are_not) {
    link_boot();
    uint8_t enq[3] = {HOST_NODE, GUEST_NODE, LLAP_TYPE_ENQ};
    guest_frame(enq, sizeof enq);
    ASSERT_EQ_INT(1, wire_count_type(GUEST_NODE, LLAP_TYPE_ACK));

    uint8_t other[3] = {HOST_NODE + 1, GUEST_NODE, LLAP_TYPE_ENQ};
    guest_frame(other, sizeof other);
    ASSERT_EQ_INT(1, wire_count_type(GUEST_NODE, LLAP_TYPE_ACK));
    link_delete();
}

// A directed data frame from the guest is preceded by the guest's RTS, which
// we answer with CTS; one of ours goes out only after the guest's CTS.  This
// drives both directions through an NBP LkUp for a name we registered.
TEST(nbp_lookup_is_answered_after_the_rts_cts_handshake) {
    link_boot();
    atalk_nbp_service_desc_t desc = {.object = "Test Host", .type = "LinkTest", .socket = 200};
    atalk_nbp_entry_t *entry = NULL;
    ASSERT_EQ_INT(0, atalk_nbp_publish(&entry, &desc));

    uint8_t rts[3] = {HOST_NODE, GUEST_NODE, LLAP_TYPE_RTS};
    guest_frame(rts, sizeof rts);
    ASSERT_EQ_INT(1, wire_count_type(GUEST_NODE, LLAP_TYPE_CTS));

    // NBP LkUp (function 2, one tuple): =:LinkTest@*, reply to socket 253.
    uint8_t lkup[64];
    size_t n = 0;
    lkup[n++] = 0x21; // function 2, tuple count 1
    lkup[n++] = 0x42; // NBP ID
    lkup[n++] = 0x00; // tuple: network (2)
    lkup[n++] = 0x00;
    lkup[n++] = GUEST_NODE; // node
    lkup[n++] = 253; // socket
    lkup[n++] = 0x00; // enumerator
    const char *parts[3] = {"=", "LinkTest", "*"};
    for (int i = 0; i < 3; i++) {
        size_t l = strlen(parts[i]);
        lkup[n++] = (uint8_t)l;
        memcpy(lkup + n, parts[i], l);
        n += l;
    }
    guest_ddp(GUEST_NODE, 2, 253, 2 /* DDP type NBP */, lkup, n);

    // The reply waits for our RTS to be answered.
    ASSERT_TRUE(wire_last_ddp(GUEST_NODE, 2, NULL) == NULL);
    guest_advance_to(link_now_ns() + 5e6);
    size_t len = 0;
    const uint8_t *reply = wire_last_ddp(GUEST_NODE, 2, &len);
    ASSERT_TRUE(reply != NULL);
    ASSERT_EQ_INT(0x31, reply[8]); // LkUp-Reply, one tuple
    ASSERT_EQ_INT(0x42, reply[9]); // same NBP ID
    ASSERT_EQ_INT(HOST_NODE, reply[12]); // the entity's node
    ASSERT_EQ_INT(200, reply[13]); // the entity's socket

    atalk_nbp_withdraw(&entry);
    link_delete();
}

// Every event type the transport can schedule is registered the moment the
// connection is plugged in -- before a checkpoint restore replays the saved
// queue -- so a checkpoint taken with an AFP command or a print job in flight
// can be restored (the printer, LaserWriter and ADSP timers are stubbed out
// of this suite and are covered by the appletalk-afp-checkpoint row).
TEST(every_transport_timer_is_registered_at_init) {
    link_boot();
    ASSERT_EQ_INT(0, sched_pending()); // registered, not armed
    ASSERT_TRUE(sched_registered("llap.rts_timeout"));
    ASSERT_TRUE(sched_registered("llap.rts_kick"));
    ASSERT_TRUE(sched_registered("atp.retry_timeout"));
    ASSERT_TRUE(sched_registered("atp.xo_release"));
    ASSERT_TRUE(sched_registered("asp.session_sweep"));
    link_delete();
}

// --- ASP, from the guest's side ------------------------------------------------

#define AFP_SOCKET         8
#define ATP_TREQ           0x40
#define ATP_TRESP          0x80
#define ATP_XO             0x20
#define ASP_OPEN_SESS      4
#define ASP_WRITE          6
#define ASP_WRITE_CONTINUE 7

// OpenSess from `node`'s workstation socket `wss`; returns the session id the
// reply carries, or 0.
static uint8_t asp_open_session(uint8_t node, uint8_t wss, uint16_t tid) {
    wire_clear();
    uint8_t atp[8] = {ATP_TREQ | ATP_XO, 0x01, (uint8_t)(tid >> 8), (uint8_t)tid, ASP_OPEN_SESS, wss, 0x01, 0x00};
    guest_ddp(node, AFP_SOCKET, 200, 3, atp, sizeof atp);
    guest_advance_to(link_now_ns() + 5e6);
    for (int i = 0; i < wire_count(); i++) {
        size_t len = 0;
        const uint8_t *f = wire_frame(i, &len);
        if (len >= 16 && f[2] == LLAP_TYPE_DDP_SHORT && f[0] == node && (f[8] & 0xC0) == ATP_TRESP)
            return f[13]; // user[1]: the session id
    }
    return 0;
}

// SPWrite of an FPWrite: the server answers with a WriteContinue TReq asking
// for the data.
static void asp_write(uint8_t node, uint8_t sid, uint16_t tid, uint16_t seq) {
    uint8_t atp[8 + 12] = {ATP_TREQ | ATP_XO, 0xFF, (uint8_t)(tid >> 8), (uint8_t)tid,
                           ASP_WRITE,         sid,  (uint8_t)(seq >> 8), (uint8_t)seq};
    atp[8] = 0x21; // FPWrite
    guest_ddp(node, AFP_SOCKET, 200, 3, atp, sizeof atp);
    guest_advance_to(link_now_ns() + 5e6);
}

// A new machine -- machine.boot, a checkpoint load -- gets a connection of its
// own: none of the old machine's outgoing ATP requests, XO cache or pending ASP
// write carries over.  Here the old machine's WriteContinue is never answered,
// and the new machine's first Write is served all the same.
TEST(a_rebuilt_stack_serves_a_write_the_old_one_left_pending) {
    link_boot();
    uint8_t s1 = asp_open_session(GUEST_NODE, 100, 0x1001);
    ASSERT_TRUE(s1 != 0);
    wire_clear();
    asp_write(GUEST_NODE, s1, 0x2001, 1);
    ASSERT_EQ_INT(1, wire_count_atp(GUEST_NODE, ATP_TREQ, ASP_WRITE_CONTINUE));
    // The guest never answers the WriteContinue: the machine goes away first.
    link_delete();

    link_boot();
    uint8_t s2 = asp_open_session(GUEST_NODE + 1, 101, 0x3001);
    ASSERT_TRUE(s2 != 0);
    wire_clear();
    asp_write(GUEST_NODE + 1, s2, 0x3002, 1);
    ASSERT_EQ_INT(1, wire_count_atp(GUEST_NODE + 1, ATP_TREQ, ASP_WRITE_CONTINUE));
    link_delete();
}

// Detaching the stack from the link (appletalk.enabled = false) left a frame
// that was waiting for its CTS in the queue, and the RTS timer kept putting
// it on the wire.
TEST(detaching_the_stack_stops_its_transmitter) {
    link_boot();
    atalk_nbp_service_desc_t desc = {.object = "Test Host", .type = "LinkTest", .socket = 200};
    atalk_nbp_entry_t *entry = NULL;
    ASSERT_EQ_INT(0, atalk_nbp_publish(&entry, &desc));
    // A directed lookup reply goes out as RTS, then data after our CTS; the
    // guest never grants it.
    uint8_t rts[3] = {HOST_NODE, GUEST_NODE, LLAP_TYPE_RTS};
    guest_frame(rts, sizeof rts);
    uint8_t lkup[] = {0x21, 0x42, 0, 0, GUEST_NODE, 253, 0, 1, '=', 8, 'L', 'i', 'n', 'k', 'T', 'e', 's', 't', 1, '*'};
    guest_ddp(GUEST_NODE, 2, 253, 2, lkup, sizeof lkup);
    // Our reply waits out the wire time reserved for the guest's data frame
    // (LLAP_MAX_FRAME_NS, ~21 ms), then its RTS goes out.  Stop at the first
    // one: after eight unanswered attempts (2 ms each) the frame is dropped
    // on its own.
    double give_up = link_now_ns() + 30e6;
    while (wire_count_type(GUEST_NODE, LLAP_TYPE_RTS) == 0 && link_now_ns() < give_up)
        guest_idle_until(link_now_ns() + 1e5);
    ASSERT_EQ_INT(1, wire_count_type(GUEST_NODE, LLAP_TYPE_RTS));

    set_enabled(false);
    wire_clear();
    // Without answering any RTS: run well past eight RTS timeouts.
    double end = link_now_ns() + 50e6;
    while (link_now_ns() < end)
        guest_idle_until(link_now_ns() + 1e6);
    ASSERT_EQ_INT(0, wire_count());

    set_enabled(true);
    atalk_nbp_withdraw(&entry);
    link_delete();
}

// The connection's checkpoint block round-trips: what was saved is applied.
TEST(the_checkpoint_block_is_restored) {
    link_boot();
    uint8_t ping[] = {1, 'p'};
    guest_ddp(GUEST_NODE, 4, 200, 4, ping, sizeof ping);
    uint64_t ddp_in = atalk_get_stats()->ddp_in;
    ASSERT_TRUE(ddp_in > 0);
    set_enabled(false);
    link_checkpoint();
    link_delete();
    link_boot_from_checkpoint(false);
    ASSERT_TRUE(!atalk_get_enabled());
    ASSERT_EQ_INT((int)ddp_in, (int)atalk_get_stats()->ddp_in); // the link's counters come back
    set_enabled(true);
    link_delete();
}

// A block read from a checkpoint in error is not applied: the connection
// starts as a new one would.
TEST(a_block_from_a_failed_checkpoint_is_not_applied) {
    link_boot();
    set_enabled(false);
    link_checkpoint();
    link_delete();
    link_boot_from_checkpoint(true);
    ASSERT_TRUE(atalk_get_enabled()); // the default, not the block's
    link_delete();
}

// --- the network outside the machine ---------------------------------------------
//
// The network -- its shares, the server's identity, the printer -- is host
// state: created once, and never torn down, carried or checkpointed by a
// machine.  Machines plug into it and out of it.

// A machine that goes leaves the network as it was, and the next machine finds
// it so: the shares (under the same volume ids), the server's name, the
// printer's settings.  Nothing of it travels in the checkpoint either.
TEST(the_network_outlives_every_machine) {
    link_boot();
    ASSERT_EQ_INT(1, g_printer_registers); // the printer joined the network once, at its creation
    char err[128];
    ASSERT_TRUE(atalk_afp_volume_add("Share A", "/share/a", err, sizeof err) >= 0);
    int slot = atalk_afp_volume_find("Share A");
    unsigned id = atalk_afp_volume_vol_id(slot);
    ASSERT_EQ_INT(0, atalk_afp_set_name("Renamed Server", err, sizeof err));
    atalk_printer_set_capture(true);
    link_checkpoint();
    link_delete();
    ASSERT_EQ_INT(slot, atalk_afp_volume_find("Share A")); // the share stays published
    ASSERT_TRUE(strcmp(atalk_afp_get_name(), "Renamed Server") == 0);
    ASSERT_TRUE(atalk_printer_get_capture());

    link_boot_from_checkpoint(false);
    ASSERT_EQ_INT((int)id, (int)atalk_afp_volume_vol_id(atalk_afp_volume_find("Share A")));
    ASSERT_EQ_INT(1, g_printer_registers); // not registered again
    link_delete();
    ASSERT_EQ_INT(0, atalk_afp_volume_remove("Share A", err, sizeof err));
    ASSERT_EQ_INT(0, atalk_afp_set_name("Test Server", err, sizeof err));
    atalk_printer_set_capture(false);
}

// Each machine built puts the printer's timers on its scheduler, and each
// one unplugged takes the printer's session with it, and restarts the
// printer.
TEST(machines_plug_into_the_printer_and_out_again) {
    int regs = g_printer_timer_registrations, unplugs = g_printer_unplugs;
    link_boot();
    ASSERT_EQ_INT(regs + 1, g_printer_timer_registrations);
    link_checkpoint();
    link_load(false); // the new machine takes the cable from the old one
    ASSERT_EQ_INT(regs + 2, g_printer_timer_registrations);
    ASSERT_EQ_INT(unplugs + 1, g_printer_unplugs);
    link_delete();
    ASSERT_EQ_INT(unplugs + 2, g_printer_unplugs);
}

// A checkpoint load that fails after the new machine was built: the new
// machine is destroyed, its connection with it, and the machine that keeps
// running was never unplugged.  The network never moved.
TEST(a_failed_load_leaves_the_running_machine_plugged_in) {
    link_boot();
    char err[128];
    ASSERT_TRUE(atalk_afp_volume_add("Live Share", "/live", err, sizeof err) >= 0);
    link_checkpoint();
    link_load(true);
    ASSERT_TRUE(link_sink_on(0));
    ASSERT_TRUE(!link_sink_on(1));
    ASSERT_TRUE(atalk_afp_volume_find("Live Share") >= 0);
    // ...and the network answers the guest on the machine that is still there.
    wire_clear();
    uint8_t enq[3] = {HOST_NODE, GUEST_NODE, LLAP_TYPE_ENQ};
    guest_frame(enq, sizeof enq);
    ASSERT_EQ_INT(1, wire_count_type(GUEST_NODE, LLAP_TYPE_ACK));
    link_delete();
    ASSERT_EQ_INT(0, atalk_afp_volume_remove("Live Share", err, sizeof err));
}

// ...and a load that succeeds leaves the cable with the new machine: taking
// it unplugged the old one, so the old machine's delete leaves the new
// machine's connection alone.
TEST(destroying_the_replaced_machine_leaves_the_new_one_plugged_in) {
    link_boot();
    link_checkpoint();
    link_load(false);
    ASSERT_TRUE(link_sink_on(1));
    ASSERT_TRUE(!link_sink_on(0));
    wire_clear();
    uint8_t enq[3] = {HOST_NODE, GUEST_NODE, LLAP_TYPE_ENQ};
    guest_frame(enq, sizeof enq);
    ASSERT_EQ_INT(1, wire_count_type(GUEST_NODE, LLAP_TYPE_ACK));
    link_delete();
}

// --- malformed input -------------------------------------------------------------

typedef struct {
    uint64_t malformed, unhandled, tx_dropped, ddp_in;
} counts_t;

static counts_t counts(void) {
    const atalk_stats_t *st = atalk_get_stats();
    return (counts_t){st->malformed, st->unhandled, st->tx_dropped, st->ddp_in};
}

// Feed one raw frame and check which counter it moved: exactly one, by one.
static void expect_drop(const uint8_t *frame, size_t len, int which /* 0 malformed, 1 unhandled */) {
    counts_t before = counts();
    guest_frame(frame, len);
    counts_t after = counts();
    ASSERT_EQ_INT(which == 0 ? 1 : 0, (int)(after.malformed - before.malformed));
    ASSERT_EQ_INT(which == 1 ? 1 : 0, (int)(after.unhandled - before.unhandled));
}

// A short-DDP frame whose DDP header cannot be what it claims.  These were
// three asserts on guest bytes: in this build (asserts on) the first frame
// below aborted the process; in the browser build (asserts compiled out) a
// frame under five bytes was parsed from stale bytes, and len - 5 wrapped.
TEST(a_malformed_ddp_frame_is_dropped_and_counted) {
    link_boot();
    uint8_t f[800];
    memset(f, 0, sizeof f);
    f[0] = HOST_NODE;
    f[1] = GUEST_NODE;
    f[2] = LLAP_TYPE_DDP_SHORT;
    // Every length from an empty DDP header to one byte short of a whole one.
    for (size_t ddp_len = 0; ddp_len < 5; ddp_len++)
        expect_drop(f, 3 + ddp_len, 0);
    // Whole headers whose 10-bit length field disagrees with the frame.
    for (size_t ddp_len = 5; ddp_len <= 12; ddp_len++) {
        f[3] = 0;
        f[4] = (uint8_t)(ddp_len + 1);
        expect_drop(f, 3 + ddp_len, 0);
        f[4] = 0;
        expect_drop(f, 3 + ddp_len, 0);
    }
    // Consistent, but longer than DDP allows (586 bytes of data).
    size_t big = 5 + 587;
    f[3] = (uint8_t)(big >> 8);
    f[4] = (uint8_t)big;
    expect_drop(f, 3 + big, 0);
    // None of it reached DDP.
    ASSERT_EQ_INT(0, (int)atalk_get_stats()->ddp_in);
    link_delete();
}

// Every other discard is counted too, by why.
TEST(every_discard_is_counted_by_reason) {
    link_boot();
    // Malformed.
    uint8_t two[2] = {HOST_NODE, GUEST_NODE};
    expect_drop(two, sizeof two, 0); // shorter than an LLAP header
    uint8_t enq4[4] = {HOST_NODE, GUEST_NODE, LLAP_TYPE_ENQ, 0};
    expect_drop(enq4, sizeof enq4, 0);
    uint8_t cts4[4] = {HOST_NODE, GUEST_NODE, LLAP_TYPE_CTS, 0};
    expect_drop(cts4, sizeof cts4, 0); // CTS had no length check at all
    uint8_t atp_short[4] = {0x40, 1, 0, 1};
    counts_t b = counts();
    guest_ddp(GUEST_NODE, 8, 200, 3, atp_short, sizeof atp_short);
    ASSERT_EQ_INT(1, (int)(counts().malformed - b.malformed));
    uint8_t atp_ctl0[8] = {0x00, 1, 0, 1, 0, 0, 0, 0}; // control type 0 is no ATP packet
    b = counts();
    guest_ddp(GUEST_NODE, 8, 200, 3, atp_ctl0, sizeof atp_ctl0);
    ASSERT_EQ_INT(1, (int)(counts().malformed - b.malformed));
    uint8_t nbp_trunc[] = {0x21, 0x42, 0, 0, GUEST_NODE, 253, 0, 1, '='}; // one tuple, cut short
    b = counts();
    guest_ddp(GUEST_NODE, 2, 253, 2, nbp_trunc, sizeof nbp_trunc);
    ASSERT_EQ_INT(1, (int)(counts().malformed - b.malformed));

    // Well-formed, but nothing here serves it.
    uint8_t ack[3] = {HOST_NODE, GUEST_NODE, LLAP_TYPE_ACK};
    expect_drop(ack, sizeof ack, 1);
    uint8_t ext[16] = {HOST_NODE, GUEST_NODE, 0x02, 0, 13, 0, 0, 0, 5, 0, 0, HOST_NODE, GUEST_NODE, 2, 253, 2};
    expect_drop(ext, sizeof ext, 1); // extended DDP for another network
    uint8_t other[8] = {HOST_NODE + 1, GUEST_NODE, LLAP_TYPE_DDP_SHORT, 0, 5, 2, 253, 2};
    expect_drop(other, sizeof other, 1); // data for another node
    b = counts();
    guest_ddp(GUEST_NODE, 99, 200, 0x55, NULL, 0); // no such DDP type
    ASSERT_EQ_INT(1, (int)(counts().unhandled - b.unhandled));
    uint8_t treq[8] = {0x40, 1, 0, 2, 0, 0, 0, 0};
    b = counts();
    guest_ddp(GUEST_NODE, 77, 200, 3, treq, sizeof treq); // no ATP handler on socket 77
    ASSERT_EQ_INT(1, (int)(counts().unhandled - b.unhandled));
    uint8_t tresp[8] = {0x80 | 0x10, 0, 0x7F, 0x7F, 0, 0, 0, 0};
    b = counts();
    guest_ddp(GUEST_NODE, 8, 200, 3, tresp, sizeof tresp); // answers nothing we asked
    ASSERT_EQ_INT(1, (int)(counts().unhandled - b.unhandled));

    // One of ours the guest never grants: after eight RTS attempts it is dropped.
    atalk_nbp_service_desc_t desc = {.object = "Test Host", .type = "LinkTest", .socket = 200};
    atalk_nbp_entry_t *entry = NULL;
    ASSERT_EQ_INT(0, atalk_nbp_publish(&entry, &desc));
    uint8_t lkup[] = {0x21, 0x42, 0, 0, GUEST_NODE, 253, 0, 1, '=', 8, 'L', 'i', 'n', 'k', 'T', 'e', 's', 't', 1, '*'};
    b = counts();
    guest_ddp(GUEST_NODE, 2, 253, 2, lkup, sizeof lkup);
    guest_idle_until(link_now_ns() + 100e6);
    ASSERT_EQ_INT(1, (int)(counts().tx_dropped - b.tx_dropped));
    atalk_nbp_withdraw(&entry);
    link_delete();
}

// --- NBP with eight tuples ----------------------------------------------------

// Walk the tuples of an NBP packet at `p`; returns how many parse.
static int nbp_count_tuples(const uint8_t *p, size_t len) {
    size_t pos = 2;
    int n = 0;
    while (pos + 5 < len) {
        pos += 5;
        for (int field = 0; field < 3; field++) {
            if (pos >= len)
                return n;
            pos += 1 + p[pos];
        }
        if (pos > len)
            return n;
        n++;
    }
    return n;
}

TEST(a_lookup_matching_eight_names_answers_with_eight_tuples) {
    link_boot();
    atalk_nbp_entry_t *entries[8] = {0};
    char names[8][8];
    for (int i = 0; i < 8; i++) {
        snprintf(names[i], sizeof names[i], "Host %d", i);
        atalk_nbp_service_desc_t desc = {.object = names[i], .type = "Eight", .socket = (unsigned)(200 + i)};
        ASSERT_EQ_INT(0, atalk_nbp_publish(&entries[i], &desc));
    }
    uint8_t lkup[] = {0x21, 0x42, 0, 0, GUEST_NODE, 253, 0, 1, '=', 5, 'E', 'i', 'g', 'h', 't', 1, '*'};
    guest_ddp(GUEST_NODE, 2, 253, 2, lkup, sizeof lkup);
    guest_advance_to(link_now_ns() + 50e6);
    size_t len = 0;
    const uint8_t *reply = wire_last_ddp(GUEST_NODE, 2, &len);
    ASSERT_TRUE(reply != NULL);
    ASSERT_EQ_INT(0x38, reply[8]); // LkUp-Reply, eight tuples...
    ASSERT_EQ_INT(8, nbp_count_tuples(reply + 8, len - 8)); // ...and it carries them
    for (int i = 0; i < 8; i++)
        atalk_nbp_withdraw(&entries[i]);
    link_delete();
}

// Eight names of 32 + 32 + 20 characters are 89 bytes a tuple, 714 for
// eight: more than one datagram holds.  The reply goes out in as many
// batches as fit (it was refused whole, and the Chooser saw nothing).
TEST(long_names_are_answered_in_batches_that_fit) {
    link_boot();
    atalk_nbp_entry_t *entries[8] = {0};
    char names[8][40];
    const char *type = "TTTTTTTTTTTTTTTTTTTTTTTTTTTTTTTT"; // 32
    for (int i = 0; i < 8; i++) {
        snprintf(names[i], sizeof names[i], "Object name number %d padded out", i); // 32
        atalk_nbp_service_desc_t desc = {
            .object = names[i], .type = type, .zone = "ZZZZZZZZZZZZZZZZZZZZ", .socket = (unsigned)(200 + i)};
        ASSERT_EQ_INT(0, atalk_nbp_publish(&entries[i], &desc));
    }
    uint8_t lkup[64] = {0x21, 0x44, 0, 0, GUEST_NODE, 253, 0, 1, '=', 32};
    size_t n = 10;
    memcpy(lkup + n, type, 32);
    n += 32;
    lkup[n++] = 1;
    lkup[n++] = '*';
    wire_clear();
    guest_ddp(GUEST_NODE, 2, 253, 2, lkup, n);
    guest_advance_to(link_now_ns() + 100e6);
    int tuples = 0, replies = 0;
    for (int i = 0; i < wire_count(); i++) {
        size_t len = 0;
        const uint8_t *f = wire_frame(i, &len);
        if (len > 9 && f[0] == GUEST_NODE && f[2] == LLAP_TYPE_DDP_SHORT && f[7] == 2 && (f[8] >> 4) == 3) {
            replies++;
            ASSERT_TRUE(len - 8 <= 586);
            tuples += nbp_count_tuples(f + 8, len - 8);
        }
    }
    ASSERT_EQ_INT(8, tuples);
    ASSERT_EQ_INT(2, replies);
    for (int i = 0; i < 8; i++)
        atalk_nbp_withdraw(&entries[i]);
    link_delete();
}

// DDP's checksum over an extended datagram (Inside AppleTalk ch. 4)
static uint16_t test_ddp_checksum(const uint8_t *d, size_t len) {
    uint16_t sum = 0;
    for (size_t i = 4; i < len; i++) {
        sum = (uint16_t)(sum + d[i]);
        sum = (uint16_t)((sum << 1) | (sum >> 15));
    }
    return sum ? sum : 0xFFFF;
}

// A LocalTalk node may send an extended header to a node on its own network
// (Inside AppleTalk p. 4-14): the lookup is answered, with a short header.
// A bad checksum is discarded; a correct one, or none, is taken.
TEST(an_extended_header_on_localtalk_is_taken) {
    link_boot();
    atalk_nbp_entry_t *entry = NULL;
    atalk_nbp_service_desc_t desc = {.object = "Ext", .type = "Ext", .socket = 200};
    ASSERT_EQ_INT(0, atalk_nbp_publish(&entry, &desc));
    uint8_t lkup[] = {0x21, 0x45, 0, 0, GUEST_NODE, 253, 0, 1, '=', 1, '=', 1, '*'};
    uint8_t f[3 + 13 + sizeof lkup] = {HOST_NODE, GUEST_NODE, 0x02};
    size_t dlen = 13 + sizeof lkup;
    uint8_t *d = f + 3;
    d[0] = 0;
    d[1] = (uint8_t)dlen;
    d[8] = HOST_NODE; // dst net 0, src net 0
    d[9] = GUEST_NODE;
    d[10] = 2;
    d[11] = 253;
    d[12] = 2;
    memcpy(d + 13, lkup, sizeof lkup);
    for (int pass = 0; pass < 3; pass++) {
        uint16_t ck = pass == 0 ? 0 : test_ddp_checksum(d, dlen);
        if (pass == 2)
            ck ^= 1; // corrupt
        d[2] = (uint8_t)(ck >> 8);
        d[3] = (uint8_t)ck;
        wire_clear();
        uint8_t rts[3] = {HOST_NODE, GUEST_NODE, LLAP_TYPE_RTS};
        guest_frame(rts, sizeof rts);
        counts_t before = counts();
        guest_frame(f, 3 + dlen);
        guest_advance_to(link_now_ns() + 10e6);
        size_t len = 0;
        const uint8_t *reply = wire_last_ddp(GUEST_NODE, 2, &len);
        if (pass < 2) {
            ASSERT_TRUE(reply != NULL);
            ASSERT_EQ_INT(0x3, reply[8] >> 4); // LkUp-Reply
            ASSERT_EQ_INT(253, reply[5]);
        } else {
            ASSERT_TRUE(reply == NULL);
            ASSERT_EQ_INT(1, (int)(counts().malformed - before.malformed));
        }
    }
    atalk_nbp_withdraw(&entry);
    link_delete();
}

static int g_lookup_results;
static void count_lookup_result(void *ctx, const atalk_nbp_info_t *info) {
    (void)ctx, (void)info;
    g_lookup_results++;
}

TEST(a_lookup_reply_with_eight_tuples_delivers_all_eight) {
    link_boot();
    g_lookup_results = 0;
    ASSERT_EQ_INT(0, atalk_nbp_lookup(link_conn(), "=", "PPCToolBox", "*", 252, count_lookup_result, NULL));
    // Our LkUp went out broadcast; find its NBP id.
    size_t len = 0;
    const uint8_t *req = wire_last_ddp(0xFF, 2, &len);
    ASSERT_TRUE(req != NULL);
    uint8_t nbp_id = req[9];

    uint8_t reply[400];
    size_t n = 0;
    reply[n++] = 0x38; // LkUp-Reply, eight tuples
    reply[n++] = nbp_id;
    for (int i = 0; i < 8; i++) {
        reply[n++] = 0;
        reply[n++] = 0;
        reply[n++] = GUEST_NODE;
        reply[n++] = (uint8_t)(100 + i);
        reply[n++] = 0;
        char obj[8];
        snprintf(obj, sizeof obj, "Mac %d", i);
        const char *fields[3] = {obj, "PPCToolBox", "*"};
        for (int f = 0; f < 3; f++) {
            size_t l = strlen(fields[f]);
            reply[n++] = (uint8_t)l;
            memcpy(reply + n, fields[f], l);
            n += l;
        }
    }
    guest_ddp(GUEST_NODE, 252, 2, 2, reply, n);
    ASSERT_EQ_INT(8, g_lookup_results);
    atalk_nbp_lookup_cancel(link_conn());
    link_delete();
}

// --- NBP names are MacRoman on the wire ----------------------------

// Answer a guest LkUp for `object`:`type`@* (raw MacRoman bytes) once the
// RTS/CTS handshake is through; the reply frame, or NULL.
static const uint8_t *guest_lookup(const uint8_t *object, size_t olen, const char *type, size_t *len) {
    uint8_t rts[3] = {HOST_NODE, GUEST_NODE, LLAP_TYPE_RTS};
    guest_frame(rts, sizeof rts);
    uint8_t lkup[128];
    size_t n = 0;
    lkup[n++] = 0x21; // LkUp, one tuple
    lkup[n++] = 0x43; // NBP ID
    lkup[n++] = 0x00;
    lkup[n++] = 0x00;
    lkup[n++] = GUEST_NODE;
    lkup[n++] = 253;
    lkup[n++] = 0x00;
    lkup[n++] = (uint8_t)olen;
    memcpy(lkup + n, object, olen);
    n += olen;
    lkup[n++] = (uint8_t)strlen(type);
    memcpy(lkup + n, type, strlen(type));
    n += strlen(type);
    lkup[n++] = 1;
    lkup[n++] = '*';
    guest_ddp(GUEST_NODE, 2, 253, 2, lkup, n);
    guest_advance_to(link_now_ns() + 5e6);
    return wire_last_ddp(GUEST_NODE, 2, len);
}

// A UTF-8 name is published as MacRoman ("Café" is 43 61 66 8E, not the
// 43 61 66 C3 A9 the Chooser would draw as "Caf√©"), and a lookup matches it
// case-insensitively by Table D-2, accented letters included.
TEST(a_published_name_goes_out_in_macroman_and_folds_by_table_d2) {
    link_boot();
    atalk_nbp_service_desc_t desc = {.object = "Caf\xc3\xa9", .type = "LinkTest", .socket = 200};
    atalk_nbp_entry_t *entry = NULL;
    ASSERT_EQ_INT(0, atalk_nbp_publish(&entry, &desc));

    const uint8_t upper[] = {'C', 'A', 'F', 0x83}; // "CAFÉ" in MacRoman
    size_t len = 0;
    const uint8_t *reply = guest_lookup(upper, sizeof upper, "LINKTEST", &len);
    ASSERT_TRUE(reply != NULL);
    ASSERT_EQ_INT(0x31, reply[8]); // LkUp-Reply, one tuple
    ASSERT_EQ_INT(4, reply[15]); // the object field: four MacRoman bytes
    const uint8_t want[] = {'C', 'a', 'f', 0x8E};
    ASSERT_TRUE(memcmp(reply + 16, want, sizeof want) == 0);

    // The registry view hands it back as UTF-8.
    atalk_nbp_info_t info;
    bool found = false;
    for (int i = 0; i < atalk_nbp_entry_max(); i++)
        if (atalk_nbp_entry_info(i, &info) && strcmp(info.type, "LinkTest") == 0)
            found = strcmp(info.object, "Caf\xc3\xa9") == 0;
    ASSERT_TRUE(found);

    // "E" is not "É": diacriticals stay significant.
    const uint8_t plain[] = {'C', 'A', 'F', 'E'};
    wire_clear();
    ASSERT_TRUE(guest_lookup(plain, sizeof plain, "LinkTest", &len) == NULL);

    atalk_nbp_withdraw(&entry);
    link_delete();
}

static char g_lookup_object[ATALK_NBP_TEXT_CAP];
static void keep_lookup_object(void *ctx, const atalk_nbp_info_t *info) {
    (void)ctx;
    snprintf(g_lookup_object, sizeof g_lookup_object, "%s", info->object);
}

// Our own lookups: the pattern goes out in MacRoman (a UTF-8 "≈" is the
// wildcard byte $C5) and the names that come back are handed on as UTF-8.
TEST(a_lookup_goes_out_in_macroman_and_its_replies_come_back_in_utf8) {
    link_boot();
    g_lookup_object[0] = '\0';
    ASSERT_EQ_INT(0,
                  atalk_nbp_lookup(link_conn(), "Caf\xe2\x89\x88", "PPCToolBox", "*", 252, keep_lookup_object, NULL));
    size_t len = 0;
    const uint8_t *req = wire_last_ddp(0xFF, 2, &len);
    ASSERT_TRUE(req != NULL);
    const uint8_t pattern[] = {4, 'C', 'a', 'f', 0xC5};
    ASSERT_TRUE(memcmp(req + 15, pattern, sizeof pattern) == 0);

    uint8_t reply[64];
    size_t n = 0;
    reply[n++] = 0x31;
    reply[n++] = req[9];
    reply[n++] = 0;
    reply[n++] = 0;
    reply[n++] = GUEST_NODE;
    reply[n++] = 100;
    reply[n++] = 0;
    const uint8_t object[] = {5, 'N', 0x96, 'n', 'e', 'z'}; // "Nñnez"
    memcpy(reply + n, object, sizeof object);
    n += sizeof object;
    reply[n++] = 10;
    memcpy(reply + n, "PPCToolBox", 10);
    n += 10;
    reply[n++] = 1;
    reply[n++] = '*';
    guest_ddp(GUEST_NODE, 252, 2, 2, reply, n);
    ASSERT_TRUE(strcmp(g_lookup_object, "N\xc3\xb1nez") == 0);

    // A pattern MacRoman cannot hold does not go out at all.
    ASSERT_EQ_INT(-EINVAL,
                  atalk_nbp_lookup(link_conn(), "\xf0\x9f\x93\x81", "PPCToolBox", "*", 252, keep_lookup_object, NULL));
    atalk_nbp_lookup_cancel(link_conn());
    link_delete();
}

// A name is refused when it is set, never sent as its UTF-8 bytes: one with
// a character MacRoman lacks, or longer than 32 MacRoman characters (which a
// name of accented letters can be well within 32 UTF-8 characters).
TEST(a_name_macroman_cannot_hold_is_refused) {
    char err[200];
    ASSERT_TRUE(atalk_nbp_name_check("server name", "\xf0\x9f\x93\x81 Files", err, sizeof err) != 0);
    ASSERT_TRUE(strstr(err, "\xf0\x9f\x93\x81") != NULL); // names the character
    ASSERT_TRUE(atalk_nbp_name_check("server name", "", err, sizeof err) != 0);

    char accents[32 * 2 + 3];
    size_t n = 0;
    for (int i = 0; i < 32; i++) {
        accents[n++] = (char)0xc3; // é
        accents[n++] = (char)0xa9;
    }
    accents[n] = '\0';
    ASSERT_EQ_INT(0, atalk_nbp_name_check("server name", accents, err, sizeof err)); // 32 MacRoman bytes
    accents[n++] = 'x';
    accents[n] = '\0';
    ASSERT_TRUE(atalk_nbp_name_check("server name", accents, err, sizeof err) != 0); // 33

    link_boot();
    atalk_nbp_service_desc_t desc = {.object = "\xf0\x9f\x93\x81", .type = "LinkTest", .socket = 200};
    atalk_nbp_entry_t *entry = NULL;
    ASSERT_EQ_INT(-EINVAL, atalk_nbp_publish(&entry, &desc));
    ASSERT_TRUE(entry == NULL);
    link_delete();
}

// AEP (Inside AppleTalk ch. 6): the Echoer on socket 4 turns an Echo Request
// (function 1) round as an Echo Reply (function 2), data unchanged; anything
// else is not for it (it echoed everything, unchanged).
TEST(the_echoer_answers_requests_on_socket_4_with_a_reply) {
    link_boot();
    uint8_t ping[] = {1, 'p', 'i', 'n', 'g'};
    guest_ddp(GUEST_NODE, 4, 200, 4, ping, sizeof ping);
    guest_advance_to(link_now_ns() + 30e6);
    size_t len = 0;
    const uint8_t *echo = wire_last_ddp(GUEST_NODE, 4, &len);
    ASSERT_TRUE(echo != NULL);
    ASSERT_EQ_INT((int)(8 + sizeof ping), (int)len);
    ASSERT_EQ_INT(200, echo[5]); // back to the requesting socket
    ASSERT_EQ_INT(2, echo[8]); // Echo Reply
    ASSERT_EQ_INT(0, memcmp(echo + 9, ping + 1, sizeof ping - 1));

    wire_clear();
    uint8_t reply[] = {2, 'x'};
    guest_ddp(GUEST_NODE, 4, 200, 4, reply, sizeof reply); // a reply is not echoed
    guest_ddp(GUEST_NODE, 5, 200, 4, ping, sizeof ping); // nor anything off socket 4
    guest_ddp(GUEST_NODE, 4, 200, 4, NULL, 0); // nor an empty packet
    guest_advance_to(link_now_ns() + 30e6);
    ASSERT_TRUE(wire_last_ddp(GUEST_NODE, 4, NULL) == NULL);
    link_delete();
}

// --- ATP exactly-once requests a handler declines -------------------------------

#define DECLINE_SOCKET 60
static int g_decline_calls;
static bool g_decline;
static void decline_or_answer(const ddp_header_t *ddp, atp_packet_t *req, void *ctx) {
    (void)ctx;
    g_decline_calls++;
    if (g_decline)
        atp_xo_forget(ddp, req);
    else
        atp_responder_send_simple(ddp, req, NULL, (const uint8_t *)"ok", 2, false);
}

// A handler that leaves an XO request for its retry (PAP's SendData past the
// flow quantum) forgets it, and the retry reaches it as a new request.  The
// dispatcher's XO entry took the retry for a duplicate of a response being
// prepared, and dropped it -- and every later one -- until the release timer.
// Once answered, a retransmit is the duplicate again: the cached response
// goes back and the handler is not run twice.
TEST(a_declined_xo_request_is_seen_again_on_its_retry) {
    link_boot();
    static const atp_socket_handler_t handler = {.handle_request = decline_or_answer};
    ASSERT_EQ_INT(0, atp_register_socket_handler(appletalk_network(), DECLINE_SOCKET, &handler, NULL));
    g_decline_calls = 0;
    g_decline = true;
    uint8_t treq[8] = {ATP_TREQ | ATP_XO, 0x01, 0x30, 0x01, 0, 0, 0, 0};
    wire_clear();
    guest_ddp(GUEST_NODE, DECLINE_SOCKET, 200, 3, treq, sizeof treq);
    guest_advance_to(link_now_ns() + 5e6);
    ASSERT_EQ_INT(1, g_decline_calls);
    ASSERT_EQ_INT(0, wire_count_atp(GUEST_NODE, ATP_TRESP, 0xFF));

    guest_ddp(GUEST_NODE, DECLINE_SOCKET, 200, 3, treq, sizeof treq); // the retry
    guest_advance_to(link_now_ns() + 5e6);
    ASSERT_EQ_INT(2, g_decline_calls);
    ASSERT_EQ_INT(0, wire_count_atp(GUEST_NODE, ATP_TRESP, 0xFF));

    g_decline = false;
    guest_ddp(GUEST_NODE, DECLINE_SOCKET, 200, 3, treq, sizeof treq);
    guest_advance_to(link_now_ns() + 5e6);
    ASSERT_EQ_INT(3, g_decline_calls);
    ASSERT_EQ_INT(1, wire_count_atp(GUEST_NODE, ATP_TRESP, 0xFF));

    guest_ddp(GUEST_NODE, DECLINE_SOCKET, 200, 3, treq, sizeof treq); // a true duplicate
    guest_advance_to(link_now_ns() + 5e6);
    ASSERT_EQ_INT(3, g_decline_calls);
    ASSERT_EQ_INT(2, wire_count_atp(GUEST_NODE, ATP_TRESP, 0xFF)); // from the cache
    atp_unregister_socket_handler(appletalk_network(), DECLINE_SOCKET);
    link_delete();
}

// --- ATP requests the host sends -----------------------------------------------

#define ATP_EOM 0x10
#define ATP_STS 0x08
static char g_resp_order[16];
static int g_resp_count;
static int g_resp_completions;
static atp_request_result_t g_resp_result;
static void collect_response(const atp_response_fragment_t *f, void *ctx) {
    (void)ctx;
    if (g_resp_count < (int)sizeof g_resp_order - 1 && f->data_len > 0)
        g_resp_order[g_resp_count++] = (char)f->data[0];
}
static void count_completion(atp_request_handle_t *h, atp_request_result_t result, void *ctx) {
    (void)h, (void)ctx;
    g_resp_completions++;
    g_resp_result = result;
}

// Send a three-packet request to the guest and return its TID.
static uint16_t host_request(uint8_t bitmap) {
    g_resp_count = 0;
    g_resp_completions = 0;
    memset(g_resp_order, 0, sizeof g_resp_order);
    static const atp_request_callbacks_t cb = {.on_response = collect_response, .on_complete = count_completion};
    atp_request_params_t p = {
        .dest = {.net = 0, .node = GUEST_NODE, .socket = 200},
        .src_socket = 61,
        .bitmap = bitmap,
        .mode = ATP_TRANSACTION_ALO,
        .retry_timeout_ms = 2000,
        .retry_limit = 3
    };
    wire_clear();
    ASSERT_TRUE(atp_request_submit(link_conn(), &p, &cb, NULL) != NULL);
    guest_advance_to(link_now_ns() + 5e6);
    size_t len = 0;
    const uint8_t *treq = wire_last_ddp(GUEST_NODE, 3, &len);
    ASSERT_TRUE(treq != NULL);
    return (uint16_t)((treq[10] << 8) | treq[11]);
}

static void guest_tresp(uint16_t tid, uint8_t seq, uint8_t flags, char body) {
    uint8_t atp[9] = {(uint8_t)(ATP_TRESP | flags), seq, (uint8_t)(tid >> 8), (uint8_t)tid, 0, 0, 0, 0, (uint8_t)body};
    guest_ddp(GUEST_NODE, 61, 200, 3, atp, sizeof atp);
}

// A packet retransmitted by bitmap arrives after its successors; the layers
// above append what they are handed, so ATP hands them up in sequence order.
TEST(atp_responses_are_handed_up_in_sequence_order) {
    link_boot();
    uint16_t tid = host_request(0x07);
    guest_tresp(tid, 1, 0, 'b');
    guest_tresp(tid, 2, ATP_EOM, 'c');
    ASSERT_EQ_INT(0, g_resp_count); // held until packet 0 is in
    guest_tresp(tid, 0, 0, 'a');
    ASSERT_EQ_INT(3, g_resp_count);
    ASSERT_TRUE(strcmp(g_resp_order, "abc") == 0);
    ASSERT_EQ_INT(1, g_resp_completions);
    ASSERT_EQ_INT((int)ATP_REQUEST_RESULT_OK, (int)g_resp_result);
    link_delete();
}

// STS on the packet that fills the last gap: the request still completes
// (it returned before the completion test, and the slot was never freed).
TEST(sts_on_the_last_missing_packet_completes_the_request) {
    link_boot();
    uint16_t tid = host_request(0x03);
    guest_tresp(tid, 1, ATP_EOM, 'b');
    guest_tresp(tid, 0, ATP_STS, 'a');
    ASSERT_EQ_INT(1, g_resp_completions);
    ASSERT_EQ_INT((int)ATP_REQUEST_RESULT_OK, (int)g_resp_result);
    ASSERT_TRUE(strcmp(g_resp_order, "ab") == 0);
    link_delete();
}

// --- ASP sessions ----------------------------------------------------------------

#define ASP_CLOSE_SESS 1
#define ASP_COMMAND    2
#define ASP_GET_STAT   3

// The last ATP response to `node`, or NULL.
static const uint8_t *last_tresp(uint8_t node, size_t *len) {
    for (int i = wire_count() - 1; i >= 0; i--) {
        size_t l = 0;
        const uint8_t *f = wire_frame(i, &l);
        if (l >= 16 && f[0] == node && f[2] == LLAP_TYPE_DDP_SHORT && f[7] == 3 && (f[8] & 0xC0) == ATP_TRESP) {
            if (len)
                *len = l;
            return f;
        }
    }
    return NULL;
}

static uint32_t tresp_result(const uint8_t *f) {
    return ((uint32_t)f[12] << 24) | ((uint32_t)f[13] << 16) | ((uint32_t)f[14] << 8) | f[15];
}

// An ASP request with user bytes [func, sid, 0, seq] and `data`.
static void asp_request(uint8_t node, uint8_t func, uint8_t sid, uint16_t tid, const uint8_t *data, size_t dlen) {
    uint8_t atp[8 + 64] = {ATP_TREQ | ATP_XO, 0x01, (uint8_t)(tid >> 8), (uint8_t)tid, func, sid, 0, 1};
    if (dlen)
        memcpy(atp + 8, data, dlen);
    guest_ddp(node, AFP_SOCKET, 200, 3, atp, 8 + dlen);
    guest_advance_to(link_now_ns() + 5e6);
}

static int live_sessions(void) {
    int n = 0;
    for (int i = 0; i < atalk_asp_session_max(); i++)
        n += atalk_asp_session_in_use(link_conn(), i);
    return n;
}

// CloseSess names its session in user byte 1 and carries no data (Inside
// AppleTalk Fig. 11-10).  The server read the session from the ATP data, so a
// real client's CloseSess closed nothing.
TEST(close_sess_closes_the_session) {
    link_boot();
    g_asp_closes = 0;
    uint8_t sid = asp_open_session(GUEST_NODE, 100, 0x1001);
    ASSERT_TRUE(sid != 0);
    ASSERT_EQ_INT(1, live_sessions());
    wire_clear();
    asp_request(GUEST_NODE, ASP_CLOSE_SESS, sid, 0x1002, NULL, 0);
    ASSERT_EQ_INT(0, live_sessions());
    ASSERT_EQ_INT(1, g_asp_closes);
    size_t len = 0;
    const uint8_t *r = last_tresp(GUEST_NODE, &len);
    ASSERT_TRUE(r != NULL);
    ASSERT_EQ_INT(16, (int)len); // no data...
    ASSERT_EQ_INT(0, (int)tresp_result(r)); // ...and zero user bytes
    link_delete();
}

// OpenSess refusals carry the spec's codes: ServerBusy when full, BadVersNum
// for anything but version 1.0.
TEST(open_sess_refusals_use_asp_error_codes) {
    link_boot();
    for (int i = 0; i < atalk_asp_session_max(); i++)
        ASSERT_TRUE(asp_open_session((uint8_t)(10 + i), 100, (uint16_t)(0x2000 + i)) != 0);
    wire_clear();
    uint8_t atp[8] = {ATP_TREQ | ATP_XO, 0x01, 0x21, 0x00, 4 /* OpenSess */, 100, 0x01, 0x00};
    guest_ddp(30, AFP_SOCKET, 200, 3, atp, sizeof atp);
    guest_advance_to(link_now_ns() + 5e6);
    const uint8_t *r = last_tresp(30, NULL);
    ASSERT_TRUE(r != NULL);
    ASSERT_EQ_INT(0xFBD1, (r[14] << 8) | r[15]); // aspServerBusy
    ASSERT_EQ_INT(0, r[13]); // no session id

    wire_clear();
    uint8_t v2[8] = {ATP_TREQ | ATP_XO, 0x01, 0x21, 0x01, 4, 100, 0x02, 0x00}; // version 2.0
    guest_ddp(31, AFP_SOCKET, 200, 3, v2, sizeof v2);
    guest_advance_to(link_now_ns() + 5e6);
    r = last_tresp(31, NULL);
    ASSERT_TRUE(r != NULL);
    ASSERT_EQ_INT(0xFBD6, (r[14] << 8) | r[15]); // aspBadVersNum
    link_delete();
}

// Session ids are one byte on the wire and unique among live sessions; the
// old ones were a counter's low byte, so two live sessions 256 opens apart
// shared an id and commands for one landed on the other.
TEST(session_ids_stay_unique_across_many_opens) {
    link_boot();
    uint8_t held = asp_open_session(GUEST_NODE, 100, 0x1001);
    ASSERT_TRUE(held != 0);
    for (int i = 0; i < 300; i++) {
        uint8_t sid = asp_open_session(GUEST_NODE + 1, 101, (uint16_t)(0x3000 + i));
        ASSERT_TRUE(sid != 0 && sid != held);
        asp_request(GUEST_NODE + 1, ASP_CLOSE_SESS, sid, (uint16_t)(0x6000 + i), NULL, 0);
    }
    ASSERT_EQ_INT(1, live_sessions());
    link_delete();
}

// A session answers only the node that opened it, and a command for a session
// that is not open is answered SessClosed and never reaches the client.
TEST(commands_reach_only_their_own_session) {
    link_boot();
    uint8_t sid = asp_open_session(GUEST_NODE, 100, 0x1001);
    ASSERT_TRUE(sid != 0);
    g_afp_calls = 0;
    uint8_t cmd[] = {0x08}; // any opcode
    wire_clear();
    asp_request(GUEST_NODE + 4, ASP_COMMAND, sid, 0x1002, cmd, sizeof cmd); // another node, same id
    ASSERT_EQ_INT(0, g_afp_calls);
    const uint8_t *r = last_tresp(GUEST_NODE + 4, NULL);
    ASSERT_TRUE(r != NULL);
    ASSERT_EQ_INT((int)0xFFFFEC62u, (int)tresp_result(r)); // SessClosed
    wire_clear();
    asp_request(GUEST_NODE, ASP_COMMAND, (uint8_t)(sid + 1), 0x1003, cmd, sizeof cmd); // no such session
    ASSERT_EQ_INT(0, g_afp_calls);
    wire_clear();
    asp_request(GUEST_NODE, ASP_COMMAND, sid, 0x1004, cmd, sizeof cmd); // the real one
    ASSERT_EQ_INT(1, g_afp_calls);
    ASSERT_EQ_INT(0x08, g_afp_last_opcode);
    link_delete();
}

// GetStatus returns the status block and runs nothing, whatever it carries:
// with data it is not a second command channel.
TEST(get_status_runs_no_command) {
    link_boot();
    g_afp_calls = 0;
    uint8_t data[] = {0, 0, 0, 0, 0, 0, 0x08, 0, 0};
    asp_request(GUEST_NODE, ASP_GET_STAT, 0, 0x1001, data, sizeof data);
    ASSERT_EQ_INT(0, g_afp_calls);
    ASSERT_TRUE(last_tresp(GUEST_NODE, NULL) != NULL);
    link_delete();
}

#define ASP_TICKLE 5

// The server tickles each open session every 30 s: a workstation that hears
// nothing from its server for two minutes closes the session.  A session
// the guest stops tickling is still closed after two minutes.
TEST(the_server_tickles_each_session) {
    link_boot();
    g_asp_closes = 0;
    uint8_t sid = asp_open_session(GUEST_NODE, 100, 0x1001);
    ASSERT_TRUE(sid != 0);
    wire_clear();
    guest_advance_to(link_now_ns() + 100e9);
    int tickles = wire_count_atp(GUEST_NODE, ATP_TREQ, ASP_TICKLE);
    ASSERT_TRUE(tickles >= 2 && tickles <= 4);
    ASSERT_EQ_INT(1, live_sessions());
    guest_advance_to(link_now_ns() + 40e9);
    ASSERT_EQ_INT(0, live_sessions());
    ASSERT_EQ_INT(1, g_asp_closes);
    link_delete();
}

// A session whose command waits for its data (a remote volume's folder or
// file on its way) is not idle, however long the wait.  System 6's AppleShare
// retries the command a while and then waits in silence, with a tickle now
// and then at most, so the server tickles it meanwhile (the session would
// otherwise expire under the waiting command after two minutes), and answers
// when the data is in.
TEST(a_session_waiting_on_a_deferred_command_stays_open) {
    link_boot();
    g_asp_closes = 0;
    uint8_t sid = asp_open_session(GUEST_NODE, 100, 0x1001);
    ASSERT_TRUE(sid != 0);
    g_afp_calls = 0;
    g_afp_defer = true;
    uint8_t cmd[] = {0x08};
    asp_request(GUEST_NODE, ASP_COMMAND, sid, 0x1002, cmd, sizeof cmd);
    ASSERT_EQ_INT(1, g_afp_calls);
    wire_clear();
    guest_advance_to(link_now_ns() + 300e9); // five minutes
    ASSERT_EQ_INT(1, live_sessions());
    ASSERT_TRUE(wire_count_atp(GUEST_NODE, ATP_TREQ, ASP_TICKLE) >= 8);
    ASSERT_TRUE(last_tresp(GUEST_NODE, NULL) == NULL);
    g_afp_defer = false;
    asp_retry_deferred();
    guest_advance_to(link_now_ns() + 5e6);
    ASSERT_EQ_INT(2, g_afp_calls);
    const uint8_t *r = last_tresp(GUEST_NODE, NULL);
    ASSERT_TRUE(r != NULL);
    ASSERT_EQ_INT(0, (int)tresp_result(r));
    ASSERT_EQ_INT(0, g_asp_closes);
    link_delete();
}

// Each session has its own pending write: with one for the whole server, a
// second session's Write while the first waited got no reply.
TEST(two_sessions_write_at_once) {
    link_boot();
    uint8_t s1 = asp_open_session(GUEST_NODE, 100, 0x1001);
    uint8_t s2 = asp_open_session(GUEST_NODE + 1, 101, 0x1002);
    ASSERT_TRUE(s1 != 0 && s2 != 0);
    wire_clear();
    asp_write(GUEST_NODE, s1, 0x2001, 1);
    asp_write(GUEST_NODE + 1, s2, 0x2002, 1);
    ASSERT_EQ_INT(1, wire_count_atp(GUEST_NODE, ATP_TREQ, ASP_WRITE_CONTINUE));
    ASSERT_EQ_INT(1, wire_count_atp(GUEST_NODE + 1, ATP_TREQ, ASP_WRITE_CONTINUE));
    // A second Write in the same session while its first waits is answered
    // with an error, not dropped.
    wire_clear();
    asp_write(GUEST_NODE, s1, 0x2003, 2);
    const uint8_t *r = last_tresp(GUEST_NODE, NULL);
    ASSERT_TRUE(r != NULL);
    ASSERT_EQ_INT((int)0xFFFFEC6Au, (int)tresp_result(r)); // MiscErr
    link_delete();
}

// A WriteContinueReply with no data is a zero-length write (FPWrite with
// ReqCount 0): it reaches the command and is answered with its result, not
// with MiscErr.
TEST(a_zero_length_write_reaches_the_command) {
    link_boot();
    uint8_t s1 = asp_open_session(GUEST_NODE, 100, 0x1001);
    ASSERT_TRUE(s1 != 0);
    wire_clear();
    asp_write(GUEST_NODE, s1, 0x2001, 1);
    size_t len = 0;
    const uint8_t *wc = wire_last_ddp(GUEST_NODE, 3, &len);
    ASSERT_TRUE(wc != NULL);
    uint16_t wc_tid = (uint16_t)((wc[10] << 8) | wc[11]);
    int calls = g_afp_calls;
    wire_clear();
    uint8_t reply[8] = {ATP_TRESP | 0x10 /* EOM */, 0, (uint8_t)(wc_tid >> 8), (uint8_t)wc_tid, 0, 0, 0, 0};
    guest_ddp(GUEST_NODE, AFP_SOCKET, 100, 3, reply, sizeof reply);
    guest_advance_to(link_now_ns() + 5e6);
    ASSERT_EQ_INT(calls + 1, g_afp_calls);
    const uint8_t *r = last_tresp(GUEST_NODE, NULL);
    ASSERT_TRUE(r != NULL);
    ASSERT_EQ_INT(0, (int)tresp_result(r));
    link_delete();
}

// A restore is a server restart.  The guest held a session when the checkpoint
// was taken; the restored connection has none, so a command on it is answered
// SessClosed -- the AppleShare client then sees the connection closed and
// drops the volume -- never dropped, which would leave it waiting out a
// timeout.  A new session gets neither the old session's wire id nor its
// reference, so the stale one stays refused.
TEST(a_restored_connection_is_a_restarted_server) {
    link_boot();
    uint8_t sid = asp_open_session(GUEST_NODE, 100, 0x1001);
    ASSERT_TRUE(sid != 0);
    atalk_session_info_t info;
    ASSERT_TRUE(atalk_asp_session_info(link_conn(), 0, &info));
    unsigned ref = info.session_ref;
    link_checkpoint();
    link_load(false);
    ASSERT_EQ_INT(0, live_sessions());

    g_afp_calls = 0;
    uint8_t cmd[] = {0x08};
    wire_clear();
    asp_request(GUEST_NODE, ASP_COMMAND, sid, 0x1002, cmd, sizeof cmd);
    ASSERT_EQ_INT(0, g_afp_calls);
    const uint8_t *r = last_tresp(GUEST_NODE, NULL);
    ASSERT_TRUE(r != NULL);
    ASSERT_EQ_INT((int)0xFFFFEC62u, (int)tresp_result(r)); // SessClosed

    uint8_t sid2 = asp_open_session(GUEST_NODE, 100, 0x1003);
    ASSERT_TRUE(sid2 != 0 && sid2 != sid);
    ASSERT_TRUE(atalk_asp_session_info(link_conn(), 0, &info));
    ASSERT_TRUE(info.session_ref != ref);
    link_delete();
}

// A rename that cannot be published changes nothing: the entry keeps its old
// name, still found by a lookup (services stored the new name first, or
// withdrew first).
static int count_named(const char *object) {
    int n = 0;
    atalk_nbp_info_t info;
    for (int i = 0; i < atalk_nbp_entry_max(); i++)
        if (atalk_nbp_entry_info(i, &info) && strcmp(info.object, object) == 0)
            n++;
    return n;
}

TEST(a_publish_that_fails_changes_nothing) {
    link_boot();
    atalk_nbp_service_desc_t alpha = {.object = "Alpha", .type = "LinkTest", .socket = 200};
    atalk_nbp_service_desc_t beta = {.object = "Beta", .type = "LinkTest", .socket = 201};
    atalk_nbp_entry_t *a = NULL, *b = NULL;
    ASSERT_EQ_INT(0, atalk_nbp_publish(&a, &alpha));
    ASSERT_EQ_INT(0, atalk_nbp_publish(&b, &beta));
    atalk_nbp_entry_t *before = a;
    alpha.object = "Beta"; // taken
    ASSERT_EQ_INT(-EINVAL, atalk_nbp_publish(&a, &alpha));
    ASSERT_TRUE(a == before);
    ASSERT_EQ_INT(1, count_named("Alpha"));
    ASSERT_EQ_INT(1, count_named("Beta"));
    alpha.object = "Gamma"; // free: renamed in place
    ASSERT_EQ_INT(0, atalk_nbp_publish(&a, &alpha));
    ASSERT_TRUE(a == before);
    ASSERT_EQ_INT(0, count_named("Alpha"));
    ASSERT_EQ_INT(1, count_named("Gamma"));
    atalk_nbp_withdraw(&a);
    ASSERT_TRUE(a == NULL);
    ASSERT_EQ_INT(0, count_named("Gamma"));
    atalk_nbp_withdraw(&b);
    link_delete();
}

// --- EtherTalk: the machine's Ethernet port ----------------------------------
//
// The port as the AV Quadras' MACE attaches it (appletalk.h, "EtherTalk"):
// 802.3 frames with the 802.2 LLC/SNAP header, extended DDP and AARP.

#define ETH_MAX 1600
static uint8_t g_eth[16][ETH_MAX];
static size_t g_eth_len[16];
static int g_neth;

// The port's send hook: what the network puts on the Ethernet cable.
static void eth_capture(void *ctx, const uint8_t *frame, int len) {
    (void)ctx;
    ASSERT_TRUE(g_neth < 16 && len <= ETH_MAX);
    memcpy(g_eth[g_neth], frame, len);
    g_eth_len[g_neth++] = len;
}
// The Ethernet port's receive side (ether_common.h)
static const ether_link_t k_eth_link = {.tx = eth_capture, .ctx = NULL};

static const uint8_t k_guest_mac[6] = {0x02, 0x00, 0x00, 0x09, 0x07, 0x02};
static const uint8_t k_host_mac[6] = ATALK_HOST_MAC_INIT;
static const uint8_t k_at_bcast[6] = {0x09, 0x00, 0x07, 0xFF, 0xFF, 0xFF};
static const uint8_t k_snap_ddp[8] = {0xAA, 0xAA, 0x03, 0x08, 0x00, 0x07, 0x80, 0x9B};
static const uint8_t k_snap_aarp[8] = {0xAA, 0xAA, 0x03, 0x00, 0x00, 0x00, 0x80, 0xF3};
#define GUEST_NET 0xFF12u

// Boot with an Ethernet port attached and nothing captured yet.
static void ether_boot(void) {
    link_boot();
    atalk_conn_attach_ether(link_conn(), &k_eth_link);
    g_neth = 0;
}

// An 802.3 frame from the guest to `dst`: SNAP `snap`, then `body`.
static void guest_ether(const uint8_t *dst, const uint8_t *snap, const uint8_t *body, size_t blen) {
    uint8_t f[ETH_MAX];
    memcpy(f, dst, 6);
    memcpy(f + 6, k_guest_mac, 6);
    size_t field = 8 + blen;
    f[12] = (uint8_t)(field >> 8);
    f[13] = (uint8_t)field;
    memcpy(f + 14, snap, 8);
    memcpy(f + 22, body, blen);
    size_t len = 22 + blen;
    while (len < 60)
        f[len++] = 0; // the minimum frame: padding the 802.3 length excludes
    atalk_conn_ether_input(link_conn(), f, len);
}

// An AARP packet from the guest at GUEST_NET.`node`, asking about
// `dst_net`.`dst_node`.
static void guest_aarp(uint8_t function, uint8_t node, uint16_t dst_net, uint8_t dst_node) {
    uint8_t p[28] = {0x00, 0x01, 0x80, 0x9B, 6, 4, 0x00, function};
    memcpy(p + 8, k_guest_mac, 6);
    p[15] = (uint8_t)(GUEST_NET >> 8);
    p[16] = (uint8_t)GUEST_NET;
    p[17] = node;
    p[25] = (uint8_t)(dst_net >> 8);
    p[26] = (uint8_t)dst_net;
    p[27] = dst_node;
    guest_ether(k_at_bcast, k_snap_aarp, p, sizeof p);
}

// An extended-DDP datagram from the guest at GUEST_NET.GUEST_NODE.
static void guest_ext_ddp(const uint8_t *dst_mac, uint16_t dst_net, uint8_t dst_node, uint8_t dst_sock,
                          uint8_t src_sock, uint8_t type, const uint8_t *payload, size_t plen) {
    uint8_t d[600];
    size_t len = 13 + plen;
    d[0] = (uint8_t)(len >> 8);
    d[1] = (uint8_t)len;
    d[2] = d[3] = 0;
    d[4] = (uint8_t)(dst_net >> 8);
    d[5] = (uint8_t)dst_net;
    d[6] = (uint8_t)(GUEST_NET >> 8);
    d[7] = (uint8_t)GUEST_NET;
    d[8] = dst_node;
    d[9] = GUEST_NODE;
    d[10] = dst_sock;
    d[11] = src_sock;
    d[12] = type;
    memcpy(d + 13, payload, plen);
    guest_ether(dst_mac, k_snap_ddp, d, len);
}

// A probe for a tentative address is none of the host's business -- unless
// it is the host's own node, which AARP defends with a response, so the
// guest picks another (Inside AppleTalk ch. 2).  A request for the host's
// address is answered the same way.
TEST(aarp_defends_and_resolves_the_host_address) {
    ether_boot();
    guest_aarp(3, GUEST_NODE, GUEST_NET, GUEST_NODE); // probing its own tentative address
    ASSERT_EQ_INT(0, g_neth);
    guest_aarp(3, HOST_NODE, GUEST_NET, HOST_NODE); // probing ours
    ASSERT_EQ_INT(1, g_neth);
    const uint8_t *r = g_eth[0];
    ASSERT_EQ_INT(0, memcmp(r, k_guest_mac, 6)); // straight back to the prober
    ASSERT_EQ_INT(0, memcmp(r + 6, k_host_mac, 6));
    ASSERT_EQ_INT(8 + 28, (r[12] << 8) | r[13]); // the 802.3 length
    ASSERT_EQ_INT(0, memcmp(r + 14, k_snap_aarp, 8));
    ASSERT_EQ_INT(2, r[22 + 7]); // AARP response
    ASSERT_EQ_INT(0, memcmp(r + 22 + 8, k_host_mac, 6));
    ASSERT_EQ_INT(HOST_NODE, r[22 + 17]);

    // A request for the host, once the guest has its address.
    guest_aarp(1, GUEST_NODE, GUEST_NET, HOST_NODE);
    ASSERT_EQ_INT(2, g_neth);
    r = g_eth[1];
    ASSERT_EQ_INT(2, r[22 + 7]);
    ASSERT_EQ_INT((int)GUEST_NET, (r[22 + 15] << 8) | r[22 + 16]); // the host is on the guest's network
    ASSERT_EQ_INT(HOST_NODE, r[22 + 17]);
    ASSERT_EQ_INT(GUEST_NODE, r[22 + 27]); // back to the asker
    // A request for some other node goes unanswered.
    guest_aarp(1, GUEST_NODE, GUEST_NET, 77);
    ASSERT_EQ_INT(2, g_neth);
    ASSERT_EQ_INT(4, (int)atalk_get_stats()->elap_rx);
    ASSERT_EQ_INT(2, (int)atalk_get_stats()->elap_tx);
    link_delete();
}

// The Chooser's lookup on an extended network: broadcast to the AppleTalk
// multicast address with an extended header (destination network 0), and
// answered straight to the guest's station with the host's real network in
// both the DDP header and the tuple -- not the 0 a LocalTalk tuple carries.
// Nothing goes out on the LocalTalk wire.
TEST(an_nbp_lookup_over_ethertalk_is_answered_with_extended_ddp) {
    ether_boot();
    atalk_nbp_service_desc_t desc = {.object = "Ether Host", .type = "EtherTest", .socket = 200};
    atalk_nbp_entry_t *entry = NULL;
    ASSERT_EQ_INT(0, atalk_nbp_publish(&entry, &desc));
    uint8_t lkup[64];
    size_t n = 0;
    lkup[n++] = 0x21; // LkUp, one tuple
    lkup[n++] = 0x42;
    lkup[n++] = (uint8_t)(GUEST_NET >> 8);
    lkup[n++] = (uint8_t)GUEST_NET;
    lkup[n++] = GUEST_NODE;
    lkup[n++] = 253;
    lkup[n++] = 0;
    const char *parts[3] = {"=", "EtherTest", "*"};
    for (int i = 0; i < 3; i++) {
        size_t l = strlen(parts[i]);
        lkup[n++] = (uint8_t)l;
        memcpy(lkup + n, parts[i], l);
        n += l;
    }
    guest_ext_ddp(k_at_bcast, 0, 0xFF, 2, 253, 2, lkup, n);
    ASSERT_EQ_INT(1, g_neth);
    ASSERT_EQ_INT(0, wire_count());
    const uint8_t *r = g_eth[0];
    ASSERT_EQ_INT(0, memcmp(r, k_guest_mac, 6));
    ASSERT_EQ_INT(0, memcmp(r + 14, k_snap_ddp, 8));
    const uint8_t *d = r + 22;
    int dlen = ((d[0] & 3) << 8) | d[1];
    ASSERT_EQ_INT(dlen + 8, (r[12] << 8) | r[13]);
    ASSERT_EQ_INT((int)GUEST_NET, (d[4] << 8) | d[5]); // destination network
    ASSERT_EQ_INT((int)GUEST_NET, (d[6] << 8) | d[7]); // source: the host on the same network
    ASSERT_EQ_INT(GUEST_NODE, d[8]);
    ASSERT_EQ_INT(HOST_NODE, d[9]);
    ASSERT_EQ_INT(253, d[10]);
    ASSERT_EQ_INT(2, d[11]);
    ASSERT_EQ_INT(2, d[12]); // NBP
    ASSERT_EQ_INT(0x31, d[13]); // LkUp-Reply, one tuple
    ASSERT_EQ_INT((int)GUEST_NET, (d[15] << 8) | d[16]); // the tuple's network
    ASSERT_EQ_INT(HOST_NODE, d[17]);
    ASSERT_EQ_INT(200, d[18]);
    atalk_nbp_withdraw(&entry);
    link_delete();
}

// An echo request to the host over Ethernet comes back over Ethernet; the
// stack's traffic follows the port the guest last spoke on.
TEST(the_echoer_answers_over_ethertalk) {
    ether_boot();
    uint8_t ping[] = {1, 'e', 't', 'h'};
    guest_ext_ddp(k_host_mac, GUEST_NET, HOST_NODE, 4, 200, 4, ping, sizeof ping);
    ASSERT_EQ_INT(1, g_neth);
    const uint8_t *d = g_eth[0] + 22;
    ASSERT_EQ_INT(4, d[12]); // AEP
    ASSERT_EQ_INT(2, d[13]); // Echo Reply
    ASSERT_EQ_INT(0, memcmp(d + 14, ping + 1, 3));
    ASSERT_EQ_INT(0, wire_count());
    link_delete();
}

// An ASP write over EtherTalk: the server's WriteContinue goes to the guest's
// real network number, the guest's answer from there matches the request, and
// the write is carried out.
TEST(a_write_over_ethertalk_takes_its_data) {
    ether_boot();
    uint8_t open[8] = {ATP_TREQ | ATP_XO, 0x01, 0x10, 0x01, 4 /* OpenSess */, 100, 0x01, 0x00};
    guest_ext_ddp(k_host_mac, GUEST_NET, HOST_NODE, AFP_SOCKET, 200, 3, open, sizeof open);
    ASSERT_EQ_INT(1, g_neth);
    uint8_t sid = g_eth[0][22 + 13 + 5];
    uint8_t wr[] = {ATP_TREQ | ATP_XO, 0x01, 0x20, 0x01, 6 /* Write */, sid, 0, 1, 0x21 /* FPWrite */, 0};
    guest_ext_ddp(k_host_mac, GUEST_NET, HOST_NODE, AFP_SOCKET, 200, 3, wr, sizeof wr);
    ASSERT_EQ_INT(2, g_neth);
    const uint8_t *wc = g_eth[1] + 22 + 13;
    ASSERT_EQ_INT(ASP_WRITE_CONTINUE, wc[4]);
    ASSERT_EQ_INT((int)GUEST_NET, (g_eth[1][22 + 4] << 8) | g_eth[1][22 + 5]);
    int calls = g_afp_calls;
    uint8_t data[] = {ATP_TRESP | 0x10 /* EOM */, 0, wc[2], wc[3], 0, 0, 0, 0, 'd'};
    guest_ext_ddp(k_host_mac, GUEST_NET, HOST_NODE, AFP_SOCKET, 100, 3, data, sizeof data);
    ASSERT_EQ_INT(calls + 1, g_afp_calls);
    link_delete();
}

// What is not EtherTalk Phase 2 for the host is ignored: a frame for another
// station (the guest's own loopback self-test frame), an Ethernet II frame,
// a datagram for another node; and nothing goes out with no port attached or
// the stack detached.
TEST(ethertalk_ignores_what_is_not_its_own) {
    ether_boot();
    uint8_t ping[] = {1, 'x'};
    guest_ext_ddp(k_guest_mac, GUEST_NET, HOST_NODE, 4, 200, 4, ping, sizeof ping); // to itself
    guest_ext_ddp(k_host_mac, GUEST_NET, 77, 4, 200, 4, ping, sizeof ping); // to node 77
    uint8_t e2[64] = {0};
    memcpy(e2, k_host_mac, 6);
    memcpy(e2 + 6, k_guest_mac, 6);
    e2[12] = 0x80; // an EtherType, not an 802.3 length
    e2[13] = 0x9B;
    atalk_conn_ether_input(link_conn(), e2, sizeof e2);
    ASSERT_EQ_INT(0, g_neth);
    atalk_conn_attach_ether(link_conn(), NULL);
    guest_ext_ddp(k_host_mac, GUEST_NET, HOST_NODE, 4, 200, 4, ping, sizeof ping);
    ASSERT_EQ_INT(0, g_neth);
    ASSERT_TRUE(atalk_get_stats()->tx_dropped >= 1);
    atalk_conn_attach_ether(link_conn(), &k_eth_link);
    set_enabled(false);
    guest_ext_ddp(k_host_mac, GUEST_NET, HOST_NODE, 4, 200, 4, ping, sizeof ping);
    ASSERT_EQ_INT(0, g_neth);
    set_enabled(true);
    link_delete();
}

int main(void) {
    RUN(a_publish_that_fails_changes_nothing);
    RUN(boot_installs_the_frame_sink_and_delete_removes_it);
    RUN(enq_for_our_node_is_acked_and_others_are_not);
    RUN(nbp_lookup_is_answered_after_the_rts_cts_handshake);
    RUN(every_transport_timer_is_registered_at_init);
    RUN(a_rebuilt_stack_serves_a_write_the_old_one_left_pending);
    RUN(detaching_the_stack_stops_its_transmitter);
    RUN(the_checkpoint_block_is_restored);
    RUN(a_block_from_a_failed_checkpoint_is_not_applied);
    RUN(the_network_outlives_every_machine);
    RUN(machines_plug_into_the_printer_and_out_again);
    RUN(a_failed_load_leaves_the_running_machine_plugged_in);
    RUN(destroying_the_replaced_machine_leaves_the_new_one_plugged_in);
    RUN(a_malformed_ddp_frame_is_dropped_and_counted);
    RUN(every_discard_is_counted_by_reason);
    RUN(a_lookup_matching_eight_names_answers_with_eight_tuples);
    RUN(long_names_are_answered_in_batches_that_fit);
    RUN(an_extended_header_on_localtalk_is_taken);
    RUN(a_lookup_reply_with_eight_tuples_delivers_all_eight);
    RUN(a_published_name_goes_out_in_macroman_and_folds_by_table_d2);
    RUN(a_lookup_goes_out_in_macroman_and_its_replies_come_back_in_utf8);
    RUN(a_name_macroman_cannot_hold_is_refused);
    RUN(the_echoer_answers_requests_on_socket_4_with_a_reply);
    RUN(a_declined_xo_request_is_seen_again_on_its_retry);
    RUN(atp_responses_are_handed_up_in_sequence_order);
    RUN(sts_on_the_last_missing_packet_completes_the_request);
    RUN(close_sess_closes_the_session);
    RUN(open_sess_refusals_use_asp_error_codes);
    RUN(session_ids_stay_unique_across_many_opens);
    RUN(commands_reach_only_their_own_session);
    RUN(get_status_runs_no_command);
    RUN(the_server_tickles_each_session);
    RUN(a_session_waiting_on_a_deferred_command_stays_open);
    RUN(two_sessions_write_at_once);
    RUN(a_zero_length_write_reaches_the_command);
    RUN(a_restored_connection_is_a_restarted_server);
    RUN(aarp_defends_and_resolves_the_host_address);
    RUN(an_nbp_lookup_over_ethertalk_is_answered_with_extended_ddp);
    RUN(the_echoer_answers_over_ethertalk);
    RUN(a_write_over_ethertalk_takes_its_data);
    RUN(ethertalk_ignores_what_is_not_its_own);
    printf("[PASS] All atalk_link tests passed\n");
    return 0;
}
