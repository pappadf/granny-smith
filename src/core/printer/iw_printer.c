// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// iw_printer.c
// The virtual ImageWriter device: configuration, connection, jobs, the
// object model and the checkpoint.  See iw_printer.h.
//
// Serial bytes arrive synchronously inside the guest's write to the SCC's
// data register (the SCC transmits instantly), so the port callback only
// queues them; a scheduler event ~1 ms of guest time later runs the
// interpreter over what has arrived.  A job ends after `idle_timeout_ms` of
// guest time with no input -- many drivers never send a final form feed --
// so everything is guest-time driven and a checkpoint restores to the same
// state.

#include "iw_printer.h"
#include "description.h"
#include "system_internal.h" // config_t: the machine a build constructs into

#include "appletalk.h"
#include "byteq.h"
#include "checkpoint.h"
#include "codec.h"
#include "iw_interp.h"
#include "log.h"
#include "machine_profile.h"
#include "object.h"
#include "pdf_writer.h"
#include "printer_sink.h"
#include "scheduler.h"
#include "system.h"
#include "value.h"
#include "vfs.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

LOG_CLASS(imagewriter, .role = "printer");

// A job is a span (log.h), from its first byte to its end
LOG_EVENT_EX(iw_ev_job_begin, imagewriter, 3, "job_begin", LOG_BEGIN, (.doc = "A print job started"),
             "job {job} '{title}' started", F_U32(job), F_STR(title))
LOG_EVENT_EX(iw_ev_job_end, imagewriter, 3, "job_end", LOG_END, (.doc = "A print job ended: pages and bytes"),
             "job {job} ended: {pages} pages, {bytes} bytes", F_U32(job), F_U32(pages), F_U64(bytes))

// Input waiting for the interpreter: far more than any serial stream
// accumulates in a millisecond, bounded so a runaway guest cannot exhaust
// memory
#define IW_INPUT_MAX (4u * 1024u * 1024u)
// A job's captured input (the `capture` switch)
#define IW_CAPTURE_MAX (32u * 1024u * 1024u)
// Guest time from the first queued byte to its interpretation
#define IW_PROCESS_DELAY_NS 1000000ull
// Guest time between the bytes of a reply (looks like a serial line, not a burst)
#define IW_REPLY_BYTE_NS 1000000ull
// A run of this many CANs, each taken by the parser as a command (not as
// graphics data or an argument), starts a new job (the Lisa Office System
// opens every job with one)
#define IW_CAN_JOB_RUN 16
// Simulated input buffer (`buffer_model`): the printer goes busy when fewer
// than FULL bytes are free and ready again once RESUME bytes are -- 30 and
// 100 with the DTR protocol, 266 and 337 with XON/XOFF (ImageWriter User's
// Manual, Part I, the data protocols) -- and prints what it holds at a rough
// print speed, checked every DRAIN_TICK
#define IW_DTR_FULL_FREE   30u
#define IW_DTR_RESUME_FREE 100u
#define IW_XON_FULL_FREE   266u
#define IW_XON_RESUME_FREE 337u
#define IW_DRAIN_TICK_NS   10000000ll
#define IW_DEFAULT_IDLE_MS 5000u

// Paper choices
typedef struct {
    const char *name;
    double width_in, height_in;
    double printable_in; // the carriage width
    double left_offset_in;
} iw_paper_t;

static const iw_paper_t papers[] = {
    {"fanfold-letter", 8.5,  11.0,  8.0,  0.25 },
    {"letter",         8.5,  11.0,  8.0,  0.25 },
    {"a4",             8.27, 11.69, 8.0,  0.135},
    {"legal",          8.5,  14.0,  8.0,  0.25 },
    {"fanfold-15in",   14.0, 11.0,  13.6, 0.2  },
};
#define N_PAPERS (sizeof(papers) / sizeof(papers[0]))

static const char *const connection_names[IW_CONN_COUNT] = {"none", "serial-a", "serial-b", "localtalk"};

// The buffer_model choices: the input buffer's size, 0 for unbounded
static const struct {
    const char *name;
    uint32_t size;
} buffer_models[] = {
    {"unlimited", 0    },
    {"2k",        2048 },
    {"32k",       32768},
};
#define N_BUFFER_MODELS (sizeof(buffer_models) / sizeof(buffer_models[0]))

