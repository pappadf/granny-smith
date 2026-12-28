// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// appletalk.h
// Public interface for the AppleTalk networking protocol stack and the AFP
// file server that rides on it.
//
// The object-model surface built on top of this API is `appletalk` with its
// `stats` and `nbp`, `appletalk.afp`, `appletalk.printer`, and the
// program-linking layers `appletalk.adsp`, `.ppc` and `.aevt`, which own
// their subtrees.  Every call that can fail for a reason a user should see
// reports it through an `err`/`err_len` buffer, so the tree can surface the
// real message instead of "failed (see log)".

#ifndef APPLETALK_H
#define APPLETALK_H

// === Includes ===
// Only what the declarations below need: a wire-level public header does not
// drag the core's common.h or the platform layer into its consumers.
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// === Forward Declarations ===
typedef struct checkpoint checkpoint_t;
typedef struct scc scc_t;
typedef struct scheduler scheduler_t;

// === Table sizes ==============================================================
//
// The stack's tables, and the object-model collections that mirror them slot
// for slot, size themselves from these: each mirror had its own constant,
// equal by hand.
// NBP names this host registers.  Four are in use today, one each: the AFP
// server (AFPServer), the LaserWriter, the ImageWriter's LocalTalk card and
// the program-linking peer (PPCToolBox); the rest is headroom.
#define ATALK_NBP_MAX_ENTRIES  16
#define ATALK_ASP_MAX_SESSIONS 8 // ASP sessions (and AFP's session table)
#define ATALK_AFP_MAX_VOLUMES  8 // published AFP volumes

// === Stack-level state (object model: `appletalk`) ==========================

// Attach/detach the plugged-in machine's connection from the SCC link.
// Enabled by default; disabling makes the emulated machine behave as if
// nothing were on the network.  False, and the setter refused, while no
// machine is plugged in.
bool atalk_get_enabled(void);
int atalk_set_enabled(bool enabled, char *err, size_t err_len);

// Current LLAP node ID (0 while unassigned or nothing is plugged in).
unsigned atalk_node_id(void);

// Link- and transport-level counters of the plugged-in connection (object
// model: `appletalk.stats`); all zero while none is.
typedef struct {
    uint64_t llap_rx;
    uint64_t llap_tx;
    uint64_t elap_rx; // EtherTalk frames (DDP and AARP) from the machine's Ethernet port
    uint64_t elap_tx; // EtherTalk frames to it
    uint64_t malformed; // frames discarded as malformed, at any layer
    uint64_t unhandled; // well-formed frames nothing here serves
    uint64_t tx_dropped; // frames the stack gave up transmitting
    uint64_t ddp_in;
    uint64_t ddp_out;
    uint64_t atp_requests;
    uint64_t atp_retries;
    uint64_t nbp_packets;
} atalk_stats_t;

const atalk_stats_t *atalk_get_stats(void);

// === NBP names ================================================================
//
// NBP names travel in MacRoman, at most 32 bytes per field (Inside AppleTalk
// 7-4).  Every NBP interface here takes and returns them as UTF-8, converted
// at the NBP boundary: a name goes out as MacRoman, a name that comes in is
// handed on as UTF-8.  A name MacRoman cannot hold is refused, never sent as
// its UTF-8 bytes (which the Chooser would draw as "Caf√©").

#define ATALK_NBP_NAME_MAX 32 // MacRoman bytes per field
#define ATALK_NBP_TEXT_CAP (ATALK_NBP_NAME_MAX * 3 + 1) // the same field as UTF-8, NUL included

// Can `name` be published as an NBP field?  0 if so; otherwise a negative errno with the
// reason in `err`, naming the field as `what` ("server name").
int atalk_nbp_name_check(const char *what, const char *name, char *err, size_t err_len);

// === NBP registry views (object model: `appletalk.nbp`) =====================

typedef struct {
    char object[ATALK_NBP_TEXT_CAP];
    char type[ATALK_NBP_TEXT_CAP];
    char zone[ATALK_NBP_TEXT_CAP];
    unsigned socket;
    unsigned node;
    unsigned net;
} atalk_nbp_info_t;

