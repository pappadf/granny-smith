// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// appletalk_internal.h
// Internal AppleTalk protocol definitions shared between implementation modules.

#ifndef APPLETALK_INTERNAL_H
#define APPLETALK_INTERNAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct log_event;
struct object;

struct atalk_conn;

// The scheduler of connection `conn`'s machine while that connection is on the
// cable (NULL otherwise), for guest-time timers in the protocol modules.
struct scheduler *atalk_scheduler(const struct atalk_conn *conn);

// A connection's clock: guest time from its machine's scheduler, in ns, so a
// run is deterministic; 0 while the connection is off the cable.  ASP, PAP and
// ADSP all read it.
uint64_t atalk_now_ns(const struct atalk_conn *conn);

// The connection on the cable (NULL while none is): for the network's own
// services that serve whichever machine is plugged in -- the object model and
// the LaserWriter's interpreter -- never for a layer's session, which knows
// its connection.
struct atalk_conn *atalk_plugged_conn(void);

// A connection's parts of the layers above, for a layer that has the
// connection (a request's ddp_header_t.conn) and wants its own part
struct asp_link;
struct afp_link;
struct adsp_link;
struct ppc_link;
struct aevt_link;
struct asp_link *atalk_conn_asp(const struct atalk_conn *conn);
struct afp_link *atalk_conn_afp(const struct atalk_conn *conn);
struct adsp_link *atalk_conn_adsp(const struct atalk_conn *conn);
struct ppc_link *atalk_conn_ppc(const struct atalk_conn *conn);
struct aevt_link *atalk_conn_aevt(const struct atalk_conn *conn);

// True while `conn` is on the cable and attached to the link: what the layers
// above may send on.
bool atalk_conn_live(const struct atalk_conn *conn);

// A guest-time timer -- one scheduler event type.
//
// Every one is registered with each machine's scheduler when that machine's
// connection is built (appletalk.c, atalk_conn_new): each module registers
// its timers from a hook that takes the connection.  Never lazily at first
// arm, and never at plug-in.  The types are unsaved: the network is
// host-side, so a checkpoint carries none of their events, and a restored
// machine comes back with no transaction in flight.  Unplugging the
// connection drops every pending event of its timers, and arming one while
// nothing is plugged in does nothing.
//
// The scheduler source is the timer itself, so a timer's callback receives
// its own address as `source`.
typedef void (*atalk_timer_fn)(void *source, uint64_t data);
typedef struct atalk_timer {
    struct event_type *ev; // its event type with its connection's scheduler (atalk_timer_init)
    struct atalk_conn *conn; // the connection it was registered on: it arms on that one's scheduler
} atalk_timer_t;

struct atalk_conn;

// Register `t` as `event_name` ("llap.rts_timeout") with `conn`'s machine's
// scheduler.  Call from the owning module's registration hook while the
// connection is being built; repeat calls are harmless.
void atalk_timer_init(struct atalk_conn *conn, atalk_timer_t *t, const char *event_name, atalk_timer_fn cb);

// The timers of the LaserWriter's job and direct transport: the job is the
// network's printer's, but its clock is the connection whose session sent it
// (laserwriter_job_conn), so the handles are the peer's (machine.appletalk.
// peer, the network's end of this machine's cable), registered with the
// connection's other timers and gone with it.
typedef enum {
    ATALK_PEER_LW_POLL, // laserwriter.transport_poll
    ATALK_PEER_LW_DIRECT, // laserwriter.direct_reply
    ATALK_PEER_TIMERS
} atalk_peer_timer_t;

// `conn`'s handle of one (for its registration hook).
atalk_timer_t *atalk_peer_timer(struct atalk_conn *conn, atalk_peer_timer_t which);
// One-shot `delay_ns` from now, carrying `data`; replaces a pending event of
// this timer with the same `data`, so distinct data (one per ATP transaction)
// can be pending together.  Delays under ATALK_TIMER_MIN_NS are raised to it:
// a zero or sub-cycle delay fires with the clock unchanged and a timer that
// re-arms itself would spin.
void atalk_timer_arm(atalk_timer_t *t, uint64_t data, uint64_t delay_ns);
// Cancel the pending event carrying `data`, or every pending event.
void atalk_timer_cancel(atalk_timer_t *t, uint64_t data);
void atalk_timer_cancel_all(atalk_timer_t *t);

#define ATALK_TIMER_MIN_NS 1000u

// Shared AppleTalk constants
#define ATALK_HOST_NODE              33
#define ATALK_HOST_AFP_SOCKET        8
#define ATALK_HOST_AFP_COMPAT_SOCKET 54
#define ATALK_HOST_PAP_SOCKET        6
#define ATALK_HOST_IW_PAP_SOCKET     9 // the ImageWriter's LocalTalk Option card

// DDP protocol type field values (Inside AppleTalk 4-11).
#define DDP_TYPE_RTMP_RESPONSE 0x01
#define DDP_TYPE_NBP           0x02
#define DDP_TYPE_ATP           0x03
#define DDP_TYPE_AEP           0x04
#define DDP_TYPE_RTMP_REQUEST  0x05
#define DDP_TYPE_ZIP           0x06
#define DDP_TYPE_ADSP          0x07

