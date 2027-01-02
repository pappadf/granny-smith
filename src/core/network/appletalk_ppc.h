// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// appletalk_ppc.h
// The PPC Toolbox session layer: a host program-linking port advertised over
// NBP, guest-mode sessions in both directions over ADSP, and the port browse
// that finds what a guest has to offer.
//
// Coding reference: docs/internals/core/network/ppc_appleevents.md §2 (record layouts),
// §3 (discovery), §4 (the session layer).  Its only client is the Apple event
// layer in appletalk_aevt.c.

#ifndef APPLETALK_PPC_H
#define APPLETALK_PPC_H

#include "appletalk.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// === Forward declarations ===
struct object;
typedef struct ppc_session ppc_session_t;

// === Constants (ppc_appleevents.md §2, §3.2) ==================================

#define PPC_NBP_TYPE      "PPCToolBox"
#define PPC_HOST_SOCKET   130 // our connection-listening socket
#define PPC_CLIENT_SOCKET 131 // the socket our outgoing connections use

#define PPC_PORT_REC_SIZE        72
#define PPC_LOCATION_SIZE        104
#define PPC_PORT_INFO_SIZE       74
#define PPC_SESSION_REQUEST_SIZE 290
#define PPC_ANSWER_SIZE          8
#define PPC_LIST_REQUEST_SIZE    114
#define PPC_LIST_TRAILER_SIZE    6
#define PPC_BLOCK_HEADER_SIZE    12

#define PPC_MAX_SESSIONS 8
#define PPC_MAX_PORTS    32
#define PPC_MAX_MESSAGE  32768 // largest reassembled message block we accept

// Rejection reasons (§4.2).
#define PPC_REJECT_PORT_NOT_SHARED 1
#define PPC_REJECT_UNKNOWN_PORT    2
#define PPC_REJECT_UNKNOWN_USER    3
#define PPC_REJECT_BAD_PASSWORD    4
#define PPC_REJECT_NOT_LISTENING   5
#define PPC_REJECT_GUESTS_REFUSED  6
#define PPC_REJECT_LINKING_OFF     7

typedef enum {
    PPC_SESSION_FREE = 0,
    PPC_SESSION_CONNECTING, // ADSP open dialog in flight
    PPC_SESSION_REQUESTED, // session request written, awaiting the answer
    PPC_SESSION_OPEN, // message blocks may flow
    PPC_SESSION_FAILED,
} ppc_session_state_t;

extern const char *const PPC_SESSION_STATE_NAMES[];
#define PPC_SESSION_STATE_COUNT 5

// One port discovered on the network (§4.6).
typedef struct {
    char name[ATALK_NBP_TEXT_CAP]; // UTF-8 (MacRoman on the wire)
    char type[ATALK_NBP_TEXT_CAP];
    char machine[ATALK_NBP_TEXT_CAP]; // the NBP object name of the machine holding it, UTF-8
    uint8_t node;
    uint8_t socket;
    bool auth_required;
} ppc_port_info_t;

// === Session client interface ===============================================

typedef struct {
    // The far side accepted: message blocks may now be written.
    void (*on_ready)(void *ctx, ppc_session_t *s);
    // The session will not happen, or has ended badly.  `reason` is a phrase.
    void (*on_failed)(void *ctx, ppc_session_t *s, const char *reason);
    // A complete message block arrived (§4.7).
    void (*on_block)(void *ctx, ppc_session_t *s, uint32_t creator, uint32_t type, uint32_t user_data,
                     const uint8_t *payload, int len);
    void (*on_closed)(void *ctx, ppc_session_t *s);
    // Optional: every block written on the session has been acknowledged by
    // the far side (nothing queued, nothing in flight).
    void (*on_sent)(void *ctx, ppc_session_t *s);
} ppc_client_t;

// === Lifecycle ==============================================================

// PPC's part of a machine's connection (atalk_conn_t): the sessions with that
// Mac and what a browse of it found.  Every operation names the link it acts
// on; the object tree shows the plugged-in connection's.  A new link listens
// for guest sessions on its connection's ADSP stack while the host port is
// published (the connection's ADSP link is made first).
// atalk_ppc_link_unplug, when the connection is unplugged, drops its sessions
// and browse results.
typedef struct ppc_link ppc_link_t;

