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

// ATP public API (implemented in appletalk.c)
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
// plus body).  Returns 0 on success, -1 if the stack is detached or the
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
// came in on (atalk_conn_pap).
typedef struct pap_printer pap_printer_t;
typedef struct pap_link pap_link_t;
pap_printer_t *atalk_printer_register(struct atalk_network *net);
pap_link_t *atalk_printer_link_new(struct atalk_conn *conn);
void atalk_printer_link_free(pap_link_t *link);
void atalk_printer_register_timers(struct atalk_conn *conn, pap_link_t *link);
void atalk_printer_link_unplug(pap_link_t *link);
void atalk_printer_link_down(pap_link_t *link);
pap_link_t *atalk_conn_pap(const struct atalk_conn *conn);

// === Advertised names of the host's services (appletalk_nbp_service.c) ====

struct atalk_nbp_entry; // appletalk.h's atalk_nbp_entry_t

// Advertise `object` as `type` on the host's `socket`, in zone "*", through
// *entry: registered, or renamed in place (atalk_nbp_publish).  0 or -1.
int atalk_nbp_publish_host(struct atalk_nbp_entry **entry, const char *object, const char *type, uint8_t socket);

// The one rename rule: `name` must pass atalk_nbp_name_check (`what` names
// it in the message) and, when the service is `published`, is advertised
// under it first -- "the name '...' is already taken on the network" when
// another entity holds it.  The caller stores the name only on 0; on -1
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

#endif // APPLETALK_INTERNAL_H