#define LLAP_HEADER_SIZE         3
#define DDP_SHORT_HEADER_SIZE    5
#define DDP_EXTENDED_HEADER_SIZE 13
#define DDP_MAX_DATA_SIZE        586

// ATP limits: a response is at most eight packets (Inside AppleTalk 9-8) of
// at most 578 bytes of data each.
#define ATP_MAX_RESPONSE_FRAGMENTS 8
#define ATP_MAX_ATP_PAYLOAD        578

// ATP control bit masks: the upper bits of the control information byte
// (Inside AppleTalk ch. 9, "ATP packet format")
#define ATP_CONTROL_TREQ  0x40
#define ATP_CONTROL_TRESP 0x80
#define ATP_CONTROL_TREL  0xC0
#define ATP_CONTROL_XO    0x20
#define ATP_CONTROL_EOM   0x10
#define ATP_CONTROL_STS   0x08

// PAP function selectors carried in ATP User Byte 2
#define PAP_FUNC_OPEN        1
#define PAP_FUNC_OPEN_REPLY  2
#define PAP_FUNC_SENDDATA    3
#define PAP_FUNC_DATA        4
#define PAP_FUNC_TICKLE      5
#define PAP_FUNC_CLOSE       6
#define PAP_FUNC_CLOSE_REPLY 7
#define PAP_FUNC_SEND_STATUS 8
#define PAP_FUNC_STATUS      9

#define PAP_RESULT_OK        0x0000
#define PAP_RESULT_BUSY      0xFFFF
#define PAP_MAX_FLOW_QUANTUM 8
#define PAP_MAX_DATA_SIZE    512

// LLAP framing header
typedef struct {
    uint8_t dst;
    uint8_t src;
    uint8_t type;
} llap_header_t;

// A parsed DDP header: host byte order, in memory only.  It is not a wire
// layout and must never be copied to or from a frame; ddp_send serializes
// one and ddp_short_in / ddp_extended_in parse one.  It carries the
// short-header fields plus the extended header's network numbers and
// checksum, which a short header does not carry: zero when one is parsed.
// LocalTalk replies go out short; EtherTalk sends and takes extended
// headers, and LocalTalk takes them too.
// The link a DDP datagram came in on, and a reply goes out on.
#define ATALK_PORT_LOCALTALK 0 // the SCC's LocalTalk channel: LLAP, short headers
#define ATALK_PORT_ETHER     1 // the machine's Ethernet port: ELAP, extended headers

typedef struct {
    struct atalk_conn *conn; // the connection an inbound datagram arrived on (ddp_in); a reply goes out on it
    llap_header_t llap; // on EtherTalk: dst/src carry the extended header's node numbers
    uint8_t port; // ATALK_PORT_*
    uint8_t hop;
    uint16_t len;
    uint16_t checksum;
    uint16_t dst_net;
    uint16_t src_net;
    uint8_t dst_socket;
    uint8_t src_socket;
    uint8_t type;
} ddp_header_t;

// A parsed ATP frame.  `data` is borrowed: it points into the received
// frame and is valid only while the handler that was given the packet runs.
// A copy kept past that -- a request held to be answered later -- either
// deep-copies the data or keeps just the header (atp_packet_header_only).
typedef struct {
    uint8_t ctl;
    uint8_t bitmap;
    uint16_t tid;
    uint8_t user[4];
    const uint8_t *data; // borrowed, see above
    int data_len;
    uint32_t span; // a request's: its transaction's log span (log.h), 0 if not logged
    uint32_t parent; // a request's: the span its handler opens for it (log_parent), 0 if none
} atp_packet_t;

// `atp` without its data: the copy to keep when only the header (TID, user
// bytes, control) is needed after the handler returns.
static inline atp_packet_t atp_packet_header_only(const atp_packet_t *atp) {
    atp_packet_t held = *atp;
    held.data = NULL;
    held.data_len = 0;
    return held;
}

// Minimal address descriptor for targeting remote AppleTalk sockets
typedef struct {
    uint16_t net;
    uint8_t node;
    uint8_t socket;
} atalk_socket_addr_t;

// Log context (appletalk.c).  Every frame in or out has a packet number, a
// counter of the network, which the events of every layer that handles it
// carry as `pkt`; atalk_log_pkt is the one being handled.  Spans nest from
// the top: an AFP call contains the ASP command that carries it, which
// contains its ATP transactions, which contain their frames.  The parent
// span is the innermost transaction open around the code running now (an
// ASP command): ATP requests started under it record it as their parent.
// atalk_log_set_parent returns the previous one, to restore.  The context is
// the connection's: each machine's traffic is numbered and nested on its own.
uint32_t atalk_log_pkt(const struct atalk_conn *conn);
uint32_t atalk_log_parent(const struct atalk_conn *conn);
uint32_t atalk_log_set_parent(struct atalk_conn *conn, uint32_t span);