int atalk_nbp_entry_max(void); // upper bound on the entry index
bool atalk_nbp_entry_in_use(int index);
bool atalk_nbp_entry_info(int index, atalk_nbp_info_t *out);

// === AFP volumes (object model: `appletalk.afp.volumes`) ====================
//
// A volume is a host directory published under an AFP name.  Slots are stable
// for the volume's lifetime; empty slots are holes in the collection.

// Publish `path` as the AFP volume `name`.  Returns the slot, or -1 with the
// reason written into `err`.
int atalk_afp_volume_add(const char *name, const char *path, char *err, size_t err_len);

// Withdraw a volume by name, closing its forks and flushing its catalog.
int atalk_afp_volume_remove(const char *name, char *err, size_t err_len);

int atalk_afp_volume_max(void);
int atalk_afp_volume_find(const char *name); // slot, or -1
bool atalk_afp_volume_in_use(int slot);
const char *atalk_afp_volume_name(int slot);
const char *atalk_afp_volume_path(int slot);
unsigned atalk_afp_volume_vol_id(int slot);
unsigned atalk_afp_volume_open_forks(int slot);
unsigned atalk_afp_volume_sessions_using(int slot);
unsigned atalk_afp_volume_catalog_generation(int slot);
unsigned atalk_afp_volume_cnid_count(int slot);

// === Further AFP servers (object model: `appletalk.remote`) =================
//
// The network's first file server is "Shared Folders" (`appletalk.afp`).  More
// can be added, each its own Chooser entry on its own ASP socket with its own
// volumes; server 0 is always the first.  Indices are 0..atalk_afp_server_max()-1.
int atalk_afp_server_add(const char *name, char *err, size_t err_len); // index, or a negative errno
int atalk_afp_server_remove(const char *name, char *err, size_t err_len);
// What atalk_afp_server_find returns when no server has the name.
#define AFP_SERVER_NONE (-1)

int atalk_afp_server_find(const char *name); // index, or AFP_SERVER_NONE
int atalk_afp_server_max(void);
const char *atalk_afp_server_name(int index); // NULL for an empty index

// === AFP server identity (object model: `appletalk.afp`) ====================

const char *atalk_afp_get_name(void);
int atalk_afp_set_name(const char *name, char *err, size_t err_len);

// Serving and advertising.  Turning the server off deregisters its NBP entry,
// warns and drops live sessions, and refuses new ones.
bool atalk_afp_get_enabled(void);
int atalk_afp_set_enabled(bool enabled, char *err, size_t err_len);

// The server message clients fetch with FPGetSrvrMsg.  Setting a non-empty
// message raises the ASP "server message available" attention.
const char *atalk_afp_get_message(void);
int atalk_afp_set_message(const char *message, char *err, size_t err_len);

// The AFP version strings we advertise and accept at login.
const char *const *atalk_afp_versions(int *count);

// Server-wide counters (object model: `appletalk.afp.stats`).
typedef struct {
    uint64_t commands_served;
    uint64_t bytes_read;
    uint64_t bytes_written;
    uint64_t errors;
    uint64_t open_forks;
} atalk_afp_stats_t;

const atalk_afp_stats_t *atalk_afp_get_stats(void);

// Per-result-code error tally.  `atalk_afp_error_code_at` walks the codes that
// have actually occurred, so the map the object model publishes stays small.
uint64_t atalk_afp_error_count(int32_t code);
int atalk_afp_error_code_at(int index, int32_t *out_code, uint64_t *out_count);
// Per-command success tally, walked the same way: the commands that have
// returned NoErr at least once, by name ("FPResolveID").
int atalk_afp_ok_command_at(int index, const char **out_name, uint64_t *out_count);

// === ASP sessions (object model: `appletalk.afp.sessions`) ==================

