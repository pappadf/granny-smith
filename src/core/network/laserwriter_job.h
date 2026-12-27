// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// laserwriter_job.h
// The PostScript side of the emulated LaserWriter: one interpreter job per
// EOF-delimited PAP job, on the network's printer, run by
// EfterScript's platen library behind a laserwriter_transport (in this
// process for headless, in a Web Worker for the browser).  Everything is asynchronous: the PAP layer
// (appletalk_printer.c) issues begin / feed / finish and hears back through
// a listener; the platform supplies the sink that keeps the document.
// The interpreter is linked only with PLATEN=1 (GS_PLATEN).  Without it the
// same entries are a spooler's (laserwriter_job.c, "The spool-only
// printer"): it answers the driver's queries from their DSC comments, raises
// the same events, and the job's PostScript (the PAP layer's capture) is its
// only output; laserwriter_job_available() reports false.

#ifndef LASERWRITER_JOB_H
#define LASERWRITER_JOB_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "laserwriter_transport.h" // LASERWRITER_OUTPUT_MAX
#include "printer_sink.h" // printer_document_t, PRINTER_TITLE_MAX

// === Constants ===

// The device the interpreter presents.  Seeded as statusdict identity
// entries, which platen also mirrors into systemdict, so the two agree;
// the prelude (laserwriter_prelude.ps) defines everything else.
//
// The product deliberately does NOT begin with "LaserWriter".  Apple's
// drivers key their native-code paths off exactly that prefix: the
// AppleDict prologue computes
//     LW = statusdict/product get (LaserWriter) anchorsearch ...
// and a non-zero LW makes the driver download 68000 code for the
// printer's own processor through `eexec` + `cexec` (System 7.1's
// LaserWriter 7.1.2 does this for its smoothing procedures).  We are a
// software interpreter with no such processor, so we answer LW = 0 and
// the driver sends the generic PostScript path instead.
#define LASERWRITER_PRODUCT  "EfterScript LaserWriter"
#define LASERWRITER_VERSION  "47.0"
#define LASERWRITER_REVISION "0"

// Longest job name kept from the driver's %%Title: comment: the one printer
// title limit (printer_sink.h).
#define LASERWRITER_TITLE_MAX PRINTER_TITLE_MAX

// === Type Definitions ===

// What the bridge tells the PAP layer, always from a scheduler event or a
// poll — never from inside a begin / feed / finish call.
typedef enum {
    LASERWRITER_EVENT_OPENED = 0, // the job takes data: the first SendData may go out
    LASERWRITER_EVENT_FED, // the last feed is acknowledged; its output is readable
    LASERWRITER_EVENT_FINISHED, // the job is over: output readable, document counted
    LASERWRITER_EVENT_FAILED // the job is gone (open refused, feed or finish failed,
                             //   interpreter lost); `detail` says why
} laserwriter_event_t;

typedef void (*laserwriter_listener_t)(laserwriter_event_t event, const char *detail, void *ctx);

// === Operations ===

// True when the interpreter is linked in (PLATEN=1); false for the spooler.
bool laserwriter_job_available(void);

// Installs the PAP layer's listener (once).
void laserwriter_job_set_listener(laserwriter_listener_t fn, void *ctx);

// Register the bridge's and the transport's timers with `conn`'s machine's
// scheduler.  Called from atalk_printer_register_timers each time a machine's
// connection is built, so a checkpoint restore finds them (atalk_timer_t).
struct atalk_conn;
void laserwriter_job_register_timers(struct atalk_conn *conn);

// Starts the job for PAP job `job_id` on the printer (created
// from the identity and prelude on its first job), opened through the
// transport.  Returns false when the request could not be issued;
// otherwise OPENED or FAILED follows.  A job still held is abandoned first.
// The job runs on `conn`'s clock: the connection of the session that sent it.
bool laserwriter_job_begin(struct atalk_conn *conn, uint32_t job_id);

