// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// iw_printer_class.c
// The ImageWriter's object surface: the `imagewriter` class (machine.printer,
// machine.appletalk.printer) -- its settings as attributes, the choices among
// names as VK_ENUM attributes, its counters, its methods -- and how the build
// engine makes one.  The device itself is iw_printer.c.

#include "iw_printer_internal.h"

#include "appletalk.h"
#include "description.h"
#include "object.h"
#include "system_internal.h" // config_t: the machine a build constructs into
#include "value.h"
#include "vfs.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static iw_printer_t *printer_from(struct object *self) {
    return (iw_printer_t *)object_data(self);
}

// Settings that reshape the printer may change only between jobs
static value_t busy_error(const char *what) {
    return val_err("%s: the printer is printing; eject() first", what);
}

// The enum attributes' names: the setters get an index into them (node_set
// turns a name into its index and refuses any other), so none parses text
static const char *const k_model_names[] = {"imagewriter", "imagewriter2", NULL}; // by iw_model_t
static const char *const k_paper_mode_names[] = {"continuous", "cut-sheet", NULL};
static const char *const k_dot_shape_names[] = {"disc", "square", NULL}; // IW_DOT_DISC, IW_DOT_SQUARE

// The index an enum setter got, -1 when it is out of `n`
static int enum_index(value_t *in, int n) {
    int idx = in->kind == VK_ENUM && in->enm.idx >= 0 && in->enm.idx < n ? in->enm.idx : -1;
    value_free(in);
    return idx;
}

static DEF_GETTER(attr_model) {
    return val_enum((int)printer_from(self)->set.icfg.model, k_model_names, 2);
}

static DEF_SETTER(attr_model_set) {
    iw_printer_t *p = printer_from(self);
    int idx = enum_index(&in, 2);
    if (idx < 0)
        return val_err("model: expected \"imagewriter\" or \"imagewriter2\"");
    iw_model_t model = (iw_model_t)idx;
    if (p->job.job_active)
        return busy_error("model");
    if (model == p->set.icfg.model)
        return val_none();
    if (model == IW_MODEL_IW1 && p->set.connection == IW_CONN_LOCALTALK)
        return val_err(
            "model: the AppleTalk ImageWriter is an ImageWriter II (the LocalTalk Option card fits no other)");
    // A different printer on the same cable: unplug, swap, power on, plug in
    iw_printer_port_attach(p, false);
    p->set.icfg.model = model;
    p->set.icfg.color_ribbon = model == IW_MODEL_IW2;
    iw_interp_power_on(&p->interp);
    iw_printer_port_attach(p, true);
    iw_printer_update_status(p);
    return val_none();
}

static DEF_GETTER(attr_connection) {
    return val_enum((int)printer_from(self)->set.connection, iw_connection_names, IW_CONN_COUNT);
}

static DEF_SETTER(attr_connection_set) {
    iw_printer_t *p = printer_from(self);
    int conn = enum_index(&in, IW_CONN_COUNT);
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
    if (!iw_printer_set_connection(p, (iw_connection_t)conn))
        return val_err("connection: the LocalTalk Option card fits only the ImageWriter II");
    iw_printer_update_status(p);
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
    iw_printer_update_ready(p);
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
    return val_enum((int)printer_from(self)->set.paper, iw_paper_names, iw_paper_count);
}

static DEF_SETTER(attr_paper_set) {
    iw_printer_t *p = printer_from(self);
    int idx = enum_index(&in, (int)iw_paper_count);
    if (idx < 0)
        return val_err("paper: expected fanfold-letter, letter, a4, legal or fanfold-15in");
    if (p->job.job_active)
        return busy_error("paper");
    p->set.paper = (uint8_t)idx;
    iw_printer_apply_paper(p);
    iw_interp_reconfigure(&p->interp);
    return val_none();
}

static DEF_GETTER(attr_paper_mode) {
    return val_enum(printer_from(self)->set.icfg.cut_sheet ? 1 : 0, k_paper_mode_names, 2);
}

static DEF_SETTER(attr_paper_mode_set) {
    iw_printer_t *p = printer_from(self);
    int mode = enum_index(&in, 2);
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
    return val_enum((int)printer_from(self)->set.buffer_model, iw_buffer_model_names, iw_buffer_model_count);
}

