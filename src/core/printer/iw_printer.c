// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// iw_printer.c
// The virtual ImageWriter device: configuration, connection, jobs and the
// checkpoint.  See iw_printer.h; its object surface is iw_printer_class.c.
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
#include "iw_printer_internal.h"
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

const iw_paper_t iw_papers[] = {
    {"fanfold-letter", 8.5,  11.0,  8.0,  0.25 },
    {"letter",         8.5,  11.0,  8.0,  0.25 },
    {"a4",             8.27, 11.69, 8.0,  0.135},
    {"legal",          8.5,  14.0,  8.0,  0.25 },
    {"fanfold-15in",   14.0, 11.0,  13.6, 0.2  },
};
const size_t iw_paper_count = sizeof(iw_papers) / sizeof(iw_papers[0]);
// The same names as a NULL-terminated table, the `paper` attribute's enum
const char *const iw_paper_names[] = {"fanfold-letter", "letter", "a4", "legal", "fanfold-15in", NULL};
_Static_assert(sizeof(iw_paper_names) / sizeof(iw_paper_names[0]) == sizeof(iw_papers) / sizeof(iw_papers[0]) + 1,
               "one name per paper");

const char *const iw_connection_names[IW_CONN_COUNT + 1] = {"none", "serial-a", "serial-b", "localtalk", NULL};

// The buffer_model choices
const iw_buffer_model_t iw_buffer_models[] = {
    {"unlimited", 0    },
    {"2k",        2048 },
    {"32k",       32768},
};
const size_t iw_buffer_model_count = sizeof(iw_buffer_models) / sizeof(iw_buffer_models[0]);
// The same names as a NULL-terminated table, the `buffer_model` attribute's enum
const char *const iw_buffer_model_names[] = {"unlimited", "2k", "32k", NULL};
_Static_assert(sizeof(iw_buffer_model_names) / sizeof(iw_buffer_model_names[0]) ==
                   sizeof(iw_buffer_models) / sizeof(iw_buffer_models[0]) + 1,
               "one name per buffer model");

// The printer on LocalTalk: the AppleTalk ImageWriter
static iw_printer_t *s_localtalk;
// The machine's AppleTalk ImageWriter, once built: what the network pulls
// when the machine is plugged in (iw_printer_network_plug)
static iw_printer_t *s_network;

static void process_event(void *source, uint64_t data);
static void idle_event(void *source, uint64_t data);
static void reply_event(void *source, uint64_t data);

// Whether this printer has an event of type `ev` (one of its own) queued
static bool pending(const iw_printer_t *p, sched_event_t ev) {
    return has_event(p->scheduler, ev);
}
static void interpret(iw_printer_t *p, const uint8_t *data, size_t len);
static void flush_input(iw_printer_t *p);
static void drain(iw_printer_t *p);

// Deselected at the front panel or out of paper: the printer stops printing.
// What it has already received stays in its buffer, and the job waits.
static bool paused(const iw_printer_t *p) {
    return p->set.panel_deselected || p->set.paper_out;
}