// Spans end on the wire's time: an ATP transaction when the frame that
// answers it has finished, and the spans of the layers above (an ASP
// command, an AFP call) no earlier.  Code producing the answer to inbound
// request `atp_span` runs between atalk_log_answering (which returns the
// previous one) and atalk_log_answered(previous); an END record it emits
// with atalk_log_end (fields as log_event_emit takes them) is held until
// that answer's frames are through.  Outside such code, or when a field is
// a string, it is emitted at once.  atp_in does this around a request's
// handler.
uint32_t atalk_log_answering(struct atalk_conn *conn, uint32_t atp_span);
void atalk_log_answered(struct atalk_conn *conn, uint32_t prev);
void atalk_log_end(struct atalk_conn *conn, struct log_event *ev, struct object *src, uint32_t span, uint32_t parent,
                   ...);

// The capture (appletalk_capture.c): the plugged cable's frames to a pcapng
// file.  start replaces a capture already running; epoch starts a new
// section (a machine took or left the cable: the guest clock restarts).
bool atalk_capture_start(const char *path, char *err, size_t err_cap);
void atalk_capture_stop(void);
bool atalk_capture_active(void);
void atalk_capture_frame(int port, const uint8_t *buf, size_t len, double time_ns);
void atalk_capture_epoch(const char *why);

// ATP public API (implemented in appletalk_atp.c)
typedef enum { ATP_TRANSACTION_ALO = 0, ATP_TRANSACTION_XO = 1 } atp_transaction_mode_t;

typedef enum { ATP_REQUEST_RESULT_OK = 0, ATP_REQUEST_RESULT_TIMEOUT, ATP_REQUEST_RESULT_ABORTED } atp_request_result_t;

typedef struct {
    uint8_t seq;
    bool duplicate;
    bool eom;
    bool sts;
    uint8_t bitmap_remaining;
    uint8_t user[4];
    const uint8_t *data;
    int data_len;
} atp_response_fragment_t;

typedef struct atp_request_handle atp_request_handle_t;

typedef struct {
    void (*on_response)(const atp_response_fragment_t *fragment, void *ctx);
    void (*on_complete)(atp_request_handle_t *handle, atp_request_result_t result, void *ctx);
} atp_request_callbacks_t;

typedef struct {
    atalk_socket_addr_t dest;
    uint8_t src_socket;
    uint8_t bitmap;
    atp_transaction_mode_t mode;
    uint8_t trel_timer_hint;
    uint8_t user[4];
    const uint8_t *payload;
    int payload_len;
    uint32_t retry_timeout_ms;
    int retry_limit; // < 0 => infinite retries
    bool one_way; // no response comes (a tickle): its log span ends once the request is through
} atp_request_params_t;

// Ask on connection `conn` (NULL, or one off the cable: nothing is sent).
atp_request_handle_t *atp_request_submit(struct atalk_conn *conn, const atp_request_params_t *params,
                                         const atp_request_callbacks_t *callbacks, void *ctx);
void atp_request_cancel(atp_request_handle_t *handle);

typedef struct {
    const uint8_t *payload;
    int payload_len;
    const uint8_t *user;
    bool sts;
    bool eom;
} atp_response_packet_desc_t;

// A server socket's handler.  log_parent (optional) is asked, before a new
// request's treq record is written, for the span the handler will open
// around it (an ASP command): it takes the id now (log_span_new), the treq
// names it as parent, and the handler opens its span with it from
// request->parent.  0 when it opens none for this request.
typedef struct {
    void (*handle_request)(const ddp_header_t *ddp, atp_packet_t *request, void *ctx);
    uint32_t (*log_parent)(const ddp_header_t *ddp, const atp_packet_t *request, void *ctx);
} atp_socket_handler_t;

// The handlers are the network's: a host service answers on every
// connection, and each request names its own (ddp_header_t.conn).
struct atalk_network;
int atp_register_socket_handler(struct atalk_network *net, uint8_t socket, const atp_socket_handler_t *handler,
                                void *ctx);
void atp_unregister_socket_handler(struct atalk_network *net, uint8_t socket);
// True when a handler serves `socket`.
bool atp_socket_handler_in_use(const struct atalk_network *net, uint8_t socket);

int atp_responder_send_packets(const ddp_header_t *request_ddp, const atp_packet_t *request_atp,
                               const atp_response_packet_desc_t *packets, size_t packet_count);

int atp_responder_send_simple(const ddp_header_t *request_ddp, const atp_packet_t *request_atp, const uint8_t user[4],
                              const uint8_t *payload, int payload_len, bool sts);

// A socket handler that declines an exactly-once request -- leaves it
// unanswered for the requester's retry -- says so here.  The XO entry the
// dispatcher opened for it is dropped, so the retry reaches the handler as a
// new request, as a request is that no GetRequest was waiting for (Inside
// AppleTalk 9-17); otherwise the retry would be taken for a duplicate of a
// response still being prepared and dropped until the release timer.  An
// entry whose response was already sent is kept.  No-op for an ALO request.
void atp_xo_forget(const ddp_header_t *request_ddp, const atp_packet_t *request_atp);