// The connection the current (or last) job runs on, whose clock paces the
// transport; NULL when none.
struct atalk_conn *laserwriter_job_conn(void);

// `conn` is leaving the cable: a job on it no longer has a clock.
void laserwriter_job_unplug(struct atalk_conn *conn);

// True between begin and FINISHED / FAILED / abort.
bool laserwriter_job_active(void);

// True once OPENED arrived and no feed or finish is outstanding: the PAP
// layer may read the next SendData's worth of data.
bool laserwriter_job_ready(void);

// True while the finish awaits FINISHED: the whole program is with the
// interpreter, so the job can outlive its connection (appletalk_printer.c
// keeps it when the workstation closes right after its EOF).
bool laserwriter_job_finishing(void);

// Feeds `len` bytes of the program (at most one flow quantum) that answered
// SendData `sequence`.  FED follows; output produced by the feed waits for
// laserwriter_job_read_output.  False when not issued (not ready).
bool laserwriter_job_feed(uint32_t sequence, const uint8_t *data, size_t len);

// Copies pending program output (replies and error reports, in the order
// each channel produced them) into `buf`, at most `cap`; returns the count,
// 0 when nothing is pending.  Call until it returns 0.
size_t laserwriter_job_read_output(uint8_t *buf, size_t cap);

// Drops pending program output unread (a job that finished after its
// connection closed has no reader; the next job's must not see it).
void laserwriter_job_discard_output(void);

// End of data: the program runs to completion; FINISHED follows, after the
// document went to the platform sink and the counters moved.  False when
// not issued (not ready).
bool laserwriter_job_finish(void);

// Frees the job without finishing (the connection went away mid-job).
void laserwriter_job_abort(void);

// Writes the PAP status text for the current state into `out`: idle,
// starting up (open outstanding), busy with the job name, or printing with
// the page count.
void laserwriter_job_status(char *out, size_t cap);

// Pages shown so far by the running job (as of the last acknowledgement).
uint32_t laserwriter_job_pages(void);

// Observability for the object model: documents produced, pages and outcome
// of the last finished job ("" before any job; "ok"; "error: <name> in
// <command>"; "budget"; "failed: <reason>").
uint32_t laserwriter_job_documents(void);
uint32_t laserwriter_job_last_pages(void);
const char *laserwriter_job_last_outcome(void);

// === The printer ===
//
// The interpreter jobs run on is the LaserWriter's: every job starts from its
// state and is reverted at its end, except what the job made permanent with
// exitserver or startjob, which every later job inherits -- the way a
// LaserWriter keeps a downloaded procset until it is switched off.  The
// printer is a node on the network, not part of a Mac: machine.restart and
// machine.reset leave it as it is.  appletalk.printer.restart() replaces it,
// and so does a change of machine (machine.boot, a checkpoint load), so a
// job never runs on from one machine to the next.  The printer is named by a process-unique id, and its
// interpreter is created on its first job, so a session that never prints
// costs nothing.

// Ends the current printer: abandons its job, has the transport free the
// interpreter, and starts the next job on a new printer.
void laserwriter_printer_retire(void);

// Jobs the current printer has served since it was created, and of those,
// the jobs whose replies carried exitserver's acknowledgement
// ("%%[exitserver: permanent state may be changed]%%").  startjob writes no
// acknowledgement and is not counted.
uint32_t laserwriter_printer_jobs(void);
uint32_t laserwriter_printer_permanent_jobs(void);

// A finished document goes to printer_sink_document (printer_sink.h) as
// printer "LaserWriter" with no file-name prefix: headless writes
// <print-dir>/<job>-<title>.pdf.  The browser never sees the bytes there
// (its worker posts the PDF to the page), so the sink is not called there.
// A job's PostScript as the workstation sent it (appletalk.printer.capture)
// goes to printer_sink_capture as <job>.ps when the job ends.

#endif // LASERWRITER_JOB_H