// Settings a checkpoint carries as one block
typedef struct {
    iw_config_t icfg;
    uint8_t connection; // iw_connection_t
    uint8_t paper; // index into papers[]
    bool capture;
    bool paper_out;
    bool panel_deselected; // the front panel's SELECT is off
    uint32_t idle_timeout_ms;
    uint8_t inks[4][3]; // Y, M, C, K ink colours
    uint8_t buffer_model; // index into buffer_models[]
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

// The printer on LocalTalk: the AppleTalk ImageWriter
static iw_printer_t *g_localtalk;
// The machine's AppleTalk ImageWriter, once built: what the network pulls
// when the machine is plugged in (iw_printer_network_plug)
static iw_printer_t *g_network;

const class_desc_t iw_printer_class;
static void process_event(void *source, uint64_t data);
static void idle_event(void *source, uint64_t data);
static void reply_event(void *source, uint64_t data);

// Whether this printer has an event of type `ev` (one of its own) queued
static bool pending(const iw_printer_t *p, sched_event_t ev) {
    return has_event(p->scheduler, ev);
}
static void update_ready(iw_printer_t *p);
static void interpret(iw_printer_t *p, const uint8_t *data, size_t len);
static void flush_input(iw_printer_t *p);
static void drain(iw_printer_t *p);
static void check_buffer(iw_printer_t *p);

// Deselected at the front panel or out of paper: the printer stops printing.
// What it has already received stays in its buffer, and the job waits.
static bool paused(const iw_printer_t *p) {
    return p->set.panel_deselected || p->set.paper_out;
}

// The simulated input buffer's size, 0 when unbounded
static uint32_t buffer_size(const iw_printer_t *p) {
    return buffer_models[p->set.buffer_model].size;
}

// --- Names ---------------------------------------------------------------------

// The AppleTalk ImageWriter is a printer of its own beside a serial
// ImageWriter II, with its own job numbers: its documents carry its own
// name, so two first documents are not both "imagewriter2-00001-...".
const char *iw_printer_name(const iw_printer_t *p) {
    if (p->network)
        return "AppleTalk ImageWriter";
    return p->set.icfg.model == IW_MODEL_IW1 ? "ImageWriter" : "ImageWriter II";
}

static const char *printer_slug(const iw_printer_t *p) {
    if (p->network)
        return "appletalk-imagewriter";
    return p->set.icfg.model == IW_MODEL_IW1 ? "imagewriter" : "imagewriter2";
}

// Whether the job has put anything on paper: a sheet, or marks on the
// current page or line.  A job before that may be the driver's status
// query (its lone `ESC ?`), which ends with no document.
static bool job_printed(const iw_printer_t *p) {
    return p->pdf || iw_page_marked(&p->interp.page) || p->interp.st.n_marks;
}

// --- Status --------------------------------------------------------------------

// Recompose the status text and tell the platform when it changed.
static void update_status(iw_printer_t *p) {
    char s[sizeof(p->status)];
    if (p->set.paper_out)
        snprintf(s, sizeof(s), "status: out of paper");
    else if (p->set.panel_deselected || !p->interp.st.selected)
        snprintf(s, sizeof(s), "status: deselected");
    else if (!p->job.job_active || !job_printed(p))
        // Idle until the job prints: a query job would otherwise flash
        // "printing" and then go back to idle without a document.
        snprintf(s, sizeof(s), "status: idle");
    else if (strcmp(p->job.title, "Print") != 0 && !strchr(p->job.title, ';'))
        // The job's name, as the LaserWriter's status gives it (not the
        // stand-in title, nor one the "; " separators would split)
        snprintf(s, sizeof(s), "status: printing; job: %s; page: %u", p->job.title,
                 (unsigned)p->interp.st.pages_done + 1);
    else
        snprintf(s, sizeof(s), "status: printing; page: %u", (unsigned)p->interp.st.pages_done + 1);
    if (strcmp(s, p->status) == 0)
        return;
    memcpy(p->status, s, sizeof(s));
    printer_sink_status(iw_printer_name(p), p->status);
}

bool iw_printer_paper_out(const iw_printer_t *p) {
    return p->set.paper_out;
}

bool iw_printer_selected(const iw_printer_t *p) {
    return !p->set.panel_deselected && p->interp.st.selected;
}

bool iw_printer_sheet_feeder(const iw_printer_t *p) {
    return p->set.icfg.sheet_feeder;
}

bool iw_printer_busy(const iw_printer_t *p) {
    return p->job.job_active;
}

// --- Configuration -------------------------------------------------------------

// Apply the chosen paper to the interpreter's configuration.
static void apply_paper(iw_printer_t *p) {
    const iw_paper_t *pp = &papers[p->set.paper < N_PAPERS ? p->set.paper : 0];
    p->set.icfg.paper_width_in = pp->width_in;
    p->set.icfg.paper_height_in = pp->height_in;
    p->set.icfg.printable_width_in = pp->printable_in;
    p->set.icfg.left_offset_in = pp->left_offset_in;
}

// Factory settings for `model`.
static void default_settings(iw_settings_t *s, iw_model_t model) {
    memset(s, 0, sizeof(*s));
    s->icfg.model = model;
    // IW II: 12 cpi (SW 1-6 closed), 9600 baud hardware handshake.  IW I: the
    // same switch positions (elite is its power-on pitch anyway).
    s->icfg.dip1 = 0x20;
    s->icfg.dip2 = IW_DIP2_BAUD;
    s->icfg.color_ribbon = model == IW_MODEL_IW2;
    s->icfg.sheet_feeder = false;
    // Where the print line sits below the sheet's top edge at top of form.
    // The Technical Reference recommends half an inch ("roll the paper so
    // that the top of the page is one half inch above the print head"); the
    // drivers assume a little more -- the Lisa Office System's driver 80/144
    // in, and the Macintosh driver backs the paper up 76/144 in at the start
    // of a job -- so 80 keeps both on the sheet they mean.
    s->icfg.tof_offset_144 = 80;
    s->icfg.cut_sheet = false;
    s->icfg.dpi = 288;
    s->icfg.dot_shape = IW_DOT_DISC;
    s->paper = 0;
    s->idle_timeout_ms = IW_DEFAULT_IDLE_MS;
    // A fresh ribbon, approximately
    static const uint8_t inks[4][3] = {
        {0xF2, 0xD2, 0x1C},
        {0xC8, 0x28, 0x7A},
        {0x1E, 0x78, 0xC8},
        {0x14, 0x14, 0x14}
    };
    memcpy(s->inks, inks, sizeof(inks));
}

// --- Jobs ------------------------------------------------------------------------

// A sheet is finished: add it to the job's document.
static void on_page_done(void *ctx, const iw_page_t *page) {
    iw_printer_t *p = ctx;
    if (!p->pdf) {
        p->pdf = pdf_writer_new(p->job.title[0] ? p->job.title : "Print", "Granny Smith");
        if (!p->pdf) {
            LOG_OBJ(p->object, 0, "out of memory starting job %u's document", (unsigned)p->job.job_id);
            return;
        }
    }
    uint8_t palette[16][3];
    iw_page_palette(p->set.inks, palette);
    if (!iw_page_emit(page, p->pdf, palette))
        LOG_OBJ(p->object, 0, "job %u: page could not be added to the document", (unsigned)p->job.job_id);
    update_status(p);
}

// Queue `len` bytes for the host and start sending them.
static void queue_reply(iw_printer_t *p, const uint8_t *data, size_t len) {
    iw_job_state_t *j = &p->job;
    // Compact what is already sent
    if (j->reply_pos) {
        memmove(j->reply, j->reply + j->reply_pos, (size_t)(j->reply_len - j->reply_pos));
        j->reply_len = (uint8_t)(j->reply_len - j->reply_pos);
        j->reply_pos = 0;
    }
    for (size_t i = 0; i < len && j->reply_len < sizeof(j->reply); i++)
        j->reply[j->reply_len++] = data[i];
    if (p->scheduler && !pending(p, p->ev_reply))
        scheduler_new_cpu_event(p->scheduler, p->ev_reply, 0, 0, IW_REPLY_BYTE_NS);
}

// The interpreter answers (ESC ?): over a serial port, byte by byte.  Over
// AppleTalk nothing carries it.
static void on_reply(void *ctx, const uint8_t *data, size_t len) {
    iw_printer_t *p = ctx;
    if (p->set.connection != IW_CONN_SERIAL_A && p->set.connection != IW_CONN_SERIAL_B)
        return;
    queue_reply(p, data, len);
}

static void on_select(void *ctx, bool selected) {
    iw_printer_t *p = ctx;
    (void)selected;
    update_ready(p);
    update_status(p);
}

// Start a job: the first byte after idle.
static void job_begin(iw_printer_t *p) {
    iw_job_state_t *j = &p->job;
    j->job_active = true;
    j->job_id++;
    j->buffer_peak = (uint32_t)byteq_len(&p->input);
    // The application printing is the one in front as the job begins
    if (!p->title_fn || !p->title_fn(j->title, sizeof(j->title)) || !j->title[0])
        snprintf(j->title, sizeof(j->title), "%s", "Print");
    byteq_clear(&p->capture);
    iw_interp_begin_job(&p->interp);
    LOG_OBJ(p->object, 2, "job %u started ('%s')", (unsigned)j->job_id, j->title);
    p->log_bytes0 = j->bytes;
    p->log_span = log_event(&iw_ev_job_begin, p->object, (unsigned)j->job_id, (const char *)j->title);
    update_status(p);
}

// End the job: finish its sheets, hand the document and the capture over.
static void job_end(iw_printer_t *p) {
    iw_job_state_t *j = &p->job;
    if (!j->job_active)
        return;
    iw_interp_end_job(&p->interp);
    j->job_active = false;
    if (p->scheduler)
        remove_event(p->scheduler, p->ev_idle);

    bool captured = p->set.capture && byteq_len(&p->capture);
    if (captured) {
        printer_capture_t cap = {.log_gate = &log_gate_imagewriter,
                                 .printer = iw_printer_name(p),
                                 .slug = printer_slug(p),
                                 .job_id = j->job_id,
                                 .ext = "iw",
                                 .data = byteq_data(&p->capture),
                                 .len = byteq_len(&p->capture),
                                 .complete = true};
        printer_sink_capture(&cap);
    }
    byteq_clear(&p->capture);

    uint32_t pages = p->pdf ? pdf_writer_pages(p->pdf) : 0;
    log_event_end(&iw_ev_job_end, p->object, p->log_span, (unsigned)j->job_id, (unsigned)pages,
                  (unsigned long long)(j->bytes - p->log_bytes0));
    p->log_span = 0;
    if (!pages) {
        // Nothing reached paper (a status query, settings only): no document
        LOG_OBJ(p->object, 2, "job %u ended with nothing printed", (unsigned)j->job_id);
        // Its number goes to the next job, documents being numbered in
        // order -- unless its capture went out under it, which the next
        // job's would then overwrite
        if (!captured)
            j->job_id--;
        pdf_writer_free(p->pdf);
        p->pdf = NULL;
        update_status(p);
        return;
    }
    uint8_t *pdf = NULL;
    size_t pdf_len = 0;
    bool ok = pdf_writer_finish(p->pdf, &pdf, &pdf_len);
    pdf_writer_free(p->pdf);
    p->pdf = NULL;
    if (!ok) {
        snprintf(j->last_outcome, sizeof(j->last_outcome), "failed: out of memory");
        LOG_OBJ(p->object, 0, "job %u: the document could not be written", (unsigned)j->job_id);
        update_status(p);
        return;
    }
    j->jobs++;
    j->pages += pages;
    j->last_job_pages = pages;
    j->last_pdf_crc = codec_crc32(0, pdf, pdf_len);
    j->last_pdf_len = (uint32_t)pdf_len;
    snprintf(j->last_outcome, sizeof(j->last_outcome), "%s",
             p->interp.st.placeholder_used ? "ok (placeholder font)" : "ok");
    printer_document_t doc = {.log_gate = &log_gate_imagewriter,
                              .printer = iw_printer_name(p),
                              .slug = printer_slug(p),
                              .job_id = j->job_id,
                              .title = j->title[0] ? j->title : "Print",
                              .pdf = pdf,
                              .pdf_len = pdf_len,
                              .pages = pages,
                              .ok = true,
                              .detail = ""};
    LOG_OBJ(p->object, 2, "job %u: %u page(s), %zu bytes", (unsigned)j->job_id, (unsigned)pages, pdf_len);
    printer_sink_document(&doc);
    free(pdf);
    update_status(p);
}

void iw_printer_end_job(iw_printer_t *p) {
    if (!p)
        return;
    // What is still queued belongs to this job
    flush_input(p);
    job_end(p);
}

void iw_printer_end_network_job(iw_printer_t *p, bool abandoned) {
    if (!p || !p->job.job_active)
        return;
    uint32_t jobs = p->job.jobs; // a document delivered counts a job
    iw_printer_end_job(p);
    if (abandoned || p->job.jobs == jobs)
        iw_interp_top_of_form(&p->interp);
}

// Interpret `len` bytes, starting a job on the first and splitting jobs at a
// long CAN run; the status line is the caller's to update.
static void interpret_bytes(iw_printer_t *p, const uint8_t *data, size_t len) {
    iw_job_state_t *j = &p->job;
    if (len == 0)
        return;
    if (!j->job_active)
        job_begin(p);
    j->bytes += len;
    if (p->set.capture && !byteq_append(&p->capture, data, len, IW_CAPTURE_MAX))
        LOG_OBJ(p->object, 1, "job %u: capture full, input no longer captured", (unsigned)j->job_id);
    // Whether a CAN counts is the parser's state when it arrives (a CAN
    // inside graphics data or a command's arguments is data), so the bytes
    // before each CAN are fed first and the state asked then.  Any other
    // byte ends a run.
    size_t i = 0;
    while (i < len) {
        const uint8_t *can = memchr(data + i, 0x18, len - i);
        size_t upto = can ? (size_t)(can - data) : len;
        if (upto > i) {
            iw_interp_feed(&p->interp, data + i, upto - i);
            j->can_run = 0;
            i = upto;
        }
        if (i == len)
            break;
        if (p->interp.st.ps == IW_PS_NORMAL) {
            // A long CAN run on a job that has printed: the next job's start
            if (++j->can_run == IW_CAN_JOB_RUN && job_printed(p)) {
                job_end(p);
                job_begin(p);
            }
        }
        iw_interp_feed(&p->interp, data + i, 1);
        i++;
    }
}

// interpret_bytes, then the status line.
static void interpret(iw_printer_t *p, const uint8_t *data, size_t len) {
    interpret_bytes(p, data, len);
    update_status(p);
}

void iw_printer_feed(iw_printer_t *p, const uint8_t *data, size_t len) {
    if (!p || !len)
        return;
    // Bytes already queued from a serial port go first
    flush_input(p);
    interpret(p, data, len);
}

// --- Scheduler events ------------------------------------------------------------

// Rough print speeds for the simulated buffer: the head prints a line in one
// pass at 18 in/s (correspondence and graphics), 25 in/s (draft) or 4.5 in/s
// (NLQ, two passes) -- the rated 250, 180 and 45 characters per second at 10
// cpi -- and the paper moves 24 lines of 1/6 in a second.  Only meant to make
// the buffer fill and drain plausibly.
#define IW_PAPER_NS_PER_144 1736111ll

// What the print time of a byte depends on, before it is interpreted
typedef struct {
    uint32_t n_marks;
    uint8_t quality;
    int64_t y;
    int32_t extent;
} iw_motion_t;

static iw_motion_t motion_before(const iw_state_t *st) {
    return (iw_motion_t){.n_marks = st->n_marks, .quality = st->quality, .y = st->y, .extent = st->line_right};
}

// Print time of the line printed and the paper moved since `before`.
static int64_t print_cost_ns(const iw_motion_t *before, const iw_state_t *after) {
    int64_t cost = 0;
    if (before->n_marks && !after->n_marks && before->extent > 0) {
        // tenths of an inch per second
        int64_t speed = before->quality == IW_QUALITY_DRAFT ? 250 : before->quality == IW_QUALITY_NLQ ? 45 : 180;
        cost += (int64_t)before->extent * 10 * 1000000000ll / (speed * IW_UNITS_PER_INCH);
    }
    int64_t dy = after->y - before->y;
    cost += (dy < 0 ? -dy : dy) * IW_PAPER_NS_PER_144;
    return cost;
}

// Whether the simulated buffer has gone (nearly) full, or has room again.
static void check_buffer(iw_printer_t *p) {
    uint32_t size = buffer_size(p);
    size_t used = byteq_len(&p->input);
    size_t free_bytes = size > used ? size - used : 0;
    bool xon = (p->set.icfg.dip2 & IW_DIP2_XONXOFF) != 0;
    size_t limit = p->job.buffer_full ? (xon ? IW_XON_RESUME_FREE : IW_DTR_RESUME_FREE)
                                      : (xon ? IW_XON_FULL_FREE : IW_DTR_FULL_FREE);
    bool full = size && free_bytes < limit;
    if (full != p->job.buffer_full) {
        p->job.buffer_full = full;
        LOG_OBJ(p->object, 3, "buffer %s (%zu of %u bytes)", full ? "full" : "has room", used, (unsigned)size);
        if (full)
            p->job.buffer_waits++;
        update_ready(p);
    }
}

// One tick of printing from the simulated buffer: as many bytes as the
// tick's print time covers, then the next tick while bytes remain.
static void drain(iw_printer_t *p) {
    iw_job_state_t *j = &p->job;
    double now = scheduler_time_ns(p->scheduler);
    double elapsed = now - j->drain_last_ns;
    j->drain_last_ns = now;
    // An idle printer saves no print time: at most one tick's worth
    j->drain_credit_ns += elapsed > 0 ? (int64_t)elapsed : 0;
    if (j->drain_credit_ns > IW_DRAIN_TICK_NS)
        j->drain_credit_ns = IW_DRAIN_TICK_NS;
    while (j->drain_credit_ns > 0 && byteq_len(&p->input) && !paused(p)) {
        uint8_t b;
        byteq_read(&p->input, &b, 1);
        iw_motion_t before = motion_before(&p->interp.st);
        interpret_bytes(p, &b, 1);
        j->drain_credit_ns -= print_cost_ns(&before, &p->interp.st);
    }
    update_status(p); // once per tick, not per byte
    if (byteq_len(&p->input) && !paused(p) && !pending(p, p->ev_process))
        scheduler_new_cpu_event(p->scheduler, p->ev_process, 0, 0, IW_DRAIN_TICK_NS);
    check_buffer(p);
}

// Run the interpreter over the queued input.
static void process_event(void *source, uint64_t data) {
    (void)data;
    iw_printer_t *p = source;
    size_t n = byteq_len(&p->input);
    if (!n || paused(p))
        return; // resumed (resume_input) when the printer is ready again
    if (buffer_size(p)) {
        drain(p);
        return;
    }
    flush_input(p);
}

// Interpret everything queued, at once.
static void flush_input(iw_printer_t *p) {
    size_t n = byteq_len(&p->input);
    if (!n)
        return;
    // Copy out first: interpreting may end a job, which must not see the queue change
    uint8_t *buf = malloc(n);
    if (!buf)
        return;
    byteq_read(&p->input, buf, n);
    interpret(p, buf, n);
    free(buf);
    check_buffer(p);
}

// The input has been quiet: end the job, or look again when it was not quiet
// long enough.
static void idle_event(void *source, uint64_t data) {
    (void)data;
    iw_printer_t *p = source;
    if (!p->job.job_active)
        return;
    double timeout = (double)p->set.idle_timeout_ms * 1e6;
    // A paused printer is not idle: its job waits for the operator
    if (paused(p)) {
        scheduler_new_cpu_event(p->scheduler, p->ev_idle, 0, 0, (uint64_t)timeout);
        return;
    }
    double quiet = scheduler_time_ns(p->scheduler) - p->job.last_rx_ns;
    if (quiet + 1.0 < timeout || byteq_len(&p->input)) {
        double left = timeout - quiet;
        scheduler_new_cpu_event(p->scheduler, p->ev_idle, 0, 0, (uint64_t)(left > 1e6 ? left : 1e6));
        return;
    }
    job_end(p);
}

// Send the next reply byte to the host.
static void reply_event(void *source, uint64_t data) {
    (void)data;
    iw_printer_t *p = source;
    iw_job_state_t *j = &p->job;
    if (j->reply_pos >= j->reply_len) {
        j->reply_pos = j->reply_len = 0;
        return;
    }
    unsigned ch = p->set.connection == IW_CONN_SERIAL_A ? 0 : 1;
    if (p->set.connection == IW_CONN_SERIAL_A || p->set.connection == IW_CONN_SERIAL_B)
        scc_port_rx_byte(p->scc, ch, j->reply[j->reply_pos]);
    j->reply_pos++;
    if (j->reply_pos < j->reply_len)
        scheduler_new_cpu_event(p->scheduler, p->ev_reply, 0, 0, IW_REPLY_BYTE_NS);
    else
        j->reply_pos = j->reply_len = 0;
}

// --- The serial port ----------------------------------------------------------------

// The SCC port its connection puts it on: 0 (A), 1 (B), or -1 (none).
static int conn_port(const iw_printer_t *p) {
    if (p->set.connection == IW_CONN_SERIAL_A)
        return 0;
    if (p->set.connection == IW_CONN_SERIAL_B)
        return 1;
    return -1;
}

// A byte from the guest, inside its write to the SCC on port `ch`: queue it,
// if the printer is on that port's cable.
static void port_tx_byte(void *ctx, unsigned int ch, uint8_t byte) {
    iw_printer_t *p = ctx;
    if (conn_port(p) != (int)ch)
        return; // a byte from the other port reaches no printer
    // A host that ignores the busy line overruns a simulated buffer
    if (!byteq_append(&p->input, &byte, 1, buffer_size(p) ? buffer_size(p) : IW_INPUT_MAX)) {
        if (!p->job.dropped++)
            LOG_OBJ(p->object, 0, "input buffer full: byte dropped (the host ignored the busy line)");
        return;
    }
    if (byteq_len(&p->input) > p->job.buffer_peak)
        p->job.buffer_peak = (uint32_t)byteq_len(&p->input);
    check_buffer(p);
    p->job.last_rx_ns = scheduler_time_ns(p->scheduler);
    if (!pending(p, p->ev_process))
        scheduler_new_cpu_event(p->scheduler, p->ev_process, 0, 0, IW_PROCESS_DELAY_NS);
    if (!pending(p, p->ev_idle))
        scheduler_new_cpu_event(p->scheduler, p->ev_idle, 0, 0, (uint64_t)p->set.idle_timeout_ms * 1000000ull);
}

// What `machine.scc.<ch>.device` reports: asked of the printer
static const char *port_name(void *ctx, unsigned int ch) {
    const iw_printer_t *p = ctx;
    if (conn_port(p) != (int)ch)
        return NULL;
    return p->set.icfg.model == IW_MODEL_IW1 ? "imagewriter" : "imagewriter2";
}

static const scc_port_peer_t iw_port_peer = {.name = port_name, .tx_byte = port_tx_byte};

// Whether the printer takes data: selected, with paper
static bool printer_ready(const iw_printer_t *p) {
    return !p->set.panel_deselected && p->interp.st.selected && !p->set.paper_out && !p->job.buffer_full;
}

// Drive the printer's lines into both SCC ports from its state: present on
// the port its connection names, and there ready when it takes data (DTR) --
// always, under XON/XOFF, where DTR stays up.  On the way in a port sees the
// printer present before ready; on the way out not ready before absent.
static void update_lines(iw_printer_t *p) {
    bool ready = (p->set.icfg.dip2 & IW_DIP2_XONXOFF) ? true : printer_ready(p);
    for (int n = 0; n < 2; n++) {
        bool there = conn_port(p) == n;
        if (there) {
            line_set(&p->present[n], true);
            line_set(&p->ready[n], ready);
        } else {
            line_set(&p->ready[n], false);
            line_set(&p->present[n], false);
        }
    }
}

// Tell the host whether the printer takes data: the ready line (DTR), or
// XON/XOFF when DIP switch 2-3 selects it.
static void update_ready(iw_printer_t *p) {
    if (conn_port(p) < 0)
        return;
    update_lines(p);
    if (!(p->set.icfg.dip2 & IW_DIP2_XONXOFF))
        return;
    bool ready = printer_ready(p);
    if (!ready && !p->job.xoff_sent) {
        uint8_t dc3 = 0x13;
        p->job.xoff_sent = true;
        queue_reply(p, &dc3, 1);
    } else if (ready && p->job.xoff_sent) {
        uint8_t dc1 = 0x11;
        p->job.xoff_sent = false;
        queue_reply(p, &dc1, 1);
    }
}

// Plug into or out of the current connection: a serial port's lines, or the
// network's name.
static void port_attach(iw_printer_t *p, bool attach) {
    if (conn_port(p) >= 0) {
        if (attach)
            update_ready(p);
        else
            for (int n = 0; n < 2; n++) {
                line_set(&p->ready[n], false);
                line_set(&p->present[n], false);
            }
    } else if (p->set.connection == IW_CONN_LOCALTALK) {
        // The LocalTalk Option card: the printer on the network, by NBP name
        if (attach) {
            g_localtalk = p;
            if (atalk_imagewriter_publish(true) != 0)
                LOG_OBJ(p->object, 0, "the LocalTalk Option card could not publish its name");
        } else if (g_localtalk == p) {
            atalk_imagewriter_publish(false);
            g_localtalk = NULL;
        }
    }
}

iw_printer_t *iw_printer_localtalk(void) {
    return g_localtalk;
}

void iw_printer_network_plug(void) {
    if (g_network && g_network != g_localtalk)
        port_attach(g_network, true);
    // Carrier lost: the network's sessions are new, so a network job this
    // printer still holds (one restored mid-job) has no session left to end
    // it. It ends with what arrived, as when a workstation vanishes.
    if (g_localtalk)
        iw_printer_end_network_job(g_localtalk, true);
}

// Change the connection: the job in progress ends with the old one.
static bool set_connection(iw_printer_t *p, iw_connection_t conn) {
    if (conn == p->set.connection)
        return true;
    if (conn == IW_CONN_LOCALTALK && p->set.icfg.model != IW_MODEL_IW2)
        return false;
    iw_printer_end_job(p);
    port_attach(p, false);
    p->set.connection = (uint8_t)conn;
    // The LocalTalk Option card needs DIP switch 2-4 closed
    if (conn == IW_CONN_LOCALTALK)
        p->set.icfg.dip2 |= IW_DIP2_OPTION;
    else
        p->set.icfg.dip2 &= (uint8_t)~IW_DIP2_OPTION;
    port_attach(p, true);
    return true;
}

// --- Lifecycle ------------------------------------------------------------------

static void interp_setup(iw_printer_t *p) {
    iw_interp_hooks_t hooks = {.ctx = p, .page_done = on_page_done, .reply = on_reply, .select_changed = on_select};
    iw_interp_init(&p->interp, &p->set.icfg, &hooks);
}

// Restore everything iw_printer_checkpoint wrote.
static void restore(iw_printer_t *p, checkpoint_t *cp) {
    system_read_checkpoint_data(cp, &p->set, sizeof(p->set), "iwset");
    system_read_checkpoint_data(cp, &p->job, sizeof(p->job), "iwjob");
    // The job block's lengths and strings, made safe to use whatever was read
    iw_job_state_t *j = &p->job;
    if (j->reply_len > sizeof(j->reply) || j->reply_pos > j->reply_len) {
        checkpoint_set_error(cp);
        j->reply_len = j->reply_pos = 0;
    }
    j->last_outcome[sizeof(j->last_outcome) - 1] = '\0';
    j->title[sizeof(j->title) - 1] = '\0';
    if (p->set.paper >= N_PAPERS || p->set.connection >= IW_CONN_COUNT || p->set.icfg.model >= IW_MODEL_COUNT ||
        p->set.buffer_model >= N_BUFFER_MODELS) {
        checkpoint_set_error(cp);
        default_settings(&p->set, IW_MODEL_IW2);
    }
    apply_paper(p);
    interp_setup(p);
    system_read_checkpoint_data(cp, &p->interp.st, sizeof(p->interp.st), "iwst");
    if (!iw_state_valid(&p->interp.st)) {
        checkpoint_set_error(cp);
        iw_interp_power_on(&p->interp);
    }
    // The sheet's geometry follows the restored form length
    iw_interp_reconfigure(&p->interp);
    uint8_t *blob;
    uint32_t len;
    // The sheet in progress
    blob = checkpoint_read_blob(cp, 64u * 1024u * 1024u, &len, "iwpage");
    if (!checkpoint_has_error(cp) && !iw_page_deserialise(&p->interp.page, blob, len))
        checkpoint_set_error(cp);
    free(blob);
    // The document so far
    blob = checkpoint_read_blob(cp, 256u * 1024u * 1024u, &len, "iwpdf");
    if (len) {
        p->pdf = pdf_writer_deserialise(blob, len);
        if (!p->pdf)
            checkpoint_set_error(cp);
    }
    free(blob);
    // Queued input and the capture
    blob = checkpoint_read_blob(cp, IW_INPUT_MAX, &len, "iwin");
    if (len)
        byteq_append(&p->input, blob, len, IW_INPUT_MAX);
    free(blob);
    blob = checkpoint_read_blob(cp, IW_CAPTURE_MAX, &len, "iwcap");
    if (len)
        byteq_append(&p->capture, blob, len, IW_CAPTURE_MAX);
    free(blob);
}

// Build a printer: the machine's serial one, or (`network`) the AppleTalk
// ImageWriter, an ImageWriter II with the LocalTalk Option card.
// The connection a printer can have: the AppleTalk ImageWriter is an
// ImageWriter II on LocalTalk, whatever its settings say; the serial printer
// is never on LocalTalk.
static void settle_connection(iw_printer_t *p) {
    if (p->network) {
        p->set.icfg.model = IW_MODEL_IW2;
        p->set.connection = IW_CONN_LOCALTALK;
        p->set.icfg.dip2 |= IW_DIP2_OPTION;
    } else if (p->set.connection == IW_CONN_LOCALTALK) {
        p->set.connection = IW_CONN_NONE;
        p->set.icfg.dip2 &= (uint8_t)~IW_DIP2_OPTION;
    }
}

static iw_printer_t *printer_build(struct scheduler *scheduler, scc_t *scc, bool network) {
    iw_printer_t *p = calloc(1, sizeof(*p));
    if (!p)
        return NULL;
    p->scheduler = scheduler;
    p->scc = scc;
    p->network = network;
    // Each printer's events: a checkpoint names them by the printer's object
    if (scheduler) {
        p->ev_process = scheduler_new_event_type(scheduler, p, "process", &process_event);
        p->ev_idle = scheduler_new_event_type(scheduler, p, "idle", &idle_event);
        p->ev_reply = scheduler_new_event_type(scheduler, p, "reply", &reply_event);
    }
    default_settings(&p->set, IW_MODEL_IW2);
    apply_paper(p);
    interp_setup(p);
    snprintf(p->job.last_outcome, sizeof(p->job.last_outcome), "%s", "");
    settle_connection(p);
    // A serial printer's lines take their levels (nothing is connected yet);
    // the AppleTalk ImageWriter publishes nothing from here: the network
    // pulls its name when the machine is plugged in (machine_booted).
    if (network)
        g_network = p;
    else
        port_attach(p, true);
    update_status(p);

    p->object = object_claim(&iw_printer_class, p, network ? "imagewriter" : "printer",
                             network ? atalk_object() : machine_object());
    if (p->object)
        object_set_label(p->object, network ? "AppleTalk ImageWriter" : "ImageWriter");
    return p;
}

const scc_port_peer_t *iw_printer_port_peer(void) {
    return &iw_port_peer;
}

line_t *iw_printer_present_line(iw_printer_t *p, unsigned int ch) {
    return p && ch < 2 ? &p->present[ch] : NULL;
}

line_t *iw_printer_ready_line(iw_printer_t *p, unsigned int ch) {
    return p && ch < 2 ? &p->ready[ch] : NULL;
}

void iw_printer_connect(iw_printer_t *p, scc_t *scc) {
    if (!p || p->network)
        return;
    p->scc = scc; // its replies' receiver; its lines are the board's to connect
}

// Load a saved printer over one as built: its settings, job, sheet and its
// lines' levels, restored without calling the SCC (which holds its own
// copies).  Which port it is on is its saved connection.  The AppleTalk
// ImageWriter's model and connection are construction parameters: a block
// that says otherwise is not this printer's.
void iw_printer_load(iw_printer_t *p, checkpoint_t *cp) {
    iw_interp_free(&p->interp); // the build's sheet: the checkpoint's replaces it
    restore(p, cp);
    if (p->network ? (p->set.icfg.model != IW_MODEL_IW2 || p->set.connection != IW_CONN_LOCALTALK)
                   : p->set.connection == IW_CONN_LOCALTALK) {
        LOG_OBJ(p->object, 0, "ImageWriter restore: connection %u, model %u is not this printer's", p->set.connection,
                p->set.icfg.model);
        checkpoint_set_error(cp);
    }
    uint8_t lines[4] = {0};
    system_read_checkpoint_data(cp, lines, sizeof lines, "iwlines");
    for (int n = 0; n < 2; n++) {
        line_restore(&p->present[n], lines[n] != 0);
        line_restore(&p->ready[n], lines[2 + n] != 0);
    }
    update_status(p);
}

bool iw_printer_install(iw_printer_t *p, iw_model_t model, iw_connection_t conn) {
    if (!p || p->network || model >= IW_MODEL_COUNT || conn >= IW_CONN_COUNT || conn == IW_CONN_LOCALTALK)
        return false; // the LocalTalk card is the AppleTalk ImageWriter's
    // Unplug, swap the printer, power it on, then plug it in where it goes
    port_attach(p, false);
    p->set.icfg.model = model;
    p->set.icfg.color_ribbon = model == IW_MODEL_IW2;
    iw_interp_power_on(&p->interp);
    port_attach(p, true);
    bool ok = set_connection(p, conn);
    update_status(p);
    return ok;
}

void iw_printer_set_title_source(iw_printer_t *p, iw_title_fn fn) {
    if (p)
        p->title_fn = fn;
}

void iw_printer_delete(iw_printer_t *p) {
    if (!p)
        return;
    if (p->scheduler)
        scheduler_forget_source(p->scheduler, p);
    // Off the network (process state); a serial port's lines go with it,
    // calling nothing
    if (p->set.connection == IW_CONN_LOCALTALK)
        port_attach(p, false);
    if (g_network == p)
        g_network = NULL;
    object_destroy(&p->object);
    iw_interp_free(&p->interp);
    pdf_writer_free(p->pdf);
    byteq_free(&p->input);
    byteq_free(&p->capture);
    free(p);
}

void iw_printer_checkpoint(iw_printer_t *p, checkpoint_t *cp) {
    if (!p || !cp)
        return;
    system_write_checkpoint_data(cp, &p->set, sizeof(p->set), "iwset");
    system_write_checkpoint_data(cp, &p->job, sizeof(p->job), "iwjob");
    system_write_checkpoint_data(cp, &p->interp.st, sizeof(p->interp.st), "iwst");
    uint8_t *blob = NULL;
    size_t len = 0;
    if (!iw_page_serialise(&p->interp.page, &blob, &len))
        checkpoint_set_error(cp);
    checkpoint_write_blob(cp, blob, (uint32_t)len, "iwpage");
    free(blob);
    blob = NULL;
    len = 0;
    if (p->pdf && !pdf_writer_serialise(p->pdf, &blob, &len))
        checkpoint_set_error(cp);
    checkpoint_write_blob(cp, blob, (uint32_t)len, "iwpdf");
    free(blob);
    checkpoint_write_blob(cp, byteq_data(&p->input), (uint32_t)byteq_len(&p->input), "iwin");
    checkpoint_write_blob(cp, byteq_data(&p->capture), (uint32_t)byteq_len(&p->capture), "iwcap");
    // Its lines into the SCC's ports (iw_printer_load)
    uint8_t lines[4] = {p->present[0].level, p->present[1].level, p->ready[0].level, p->ready[1].level};
    system_write_checkpoint_data(cp, lines, sizeof lines, "iwlines");
}

// --- Object model --------------------------------------------------------------------

static iw_printer_t *printer_from(struct object *self) {
    return (iw_printer_t *)object_data(self);
}

// Settings that reshape the printer may change only between jobs
static value_t busy_error(const char *what) {
    return val_err("%s: the printer is printing; eject() first", what);
}

static DEF_GETTER(attr_model) {
    iw_printer_t *p = printer_from(self);
    return val_str(p->set.icfg.model == IW_MODEL_IW1 ? "imagewriter" : "imagewriter2");
}

static DEF_SETTER(attr_model_set) {
    iw_printer_t *p = printer_from(self);
    iw_model_t model;
    if (in.s && strcmp(in.s, "imagewriter") == 0)
        model = IW_MODEL_IW1;
    else if (in.s && strcmp(in.s, "imagewriter2") == 0)
        model = IW_MODEL_IW2;
    else {
        value_free(&in);
        return val_err("model: expected \"imagewriter\" or \"imagewriter2\"");
    }
    value_free(&in);
    if (p->job.job_active)
        return busy_error("model");
    if (model == p->set.icfg.model)
        return val_none();
    if (model == IW_MODEL_IW1 && p->set.connection == IW_CONN_LOCALTALK)
        return val_err(
            "model: the AppleTalk ImageWriter is an ImageWriter II (the LocalTalk Option card fits no other)");
    // A different printer on the same cable: unplug, swap, power on, plug in
    port_attach(p, false);
    p->set.icfg.model = model;
    p->set.icfg.color_ribbon = model == IW_MODEL_IW2;
    iw_interp_power_on(&p->interp);
    port_attach(p, true);
    update_status(p);
    return val_none();
}

static DEF_GETTER(attr_connection) {
    iw_printer_t *p = printer_from(self);
    return val_str(connection_names[p->set.connection]);
}

static DEF_SETTER(attr_connection_set) {
    iw_printer_t *p = printer_from(self);
    int conn = -1;
    for (int i = 0; i < IW_CONN_COUNT && in.s; i++)
        if (strcmp(in.s, connection_names[i]) == 0)
            conn = i;
    value_free(&in);
    if (conn < 0)
        return val_err("connection: expected none, serial-a, serial-b or localtalk");
    // The two printers are independent: the AppleTalk one is always on the
    // network, the machine's on a serial port or none
    if (p->network && conn != IW_CONN_LOCALTALK)
        return val_err("connection: the AppleTalk ImageWriter is always on LocalTalk");
    if (!p->network && conn == IW_CONN_LOCALTALK)
        return val_err(
            "connection: the printer on AppleTalk is machine.appletalk.printer; this one takes none, serial-a "
            "or serial-b");
    if (!set_connection(p, (iw_connection_t)conn))
        return val_err("connection: the LocalTalk Option card fits only the ImageWriter II");
    update_status(p);
    return val_none();
}

static DEF_GETTER(attr_dip1) {
    return val_uint(1, printer_from(self)->set.icfg.dip1);
}

static DEF_SETTER(attr_dip1_set) {
    iw_printer_t *p = printer_from(self);
    p->set.icfg.dip1 = (uint8_t)in.u;
    return val_none();
}

static DEF_GETTER(attr_dip2) {
    return val_uint(1, printer_from(self)->set.icfg.dip2);
}

static DEF_SETTER(attr_dip2_set) {
    iw_printer_t *p = printer_from(self);
    p->set.icfg.dip2 = (uint8_t)in.u;
    update_ready(p);
    return val_none();
}

static DEF_GETTER(attr_color_ribbon) {
    return val_bool(printer_from(self)->set.icfg.color_ribbon);
}

static DEF_SETTER(attr_color_ribbon_set) {
    iw_printer_t *p = printer_from(self);
    if (p->job.job_active)
        return busy_error("color_ribbon");
    if (in.b && p->set.icfg.model != IW_MODEL_IW2)
        return val_err("color_ribbon: the ImageWriter has no colour ribbon");
    p->set.icfg.color_ribbon = in.b;
    iw_interp_reconfigure(&p->interp);
    return val_none();
}

static DEF_GETTER(attr_sheet_feeder) {
    return val_bool(printer_from(self)->set.icfg.sheet_feeder);
}

static DEF_SETTER(attr_sheet_feeder_set) {
    printer_from(self)->set.icfg.sheet_feeder = in.b;
    return val_none();
}

static DEF_GETTER(attr_paper) {
    iw_printer_t *p = printer_from(self);
    return val_str(papers[p->set.paper].name);
}

static DEF_SETTER(attr_paper_set) {
    iw_printer_t *p = printer_from(self);
    int idx = -1;
    for (size_t i = 0; i < N_PAPERS && in.s; i++)
        if (strcmp(in.s, papers[i].name) == 0)
            idx = (int)i;
    value_free(&in);
    if (idx < 0)
        return val_err("paper: expected fanfold-letter, letter, a4, legal or fanfold-15in");
    if (p->job.job_active)
        return busy_error("paper");
    p->set.paper = (uint8_t)idx;
    apply_paper(p);
    iw_interp_reconfigure(&p->interp);
    return val_none();
}

static DEF_GETTER(attr_paper_mode) {
    return val_str(printer_from(self)->set.icfg.cut_sheet ? "cut-sheet" : "continuous");
}

static DEF_SETTER(attr_paper_mode_set) {
    iw_printer_t *p = printer_from(self);
    int mode = -1;
    if (in.s && strcmp(in.s, "continuous") == 0)
        mode = 0;
    else if (in.s && strcmp(in.s, "cut-sheet") == 0)
        mode = 1;
    value_free(&in);
    if (mode < 0)
        return val_err("paper_mode: expected continuous or cut-sheet");
    if (p->job.job_active)
        return busy_error("paper_mode");
    p->set.icfg.cut_sheet = mode == 1;
    iw_interp_reconfigure(&p->interp);
    return val_none();
}

static DEF_GETTER(attr_idle_timeout) {
    return val_uint(4, printer_from(self)->set.idle_timeout_ms);
}

static DEF_SETTER(attr_idle_timeout_set) {
    if (in.u < 10 || in.u > 3600000)
        return val_err("idle_timeout_ms: expected 10 .. 3600000");
    printer_from(self)->set.idle_timeout_ms = (uint32_t)in.u;
    return val_none();
}

static DEF_GETTER(attr_buffer_model) {
    return val_str(buffer_models[printer_from(self)->set.buffer_model].name);
}

static DEF_SETTER(attr_buffer_model_set) {
    iw_printer_t *p = printer_from(self);
    int idx = -1;
    for (size_t i = 0; i < N_BUFFER_MODELS && in.s; i++)
        if (strcmp(in.s, buffer_models[i].name) == 0)
            idx = (int)i;
    value_free(&in);
    if (idx < 0)
        return val_err("buffer_model: expected unlimited, 2k or 32k");
    if (p->job.job_active)
        return busy_error("buffer_model");
    p->set.buffer_model = (uint8_t)idx;
    check_buffer(p);
    return val_none();
}

static DEF_GETTER(attr_resolution) {
    return val_uint(2, printer_from(self)->set.icfg.dpi);
}

static DEF_SETTER(attr_resolution_set) {
    iw_printer_t *p = printer_from(self);
    if (in.u != 288 && in.u != 576)
        return val_err("resolution: expected 288 or 576");
    if (p->job.job_active)
        return busy_error("resolution");
    p->set.icfg.dpi = (uint16_t)in.u;
    iw_interp_reconfigure(&p->interp);
    return val_none();
}

static DEF_GETTER(attr_dot_shape) {
    return val_str(printer_from(self)->set.icfg.dot_shape == IW_DOT_SQUARE ? "square" : "disc");
}

static DEF_SETTER(attr_dot_shape_set) {
    iw_printer_t *p = printer_from(self);
    int shape = -1;
    if (in.s && strcmp(in.s, "disc") == 0)
        shape = IW_DOT_DISC;
    else if (in.s && strcmp(in.s, "square") == 0)
        shape = IW_DOT_SQUARE;
    value_free(&in);
    if (shape < 0)
        return val_err("dot_shape: expected disc or square");
    if (p->job.job_active)
        return busy_error("dot_shape");
    p->set.icfg.dot_shape = (uint8_t)shape;
    iw_interp_reconfigure(&p->interp);
    return val_none();
}

static DEF_GETTER(attr_tof_offset) {
    return val_uint(2, (uint64_t)printer_from(self)->set.icfg.tof_offset_144);
}

static DEF_SETTER(attr_tof_offset_set) {
    iw_printer_t *p = printer_from(self);
    if (in.u > 720)
        return val_err("tof_offset: expected 0 .. 720 (1/144 in)");
    // Takes effect at the next power-on, so a job in progress is unaffected:
    // it says where the paper was loaded
    p->set.icfg.tof_offset_144 = (int32_t)in.u;
    return val_none();
}

// Pick up queued input once the printer is ready again.
static void resume_input(iw_printer_t *p) {
    if (paused(p) || !byteq_len(&p->input) || !p->scheduler)
        return;
    if (!pending(p, p->ev_process))
        scheduler_new_cpu_event(p->scheduler, p->ev_process, 0, 0, IW_PROCESS_DELAY_NS);
}

static DEF_GETTER(attr_localtalk_name) {
    return val_str(atalk_imagewriter_name());
}

static DEF_SETTER(attr_localtalk_name_set) {
    char err[160];
    int rc = atalk_imagewriter_set_name(in.s, err, sizeof err);
    value_free(&in);
    if (rc != 0)
        return val_err("localtalk_name: %s", err);
    return val_none();
}

static DEF_GETTER(attr_selected) {
    return val_bool(iw_printer_selected(printer_from(self)));
}

// The front panel's SELECT button: off, the printer drops its ready line and
// stops; on, it is selected again (also after a DC3 from the host)
static DEF_SETTER(attr_selected_set) {
    iw_printer_t *p = printer_from(self);
    p->set.panel_deselected = !in.b;
    if (in.b)
        p->interp.st.selected = true;
    update_ready(p);
    update_status(p);
    resume_input(p);
    return val_none();
}

static DEF_GETTER(attr_paper_out) {
    return val_bool(printer_from(self)->set.paper_out);
}

static DEF_SETTER(attr_paper_out_set) {
    iw_printer_t *p = printer_from(self);
    p->set.paper_out = in.b;
    update_ready(p);
    update_status(p);
    resume_input(p);
    return val_none();
}

static DEF_GETTER(attr_capture) {
    return val_bool(printer_from(self)->set.capture);
}

static DEF_SETTER(attr_capture_set) {
    printer_from(self)->set.capture = in.b;
    return val_none();
}

static DEF_GETTER(attr_status) {
    return val_str(printer_from(self)->status);
}

static DEF_GETTER(attr_jobs) {
    return val_uint(4, printer_from(self)->job.jobs);
}

static DEF_GETTER(attr_pages) {
    return val_uint(4, printer_from(self)->job.pages);
}

static DEF_GETTER(attr_buffered) {
    return val_uint(4, (uint32_t)byteq_len(&printer_from(self)->input));
}

static DEF_GETTER(attr_buffer_waits) {
    return val_uint(4, printer_from(self)->job.buffer_waits);
}

static DEF_GETTER(attr_buffer_peak) {
    return val_uint(4, printer_from(self)->job.buffer_peak);
}

static DEF_GETTER(attr_dropped) {
    return val_uint(8, printer_from(self)->job.dropped);
}

static DEF_GETTER(attr_bytes) {
    return val_uint(8, printer_from(self)->job.bytes);
}

static DEF_GETTER(attr_busy) {
    return val_bool(printer_from(self)->job.job_active);
}

static DEF_GETTER(attr_last_job_pages) {
    return val_uint(4, printer_from(self)->job.last_job_pages);
}

static DEF_GETTER(attr_last_outcome) {
    return val_str(printer_from(self)->job.last_outcome);
}

static DEF_GETTER(attr_last_pdf_crc) {
    return val_uint(4, printer_from(self)->job.last_pdf_crc);
}

static DEF_GETTER(attr_last_pdf_bytes) {
    return val_uint(4, printer_from(self)->job.last_pdf_len);
}

static DEF_GETTER(attr_pitch) {
    return val_str(iw_pitch_name(printer_from(self)->interp.st.pitch));
}

static DEF_GETTER(attr_line_spacing) {
    return val_uint(2, (uint64_t)printer_from(self)->interp.st.line_spacing);
}

static DEF_GETTER(attr_soft_switches) {
    const iw_printer_t *p = printer_from(self);
    return val_uint(2, (uint64_t)p->interp.st.soft_a << 8 | p->interp.st.soft_b);
}

static DEF_METHOD(method_eject) {
    iw_printer_end_job(printer_from(self));
    return val_none();
}

static DEF_METHOD(method_reset) {
    iw_printer_t *p = printer_from(self);
    iw_printer_end_job(p);
    iw_interp_power_on(&p->interp);
    // A power cycle also drops a reply still being sent (a self-ID)
    p->job.reply_len = p->job.reply_pos = 0;
    if (p->scheduler)
        remove_event(p->scheduler, p->ev_reply);
    update_ready(p);
    update_status(p);
    return val_none();
}

static DEF_METHOD(method_feed) {
    iw_printer_t *p = printer_from(self);
    if (argv[0].kind == VK_BYTES) {
        iw_printer_feed(p, argv[0].bytes.p, argv[0].bytes.n);
        return val_uint(4, argv[0].bytes.n);
    }
    if (argv[0].kind == VK_STRING) {
        size_t n = argv[0].s ? strlen(argv[0].s) : 0;
        iw_printer_feed(p, (const uint8_t *)argv[0].s, n);
        return val_uint(4, n);
    }
    if (argv[0].kind == VK_INT || argv[0].kind == VK_UINT) {
        uint8_t b = (uint8_t)(argv[0].kind == VK_INT ? (uint64_t)argv[0].i : argv[0].u);
        iw_printer_feed(p, &b, 1);
        return val_uint(4, 1);
    }
    return val_err("feed: expected a string, bytes or a byte value");
}

static DEF_METHOD(method_feed_file) {
    iw_printer_t *p = printer_from(self);
    const char *path = argv[0].s;
    vfs_file_t *f = NULL;
    const vfs_backend_t *be = NULL;
    if (vfs_open(path, &f, &be) != 0 || !f)
        return val_err("feed_file: cannot open '%s'", path);
    uint8_t buf[8192];
    uint64_t off = 0;
    for (;;) {
        size_t got = 0;
        if (be->read(f, off, buf, sizeof(buf), &got) != 0) {
            be->close(f);
            return val_err("feed_file: read error in '%s'", path);
        }
        if (!got)
            break;
        iw_printer_feed(p, buf, got);
        off += got;
    }
    be->close(f);
    return val_uint(8, off);
}

static const arg_decl_t feed_args[] = {
    {.name = "data", .kind = VK_ANY, .validation_flags = OBJ_ARG_POLY, .doc = "Bytes, a string, or one byte value"},
};

static const arg_decl_t feed_file_args[] = {
    ARG_PATH("path", "File holding a raw ImageWriter byte stream"),
};

static const member_t iw_printer_members[] = {
    {.kind = MK_ATTR,
     .name = "model",
     .doc = "Which printer: imagewriter (the original) or imagewriter2",
     .attr = {.type = VK_STRING, .get = attr_model, .set = attr_model_set}},
    {.kind = MK_ATTR,
     .name = "connection",
     .doc = "Where it is plugged in: none, serial-a or serial-b (machine.printer); always localtalk, the "
            "LocalTalk Option card, for machine.appletalk.printer", .examples = EXAMPLES("machine.printer.connection = \"serial-b\""),
     .attr = {.type = VK_STRING, .get = attr_connection, .set = attr_connection_set}},
    {.kind = MK_ATTR,
     .name = "localtalk_name",
     .doc = "The name the LocalTalk Option card publishes (NBP <name>:ImageWriter@*), what the Chooser lists",
     .attr = {.type = VK_STRING, .get = attr_localtalk_name, .set = attr_localtalk_name_set}},
    {.kind = MK_ATTR,
     .name = "status",
     .doc = "What the printer is doing, as the UI shows it",
     .attr = {.type = VK_STRING, .get = attr_status}},
    {.kind = MK_ATTR,
     .name = "busy",
     .doc = "True while a job is in progress",
     .attr = {.type = VK_BOOL, .get = attr_busy}},
    {.kind = MK_ATTR,
     .name = "dip1",
     .flags = M_CAT_ADVANCED,
     .doc = "DIP switch bank 1, bit n-1 = switch 1-n closed (language, form length, perforation skip, pitch, "
            "LF after CR); read at power-on", .attr = {.type = VK_UINT, .width = 1, .presentation_flags = VFLAG_HEX, .get = attr_dip1, .set = attr_dip1_set}},
    {.kind = MK_ATTR,
     .name = "dip2",
     .flags = M_CAT_ADVANCED,
     .doc = "DIP switch bank 2, bit n-1 = switch 2-n closed (baud rate, XON/XOFF, option card)",
     .attr = {.type = VK_UINT, .width = 1, .presentation_flags = VFLAG_HEX, .get = attr_dip2, .set = attr_dip2_set}},
    {.kind = MK_ATTR,
     .name = "color_ribbon",
     .doc = "A colour ribbon is fitted (ImageWriter II)",
     .attr = {.type = VK_BOOL, .get = attr_color_ribbon, .set = attr_color_ribbon_set}},
    {.kind = MK_ATTR,
     .name = "sheet_feeder",
     .doc = "A SheetFeeder is fitted (reported by ESC ? and the AppleTalk status)",
     .attr = {.type = VK_BOOL, .get = attr_sheet_feeder, .set = attr_sheet_feeder_set}},
    {.kind = MK_ATTR,
     .name = "paper",
     .doc = "Paper loaded: fanfold-letter, letter, a4, legal or fanfold-15in",
     .attr = {.type = VK_STRING, .get = attr_paper, .set = attr_paper_set}},
    {.kind = MK_ATTR,
     .name = "paper_mode",
     .doc = "continuous (fanfold) or cut-sheet (each form feed ejects the sheet)",
     .attr = {.type = VK_STRING, .get = attr_paper_mode, .set = attr_paper_mode_set}},
    {.kind = MK_ATTR,
     .name = "idle_timeout_ms",
     .flags = M_CAT_ADVANCED,
     .doc = "Guest time with no input after which a serial job ends",
     .attr = {.type = VK_UINT, .get = attr_idle_timeout, .set = attr_idle_timeout_set}},
    {.kind = MK_ATTR,
     .name = "buffer_model",
     .flags = M_CAT_ADVANCED,
     .doc = "Input buffer: unlimited (default), or a simulated 2k or 32k one that prints at about the printer's "
            "speed and drops the ready line (or sends XOFF) when full, to test a driver's flow control", .attr = {.type = VK_STRING, .get = attr_buffer_model, .set = attr_buffer_model_set}},
    {.kind = MK_ATTR,
     .name = "resolution",
     .flags = M_CAT_ADVANCED,
     .doc = "Raster resolution of the PDF's pages: 288 or 576 dpi",
     .attr = {.type = VK_UINT, .get = attr_resolution, .set = attr_resolution_set}},
    {.kind = MK_ATTR,
     .name = "dot_shape",
     .flags = M_CAT_ADVANCED,
     .doc = "disc (like the wires) or square (crisp, for diagnosis)",
     .attr = {.type = VK_STRING, .get = attr_dot_shape, .set = attr_dot_shape_set}},
    {.kind = MK_ATTR,
     .name = "tof_offset",
     .flags = M_CAT_ADVANCED,
     .doc = "How far below the sheet's top edge the print line is at top of form, in 1/144 in (default 80, "
            "what the drivers assume; the manual recommends 72); applies from the next reset", .attr = {.type = VK_UINT, .get = attr_tof_offset, .set = attr_tof_offset_set}},
    {.kind = MK_ATTR,
     .name = "selected",
     .doc = "The front panel's SELECT light: deselected, the printer drops its ready line and stops printing "
            "(what it already received waits in its buffer)", .attr = {.type = VK_BOOL, .get = attr_selected, .set = attr_selected_set}},
    {.kind = MK_ATTR,
     .name = "paper_out",
     .doc = "Simulate running out of paper",
     .attr = {.type = VK_BOOL, .get = attr_paper_out, .set = attr_paper_out_set}},
    {.kind = MK_ATTR,
     .name = "capture",
     .flags = M_CAT_ADVANCED,
     .doc = "Also hand each job's raw input to the platform (<print-dir>/<printer>-<job>.iw in headless)",
     .attr = {.type = VK_BOOL, .get = attr_capture, .set = attr_capture_set}},
    {.kind = MK_ATTR, .name = "jobs", .doc = "Documents printed", .attr = {.type = VK_UINT, .get = attr_jobs}},
    {.kind = MK_ATTR,
     .name = "pages",
     .doc = "Pages printed, all documents",
     .attr = {.type = VK_UINT, .get = attr_pages}},
    {.kind = MK_ATTR,
     .name = "buffered",
     .flags = M_CAT_ADVANCED,
     .doc = "Bytes received and not yet printed",
     .attr = {.type = VK_UINT, .get = attr_buffered}},
    {.kind = MK_ATTR,
     .name = "buffer_waits",
     .flags = M_CAT_ADVANCED,
     .doc = "Times the simulated buffer (buffer_model) filled and the printer told the host to wait",
     .attr = {.type = VK_UINT, .get = attr_buffer_waits}},
    {.kind = MK_ATTR,
     .name = "buffer_peak",
     .flags = M_CAT_ADVANCED,
     .doc = "The most bytes waiting to be printed at once since the current (or last) job began",
     .attr = {.type = VK_UINT, .get = attr_buffer_peak}},
    {.kind = MK_ATTR,
     .name = "dropped",
     .flags = M_CAT_ADVANCED,
     .doc = "Bytes lost because the host sent them into a full simulated buffer",
     .attr = {.type = VK_UINT, .get = attr_dropped}},
    {.kind = MK_ATTR,
     .name = "bytes",
     .flags = M_CAT_ADVANCED,
     .doc = "Bytes received",
     .attr = {.type = VK_UINT, .get = attr_bytes}},
    {.kind = MK_ATTR,
     .name = "last_job_pages",
     .doc = "Pages in the last document",
     .attr = {.type = VK_UINT, .get = attr_last_job_pages}},
    {.kind = MK_ATTR,
     .name = "last_outcome",
     .doc = "How the last job ended: \"\" before any, \"ok\", \"ok (placeholder font)\" or \"failed: <why>\"",
     .attr = {.type = VK_STRING, .get = attr_last_outcome}},
    {.kind = MK_ATTR,
     .name = "last_pdf_crc",
     .flags = M_CAT_ADVANCED,
     .doc = "CRC-32 of the last document's PDF (byte-exact goldens)",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, .get = attr_last_pdf_crc}},
    {.kind = MK_ATTR,
     .name = "last_pdf_bytes",
     .flags = M_CAT_ADVANCED,
     .doc = "Size of the last document's PDF",
     .attr = {.type = VK_UINT, .get = attr_last_pdf_bytes}},
    {.kind = MK_ATTR,
     .name = "pitch",
     .flags = M_CAT_ADVANCED,
     .doc = "The character pitch selected now",
     .attr = {.type = VK_STRING, .get = attr_pitch}},
    {.kind = MK_ATTR,
     .name = "line_spacing",
     .flags = M_CAT_ADVANCED,
     .doc = "The line feed distance now, in 1/144 in",
     .attr = {.type = VK_UINT, .get = attr_line_spacing}},
    {.kind = MK_ATTR,
     .name = "soft_switches",
     .flags = M_CAT_ADVANCED,
     .doc = "Software switch registers A (high byte) and B (low byte), bit set = switch closed",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, .get = attr_soft_switches}},
    {.kind = MK_METHOD,
     .name = "eject",
     .doc = "End the job now: its document goes out",
     .method = {.args = NULL, .nargs = 0, .result = VK_NONE, .fn = method_eject, .ui_flags = MM_MUTATE}},
    {.kind = MK_METHOD,
     .name = "reset",
     .doc = "Switch the printer off and on: settings from the DIP switches, custom characters gone",
     .method = {.args = NULL, .nargs = 0, .result = VK_NONE, .fn = method_reset, .ui_flags = MM_MUTATE}},
    {.kind = MK_METHOD,
     .name = "feed",
     .flags = M_CAT_ADVANCED,
     .doc = "Give the printer bytes directly, as if they came down the cable",
     .method = {.args = feed_args, .nargs = 1, .result = VK_UINT, .fn = method_feed, .ui_flags = MM_MUTATE}},
    {.kind = MK_METHOD,
     .name = "feed_file",
     .flags = M_CAT_ADVANCED,
     .doc = "Give the printer a file's bytes (a captured job)",
     .method = {.args = feed_file_args, .nargs = 1, .result = VK_UINT, .fn = method_feed_file, .ui_flags = MM_MUTATE}},
};