// A handler took `request` as one-way (an ASP Tickle, which nothing answers):
// its transaction's span ends once the request's frame is through.
void atp_log_one_way(const ddp_header_t *ddp, const atp_packet_t *request);

// Send one datagram to a remote AppleTalk socket.  The DDP/LLAP headers are
// built here; `data` is the protocol payload (for ADSP, its 13-byte header
// plus body).  Returns 0 on success, a negative errno if the stack is detached or the
// payload does not fit a DDP packet.
int atalk_ddp_send_to(struct atalk_conn *conn, const atalk_socket_addr_t *dest, uint8_t src_socket, uint8_t ddp_type,
                      const uint8_t *data, int len);

// Printer AppleTalk entry points.  register runs once, when the network comes
// up: it makes the printer -- the network owns what it returns -- and takes
// the PAP socket and the advertisement.  A machine's connection carries a
// PAP link, the printer's session with that Mac; register_timers runs when
// the connection is built (the PAP timers on the link, the LaserWriter's, all
// on its scheduler).  link_down drops the session when the connection is
// detached from the link, since its client is unreachable.  link_unplug,
// when the machine leaves the cable (a machine.boot or a checkpoint load),
// drops its session and, when the printer was that machine's, restarts it:
// any job in flight and what jobs made permanent go.  Its name and
// configuration stay.  A request reaches the session of the connection it
// came in on (atalk_conn_pap).  link_connection reports the open connection
// for a checkpoint (its id, 0 when none is open, and the workstation's end);
// link_set_stale tells a restored link of it, to be closed when the
// workstation next uses it.
typedef struct pap_printer pap_printer_t;
typedef struct pap_link pap_link_t;
pap_printer_t *atalk_printer_register(struct atalk_network *net);
pap_link_t *atalk_printer_link_new(struct atalk_conn *conn);
void atalk_printer_link_free(pap_link_t *link);
void atalk_printer_register_timers(struct atalk_conn *conn, pap_link_t *link);
void atalk_printer_link_unplug(pap_link_t *link);
void atalk_printer_link_down(pap_link_t *link);
uint8_t atalk_printer_link_connection(const pap_link_t *link, atalk_socket_addr_t *client);
void atalk_printer_link_set_stale(pap_link_t *link, uint8_t conn_id, const atalk_socket_addr_t *client);
pap_link_t *atalk_conn_pap(const struct atalk_conn *conn);

// === Advertised names of the host's services (appletalk_nbp_service.c) ====

struct atalk_nbp_entry; // appletalk.h's atalk_nbp_entry_t

// Advertise `object` as `type` on the host's `socket`, in zone "*", through
// *entry: registered, or renamed in place (atalk_nbp_publish).  0 or -1.
int atalk_nbp_publish_host(struct atalk_nbp_entry **entry, const char *object, const char *type, uint8_t socket);

// The one rename rule: `name` must pass atalk_nbp_name_check (`what` names
// it in the message) and, when the service is `published`, is advertised
// under it first -- "the name '...' is already taken on the network" when
// another entity holds it.  The caller stores the name only on 0; on a negative errno
// nothing changed and `err` says why.
int atalk_nbp_rename(struct atalk_nbp_entry **entry, const char *what, const char *name, const char *type,
                     uint8_t socket, bool published, char *err, size_t err_len);

// The ImageWriter's LocalTalk Option card (appletalk_imagewriter.c): its
// socket is installed when the network comes up; each connection has its own
// session with the workstation (an iw_link_t, reached by atalk_conn_iw), its
// timers registered when the connection is built, and the session drops when
// the machine is unplugged.
typedef struct iw_link iw_link_t;
void atalk_imagewriter_register(struct atalk_network *net);
iw_link_t *atalk_imagewriter_link_new(struct atalk_conn *conn);
void atalk_imagewriter_link_free(iw_link_t *iw);
void atalk_imagewriter_register_timers(struct atalk_conn *conn, iw_link_t *iw);
void atalk_imagewriter_link_unplug(iw_link_t *iw);
iw_link_t *atalk_conn_iw(const struct atalk_conn *conn);

// Publish (or rename) / withdraw the LaserWriter NBP entity.  The object model
// drives these through atalk_printer_set_enabled / atalk_printer_set_name.
int atalk_printer_enable(const char *object_name);
int atalk_printer_disable(void);

// Build the `appletalk` object tree (appletalk_object.c), once, when the
// network comes up.
void atalk_install_objects(void);

// ============================================================================
// The stack's own types, private to its files (appletalk.c, appletalk_atp.c,
// appletalk_nbp.c, appletalk_object.c), which define ATALK_STACK_PRIVATE
// before including this header
// ============================================================================

#ifdef ATALK_STACK_PRIVATE

#include "ether_common.h"
#include "log.h"

#include <assert.h>

// The layers' parts a connection and the network hold, by name only: their
// headers include this one.
typedef struct afp_link afp_link_t;
typedef struct afp_server afp_server_t;
typedef struct adsp_host adsp_host_t;
typedef struct adsp_link adsp_link_t;
typedef struct aevt_host aevt_host_t;
typedef struct aevt_link aevt_link_t;
typedef struct asp_link asp_link_t;
typedef struct asp_server asp_server_t;
typedef struct ppc_host ppc_host_t;
typedef struct ppc_link ppc_link_t;