typedef struct {
    unsigned session_ref;
    unsigned client_node;
    unsigned socket;
    unsigned server_socket; // the server's socket: which file server the session is with
    char afp_version[24];
    unsigned open_forks;
    uint64_t idle_ns; // since the last packet from this client
} atalk_session_info_t;

// The ASP sessions of connection `conn` (none for NULL)
struct atalk_conn;
int atalk_asp_session_max(void);
bool atalk_asp_session_in_use(const struct atalk_conn *conn, int index);
bool atalk_asp_session_info(const struct atalk_conn *conn, int index, atalk_session_info_t *out);

// ASP Attention codes we raise (AFP_21_22 Table 1-7).
#define ATALK_ATTN_SHUTDOWN   0x8000u // shutdown, no message
#define ATALK_ATTN_SERVER_MSG 0x2000u // a server message is available

// === The ImageWriter's LocalTalk Option card (appletalk_imagewriter.c) ======
//
// The AppleTalk ImageWriter (iw_printer.h, `machine.appletalk.printer`), a part
// of every machine with AppleTalk, publishes itself on the network: NBP
// `<name>:ImageWriter@*`, a PAP server feeding each job to the printer.

// Publish (true) or withdraw (false) the card's NBP entry; a connection in
// progress is closed on withdrawal.  A negative errno when the network is down or the name
// is taken.
int atalk_imagewriter_publish(bool on);

// The `appletalk` object at the root (NULL before the network is up): the
// AppleTalk ImageWriter, a part of each machine, attaches under it.
struct object *atalk_object(void);
// The protocol objects records name as their source: appletalk.llap,
// appletalk.atp, appletalk.asp, appletalk.nbp, appletalk.afp, appletalk.printer
// (NULL before atalk_install_objects)
struct object *atalk_llap_object(void);
struct object *atalk_atp_object(void);
struct object *atalk_asp_object(void);
struct object *atalk_nbp_object(void);
struct object *atalk_afp_object(void);
struct object *atalk_printer_object(void);

// The link as the build engine makes it (machine_build.h): `appletalk`, a
// node of atalk_link_class, no parameters; its AppleTalk ImageWriter is its
// child `printer`.  Its machine connects it to the SCC's LocalTalk channel
// (atalk_conn_set_scc).
struct class_desc;
extern const struct class_desc atalk_link_class;
// The NBP object name ("Virtual ImageWriter"); renaming re-publishes.  The
// name follows NBP's rule (atalk_nbp_name_check); -1 with `err` saying why.
const char *atalk_imagewriter_name(void);
int atalk_imagewriter_set_name(const char *name, char *err, size_t err_len);

// === Printer (object model: `appletalk.printer`) ============================

bool atalk_printer_get_enabled(void);
const char *atalk_printer_get_name(void);
int atalk_printer_set_enabled(bool enabled, char *err, size_t err_len);
int atalk_printer_set_name(const char *name, char *err, size_t err_len);

// The PAP status string as the workstation reads it.
const char *atalk_printer_get_status(void);

// True when the build links the PostScript interpreter (PLATEN=1); then a
// job produces a PDF through the platform sink and the capture is optional.
bool atalk_printer_has_interpreter(void);

// Whether each job's PostScript is also handed to the platform, as it was
// sent (printer_sink_capture): a .ps beside the PDF, or a download.
bool atalk_printer_get_capture(void);
void atalk_printer_set_capture(bool enabled);

// Printer counters (object model: `appletalk.printer.stats`) -- what a
// script needs to see that a job happened, how big it was and what became of
// it; the printer published two attributes and nothing else.
typedef struct {
    uint64_t jobs; // jobs that ran to their end
    uint64_t aborts; // jobs cut off: timeout, too large, closed early
    uint64_t bytes; // PostScript bytes received
    uint64_t captures; // captures handed to the platform
    uint64_t last_capture; // bytes in the last of them
} atalk_printer_stats_t;

const atalk_printer_stats_t *atalk_printer_get_stats(void);