// The ImageWriter's lifecycle: its block, saved and loaded over it as built.
static void iw_printer_class_life_save(void *self, checkpoint_t *cp) {
    iw_printer_checkpoint((iw_printer_t *)self, cp);
}
static void iw_printer_class_life_load(void *self, checkpoint_t *cp) {
    iw_printer_load((iw_printer_t *)self, cp);
}
static const object_life_t iw_printer_class_life = {.save = iw_printer_class_life_save,
                                                    .load = iw_printer_class_life_load};

// Built by the engine (machine_build.h): a printer with no cable yet; its
// machine connects the serial one to the SCC (iw_printer_connect).
static void *iw_printer_build_construct(struct object *self, const void *params, struct config *cfg) {
    (void)self;
    const iw_printer_params_t *pp = params;
    return printer_build(cfg->scheduler, NULL, pp->network);
}
static void iw_printer_build_destroy(void *state, struct config *cfg) {
    (void)cfg;
    iw_printer_delete(state);
}
// The printer's entry
static const param_field_t iw_printer_fields[] = {
    PARAM_FIELD(iw_printer_params_t, network, PARAM_BOOL, "network"),
};
static const object_build_ops_t iw_printer_build = {.fields = iw_printer_fields,
                                                    .n_fields = sizeof iw_printer_fields / sizeof iw_printer_fields[0],
                                                    .construct = iw_printer_build_construct,
                                                    .destroy = iw_printer_build_destroy};

// The printer's timers (each saved)
static const event_decl_t iw_printer_events[] = {
    {"idle",    true },
    {"process", true },
    {"reply",   true },
    {NULL,      false}
};

const class_desc_t iw_printer_class = {
    .events = iw_printer_events,
    .build = &iw_printer_build,
    .params_size = sizeof(iw_printer_params_t),
    .life = &iw_printer_class_life,
    .name = "imagewriter",
    .role = "printer",
    .doc = "The virtual ImageWriter dot-matrix printer; each job becomes a PDF",
    .members = iw_printer_members,
    .n_members = sizeof(iw_printer_members) / sizeof(iw_printer_members[0]),
};