// ============================================================================
// Constants and Macros
// ============================================================================

// LLAP's data field holds at most 600 bytes (Inside AppleTalk, LLAP chapter), the
// link's own limit: the longest DDP datagram, an extended header and a full
// 586-byte payload, fits it with a byte to spare.
#define LLAP_DATA_MAX_SIZE 600
static_assert(DDP_EXTENDED_HEADER_SIZE + DDP_MAX_DATA_SIZE <= LLAP_DATA_MAX_SIZE,
              "a DDP datagram must fit one LLAP frame");

#define LLAP_DDP_SHORT    0x01
#define LLAP_DDP_EXTENDED 0x02

#define LLAP_ENQ 0x81
#define LLAP_ACK 0x82
#define LLAP_RTS 0x84
#define LLAP_CTS 0x85

// One directed data frame parked for LocalTalk's RTS/CTS exchange: LLAP
// requires a directed transmission to open with lapRTS and send the data
// only after the receiver grants a lapCTS.  The classic 68k .MPP driver
// happens to latch a bare data frame anyway, but Mac OS 8.1's native
// PowerMac LocalTalk driver's receive state machine only accepts a data
// frame it has granted — without the handshake every directed reply
// (e.g. the Chooser's NBP LookupReply) is silently discarded by the
// guest.  Control frames and broadcasts stay direct (broadcasts open
// with an ungated lapRTS to $FF on the wire; our transport delivers
// whole frames, so the preamble is not needed there).
//
// A FIFO, not a single slot: an ATP response arrives here as a burst of up
// to eight directed frames, and every one of them has to complete its own
// RTS/CTS exchange in turn — a single parking slot would drop all but the
// last and stall every multi-packet transfer (the AFP file copy hung on
// exactly that).  One frame is in flight at a time; the next RTS goes out
// when the previous frame's CTS-triggered send has happened.
#define LLAP_RTS_QUEUE_DEPTH 32

// What a datagram of ours logs above the link once its frame is on the wire
// (a directed frame waits for its lapCTS): the ATP packet it carries, in
// transaction `span` inside `parent`.  A request's treq opens the span with
// the first frame of its dialog (its lapRTS); a tresp or trel ends it, and a
// one-way request closes it, when the frame has finished on the wire.
typedef struct {
    bool atp; // it carries an ATP packet to log
    bool retry; // a retransmission
    bool one_way; // a request no response answers: its span ends with its frame
    bool begun; // its treq is logged (at its lapRTS)
    uint32_t span, parent;
} tx_log_t;

typedef struct {
    uint8_t dst;
    size_t len;
    uint8_t buf[3 + LLAP_DATA_MAX_SIZE]; // header + payload
    uint32_t pkt; // its packet number in the log (atalk_log_pkt)
    uint32_t parent; // the span it was sent inside
    tx_log_t tx; // what it logs above the link when it goes out
} llap_queued_frame_t;

// The RTS/CTS queue of one connection.
typedef struct {
    llap_queued_frame_t q[LLAP_RTS_QUEUE_DEPTH];
    int head, count; // ring; q[head] is the frame whose RTS is on the wire
    bool rts_out; // an RTS for q[head] has been sent and awaits its CTS
    int attempts; // RTSs sent for q[head] without a CTS
    uint32_t generation; // bumps on every RTS; a stale timeout is ignored
} llap_rts_queue_t;

#define ATP_MAX_HANDLERS     8
#define ATP_MAX_OUTGOING     16
#define ATP_MAX_XO_CACHE     16
#define ATP_DEFAULT_RETRY_MS 2000u

// A server socket's request handler (ASP on 8 and 54, PAP on 6).
typedef struct {
    bool in_use;
    uint8_t socket;
    atp_socket_handler_t handler;
    void *ctx;
} atp_handler_slot_t;

// One transaction this host originated.
struct atp_request_handle {
    struct atalk_conn *conn; // the connection the request was submitted on (its slot pool's owner)
    bool in_use;
    bool xo;
    bool infinite_retries;
    uint8_t src_socket;
    uint16_t tid;
    uint8_t base_ctl;
    uint8_t trel_hint;
    uint8_t initial_bitmap;
    uint8_t pending_bitmap;
    uint8_t user[4];
    uint8_t payload[ATP_MAX_ATP_PAYLOAD];
    int payload_len;
    atalk_socket_addr_t dest;
    uint64_t retry_timeout_ns;
    int retries_remaining;
    uint32_t timer_generation;
    atp_request_callbacks_t callbacks;
    void *cb_ctx;
    uint32_t span, parent; // the transaction's log span and what it runs inside
    bool one_way; // no response comes (a tickle): its span ends with its frame
    // Responses are handed up in sequence order: next_seq is the lowest
    // requested sequence number not yet delivered, held_mask the packets
    // that arrived ahead of it (their bytes wait in the connection's
    // atp_held table, indexed like atp_requests).
    uint8_t next_seq;
    uint8_t held_mask;
};

