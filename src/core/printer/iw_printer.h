// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// iw_printer.h
// The virtual ImageWriters: the machine's dot-matrix printer,
// `machine.imagewriter`, on a serial port (the guest's own ImageWriter
// driver talks to it through the SCC), and, independent of it, the AppleTalk
// ImageWriter, `appletalk.imagewriter`: an ImageWriter II with the LocalTalk
// Option card, always on the network (PAP) like the LaserWriter.  Whatever
// feeds it, the bytes go to one interpreter (iw_interp.h); a job ends when
// the input goes quiet (serial), at the PAP EOF (AppleTalk) or on eject(),
// and becomes one PDF handed to the platform's printer sink.

#ifndef IW_PRINTER_H
#define IW_PRINTER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "checkpoint.h"
#include "common.h"
#include "iw_interp.h"
#include "line.h"
#include "scc.h"

struct scheduler;
typedef struct iw_printer iw_printer_t;

// Where the printer is plugged in
typedef enum {
    IW_CONN_NONE = 0,
    IW_CONN_SERIAL_A, // SCC channel A: the Mac modem port, the Lisa's Serial A
    IW_CONN_SERIAL_B, // SCC channel B: the Mac printer port, the Lisa's Serial B
    IW_CONN_LOCALTALK, // the LocalTalk Option card (ImageWriter II only)
    IW_CONN_COUNT
} iw_connection_t;

// Where a job's title comes from: the name of the guest's foreground
// application as UTF-8 in `out` (`cap` bytes), false when there is none.
typedef bool (*iw_title_fn)(char *out, size_t cap);

// Build the machine's printer.
iw_printer_t *iw_printer_new(struct scheduler *scheduler, scc_t *scc);

// The printer as the build engine makes it (machine_build.h): a node of
// iw_printer_class with these parameters -- the serial printer, or the
// AppleTalk one.  Its cable is a connection (below).
typedef struct iw_printer_params {
    bool network;
} iw_printer_params_t;
struct class_desc;
extern const struct class_desc iw_printer_class;

// Connect the serial printer to the machine's SCC: where its replies go.
// The family joins it to both SCC ports itself (scc_set_port_peer with
// iw_printer_port_peer, and each port's two lines): which port it is on is
// the printer's saved connection.  The AppleTalk printer takes none.
void iw_printer_connect(iw_printer_t *p, scc_t *scc);
const scc_port_peer_t *iw_printer_port_peer(void);
line_t *iw_printer_present_line(iw_printer_t *p, unsigned int ch);
line_t *iw_printer_ready_line(iw_printer_t *p, unsigned int ch);

// The machine's title source (a Macintosh reads CurApName); jobs without
// one are titled "Print".
void iw_printer_set_title_source(iw_printer_t *p, iw_title_fn fn);

// The AppleTalk ImageWriter: an ImageWriter II with the LocalTalk Option
// card, published on the network from now on.  Built after the machine's
// AppleTalk connection; the newest one takes the card over (build, swap,
// destroy).
iw_printer_t *iw_printer_new_network(struct scheduler *scheduler);

// Load a saved printer over one as built (iw_printer_checkpoint's block):
// its settings, job, sheet and queued input, plugged into the saved port.
void iw_printer_load(iw_printer_t *p, checkpoint_t *cp);

// The machine configuration's serial printer, at a fresh boot: `model` powered
// on and plugged into `conn` (a serial port or none).  False when the
// combination is impossible: LocalTalk is the AppleTalk ImageWriter's.
bool iw_printer_install(iw_printer_t *p, iw_model_t model, iw_connection_t conn);

void iw_printer_delete(iw_printer_t *p);

void iw_printer_checkpoint(iw_printer_t *p, checkpoint_t *checkpoint);

// Bytes for the printer from the AppleTalk front end: interpreted now.
// A job starts with the first byte.
void iw_printer_feed(iw_printer_t *p, const uint8_t *data, size_t len);

// End the current job now (PAP EOF, eject()): the document goes to the sink.
void iw_printer_end_job(iw_printer_t *p);

// End a job that came over LocalTalk: as iw_printer_end_job, and when the
// job was cut off (`abandoned`) or printed nothing, the paper goes on to the
// next top of form, so the next job starts on a new page.
void iw_printer_end_network_job(iw_printer_t *p, bool abandoned);

// The AppleTalk ImageWriter, or NULL: the PAP server's ImageWriter
// personality prints on it.
iw_printer_t *iw_printer_localtalk(void);

// The network pulls the machine's AppleTalk ImageWriter when the machine is
// plugged in (machine_booted): the printer publishes its name then, never
// from its constructor or a load.  Later changes of its name or connection
// are run-time changes, which it pushes itself.  The plug-in is also carrier
// lost: a network job left open (restored mid-job) ends, abandoned.
void iw_printer_network_plug(void);

// Status for the PAP status word and the UI
bool iw_printer_paper_out(const iw_printer_t *p);
bool iw_printer_selected(const iw_printer_t *p);
bool iw_printer_sheet_feeder(const iw_printer_t *p);
bool iw_printer_busy(const iw_printer_t *p); // a job is in progress
const char *iw_printer_status(const iw_printer_t *p);
const char *iw_printer_name(const iw_printer_t *p);

// The ImageWriter's node in the machine's tree (its checkpoint block is keyed by
// the node's path, checkpoint_blocks.h).
struct object *iw_printer_object(iw_printer_t *self);

#endif // IW_PRINTER_H