// The simulated input buffer's size, 0 when unbounded
static uint32_t buffer_size(const iw_printer_t *p) {
    return iw_buffer_models[p->set.buffer_model].size;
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
void iw_printer_update_status(iw_printer_t *p) {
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

bool iw_printer_color_ribbon(const iw_printer_t *p) {
    return p->set.icfg.color_ribbon;
}

bool iw_printer_sheet_feeder(const iw_printer_t *p) {
    return p->set.icfg.sheet_feeder;
}

bool iw_printer_busy(const iw_printer_t *p) {
    return p->job.job_active;
}

// --- Configuration -------------------------------------------------------------

// Apply the chosen paper to the interpreter's configuration.
void iw_printer_apply_paper(iw_printer_t *p) {
    const iw_paper_t *pp = &iw_papers[p->set.paper < iw_paper_count ? p->set.paper : 0];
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
    iw_printer_update_status(p);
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
    iw_printer_update_ready(p);
    iw_printer_update_status(p);
}

// Whose job it is, asked again as more of it arrives: another application may
// have the processor for the moment the first byte takes, so the title is the
// name most of the asking finds (a majority vote, `title_votes` ahead).  It
// is settled once the document that carries it is started.
static void job_retitle(iw_printer_t *p) {
    iw_job_state_t *j = &p->job;
    char now[sizeof(j->title)];
    if (p->pdf || !p->title_fn || !p->title_fn(now, sizeof(now)) || !now[0])
        return;
    if (strcmp(now, j->title) == 0)
        j->title_votes++;
    else if (j->title_votes > 0)
        j->title_votes--;
    else {
        snprintf(j->title, sizeof(j->title), "%s", now);
        j->title_votes = 1;
    }
}

// Start a job: the first byte after idle.
static void job_begin(iw_printer_t *p) {
    iw_job_state_t *j = &p->job;
    j->job_active = true;
    j->job_id++;
    j->buffer_peak = (uint32_t)byteq_len(&p->input);
    // The application printing is the one in front (job_retitle)
    snprintf(j->title, sizeof(j->title), "%s", "Print");
    j->title_votes = 0;
    job_retitle(p);
    byteq_clear(&p->capture);
    iw_interp_begin_job(&p->interp);
    LOG_OBJ(p->object, 2, "job %u started ('%s')", (unsigned)j->job_id, j->title);
    p->log_bytes0 = j->bytes;
    p->log_span = log_event(&iw_ev_job_begin, p->object, (unsigned)j->job_id, (const char *)j->title);
    iw_printer_update_status(p);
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
        iw_printer_update_status(p);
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
        iw_printer_update_status(p);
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
    iw_printer_update_status(p);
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
    if (p->job.job_active)
        job_retitle(p);
    interpret_bytes(p, data, len);
    iw_printer_update_status(p);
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
void iw_printer_check_buffer(iw_printer_t *p) {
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
        iw_printer_update_ready(p);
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
    iw_printer_update_status(p); // once per tick, not per byte
    if (byteq_len(&p->input) && !paused(p) && !pending(p, p->ev_process))
        scheduler_new_cpu_event(p->scheduler, p->ev_process, 0, 0, IW_DRAIN_TICK_NS);
    iw_printer_check_buffer(p);
}

// Run the interpreter over the queued input.
static void process_event(void *source, uint64_t data) {
    (void)data;
    iw_printer_t *p = source;
    size_t n = byteq_len(&p->input);
    if (!n || paused(p))
        return; // resumed (iw_printer_resume_input) when the printer is ready again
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
    iw_printer_check_buffer(p);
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

// What conn_port returns when the connection is on no SCC port.
#define IW_PORT_NONE (-1)

// The SCC port its connection puts it on: 0 (A), 1 (B), or IW_PORT_NONE (none).
static int conn_port(const iw_printer_t *p) {
    if (p->set.connection == IW_CONN_SERIAL_A)
        return 0;
    if (p->set.connection == IW_CONN_SERIAL_B)
        return 1;
    return IW_PORT_NONE;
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
    iw_printer_check_buffer(p);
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
void iw_printer_update_ready(iw_printer_t *p) {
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
void iw_printer_port_attach(iw_printer_t *p, bool attach) {
    if (conn_port(p) >= 0) {
        if (attach)
            iw_printer_update_ready(p);
        else
            for (int n = 0; n < 2; n++) {
                line_set(&p->ready[n], false);
                line_set(&p->present[n], false);
            }
    } else if (p->set.connection == IW_CONN_LOCALTALK) {
        // The LocalTalk Option card: the printer on the network, by NBP name
        if (attach) {
            s_localtalk = p;
            if (atalk_imagewriter_publish(true) != 0)
                LOG_OBJ(p->object, 0, "the LocalTalk Option card could not publish its name");
        } else if (s_localtalk == p) {
            atalk_imagewriter_publish(false);
            s_localtalk = NULL;
        }
    }
}

iw_printer_t *iw_printer_localtalk(void) {
    return s_localtalk;
}

void iw_printer_network_plug(void) {
    if (s_network && s_network != s_localtalk)
        iw_printer_port_attach(s_network, true);
    // Carrier lost: the network's sessions are new, so a network job this
    // printer still holds (one restored mid-job) has no session left to end
    // it. It ends with what arrived, as when a workstation vanishes.
    if (s_localtalk)
        iw_printer_end_network_job(s_localtalk, true);
}

// Change the connection: the job in progress ends with the old one.
bool iw_printer_set_connection(iw_printer_t *p, iw_connection_t conn) {
    if (conn == p->set.connection)
        return true;
    if (conn == IW_CONN_LOCALTALK && p->set.icfg.model != IW_MODEL_IW2)
        return false;
    iw_printer_end_job(p);
    iw_printer_port_attach(p, false);
    p->set.connection = (uint8_t)conn;
    // The LocalTalk Option card needs DIP switch 2-4 closed
    if (conn == IW_CONN_LOCALTALK)
        p->set.icfg.dip2 |= IW_DIP2_OPTION;
    else
        p->set.icfg.dip2 &= (uint8_t)~IW_DIP2_OPTION;
    iw_printer_port_attach(p, true);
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
    if (p->set.paper >= iw_paper_count || p->set.connection >= IW_CONN_COUNT || p->set.icfg.model >= IW_MODEL_COUNT ||
        p->set.buffer_model >= iw_buffer_model_count) {
        checkpoint_set_error(cp);
        default_settings(&p->set, IW_MODEL_IW2);
    }
    iw_printer_apply_paper(p);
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

iw_printer_t *iw_printer_new(struct object *node, struct scheduler *scheduler, scc_t *scc, bool network) {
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
    iw_printer_apply_paper(p);
    interp_setup(p);
    snprintf(p->job.last_outcome, sizeof(p->job.last_outcome), "%s", "");
    settle_connection(p);
    // A serial printer's lines take their levels (nothing is connected yet);
    // the AppleTalk ImageWriter publishes nothing from here: the network
    // pulls its name when the machine is plugged in (machine_booted).
    if (network)
        s_network = p;
    else
        iw_printer_port_attach(p, true);
    iw_printer_update_status(p);

    p->object = object_claim(node, &iw_printer_class, p, network ? "imagewriter" : "printer",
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
    iw_printer_update_status(p);
}

bool iw_printer_install(iw_printer_t *p, iw_model_t model, iw_connection_t conn) {
    if (!p || p->network || model >= IW_MODEL_COUNT || conn >= IW_CONN_COUNT || conn == IW_CONN_LOCALTALK)
        return false; // the LocalTalk card is the AppleTalk ImageWriter's
    // Unplug, swap the printer, power it on, then plug it in where it goes
    iw_printer_port_attach(p, false);
    p->set.icfg.model = model;
    p->set.icfg.color_ribbon = model == IW_MODEL_IW2;
    iw_interp_power_on(&p->interp);
    iw_printer_port_attach(p, true);
    bool ok = iw_printer_set_connection(p, conn);
    iw_printer_update_status(p);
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
        iw_printer_port_attach(p, false);
    if (s_network == p)
        s_network = NULL;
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

// Pick up queued input once the printer is ready again.
void iw_printer_resume_input(iw_printer_t *p) {
    if (paused(p) || !byteq_len(&p->input) || !p->scheduler)
        return;
    if (!pending(p, p->ev_process))
        scheduler_new_cpu_event(p->scheduler, p->ev_process, 0, 0, IW_PROCESS_DELAY_NS);
}