// A response packet that arrived ahead of a lower-numbered one it follows
typedef struct {
    bool eom, sts;
    uint8_t user[4];
    int len;
    uint8_t data[ATP_MAX_ATP_PAYLOAD];
} atp_held_packet_t;

typedef struct {
    bool valid;
    uint8_t seq;
    int len;
    uint8_t bytes[DDP_MAX_DATA_SIZE];
} atp_resp_packet_cache_t;

// An exactly-once transaction the guest sent us: the response, kept for a
// retransmitted request until the release timer or the guest's TRel.
typedef struct {
    bool in_use;
    bool response_ready;
    uint16_t tid;
    uint8_t requester_node;
    uint8_t requester_socket;
    uint8_t responder_socket;
    uint8_t trel_hint;
    uint32_t release_generation;
    uint32_t span; // the transaction's log span: a retransmitted request repeats it
    uint32_t parent; // the span its handler opened around it (atp_packet_t.parent)
    atp_resp_packet_cache_t packets[ATP_MAX_RESPONSE_FRAGMENTS];
} atp_xo_entry_t;

#define NBP_OBJECT_MAX            ATALK_NBP_NAME_MAX
#define NBP_TYPE_MAX              ATALK_NBP_NAME_MAX
#define NBP_ZONE_MAX              ATALK_NBP_NAME_MAX
#define NBP_MAX_ENTRIES           ATALK_NBP_MAX_ENTRIES
#define NBP_MAX_TUPLES_PER_PACKET 8
#define NBP_APPROX_CHAR           0xC5 // MacRoman "≈" wildcard per Inside AppleTalk

struct atalk_nbp_entry {
    bool in_use;
    char object[NBP_OBJECT_MAX + 1];
    char type[NBP_TYPE_MAX + 1];
    char zone[NBP_ZONE_MAX + 1];
    uint8_t object_len;
    uint8_t type_len;
    uint8_t zone_len;
    uint16_t net;
    uint8_t node;
    uint8_t socket;
    uint8_t enumerator;
};

// One outstanding outgoing lookup.  The PPC browse is the only client, and it
// re-issues rather than queueing, so a single slot is enough.
typedef struct {
    bool active;
    uint8_t nbp_id;
    atalk_nbp_reply_fn cb;
    void *ctx;
} nbp_lookup_t;

// EtherTalk Phase 2 on a machine's Ethernet port (Inside AppleTalk, 2nd ed.,
// ch. 3, "EtherTalk and TokenTalk"; ch. 2, "AARP").
#define ELAP_LLC_SIZE    8 // AA AA 03 + the SNAP protocol identifier
#define ELAP_HEADER_SIZE (14 + ELAP_LLC_SIZE)
#define ELAP_MAX_FRAME   (ELAP_HEADER_SIZE + DDP_EXTENDED_HEADER_SIZE + DDP_MAX_DATA_SIZE)
#define AARP_PACKET_SIZE 28
#define AARP_REQUEST     1
#define AARP_RESPONSE    2
#define AARP_PROBE       3
#define ELAP_AARP_CACHE  8

// What the network knows of the Ethernet cable: the port's hooks, the
// host's address on it, and the stations it has heard.
typedef struct {
    ether_link_t to_nic; // the controller's receive side (no hook: no Ethernet port attached)
    uint16_t net; // the host's network number on the cable (the guest's)
    bool net_known;
    uint8_t guest_mac[6]; // the last station heard: the default destination
    bool guest_known;
    struct {
        bool valid;
        uint16_t net;
        uint8_t node;
        uint8_t mac[6];
    } aarp[ELAP_AARP_CACHE];
    int aarp_next; // round-robin replacement cursor
} atalk_ether_t;

// Every timer one connection has registered with its machine's scheduler,
// so unplugging it can drop their pending events: the link and transport
// timers below, and those of the layers above (ASP, ADSP, the printer's PAP
// and LaserWriter timers).
#define ATALK_MAX_TIMERS 16

// ============================================================================
// The network and the connection (appletalk.h, "Lifecycle")
// ============================================================================

// An ATP record that ends a transaction (a tresp, a trel, a close), waiting
// for the end of the frame that carries it: a span ends when its last frame
// has finished on the wire, so the frames nest inside it in time
typedef struct {
    bool in_use;
    bool retry;
    uint8_t dir, src, dst;
    uint8_t close; // 0: the packet's own record; else an atp close reason + 1
    uint8_t hdr[8]; // the ATP header (control, bitmap, tid, user bytes)
    uint32_t pkt, span, parent;
} atp_log_end_t;

#define ATP_LOG_ENDS 32

// A machine's connection to the network: its end of the cable and everything
// that exists only between the network and that one Mac -- the link's state
// and counters, the RTS/CTS exchange and the wire's timing, ATP transactions
// in either direction, the NBP lookup in flight, and the session tables of
// the layers above.
// An end record of a layer above ATP, held for the response of transaction
// `atp_span`
typedef struct {
    bool in_use;
    uint32_t seq; // order of holding: released newest first (inner spans end first)
    uint32_t atp_span;
    log_event_t *ev;
    struct object *src;
    uint32_t span, parent;
    log_fval_t vals[LOG_EVENT_MAX_FIELDS];
} atalk_held_end_t;