struct atalk_conn;
ppc_link_t *atalk_ppc_link_new(struct atalk_conn *conn);
void atalk_ppc_link_free(ppc_link_t *link);
void atalk_ppc_link_unplug(ppc_link_t *link);

// Once, when the network comes up: make PPC's part of the network, the host
// port (named PPC_HOST_PORT_DEFAULT, not yet published), which the network
// owns.
#define PPC_HOST_PORT_DEFAULT "gs-host"
typedef struct ppc_host ppc_host_t;
ppc_host_t *atalk_ppc_init(void);

// Publish (or withdraw) the host port; a NULL or empty name keeps the
// current one.  Registering it puts the NBP entity on the network and starts
// accepting guest sessions on PPC_HOST_SOCKET, on every connection.
int atalk_ppc_set_host_port(const char *name, bool enabled, char *err, size_t err_len);
const char *atalk_ppc_host_port_name(void);
bool atalk_ppc_host_port_enabled(void);

// Where inbound events go.  Set once by the Apple event layer.
void atalk_ppc_set_inbound_client(const ppc_client_t *client, void *ctx);

// === Browse (§3, §4.6) ======================================================

// Kick off a fresh discovery: NBP lookup for PPC machines, then a list-ports
// exchange with each.  Non-blocking — results land in the port table as the
// guest answers, so the caller runs the scheduler and reads it afterwards.
// A link off the cable, or detached from it, cannot browse.
int atalk_ppc_browse(ppc_link_t *link, char *err, size_t err_len);

int atalk_ppc_port_count(const ppc_link_t *link);
bool atalk_ppc_port_info(const ppc_link_t *link, int index, ppc_port_info_t *out);
// What atalk_ppc_port_find returns when no port has the name.
#define PPC_PORT_NONE (-1)

// The first port of that name on `machine`, or on any machine when `machine`
// is NULL or empty: its index, or PPC_PORT_NONE.
int atalk_ppc_port_find(const ppc_link_t *link, const char *machine, const char *name);
bool atalk_ppc_browse_in_flight(const ppc_link_t *link);

// === Sessions ===============================================================

// Open a guest session to a discovered port.  `machine` says whose (NULL or
// empty: the only machine that has it).  Returns NULL with a reason in `err`
// when the port is unknown, when several machines have it and none is named,
// or when no session slot is free.  The session is
// not usable until `on_ready` fires.
ppc_session_t *atalk_ppc_open(ppc_link_t *link, const char *machine, const char *port_name, const ppc_client_t *client,
                              void *ctx, char *err, size_t err_len);

// Write one message block (§4.7).  Returns 0 on success.  A block larger than
// the ADSP send queue is streamed into it as the far side acknowledges what
// went before; until it is all queued the session takes no other block.
int atalk_ppc_send_block(ppc_session_t *s, uint32_t creator, uint32_t type, uint32_t user_data, const uint8_t *payload,
                         int len);

void atalk_ppc_close(ppc_session_t *s, const char *reason);
void atalk_ppc_close_all(ppc_link_t *link, const char *reason);

// Accessors for the object model.
ppc_session_t *atalk_ppc_session_at(ppc_link_t *link, int slot);
// The connection the session is on.
struct atalk_conn *atalk_ppc_session_conn(const ppc_session_t *s);
ppc_session_state_t atalk_ppc_session_state(const ppc_session_t *s);
bool atalk_ppc_session_initiator(const ppc_session_t *s);
const char *atalk_ppc_session_port(const ppc_session_t *s);
uint8_t atalk_ppc_session_peer_node(const ppc_session_t *s);
uint64_t atalk_ppc_session_bytes_in(const ppc_session_t *s);
uint64_t atalk_ppc_session_bytes_out(const ppc_session_t *s);
uint32_t atalk_ppc_session_id(const ppc_session_t *s);

// === Object model ===========================================================

// Attaches `ppc` under `appletalk`, once, after atalk_ppc_init.
void atalk_ppc_install_objects(struct object *parent);

#endif // APPLETALK_PPC_H
