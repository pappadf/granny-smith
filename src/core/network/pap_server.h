// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// pap_server.h
// The server side of the Printer Access Protocol that both of the host's
// printers speak -- the LaserWriter (appletalk_printer.c) and the
// ImageWriter's LocalTalk Option card (appletalk_imagewriter.c): the shared
// timing, the status-reply prefix, the OpenConn acceptance rule, the
// SendData and CloseConn requests and the session predicate, once -- and
// the session itself (pap_session_t): the connection, its client, the
// SendData pacing with the gap and connection timers, the Tickle, the
// workstation's held reads.  A printer supplies what differs through its
// callback table (pap_session_ops_t): what it does with the data, when a
// read may go out, and what a timeout or a finished read means to its job.
//
// Sources: Inside AppleTalk, 2nd ed., ch. 10 (PAP); Technical Note NW20.

#ifndef GS_PAP_SERVER_H
#define GS_PAP_SERVER_H

#include "appletalk_internal.h"

#include <stdbool.h>
#include <stdint.h>

// The connection timer: a workstation silent this long is gone.
#define PAP_SESSION_TIMEOUT_NS (120ull * 1000000000ull)
// Guest time between a SendData transaction's end and the next one.
#define PAP_SENDDATA_GAP_NS 10000000ull
// A SendData's ATP retry interval.
#define PAP_SENDDATA_RETRY_MS 8000u
// A SendData is retried without end (Inside AppleTalk 10-9): the workstation
// may hold it for as long as its driver waits (an alert, a page being
// imaged), and the connection timer, not the retry count, says when the
// workstation is gone.
#define PAP_SENDDATA_RETRY_FOREVER -1
// Our Tickle's interval: half the connection timeout (Inside AppleTalk 10-9).
// The retries of a SendData the workstation holds do not keep the connection
// alive (measured: System 6.0.8 drops it two minutes after the printer's
// last new packet).
#define PAP_TICKLE_MS 60000u

// The first four bytes of an OpenConnReply / Status: the server's socket,
// its flow quantum and the result word, big-endian.  The status data follows.
void pap_status_prefix(uint8_t out[4], uint8_t socket, uint8_t quantum, uint16_t result);

// Whether an OpenConn is to be answered at all.  Its result is OK or
// PrinterBusy -- the spec has no other refusal -- and a workstation answers
// busy by retrying, without end.  So a printer that is not advertised stays
// silent, as one switched off would, and a malformed request (less than its
// 4 bytes: socket, flow quantum, wait time) is dropped: either way the
// workstation's open times out with an error.
bool pap_open_answerable(bool advertised, const atp_packet_t *open);

// The workstation's flow quantum from an OpenConn: 1..8 by spec (one ATP
// response is at most eight packets); 0 or more is taken as the maximum.
uint8_t pap_open_quantum(const atp_packet_t *open);

// The next SendData sequence number from *next, which wraps past 0 (0 means
// "unsequenced" in PAP).
uint16_t pap_take_seq(uint16_t *next);

// True when a request belongs to the connection `conn_id` opened from
// `client`: its connection id, from the node and network that opened it.  The
// id is one byte the workstation chose, so on its own it is anyone's.
bool pap_request_is_session(bool active, uint8_t conn_id, const atalk_socket_addr_t *client, const ddp_header_t *ddp,
                            const atp_packet_t *atp);

// Pull the next `quantum` packets from the workstation: a SendData request
// (XO, SendData's release hint) for sequence `seq`, retried every
// PAP_SENDDATA_RETRY_MS up to `retry_limit` times (-1: without end).
struct atalk_conn;
atp_request_handle_t *pap_submit_senddata(struct atalk_conn *conn, const atalk_socket_addr_t *client,
                                          uint8_t src_socket, uint8_t conn_id, uint8_t quantum, uint16_t seq,
                                          int retry_limit, const atp_request_callbacks_t *cb, void *ctx);

// Start the printer's Tickle to the workstation, as soon as connection
// `conn_id` is open: an at-least-once request with PAP function Tickle,
// retried every PAP_TICKLE_MS without end, so each retry reaches the
// workstation as a sign of life (Inside AppleTalk 10-9).  Cancel it when
// the connection ends.
atp_request_handle_t *pap_submit_tickle(struct atalk_conn *conn, const atalk_socket_addr_t *client, uint8_t src_socket,
                                        uint8_t conn_id);

// Ask the workstation to close connection `conn_id`.  Exactly-once, as every
// PAP request but Tickle is: the workstation's PAP keeps the CloseConnReply
// for a retransmission, which an ALO request would make it act on twice.  The
// release hint is SendData's; retried every 2 s, five times.  `cb` may be NULL.
atp_request_handle_t *pap_submit_close_conn(struct atalk_conn *conn, const atalk_socket_addr_t *client,
                                            uint8_t src_socket, uint8_t conn_id, const atp_request_callbacks_t *cb,
                                            void *ctx);

// === The session ================================================================

typedef struct pap_session pap_session_t;