#define ATALK_HELD_ENDS 16

// A connection's log context: the packet being handled and the spans open
// around the running code, for that machine's traffic
typedef struct {
    uint32_t pkt; // the packet being handled
    uint32_t parent; // the span open around the running code
    // The span an inbound packet belongs to, found when its frame was logged:
    // the frame and its datagram name it as their parent, and a new request
    // takes it as its transaction's span (in_pkt: the packet it is for)
    uint32_t in_pkt;
    uint32_t in_span;
    // The wire time of the inbound LocalTalk frame of packet wire_pkt: what an
    // ATP end it carries waits for (the frame reaches the stack at its start)
    uint32_t wire_pkt;
    double wire_ns;
    atalk_held_end_t held[ATALK_HELD_ENDS];
    uint32_t held_seq;
    uint32_t answering; // the transaction whose answer the running code produces (0: none)
} atalk_log_ctx_t;

struct atalk_conn {
    atalk_log_ctx_t log;
    scc_t *scc;
    scheduler_t *scheduler;
    struct object *object; // machine.appletalk, once attached
    struct object *peer_object; // machine.appletalk.peer: the network's end of the cable
    // Attached to the link.  The object model is the user's switch to take
    // the machine off the network; every frame in and out passes this guard.
    bool enabled;
    atalk_stats_t stats; // published as `appletalk.stats`

    atalk_timer_t *timers[ATALK_MAX_TIMERS];
    int num_timers;
    // The process-level printer services' timers (atalk_peer_timer)
    atalk_timer_t peer_timers[ATALK_PEER_TIMERS];

    // LLAP
    llap_rts_queue_t llap_rts;
    atalk_timer_t llap_rts_timer; // CTS did not come: retry the RTS (data = generation)
    atalk_timer_t llap_kick_timer; // the wire is free again: open the next dialog
    double wire_busy_until_ns; // scheduler time the wire frees up
    // Set between answering the guest's lapRTS with lapCTS and the arrival of
    // its data frame: the wire is reserved for that dialog, and our own lapRTS
    // must wait (see llap_wire_note_peer_frame).
    bool peer_reserved;

    // EtherTalk (the machine's Ethernet port, when it has one cabled)
    atalk_ether_t ether;
    // The port the guest last sent DDP on: where traffic this host
    // originates (ATP requests, ADSP, NBP lookups) goes.
    uint8_t ddp_port;

    // ATP
    atp_request_handle_t atp_requests[ATP_MAX_OUTGOING];
    atp_held_packet_t atp_held[ATP_MAX_OUTGOING][ATP_MAX_RESPONSE_FRAGMENTS];
    atp_xo_entry_t xo_entries[ATP_MAX_XO_CACHE];
    uint32_t next_tid; // atalk_id_alloc cursor
    // Per-request retry and per-transaction XO release; many can be pending at
    // once, told apart by their data (atp_encode_event_data).
    atalk_timer_t atp_retry_timer;
    atalk_timer_t atp_release_timer;
    // Transaction ends waiting for their frame to finish (data: the slot)
    atp_log_end_t atp_log_ends[ATP_LOG_ENDS];
    atalk_timer_t atp_log_timer;

    // NBP
    nbp_lookup_t nbp_lookup;
    uint8_t nbp_next_lookup_id;

    // The layers above: their sessions with this Mac
    asp_link_t *asp;
    afp_link_t *afp;
    adsp_link_t *adsp;
    ppc_link_t *ppc;
    aevt_link_t *aevt;
    pap_link_t *pap;
    iw_link_t *iw;
};

// The network: one per process, created by appletalk_network_init.  The
// nodes it provides keep their own state in their modules (the AFP server in
// afp_volume.c, the printer in appletalk_printer.c and laserwriter_job.c, the
// program-linking peer in appletalk_ppc.c and appletalk_aevt.c); what is
// gathered here is the registry they share and the cable.
struct atalk_network {
    bool up; // appletalk_network_init has run
    // The cable: the one connection the network is serving, or NULL.  The
    // active machine's connection is plugged in (atalk_conn_plug, from
    // system_install); deleting it leaves the cable empty.
    atalk_conn_t *plugged;
    atalk_nbp_entry_t nbp_entries[NBP_MAX_ENTRIES]; // names this host registers
    // Enumerator cursor.  One for every socket: an enumerator only has to
    // be unique on its own socket, which nbp_alloc_enumerator checks, so a
    // cursor per socket number (256 of them) bought nothing.
    uint8_t nbp_next_enum;
    atp_handler_slot_t atp_handlers[ATP_MAX_HANDLERS];
    // The nodes' parts, each made by its module when the network comes up
    // and reached by that module through its own pointer to it: the file
    // server and the ASP sessions it serves, the LaserWriter, and the
    // program-linking peer (ADSP carries PPC sessions, which carry Apple
    // events).  They live as long as the network, which is the process.
    asp_server_t *asp;
    afp_server_t *afp;
    pap_printer_t *printer;
    adsp_host_t *adsp;
    ppc_host_t *ppc;
    aevt_host_t *aevt;
    uint32_t pkt_next; // the log's packet counter (atalk_log_pkt)
};

