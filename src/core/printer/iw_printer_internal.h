// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// iw_printer_internal.h
// The ImageWriter's state and the device operations its object surface
// (iw_printer_class.c) drives; private to src/core/printer.

#ifndef IW_PRINTER_INTERNAL_H
#define IW_PRINTER_INTERNAL_H

#include "byteq.h"
#include "iw_interp.h"
#include "iw_printer.h"
#include "pdf_writer.h"
#include "printer_sink.h"
#include "scheduler.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Paper choices
typedef struct {
    const char *name;
    double width_in, height_in;
    double printable_in; // the carriage width
    double left_offset_in;
} iw_paper_t;

// The paper choices (iw_papers[iw_paper_count]); `paper` indexes them
extern const iw_paper_t iw_papers[];
extern const size_t iw_paper_count;
extern const char *const iw_paper_names[]; // their names, NULL-terminated

// The connection names, by iw_connection_t, NULL-terminated
extern const char *const iw_connection_names[];

// The buffer_model choices: the input buffer's size, 0 for unbounded
typedef struct {
    const char *name;
    uint32_t size;
} iw_buffer_model_t;
extern const iw_buffer_model_t iw_buffer_models[];
extern const size_t iw_buffer_model_count;
extern const char *const iw_buffer_model_names[]; // their names, NULL-terminated

// Settings a checkpoint carries as one block
typedef struct {
    iw_config_t icfg;
    uint8_t connection; // iw_connection_t
    uint8_t paper; // index into iw_papers[]
    bool capture;
    bool paper_out;
    bool panel_deselected; // the front panel's SELECT is off
    uint32_t idle_timeout_ms;
    uint8_t inks[4][3]; // Y, M, C, K ink colours
    uint8_t buffer_model; // index into iw_buffer_models[]
} iw_settings_t;

// Job and counter state a checkpoint carries as one block
typedef struct {
    bool job_active;
    uint32_t job_id; // the current (or last) job's number
    uint32_t jobs; // documents produced
    uint32_t pages; // pages in all documents
    uint64_t bytes; // input bytes received
    uint32_t last_job_pages;
    uint32_t last_pdf_crc;
    uint32_t last_pdf_len;
    char last_outcome[64];
    double last_rx_ns; // guest time of the last byte (idle timeout)
    uint32_t can_run; // consecutive CANs the parser took as commands
    uint8_t reply[16]; // bytes queued for the host (ESC ?, XON/XOFF)
    uint8_t reply_len, reply_pos;
    bool xoff_sent; // XON/XOFF: DC3 sent, DC1 owed
    bool buffer_full; // the simulated buffer is (nearly) full: busy
    uint32_t buffer_waits; // times the simulated buffer filled and the printer went busy
    uint64_t dropped; // bytes lost to a full buffer
    uint32_t buffer_peak; // the most bytes waiting at once, since the last job began
    char title[PRINTER_TITLE_MAX + 1]; // the current (or last) job's title
    uint32_t title_votes; // how far ahead that name is (job_retitle)
    int64_t drain_credit_ns; // print time available (negative: still printing what was taken)
    double drain_last_ns; // guest time the credit was last brought up to date
} iw_job_state_t;

struct iw_printer {
    struct scheduler *scheduler;
    sched_event_t ev_process, ev_idle, ev_reply; // its event types (scheduler handles)
    scc_t *scc; // where its replies go (the machine's connect)
    // Its two lines into each SCC port (scc.h, scc_port_peer_t): on the
    // port's cable, and ready to take data.  The levels are the printer's,
    // saved with it; a load restores them without calling the SCC.
    line_t present[2];
    line_t ready[2];
    iw_settings_t set;
    iw_job_state_t job;
    iw_interp_t interp;
    byteq_t input; // serial bytes not yet interpreted
    byteq_t capture; // this job's input, when capturing
    pdf_writer_t *pdf; // this job's document, from its first page
    char status[128]; // room for the job's title (PRINTER_TITLE_MAX)
    iw_title_fn title_fn; // the machine's title source, or NULL
    bool network; // the AppleTalk ImageWriter: always on LocalTalk, never serial
    struct object *object;
    // The job's log span, and the input count at its start (not saved: a
    // restore starts no span)
    uint32_t log_span;
    uint64_t log_bytes0;
};

// === Device operations (iw_printer.c) ===

// A printer, its node `node` when the build engine made it (object_claim);
// its serial port's SCC `scc` (NULL: connected later); `network` for the
// AppleTalk ImageWriter
iw_printer_t *iw_printer_new(struct object *node, struct scheduler *scheduler, scc_t *scc, bool network);

// Unplug the printer from its serial port (false) or plug it in (true)
void iw_printer_port_attach(iw_printer_t *p, bool attach);

// Move the printer to another connection; false when the model cannot use it
bool iw_printer_set_connection(iw_printer_t *p, iw_connection_t conn);

// Recompute what `status` says
void iw_printer_update_status(iw_printer_t *p);

// Drive the ready line from the printer's state
void iw_printer_update_ready(iw_printer_t *p);

// Apply the selected paper to the interpreter's page geometry
void iw_printer_apply_paper(iw_printer_t *p);

// Re-evaluate the simulated input buffer (busy or ready)
void iw_printer_check_buffer(iw_printer_t *p);

// Pick up queued input once the printer is ready again
void iw_printer_resume_input(iw_printer_t *p);

#endif // IW_PRINTER_INTERNAL_H