// Documents produced, and the page count and outcome of the last finished
// job ("" before any; "ok"; "error: <name> in <command>"; "budget").
uint32_t atalk_printer_documents(void);
uint32_t atalk_printer_last_pages(void);
const char *atalk_printer_last_outcome(void);

// The printer (laserwriter_job.h, "The printer"): jobs it has
// served since it was created, and of those, jobs exitserver made permanent.
uint32_t atalk_printer_interpreter_jobs(void);
uint32_t atalk_printer_interpreter_permanent_jobs(void);

// Power-cycles the printer: a PAP session in progress is closed and its job
// abandoned, and the next job starts on a new interpreter.  Configuration
// (name, enabled, capture) and the advertisement are untouched.  Nonzero,
// with the reason in `err`, when the build has no interpreter.
int atalk_printer_restart(char *err, size_t err_len);

// === NBP (Name Binding Protocol) ===

// NBP service publication helpers.
// Server/printer modules use these to expose NVEs without touching the core NBP tables.
typedef struct atalk_nbp_entry atalk_nbp_entry_t; // opaque handle returned on registration

typedef struct {
    const char *object; // required, UTF-8, at most 32 MacRoman characters
    const char *type; // required, UTF-8, at most 32 MacRoman characters
    const char *zone; // optional, defaults to "*"
    uint8_t socket; // required destination socket
    uint8_t node; // optional, defaults to ATALK_HOST_NODE
    uint16_t net; // optional, defaults to 0 (unknown)
} atalk_nbp_service_desc_t;

// Advertise `desc` through `*entry`: registered when *entry is NULL, updated in
// place otherwise.  All or nothing: on failure -- the name is taken, the table
// is full -- *entry and what it advertises are unchanged, so a service that
// publishes a new name before storing it keeps the old one whole.  Renames
// used to store the new name first (AFP, the printer: the tree showed a name
// nobody could look up) or withdraw first (PPC: the port vanished).  0, or a negative errno
// with nothing changed.
int atalk_nbp_publish(atalk_nbp_entry_t **entry, const atalk_nbp_service_desc_t *desc);

// Withdraw *entry, if published, and clear it.
void atalk_nbp_withdraw(atalk_nbp_entry_t **entry);

// Look an entity pattern up on the network.  `object` and `type` may use the
// NBP wildcards ("=" matches everything, "≈" any run of characters); replies are delivered to `cb` one
// tuple at a time as they arrive, so the caller must run the scheduler before
// expecting results.  One lookup is outstanding at a time: issuing another
// replaces it.  Returns 0 if the request went out; -1 if not, as for a
// pattern MacRoman cannot hold.
typedef void (*atalk_nbp_reply_fn)(void *ctx, const atalk_nbp_info_t *info);
struct atalk_conn;
int atalk_nbp_lookup(struct atalk_conn *conn, const char *object, const char *type, const char *zone,
                     uint8_t reply_socket, atalk_nbp_reply_fn cb, void *ctx);
void atalk_nbp_lookup_cancel(struct atalk_conn *conn);

// === Lifecycle ===
//
// The network is host state, one per process: the LocalTalk cable and the
// nodes the emulator puts on it -- the AFP file server with its shares, the
// LaserWriter, the "gs-host" program-linking peer -- with their NBP names and
// the `appletalk` object tree.  appletalk_network_init creates it at startup,
// and with it each node's part, which the network owns (atalk_network_t);
// no machine creates, tears down, carries or checkpoints it.
//
// Nor does anything persist it: the network's settings (shares added or
// removed, the printer's name and enabled state, the peer) last as long as
// the process.  On the web a page reload starts a new process, and the
// network comes back with only the default share the platform publishes at
// startup (system_set_default_share); a checkpoint restored there plugs its
// machine into that network, not the one it was saved beside.
//
// A machine is plugged into it through its connection (config_t.atalk),
// which its substrate constructs with the network as an argument when it
// builds the SCC.  The connection holds what exists only between the network
// and that one Mac: the link's state and counters, LLAP timing, ATP
// transactions, and the ASP / AFP / ADSP / PPC / PAP sessions with it, their
// open forks, enumeration snapshots and Apple-event traffic and counters.
// Only the link's settings, its counters and the session and ATP
// transaction numbering go into a checkpoint; the sessions never do.
//
// The network has one cable.  A connection is built off it and plugged in
// when its machine becomes the active one (system_install), which unplugs
// whichever was.  To the restored or new Mac every node has restarted: the
// servers have no sessions with it, and the LaserWriter has restarted, so no
// print job runs on from one machine into the next (the nodes keep their
// configuration: shares, names, settings).  Deleting
// a connection unplugs it only if it is the one on the cable, so a machine
// whose build failed was never plugged in and leaves nothing to unplug.
typedef struct atalk_network atalk_network_t;
typedef struct atalk_conn atalk_conn_t;