extern atalk_network_t g_net; // appletalk.c

// The connection a timer belongs to, from the address of its timer member.
#define CONN_OF(source, member) ((atalk_conn_t *)(void *)((char *)(source) - offsetof(atalk_conn_t, member)))

// Counters read while no machine is plugged in.

// === Shared by the stack's files =============================================

// The data link (appletalk.c, LLAP): forget every frame waiting for a CTS.
void llap_rts_reset(atalk_conn_t *c);

// DDP (appletalk.c)
void ddp_setup_reply(const ddp_header_t *request, ddp_header_t *reply);
void ddp_header_to(const atalk_conn_t *c, ddp_header_t *ddp, const atalk_socket_addr_t *dest, uint8_t src_socket,
                   uint8_t type, int payload_len);
int ddp_send(atalk_conn_t *c, const ddp_header_t *header, const uint8_t *data, int size, const tx_log_t *log);

// ATP (appletalk_atp.c)
void atp_timers_init(atalk_conn_t *c);
void atp_reset(atalk_conn_t *c, bool teardown);
void atp_in(atalk_conn_t *c, const ddp_header_t *ddp, const uint8_t *buf, int len);
int atp_encode_header(uint8_t out[8], uint8_t ctl, uint8_t bitmap_or_seq, uint16_t tid, const uint8_t user[4]);
// The span an inbound frame's events nest under (its ATP transaction's)
uint32_t inbound_frame_parent(atalk_conn_t *c, const uint8_t *d, size_t len, bool extended);

// NBP (appletalk_nbp.c)
void nbp_in(atalk_conn_t *c, ddp_header_t *ddp, const uint8_t *buf, size_t len);

// Logging (appletalk.c): ATP and NBP log through their own objects' gates.
LOG_DECLARE_GATE(atalk_atp);
LOG_DECLARE_GATE(atalk_nbp);
#define LOG_ATP(level, fmt, ...) LOG_CLASS_OBJ(atalk_atp, atalk_atp_object(), (level), fmt, ##__VA_ARGS__)

#define LOG_NBP(level, fmt, ...) LOG_CLASS_OBJ(atalk_nbp, atalk_nbp_object(), (level), fmt, ##__VA_ARGS__)

enum { ATALK_DIR_IN, ATALK_DIR_OUT };

// Why a transaction ended with no response: a one-way request (a tickle,
// which none answers) once its frame is through, or one that timed out or
// was cancelled
enum { ATP_CLOSE_ONE_WAY, ATP_CLOSE_TIMEOUT, ATP_CLOSE_ABORTED };

// Every frame the stack discards goes through here, counted by why, so
// `appletalk.stats` says what was thrown away.  There is no
// CRC anywhere in the stack -- the SCC hands over whole frames -- so there is
// no "CRC error"; what the old crc_errors counted was malformed frames, and
// only three of the thirty-odd places that drop one counted anything.
typedef enum {
    ATALK_DROP_MALFORMED, // cannot be parsed: short, lengths disagree, bad type
    ATALK_DROP_UNHANDLED, // well-formed, but nothing here serves it
    ATALK_DROP_TX, // one of ours that could not be transmitted
} atalk_drop_t;

void atalk_drop(atalk_conn_t *c, atalk_drop_t kind, const char *fmt, ...)
#ifdef __GNUC__
    __attribute__((format(printf, 3, 4)))
#endif
    ;

LOG_DECLARE_EVENT(atp_ev_treq);
LOG_DECLARE_EVENT(atp_ev_tresp);
LOG_DECLARE_EVENT(atp_ev_trel);
LOG_DECLARE_EVENT(atp_ev_tclose);
LOG_DECLARE_EVENT(nbp_ev_lookup);
LOG_DECLARE_EVENT(nbp_ev_reply);
LOG_DECLARE_EVENT(nbp_ev_register);
bool atp_log_on(void);
uint32_t log_atp(atalk_conn_t *c, int dir, unsigned src, unsigned dst, const uint8_t *buf, int len, uint32_t span,
                 uint32_t parent, bool retry);
void log_nbp(atalk_conn_t *c, int dir, unsigned src, unsigned dst, const uint8_t *buf, size_t len);
void atalk_log_settle(atalk_conn_t *c, uint32_t atp_span);
void atp_log_end_after(atalk_conn_t *c, int dir, unsigned src, unsigned dst, const uint8_t *hdr, uint32_t pkt,
                       uint32_t span, uint32_t parent, bool retry, int close, double delay_ns);
void atp_log_end_cb(void *source, uint64_t data);
void atp_log_ends_flush(atalk_conn_t *c);

#endif // ATALK_STACK_PRIVATE

#endif // APPLETALK_INTERNAL_H