static DEF_SETTER(attr_buffer_model_set) {
    iw_printer_t *p = printer_from(self);
    int idx = enum_index(&in, (int)iw_buffer_model_count);
    if (idx < 0)
        return val_err("buffer_model: expected unlimited, 2k or 32k");
    if (p->job.job_active)
        return busy_error("buffer_model");
    p->set.buffer_model = (uint8_t)idx;
    iw_printer_check_buffer(p);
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
    return val_enum(printer_from(self)->set.icfg.dot_shape == IW_DOT_SQUARE ? 1 : 0, k_dot_shape_names, 2);
}

static DEF_SETTER(attr_dot_shape_set) {
    iw_printer_t *p = printer_from(self);
    int shape = enum_index(&in, 2);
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
    iw_printer_update_ready(p);
    iw_printer_update_status(p);
    iw_printer_resume_input(p);
    return val_none();
}

static DEF_GETTER(attr_paper_out) {
    return val_bool(printer_from(self)->set.paper_out);
}

static DEF_SETTER(attr_paper_out_set) {
    iw_printer_t *p = printer_from(self);
    p->set.paper_out = in.b;
    iw_printer_update_ready(p);
    iw_printer_update_status(p);
    iw_printer_resume_input(p);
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
    iw_printer_update_ready(p);
    iw_printer_update_status(p);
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
     .attr = {.type = VK_ENUM, .enum_values = k_model_names, .get = attr_model, .set = attr_model_set}},
    {.kind = MK_ATTR,
     .name = "connection",
     .doc = "Where it is plugged in: none, serial-a or serial-b (machine.printer); always localtalk, the "
            "LocalTalk Option card, for machine.appletalk.printer", .examples = EXAMPLES("machine.printer.connection = \"serial-b\""),
     .attr = {.type = VK_ENUM, .enum_values = iw_connection_names, .get = attr_connection, .set = attr_connection_set}},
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
     .attr = {.type = VK_ENUM, .enum_values = iw_paper_names, .get = attr_paper, .set = attr_paper_set}},
    {.kind = MK_ATTR,
     .name = "paper_mode",
     .doc = "continuous (fanfold) or cut-sheet (each form feed ejects the sheet)",
     .attr = {.type = VK_ENUM, .enum_values = k_paper_mode_names, .get = attr_paper_mode, .set = attr_paper_mode_set}},
    {.kind = MK_ATTR,
     .name = "idle_timeout_ms",
     .flags = M_CAT_ADVANCED,
     .doc = "Guest time with no input after which a serial job ends",
     .attr = {.type = VK_UINT, .get = attr_idle_timeout, .set = attr_idle_timeout_set}},
    {.kind = MK_ATTR,
     .name = "buffer_model",
     .flags = M_CAT_ADVANCED,
     .doc = "Input buffer: unlimited (default), or a simulated 2k or 32k one that prints at about the printer's "
            "speed and drops the ready line (or sends XOFF) when full, to test a driver's flow control", .attr = {.type = VK_ENUM,
              .enum_values = iw_buffer_model_names,
              .get = attr_buffer_model,
              .set = attr_buffer_model_set}},
    {.kind = MK_ATTR,
     .name = "resolution",
     .flags = M_CAT_ADVANCED,
     .doc = "Raster resolution of the PDF's pages: 288 or 576 dpi",
     .attr = {.type = VK_UINT, .get = attr_resolution, .set = attr_resolution_set}},
    {.kind = MK_ATTR,
     .name = "dot_shape",
     .flags = M_CAT_ADVANCED,
     .doc = "disc (like the wires) or square (crisp, for diagnosis)",
     .attr = {.type = VK_ENUM, .enum_values = k_dot_shape_names, .get = attr_dot_shape, .set = attr_dot_shape_set}},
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
OBJECT_LIFE_SAVE_LOAD(iw_printer_class_life, iw_printer_t, iw_printer_checkpoint, iw_printer_load);

// Built by the engine (machine_build.h): a printer with no cable yet; its
// machine connects the serial one to the SCC (iw_printer_connect).
static void *iw_printer_build_construct(struct object *self, const void *params, struct config *cfg) {
    const iw_printer_params_t *pp = params;
    return iw_printer_new(self, cfg->scheduler, NULL, pp->network);
}
// Freed with the machine
OBJECT_DESTROY_WITH(iw_printer_build_destroy, iw_printer_t, iw_printer_delete)
// The printer's entry
static const param_field_t iw_printer_fields[] = {
    PARAM_FIELD(iw_printer_params_t, network, PARAM_BOOL, "network"),
};
static const object_build_ops_t iw_printer_build = {
    PARAM_FIELDS(iw_printer_fields), .construct = iw_printer_build_construct, .destroy = iw_printer_build_destroy};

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