// Create the network (once; later calls return it).  Called from system_init.
atalk_network_t *appletalk_network_init(void);
// The network, or NULL before appletalk_network_init.
atalk_network_t *appletalk_network(void);

// Construct a machine's connection on `scc` and `scheduler`, not plugged in;
// its timers are registered with `scheduler`.
atalk_conn_t *atalk_conn_new(atalk_network_t *network, scheduler_t *scheduler, scc_t *scc);
// Connect the link to the SCC's LocalTalk channel (atalk_link_class).
void atalk_conn_set_scc(atalk_conn_t *c, scc_t *scc);
// Load a saved connection over one as built: the link's enabled flag and
// counters, the next session reference and the ATP TID cursor.  It comes
// back with no sessions -- to the guest, the server has restarted.
void atalk_conn_load(atalk_conn_t *c, checkpoint_t *checkpoint);

// Write the connection's block (checkpoint_blocks.h).
void atalk_conn_checkpoint(const atalk_conn_t *conn, checkpoint_t *checkpoint);

// === EtherTalk: a machine's Ethernet port ===================================
//
// A machine whose Ethernet controller is cabled to the network attaches its
// port to its connection: the network sends frames to the machine through
// `to_nic` (the controller's receive link, ether_common.h: an 802.3 frame,
// destination address first, no FCS), and the controller transmits into
// atalk_conn_ether_link -- the same cable, the other direction.  The
// network speaks EtherTalk Phase 2 there: ELAP (802.2 LLC/SNAP, protocol
// $809B) carrying extended DDP, and AARP ($80F3) to resolve and defend the
// host's AppleTalk address.  With no router on the cable the guest keeps an
// address in the startup range, and the host takes its node on the guest's
// network.  NULL detaches the port.
struct ether_link;
void atalk_conn_attach_ether(atalk_conn_t *conn, const struct ether_link *to_nic);
// The link a controller transmits into (atalk_conn_ether_input).
struct ether_link atalk_conn_ether_link(atalk_conn_t *conn);
// A frame the machine's controller transmitted; only the plugged-in,
// enabled connection acts on it.
void atalk_conn_ether_input(atalk_conn_t *conn, const uint8_t *frame, size_t len);
// The host's Ethernet station address on that cable.
#define ATALK_HOST_MAC_INIT {0x02, 0x00, 0x00, 0x47, 0x53, 0x21}

// Put `conn` on the cable, unplugging whichever connection is there.
void atalk_conn_plug(atalk_conn_t *conn);

// Destroy a machine's connection (machine teardown).  Closes its sessions if
// it is plugged in; the network is untouched.
void atalk_conn_delete(atalk_conn_t *conn);

// The AFP server's network hook (appletalk_network_init): make the server,
// register it as ASP's client and publish its NBP advertisement.  The network
// owns what it returns.
typedef struct afp_server afp_server_t;
afp_server_t *atalk_server_init(void);

struct object; // `node`: the one the build engine made, or NULL (object_claim)
// Put the machine's link in its tree as `appletalk` under `parent` (class
// atalk_link); its checkpoint part is keyed by the node's path.
struct object *atalk_conn_attach_object(struct object *node, atalk_conn_t *c, struct object *parent);

#endif // APPLETALK_H