// Why a session cannot go on
typedef enum {
    PAP_SESSION_TIMEOUT, // the connection timer ran out: the workstation is gone
    PAP_SESSION_SUBMIT_FAILED, // a SendData could not be submitted
} pap_session_failure_t;

// What a printer does with its session.  Each gets the session; the printer
// finds its own state around it (the session is embedded in its link).
typedef struct {
    // One Data packet of a SendData response, not a duplicate
    void (*data)(pap_session_t *s, const atp_response_fragment_t *f);
    // A SendData transaction ended: `seq` is its sequence number.  The
    // printer schedules the next read (pap_session_schedule_read), or not.
    void (*read_done)(pap_session_t *s, atp_request_result_t result, uint16_t seq);
    // The session cannot go on (pap_session_failure_t); the printer ends it
    void (*fail)(pap_session_t *s, pap_session_failure_t why);
    // A SendData went out (optional, NULL: nothing to note)
    void (*read_sent)(pap_session_t *s, uint16_t seq);
    // May a SendData go out now?  NULL: whenever the session is idle.  A
    // printer that says no re-schedules the read itself.
    bool (*may_read)(pap_session_t *s);
} pap_session_ops_t;

// A read of the workstation's held: its SendData, answered when there is
// output for it (or EOF at the job's end)
typedef struct {
    ddp_header_t ddp;
    atp_packet_t atp;
} pap_held_read_t;

// One connection with one workstation (one at a time per printer and
// machine).  Embedded in the printer's part of the machine's connection.
struct pap_session {
    const pap_session_ops_t *ops;
    struct atalk_conn *conn; // the machine's connection it is on
    uint8_t socket; // the printer's PAP socket
    bool active;
    uint8_t conn_id;
    atalk_socket_addr_t client; // the workstation's PAP socket
    uint8_t quantum; // packets the printer asks for per SendData
    uint8_t client_quantum; // the workstation's, from its OpenConn
    uint16_t next_seq;
    uint16_t inflight_seq; // the SendData outstanding (0: none)
    bool awaiting; // a SendData is outstanding
    atp_request_handle_t *send;
    atp_request_handle_t *tickle; // ours to the workstation, while connected
    uint64_t last_activity_ns;
    atalk_timer_t gap_timer; // the deferred SendData
    atalk_timer_t idle_timer; // the connection timer
    // The held reads, a ring: a flow quantum bounds them at eight
    pap_held_read_t held[PAP_MAX_FLOW_QUANTUM];
    uint8_t held_head;
    uint8_t held_count;
};

// A session on `conn`, served from `socket`, idle.
void pap_session_init(pap_session_t *s, struct atalk_conn *conn, uint8_t socket, const pap_session_ops_t *ops);
// Register its two timers with the connection's machine, under the names
// `gap_name` and `idle_name` (atalk_timer_init).
void pap_session_register_timers(pap_session_t *s, struct atalk_conn *conn, const char *gap_name,
                                 const char *idle_name);
// Accept an OpenConn: the session is the workstation's from now, its
// connection timer runs.  The printer answers the OpenConn, then starts
// the Tickle (pap_session_start_tickle) and its first read.
void pap_session_open(pap_session_t *s, const ddp_header_t *ddp, const atp_packet_t *open);
// Each end tickles the other from the moment the connection opens (Inside
// AppleTalk 10-9): see pap_submit_tickle.
void pap_session_start_tickle(pap_session_t *s);
// End it here: its timers, its SendData and its Tickle are cancelled, its
// held reads forgotten (unanswered), and it is inactive.
void pap_session_reset(pap_session_t *s);
// The workstation was heard from: its connection timer starts over.
void pap_session_touch(pap_session_t *s);
// True when a request belongs to this session (pap_request_is_session).
bool pap_session_owns(const pap_session_t *s, const ddp_header_t *ddp, const atp_packet_t *atp);
// The next SendData in `delay_ns` (PAP_SENDDATA_GAP_NS between reads).
void pap_session_schedule_read(pap_session_t *s, uint64_t delay_ns);
void pap_session_cancel_read(pap_session_t *s);
// Pull the next quantum from the workstation now; false when none went out
// (inactive, one outstanding, the printer's may_read said no, or it could
// not be submitted -- then the printer's fail ends it).
bool pap_session_read(pap_session_t *s);
// Ask the workstation to close the connection (pap_submit_close_conn).
void pap_session_close_conn(pap_session_t *s, const atp_request_callbacks_t *cb, void *ctx);
// Hold a SendData of the workstation's; false when the ring is full.
bool pap_session_hold_read(pap_session_t *s, const ddp_header_t *ddp, const atp_packet_t *atp);
// The oldest held read (NULL: none), and its removal
pap_held_read_t *pap_session_held_read(pap_session_t *s);
void pap_session_pop_read(pap_session_t *s);
// Answer every held read with an empty EOF: the job is over.
void pap_session_release_reads(pap_session_t *s);

#endif // GS_PAP_SERVER_H
