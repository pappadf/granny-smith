// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// headless_main.c
// Command-line entry point for running the emulator without a GUI.

#include "checkpoint_images.h"
#include "platform.h"

#include "headless.h"

#include "api.h"
#include "appletalk.h"
#include "checkpoint_machine.h"
#include "core_init.h"
#include "cpu.h"
#include "debug.h"
#include "floppy.h"
#include "gs_assert.h"
#include "gs_lua.h"
#include "image.h"
#include "json_value.h"
#include "log.h"
#include "machine.h"
#include "machine_config.h"
#include "memory.h"
#include "nubus.h"
#include "platform_hooks.h"
#include "printer_sink.h"
#include "prom.h"
#include "rom.h"
#include "scheduler.h"
#include "scsi.h"
#include "shell.h"
#include "storage_util.h"
#include "system.h"
#include "vrom.h"
#include "event/event.h"
#include "io/io_worker.h"
#include "job/job.h"
#include "mailbox/mailbox.h"
#include "record/record.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#if defined(__linux__) || defined(__APPLE__)
#include <execinfo.h>
#endif

// The host directory published as the default AppleShare volume, resolved at
// startup from --shared-dir or $GS_SHARED_DIR.  The path literal lives here in
// the platform layer, never in src/core (PR #69): core only ever executes the
// tree operation it is handed.  Empty means "no default volume".
static char g_shared_dir[PATH_MAX];

// Where the LaserWriter's documents land, from --print-dir or $GS_PRINT_DIR.
// Empty means "no directory": a finished job is logged and dropped.
static char g_print_dir[PATH_MAX];

// The console name of a printer: its file-name slug, else its display name
// in lower case ("laserwriter").
static void hl_print_who(char *out, size_t cap, const char *printer, const char *slug) {
    const char *src = slug && *slug ? slug : printer ? printer : "printer";
    size_t n = 0;
    for (; src[n] && n + 1 < cap; n++)
        out[n] = (char)tolower((unsigned char)src[n]);
    out[n] = '\0';
}

// Write a print job's output to <print-dir>/<name>: the one writer under the
// document and capture sinks (the caller has checked --print-dir).  True with
// the path written in `path`, or false with the reason printed.
static bool hl_print_write(const char *who, const char *name, const void *data, size_t len, char *path,
                           size_t path_cap) {
    if (mkdir(g_print_dir, 0755) != 0 && errno != EEXIST) {
        printf("%s: cannot create print directory %s: %s\n", who, g_print_dir, strerror(errno));
        return false;
    }
    snprintf(path, path_cap, "%s/%s", g_print_dir, name);
    FILE *f = fopen(path, "wb");
    if (!f) {
        printf("%s: cannot write %s: %s\n", who, path, strerror(errno));
        return false;
    }
    size_t wrote = fwrite(data, 1, len, f);
    fclose(f);
    if (wrote != len)
        printf("%s: short write to %s (%zu of %zu bytes)\n", who, path, wrote, len);
    return true;
}

// Platform sink for a finished document from any printer (printer_sink.h):
// <print-dir>/<printer_file_name>.  An error outcome keeps its document (the
// pages shown before the error are in it) and is reported on the console.
void printer_sink_document(const printer_document_t *doc) {
    char who[64];
    hl_print_who(who, sizeof who, doc->printer, doc->slug);
    if (!g_print_dir[0]) {
        printf("%s: job %u '%s' (%u pages) discarded: no --print-dir\n", who, (unsigned)doc->job_id, doc->title,
               (unsigned)doc->pages);
        return;
    }
    char name[PRINTER_TITLE_MAX + 64], path[PATH_MAX + sizeof name];
    printer_file_name(name, sizeof name, doc->slug, doc->job_id, doc->title, "pdf");
    if (!hl_print_write(who, name, doc->pdf, doc->pdf_len, path, sizeof path))
        return;
    if (doc->ok)
        printf("%s: job %u '%s': %u pages -> %s\n", who, (unsigned)doc->job_id, doc->title, (unsigned)doc->pages, path);
    else
        printf("%s: job %u '%s': %u pages -> %s (%s)\n", who, (unsigned)doc->job_id, doc->title, (unsigned)doc->pages,
               path, doc->detail);
}

// Platform sink for a printer job's raw input (the printer's `capture`):
// <print-dir>/<printer_file_name>, beside its PDF.
void printer_sink_capture(const printer_capture_t *cap) {
    char who[64];
    hl_print_who(who, sizeof who, cap->printer, cap->slug);
    if (!g_print_dir[0]) {
        printf("%s: job %u input (%zu bytes) discarded: no --print-dir\n", who, (unsigned)cap->job_id, cap->len);
        return;
    }
    char name[64], path[PATH_MAX + sizeof name];
    printer_file_name(name, sizeof name, cap->slug, cap->job_id, NULL, cap->ext);
    if (hl_print_write(who, name, cap->data, cap->len, path, sizeof path))
        printf("%s: job %u input%s -> %s\n", who, (unsigned)cap->job_id, cap->complete ? "" : " (cut off)", path);
}

// VBL is
// no longer a scheduler event armed per machine: the run loop injects it
// imperatively, one VBL pulse per frame-unit, via scheduler_run_frame() — the
// same path web2's scheduler_main_loop() takes.  See hl_run_statement
// / the main loop below, and docs/internals/core/scheduler/scheduler.md §10.

// The loop's flags (headless.h).  The handlers only set a flag: nothing a
// signal handler may call (signal-safety(7)) stops a scheduler, so the loops
// act on them -- SIGTERM ends every loop and stops the machine, SIGINT is
// Ctrl-C (hl_interrupt).
volatile sig_atomic_t g_running = 1;
volatile sig_atomic_t g_interrupted = 0;
volatile sig_atomic_t g_quit_requested = 0;

// SIGINT: Ctrl-C
static void sigint_handler(int sig) {
    (void)sig;
    g_interrupted = 1; // the loop acts: cancel stdin's job, stop its run
}

// SIGTERM: shut down
static void sigterm_handler(int sig) {
    (void)sig;
    g_running = 0; // every loop checks it; hl_run_statement stops the machine
}

// Install `handler` for `sig`.  SA_RESTART keeps the semantics signal() had
// here (glibc's BSD signal): a blocking getline on stdin survives a Ctrl-C;
// poll()-based waits return EINTR and re-check the flags.
static void install_signal(int sig, void (*handler)(int)) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    sigaction(sig, &sa, NULL);
}

// Print usage information
static void print_usage(const char *program) {
    printf("Usage: %s rom=<file> [hd=<file>] [cdrom=<file>] [fd=<file>] [script=<file>]\n", program);
    printf("\n");
    printf("Arguments:\n");
    printf("  rom=<file>      ROM image file (required)\n");
    printf("  ram=<kb>        RAM size in kilobytes (default: machine-specific)\n");
    printf("  model=<id>      Machine model (e.g. pm8500) when the ROM serves several;\n");
    printf("                  default: the first model the ROM identifies as\n");
    printf("  hd=<file>       Hard disk image (optional, repeatable): each goes into the model's\n");
    printf("                  next hard-disk bay, the boot bay first (the ProFile on a Lisa)\n");
    printf("  cdrom=<file>    CD-ROM image (optional, once): into the model's CD bay --\n");
    printf("                  SCSI ID 3 on a Macintosh, 0 on a Network Server\n");
    printf("  fd=<file>       Floppy disk image file (optional, can specify multiple)\n");
    printf("  fd0=<file>      Floppy disk image for drive 0 (internal)\n");
    printf("  fd1=<file>      Floppy disk image for drive 1 (the second position; it gets a drive)\n");
    printf("  config=<doc>    configuration document: a JSON file, or JSON inline\n");
    printf("                  (see catalog.default_config); the arguments here are shorthand\n");
    printf("  drive=<spec>    add a drive, bay:type[:image] (the bay by its path, as\n");
    printf("                  catalog.profile lists it; type hd or cd; repeatable), e.g.\n");
    printf("                  drive=machine.scsi.bus.device[4]:hd:data.img\n");
    printf("                  a CD-ROM drive may name its model:\n");
    printf("                  drive=machine.scsi.bus.device[3]:cd@applecd600i\n");
    printf("  video_card=<id> NuBus video card for the configurable slot (e.g. 824gc);\n");
    printf("                  default: the machine's default card\n");
    printf("  slots=<spec>    expansion-slot cards, 'SLOT=CARD[,key=value]*;...'\n");
    printf("                  (e.g. slots='$A=824gc,mode=gc_640x480_8bpp;$B=mdc_8_24,rom=substitute')\n");
    printf("  monitor=<id>    monitor on the built-in video port ('none' = unconnected,\n");
    printf("                  which hands the screen to a NuBus card)\n");
    printf("  script=<file>   Lua script file to run at startup (optional)\n");
    printf("\n");
    printf("  Startup order: script= first, then --script-stdin, then the daemon or the\n");
    printf("  interactive prompt.  A `quit` in a script, or a script= that fails, ends the\n");
    printf("  run there (a daemon still prints READY, then exits).\n");
    printf("\n");
    printf("Options:\n");
    printf("  --help, -h      Display this help message\n");
    printf("  --speed=MODE    Pacing mode: paced, accelerated, turbo (default: paced). Headless\n");
    printf("                  runs are budget-driven; only 'accelerated' changes execution\n");
    printf("                  (more instructions per frame-unit, machine.scheduler.speed multiplier).\n");
    printf("  --cycles=N      Run for N CPU cycles then exit (for testing)\n");
    printf("  --quiet, -q     Suppress startup messages\n");
    printf("  --daemon        Start in daemon mode (TCP socket interface for AI agents).\n");
    printf("                  Listens on 127.0.0.1 with NO authentication: any local process\n");
    printf("                  can run any statement, host file access included, as this user\n");
    printf("  --port=PORT     TCP port for daemon mode (default: 6800)\n");
    printf("  --kill          Kill existing daemon on same port before starting (SIGTERM,\n");
    printf("                  SIGKILL after 5 s); PID file /tmp/gs-headless-<port>.pid\n");
    printf("  --script-stdin  Read script commands from stdin instead of a file\n");
    printf("  --var NAME=VAL  Set a shell variable (can be repeated)\n");
    printf("  --no-prompt     Disable the prompt status line for all connections\n");
    printf("  --checkpoint-dir=DIR  Machine directory: writable image deltas and the quick checkpoint\n");
    printf("                       (default: none; deltas in a scratch directory, no quick checkpoint)\n");
    printf("  --shared-dir=DIR     Publish DIR as the default AppleShare volume \"Shared\"\n");
    printf("                       (also settable with $GS_SHARED_DIR; created if missing)\n");
    printf("  --print-dir=DIR      Write each LaserWriter job's PDF as DIR/<job>-<title>.pdf\n");
    printf("                       (also $GS_PRINT_DIR; created if missing; needs a PLATEN=1 build)\n");
    printf("  --calibrate     Time the host-yardstick kernels (CPU benchmarks, metric C) and exit\n");
    printf("  --framed        Core events as `@event <kind> <json>` lines, a job's output as `@out <json>`,\n");
    printf("                  an I/O job's progress as `@progress <json>`, and `@end ok|error` after each\n");
    printf("                  statement (for a client that parses)\n");
    printf("  --io=sync       No I/O worker: file work runs on the emulator thread (a bisecting aid)\n");
    printf("  --record=PATH   Record the screen and sound to PATH (.mkv) from the first frame (recorder.start)\n");
    printf("  --recorder=inline  Code recordings on the emulator thread, not a recorder thread (byte-identical)\n");
    printf("\n");
    printf("Examples:\n");
    printf("  %s rom=plus.rom\n", program);
    printf("  %s rom=plus.rom hd=disk.img\n", program);
    printf("  %s rom=plus.rom fd=system.dsk script=boot.lua\n", program);
    printf("  %s --daemon rom=iix-iicx-se30-97221136.rom\n", program);
    printf("  %s --daemon --port=7000 rom=iix-iicx-se30-97221136.rom hd=disk.img\n", program);
}

// Assertion failures seen this run.  A failed GS_ASSERT prints its
// diagnostics and pauses the machine (debug.c diagnose_and_halt) so it can be
// examined on the spot; it does not stop a script, which would otherwise run
// on and pass.  So the run's exit status carries it.
static unsigned g_assert_failures;

static void headless_failure_hook(const char *kind, const char *expr, const char *file, int line, const char *func) {
    (void)expr, (void)func;
    if (strcmp(kind, "assertion") != 0)
        return; // GS_UNIMPLEMENTED: a gap in the model, reported, not a failed invariant
    g_assert_failures++;
    fprintf(stderr, "headless: assertion %u failed at %s:%d -- this run will exit non-zero\n", g_assert_failures,
            file ? file : "<unknown>", line);
}

// The exit status: the scripts' own (`script_rc`, from script= and
// --script-stdin), or 3 if any assertion failed.
static int headless_exit_code(int script_rc) {
    if (g_assert_failures) {
        fprintf(stderr, "headless: %u assertion failure(s) this run\n", g_assert_failures);
        if (script_rc == 0)
            return 3;
    }
    return script_rc;
}

// Platform impl of platform_quit (the weak default in system.c says "not
// supported": the browser owns the page).
int platform_quit(void) {
    g_quit_requested = 1;
    // Stop scheduler to break out of any running emulation
    scheduler_t *sched = system_scheduler();
    if (sched) {
        scheduler_stop(sched);
    }
    return 0;
}

// ============================================================================
// The loop: frame, drain, and scripts as jobs
// ============================================================================
//
// Headless is a client of its own mailbox (mailbox.h, "an in-process
// client").  Every statement -- from the script file, stdin, the REPL or a
// daemon connection -- is posted as a REQ_SCRIPT and runs as a job
// (job/job.h), exactly as a terminal line does in the browser; this thread
// does what the browser's tick does: one frame-unit when the machine runs,
// then a drain, which steps the job's task and delivers its result.  `scheduler.run N` inside a
// script waits for N because the job waits for its mode; `scheduler.run`
// returns at once and the machine runs on between statements.

#define HL_DRIVE_ARG_MAX 512 // the longest drive= argument (bay:type:image)
#define HL_MBX_RING      (64u << 10)

static mailbox_t g_mbx;
static uint8_t g_mbx_region[GS_MBX_ALIGN + GS_MBX_CTRL_WORDS * 4u + 2 * HL_MBX_RING];
static mailbox_client_t g_cli;
static int g_framed = 0; // --framed: @event / @end lines on stdout
static int g_io_sync = 0; // --io=sync: no I/O worker
static uint32_t g_foreground_job = 0; // the statement in flight (its request id)
static uint32_t g_foreground_client = 0;

// Core events (event.h): with --framed each one is a line a client can
// parse; otherwise they are silent here (the REPL prints its own state).
void event_emit(event_kind_t kind, const char *json) {
    if (!g_framed)
        return;
    printf("@event %u %s\n", (unsigned)kind, json);
    fflush(stdout);
}

uint32_t platform_current_client(void) {
    return mailbox_current_client(&g_mbx);
}

static void hl_mailbox_init(void) {
    if (!mailbox_init(&g_mbx, g_mbx_region, HL_MBX_RING, HL_MBX_RING, object_eval)) {
        fprintf(stderr, "headless: mailbox init failed\n");
        exit(1);
    }
    mailbox_client_init(&g_cli, &g_mbx);
    mailbox_set_ready(&g_mbx);
}

// The daemon's pacing (--speed=, scheduler.mode / speed / max_speed): host
// state, so it outlives every machine and is never in a checkpoint.  Headless
// execution is budget-driven and never consults the *pacing*; 'accelerated'
// does change execution -- frame-units retire more instructions at the
// lowered effective CPI, at the pinned scheduler.speed.
static host_pacing_t s_pacing = HOST_PACING_DEFAULT;

host_pacing_t *platform_pacing(void) {
    return &s_pacing;
}

// A new machine is the active one: what the session counts of the previous
// machine is not compared with it (the --max-cycles count, main()).
static bool s_count_rebase;

void platform_machine_attached(void) {
    s_count_rebase = true;
}

// --cycles: the instruction budget for the session (0 = none), and what has
// been spent of it.  Counts across every machine the session runs: a
// machine.boot or checkpoint.load replaces the one being counted, and the
// count carries on from the new one's start (platform_machine_attached)
// rather than subtracting across them.
static uint64_t s_max_cycles;
static uint64_t s_spent_cycles;
static uint64_t s_last_cycles;
static bool s_cycles_counting; // hl_cycles_start has run

void hl_cycles_start(void) {
    s_cycles_counting = true;
    s_count_rebase = true; // count from here, not from the session's start
}

// True once the --cycles budget is spent (never without one).
static bool cycle_budget_spent(void) {
    if (!s_max_cycles || !s_cycles_counting)
        return false;
    uint64_t now = cpu_instr_count();
    if (s_count_rebase) {
        s_count_rebase = false;
        s_last_cycles = now;
    }
    if (now > s_last_cycles)
        s_spent_cycles += now - s_last_cycles;
    s_last_cycles = now;
    return s_spent_cycles >= s_max_cycles;
}

// One turn of the loop: a frame-unit if the machine runs, then the drain.
// Returns whether anything happened (a frame ran or a request was served).
// One frame, when the machine runs.  Also the frame runner (job.h) a tree
// call that cannot suspend runs while it waits for the mode it started.
static bool hl_run_frame(void) {
    scheduler_t *sched = system_scheduler();
    config_t *cfg = system_config();
    if (sched && cfg && scheduler_is_running(sched)) {
        scheduler_run_frame(sched, &s_pacing);
        return true;
    }
    return false;
}

static void hl_frame_runner(void) {
    if (!hl_run_frame())
        usleep(1000);
}

bool hl_pump_once(void) {
    // Every loop pumps here -- the REPL, the daemon, a statement holding the
    // line with a run -- so this is where --cycles ends the session: as
    // `quit` does, which each of them already honours.
    if (!g_quit_requested && cycle_budget_spent()) {
        fprintf(stderr, "\nReached cycle limit (%llu cycles)\n", (unsigned long long)s_max_cycles);
        platform_quit();
    }
    bool did = hl_run_frame();
    log_files_poll(); // a log file's buffer reaches the file, running or not
    if (mailbox_drain(&g_mbx, 0, NULL) > 0)
        did = true;
    if (job_layer_has_work())
        did = true;
    return did;
}

// A job's records on the EVT_LOG ring (mailbox.h), each one JSON object
// whose "event" names it.  Framed, `output` goes to the client as an `@out`
// line and the annotations (value_begin / value / error) as `@value_begin
// <json>`, `@value <json>`, `@error <json>` lines among them.  Unframed, an
// output record's text is printed and an error's lines go to stderr; the
// rest is ignored.  The record is read with the one JSON reader
// (json_value_parse), so every escape the core writes decodes, whatever
// the field order.
static void hl_print_log_record(const char *json) {
    static const char *const annotations[] = {"value_begin", "value", "error"};
    value_t rec;
    if (!json_value_parse(json, &rec, NULL, 0))
        return;
    const char *event = val_as_str(value_map_get(&rec, "event"));
    if (!event) {
        value_free(&rec);
        return;
    }
    if (g_framed) {
        bool forward = strcmp(event, "output") == 0;
        for (size_t i = 0; !forward && i < GS_ARRAY_LEN(annotations); i++)
            forward = strcmp(event, annotations[i]) == 0;
        if (forward) {
            printf("@%s %s\n", strcmp(event, "output") == 0 ? "out" : event, json);
            fflush(stdout);
        }
    } else if (strcmp(event, "output") == 0) {
        const char *text = val_as_str(value_map_get(&rec, "text"));
        if (text) {
            fputs(text, stdout);
            fflush(stdout);
        }
    } else if (strcmp(event, "error") == 0) {
        // The core writes a job's error only as this record; a `truncated`
        // record's full text is already on stderr.
        const value_t *truncated = value_map_get(&rec, "truncated");
        const value_t *lines = value_map_get(&rec, "lines");
        if (!(truncated && val_as_bool(truncated)) && lines && lines->kind == VK_LIST) {
            fflush(stdout); // keep the job's text before its error
            for (size_t i = 0; i < lines->list.len; i++) {
                const char *line = val_as_str(&lines->list.items[i]);
                if (line)
                    fprintf(stderr, "%s\n", line);
            }
            fflush(stderr);
        }
    }
    value_free(&rec);
}

// Takes every event off the ring: a job's output is printed, the result
// of `id` (when non-zero) is reported through *rc.  Returns whether that
// result arrived.
static bool hl_take_events(uint32_t id, int *rc) {
    static uint8_t buf[128u << 10];
    uint32_t len, kind;
    bool got = false;
    while ((kind = mailbox_client_take(&g_cli, buf, sizeof buf, &len)) != 0) {
        if (kind == GS_MBX_EVT_RESULT) {
            if (id && RD_LE32(buf + 4 * GS_MBX_RESULT_ID) == id) {
                *rc = RD_LE32(buf + 4 * GS_MBX_RESULT_OK) ? 0 : -1;
                got = true;
            }
        } else if (kind == GS_MBX_EVT_PROGRESS && g_framed && len < sizeof buf) {
            uint32_t n = RD_LE32(buf + 4 * GS_MBX_EVENT_JSON_LEN);
            char *json = (char *)buf + 4 * GS_MBX_EVENT_WORDS;
            if (4 * GS_MBX_EVENT_WORDS + n < sizeof buf) {
                json[n] = '\0';
                printf("@progress %s\n", json);
                fflush(stdout);
            }
        } else if (kind == GS_MBX_EVT_LOG && len < sizeof buf) {
            uint32_t n = RD_LE32(buf + 4 * GS_MBX_EVENT_JSON_LEN);
            char *json = (char *)buf + 4 * GS_MBX_EVENT_WORDS;
            if (4 * GS_MBX_EVENT_WORDS + n < sizeof buf) {
                json[n] = '\0';
                hl_print_log_record(json);
            }
        }
    }
    return got;
}

// Ctrl-C, exactly (the same rule as the browser terminal): cancel the
// statement in flight if there is one, else stop a run stdin started, else
// stop whatever runs -- headless has no toolbar, so an unowned run (the
// boot) is the user's to stop too.
static void hl_interrupt(uint32_t client) {
    scheduler_t *s = system_scheduler();
    if (g_foreground_job && g_foreground_client == client) {
        job_cancel(client, g_foreground_job);
        return;
    }
    if (s && !scheduler_stop_owned(s, client))
        scheduler_stop_owned(s, 0);
}

// SIGTERM arrived (g_running cleared): stop the machine, once, so a run in
// flight ends and every loop can unwind.  The handler only sets the flag.
static void hl_honour_sigterm(void) {
    static bool done;
    if (g_running || done)
        return;
    done = true;
    scheduler_t *sched = system_scheduler();
    if (sched)
        scheduler_stop(sched);
}

// Runs one statement as a job and waits for its result (headless.h).
int hl_run_statement(uint32_t client, const char *src) {
    uint32_t id = mailbox_client_script(&g_cli, client, src, strlen(src));
    if (!id) {
        printf("error: statement too long for the mailbox\n");
        return -1;
    }
    g_foreground_job = id;
    g_foreground_client = client;
    double last_heartbeat = host_time_ms();
    uint64_t start_instr = cpu_instr_count();
    bool cancelled_for_quit = false; // `quit` or SIGTERM: the job was cancelled
    int rc = -1;
    for (;;) {
        bool did = hl_pump_once();
        // Results: ours ends the wait; another client's (none today) is
        // dropped.  The job's output is printed as it arrives.
        if (hl_take_events(id, &rc))
            break;
        if (g_interrupted) {
            g_interrupted = 0;
            hl_interrupt(HL_CLIENT_STDIN);
            printf("\n[Interrupted]\n");
        }
        hl_honour_sigterm();
        if ((g_quit_requested || !g_running) && !cancelled_for_quit) {
            // `quit` inside a script, or SIGTERM: the machine is stopped;
            // the script must not start the next run.
            cancelled_for_quit = true;
            job_cancel(client, id);
        }
        scheduler_t *sched = system_scheduler();
        bool running = sched && scheduler_is_running(sched);
        if (running) {
            double now = host_time_ms();
            if (now - last_heartbeat >= 1000.0) {
                uint64_t current = cpu_instr_count();
                printf("# running... %llu instructions (+%llu since start)\n", (unsigned long long)current,
                       (unsigned long long)(current - start_instr));
                fflush(stdout);
                last_heartbeat = now;
            }
        }
        daemon_watch_statement(client, running); // a no-op without a daemon client
        if (!did && !running)
            usleep(1000);
    }
    g_foreground_job = 0;
    if (g_framed) {
        printf("@end %s\n", rc == 0 ? "ok" : "error");
        fflush(stdout);
    }
    return rc;
}

// === Statements from a stream (headless.h) =================================
//
// The daemon (headless_daemon.c), stdin and the REPL all feed lines to this
// one assembler and run each statement the moment it is complete.

// The length of a long bracket opening at s[i] ('[' then n '=' then '['),
// with *level = n + 1; 0 when s[i] opens none.
static size_t long_open(const char *s, size_t i, size_t len, int *level) {
    size_t j = i + 1;
    while (j < len && s[j] == '=')
        j++;
    if (j < len && s[j] == '[') {
        *level = (int)(j - i - 1) + 1;
        return j - i + 1;
    }
    return 0;
}

// Feed one line to the scan.  Keywords inside strings and comments do not
// count; a line comment ends with the line.
static void stmt_scan_line(stmt_scan_t *sc, const char *s, size_t len) {
    size_t i = 0;
    while (i < len) {
        char c = s[i];
        if (sc->long_level) {
            // Inside [==[ ... ]==]: look for its closing bracket
            if (c == ']') {
                size_t j = i + 1;
                while (j < len && s[j] == '=')
                    j++;
                if (j < len && s[j] == ']' && (int)(j - i - 1) + 1 == sc->long_level) {
                    sc->long_level = 0;
                    sc->long_comment = false;
                    i = j + 1;
                    continue;
                }
            }
            i++;
            continue;
        }
        if (sc->quote) {
            if (c == '\\')
                i += 2; // an escape: the next byte is never the closing quote
            else if (c == sc->quote) {
                sc->quote = 0;
                i++;
            } else
                i++;
            continue;
        }
        if (c == '"' || c == '\'') {
            sc->quote = c;
            i++;
        } else if (c == '-' && i + 1 < len && s[i + 1] == '-') {
            int level = 0;
            size_t n = i + 2 < len && s[i + 2] == '[' ? long_open(s, i + 2, len, &level) : 0;
            if (!n)
                return; // a line comment: the rest of the line
            sc->long_level = level;
            sc->long_comment = true;
            i += 2 + n;
        } else if (c == '[') {
            int level = 0;
            size_t n = long_open(s, i, len, &level);
            if (n) {
                sc->long_level = level;
                i += n;
            } else {
                sc->brackets++;
                i++;
            }
        } else if (c == '(' || c == '{') {
            sc->brackets++;
            i++;
        } else if (c == ')' || c == '}' || c == ']') {
            sc->brackets--;
            i++;
        } else if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_') {
            size_t j = i;
            while (j < len && ((s[j] >= 'a' && s[j] <= 'z') || (s[j] >= 'A' && s[j] <= 'Z') ||
                               (s[j] >= '0' && s[j] <= '9') || s[j] == '_'))
                j++;
            size_t n = j - i;
            // Not a field name (t.end is not Lua; a.do would not be either)
            bool field = i > 0 && s[i - 1] == '.' && !(i > 1 && s[i - 2] == '.');
            if (!field) {
                if ((n == 8 && !memcmp(s + i, "function", 8)) || (n == 2 && !memcmp(s + i, "do", 2)) ||
                    (n == 2 && !memcmp(s + i, "if", 2)) || (n == 6 && !memcmp(s + i, "repeat", 6)))
                    sc->blocks++;
                else if ((n == 3 && !memcmp(s + i, "end", 3)) || (n == 5 && !memcmp(s + i, "until", 5)))
                    sc->blocks--;
            }
            i = j;
        } else {
            i++;
        }
    }
    // A short string does not run on past its line (Lua would say so)
    sc->quote = 0;
}

// The scan's verdict: true when the statement certainly is not complete yet
// (a block, bracket or long string still open), so the full check can wait.
// At most every 64 lines the full check runs anyway, so a line the scan
// misreads delays a statement by a bounded amount, never for good.
static bool stmt_scan_incomplete(stmt_scan_t *sc) {
    if (sc->blocks <= 0 && sc->brackets <= 0 && !sc->long_level)
        return false;
    if (++sc->lines_since_check >= 64) {
        sc->lines_since_check = 0;
        return false;
    }
    return true;
}

// Blank lines outside a statement are skipped.
int stmt_feed_line(stmt_asm_t *a, const char *line, size_t len) {
    while (len > 0 && line[len - 1] == '\r')
        len--;
    if (len == 0 && a->len == 0)
        return 0;
    if (a->len + len + 2 > STMT_MAX) {
        stmt_reset(a);
        return -1;
    }
    if (a->len + len + 2 > a->cap) {
        size_t cap = a->cap ? a->cap : 4096;
        while (cap < a->len + len + 2)
            cap *= 2;
        char *grown = realloc(a->buf, cap);
        if (!grown) {
            stmt_reset(a);
            return -1;
        }
        a->buf = grown;
        a->cap = cap;
    }
    memcpy(a->buf + a->len, line, len);
    a->len += len;
    a->buf[a->len++] = '\n';
    a->buf[a->len] = '\0';
    stmt_scan_line(&a->scan, line, len);
    // The first line always gets the full check (it may be a command line,
    // which the scan does not understand); a Lua chunk running on is
    // checked again only once the scan says it could be complete.
    if (a->lines++ > 0 && stmt_scan_incomplete(&a->scan))
        return 0;
    return gs_lua_needs_continuation(a->buf) ? 0 : 1;
}

// Empty the assembler for the next statement (keeps its buffer)
void stmt_reset(stmt_asm_t *a) {
    a->len = 0;
    a->lines = 0;
    a->scan = (stmt_scan_t){0};
    if (a->buf)
        a->buf[0] = '\0';
}

// Release the assembler's buffer
void stmt_free(stmt_asm_t *a) {
    free(a->buf);
    *a = (stmt_asm_t){0};
}

// Parse key=value argument, returns value or NULL if key doesn't match
static const char *parse_arg(const char *arg, const char *key) {
    size_t key_len = strlen(key);
    if (strncmp(arg, key, key_len) == 0 && arg[key_len] == '=') {
        return arg + key_len + 1;
    }
    return NULL;
}

// Run a script file: one `dofile` as a job, so `require` and `dofile` paths
// inside it resolve relative to the file and diagnostics carry its name.
// Returns the script's exit status: 0, or 1 when it failed.
static int run_script_file(const char *filename) {
    printf("> running %s\n", filename);
    char stmt[4096];
    size_t o = 0;
    o += (size_t)snprintf(stmt + o, sizeof stmt - o, "dofile(\"");
    for (const char *c = filename; *c && o + 4 < sizeof stmt; c++) {
        if (*c == '"' || *c == '\\')
            stmt[o++] = '\\';
        stmt[o++] = *c;
    }
    snprintf(stmt + o, sizeof stmt - o, "\")");
    int result = hl_run_statement(HL_CLIENT_STDIN, stmt);
    if (result != 0) {
        // A script aborts on the first error and never reaches its
        // `quit`, so exit here instead of dropping into the interactive
        // loop.
        g_quit_requested = 1;
        return 1;
    }
    return 0;
}

// Run statements from stdin, each as soon as it is complete: a
// line at a time through the statement assembler, so a multi-line block
// runs when it closes.  getline, not a 1024-byte fgets: a longer line used to
// be split into two statements.  Returns the exit status: 1 if any statement
// failed, else 0.
static int run_script_stdin(void) {
    int exit_code = 0;
    stmt_asm_t stmt = {0};
    char *line = NULL;
    size_t line_cap = 0;
    char *last_cmd = NULL;
    ssize_t n;
    while (g_running && !g_quit_requested && (n = getline(&line, &line_cap, stdin)) >= 0) {
        size_t len = (size_t)n;
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r'))
            line[--len] = '\0';

        // Skip comments
        if (line[0] == '#')
            continue;

        // An empty line repeats the last command -- only outside a
        // continuation.
        if (len == 0 && stmt.len == 0) {
            if (!last_cmd)
                continue;
            free(line);
            line = strdup(last_cmd);
            line_cap = line ? strlen(line) + 1 : 0;
            if (!line)
                break;
            len = strlen(line);
        } else if (stmt.len == 0) {
            free(last_cmd);
            last_cmd = strdup(line);
        }

        int r = stmt_feed_line(&stmt, line, len);
        if (r < 0) {
            printf("error: statement too long (over %u bytes); discarded\n", STMT_MAX);
            exit_code = 1;
            continue;
        }
        if (r == 0)
            continue;

        printf("> %s\n", stmt.buf);
        int result = hl_run_statement(HL_CLIENT_STDIN, stmt.buf); // interactive: results print
        stmt_reset(&stmt);
        if (result != 0)
            exit_code = 1;
    }
    if (stmt.len) {
        printf("error: incomplete chunk at end of input; not run\n");
        exit_code = 1;
    }
    stmt_free(&stmt);
    free(line);
    free(last_cmd);
    return exit_code;
}

// Shell prompt -- shared builder in shell.c (same text as the web shell)
static void print_prompt(void) {
    char buf[256];
    shell_build_prompt(buf, sizeof(buf));
    printf("%s", buf);
    fflush(stdout);
}

// The REPL's stdin, read with read() into our own buffer.  A FILE* would
// read ahead: paste three lines and getline returns the first while the
// other two sit in stdio's buffer, where poll() on the descriptor cannot see
// them -- they ran only when more input arrived.  Here the buffer is ours,
// so a complete line in it is taken before the descriptor is waited on.
static char *g_stdin_buf;
static size_t g_stdin_len, g_stdin_cap;
static bool g_stdin_eof;

// Take the next line out of g_stdin_buf into `line` (NUL-terminated, without
// its newline; the caller frees it), waiting up to `timeout_ms` for input when
// none is buffered.  At end of input the unterminated remainder is the last
// line.  Returns false when there is no line yet (or no more input).
static bool stdin_take_line(int timeout_ms, char **line, size_t *len) {
    char *nl = g_stdin_len ? memchr(g_stdin_buf, '\n', g_stdin_len) : NULL;
    if (!nl && !g_stdin_eof) {
        struct pollfd pfd = {.fd = STDIN_FILENO, .events = POLLIN, .revents = 0};
        if (poll(&pfd, 1, timeout_ms) > 0) {
            if (g_stdin_cap - g_stdin_len < 4096) {
                size_t cap = g_stdin_cap ? g_stdin_cap * 2 : 8192;
                char *grown = realloc(g_stdin_buf, cap);
                if (!grown)
                    return false;
                g_stdin_buf = grown;
                g_stdin_cap = cap;
            }
            ssize_t n = read(STDIN_FILENO, g_stdin_buf + g_stdin_len, g_stdin_cap - g_stdin_len);
            if (n > 0)
                g_stdin_len += (size_t)n;
            else if (n == 0 || (errno != EINTR && errno != EAGAIN))
                g_stdin_eof = true; // end of input (or a dead descriptor): stop polling it
            nl = g_stdin_len ? memchr(g_stdin_buf, '\n', g_stdin_len) : NULL;
        }
    } else if (!nl && timeout_ms > 0) {
        usleep((useconds_t)timeout_ms * 1000); // no input will come: the caller's idle wait
    }
    size_t line_len, used;
    if (nl) {
        line_len = (size_t)(nl - g_stdin_buf);
        used = line_len + 1;
    } else if (g_stdin_eof && g_stdin_len) {
        line_len = used = g_stdin_len;
    } else {
        return false;
    }
    *line = malloc(line_len + 1);
    if (!*line)
        return false;
    memcpy(*line, g_stdin_buf, line_len);
    (*line)[line_len] = '\0';
    *len = line_len;
    memmove(g_stdin_buf, g_stdin_buf + used, g_stdin_len - used);
    g_stdin_len -= used;
    return true;
}

// Poll for shell input (called from the main loop, which passes how long it
// may wait): a line at a time through the statement assembler, with the
// continuation prompt "... " while a block is open.  Returns whether a line
// was taken.
static stmt_asm_t g_repl;

static bool repl_poll(int timeout_ms) {
    char *line;
    size_t len;
    if (!stdin_take_line(timeout_ms, &line, &len))
        return false;
    while (len > 0 && line[len - 1] == '\r')
        line[--len] = '\0';

    int r = stmt_feed_line(&g_repl, line, len);
    free(line);
    if (r < 0) {
        printf("error: statement too long (over %u bytes); discarded\n", STMT_MAX);
        return true;
    }
    if (r == 0) {
        if (g_repl.len) {
            printf("... ");
            fflush(stdout);
        }
        return true;
    }

    hl_run_statement(HL_CLIENT_STDIN, g_repl.buf);
    stmt_reset(&g_repl);
    return true;
}

// Offer the ROM file's sibling *.vrom and *.prom files to the core's
// content-addressed registries.  The platform owns the filesystem: it names
// the directory; core walks it (offer_registry_add_dir), identifies each file
// by content and never fabricates a path itself.  This is what makes sibling
// card ROMs (e.g. the integration harness's tests/data/roms, reached via the
// absolute rom= path) discoverable without core knowing any directory.
static void offer_sibling_card_roms(const char *rom_path) {
    if (!rom_path || !*rom_path)
        return;
    const char *slash = strrchr(rom_path, '/');
    char dir[1024];
    if (slash) {
        size_t dir_len = (size_t)(slash - rom_path);
        if (dir_len == 0)
            dir_len = 1; // ROM at filesystem root → "/"
        if (dir_len >= sizeof(dir))
            return;
        memcpy(dir, rom_path, dir_len);
        dir[dir_len] = '\0';
    } else {
        strcpy(dir, "."); // bare filename → the current directory
    }
    vrom_offer_dir(dir, ".vrom");
    prom_offer_dir(dir, ".prom");
}

// === The platform contract (src/platform/platform.h) =======================

// A script's `machine.boot rom=<elsewhere>` gets the same walk the CLI's
// rom= got at startup; without it a ROM booted from another directory found
// none of the card ROMs beside it (#187).
void platform_offer_sibling_card_roms(const char *rom_path) {
    offer_sibling_card_roms(rom_path);
}

// The host callstack, for the failure handler: glibc's backtrace where there
// is one (this lived in em_main.c's never-compiled native branch).
void platform_print_host_callstack(void) {
    printf("\n=== Host callstack ===\n");
#if defined(__linux__) || defined(__APPLE__)
    void *frames[64];
    int n = backtrace(frames, 64);
    char **syms = backtrace_symbols(frames, n);
    if (syms) {
        for (int i = 0; i < n; i++)
            printf("%s\n", syms[i]);
        free(syms);
        return;
    }
#endif
    printf("(unavailable)\n");
}

// Limits on the repeatable arguments.  Going past one is an error, not a
// warning: a run must not go on without media it was asked for (and in
// daemon mode a warning would reach no client).
#define HL_MAX_HD     8
#define HL_MAX_CDROM  8
#define HL_MAX_DRIVES 16
#define HL_MAX_VARS   64

// Report a repeatable argument given more than `max` times.  Returns main's
// exit status.
static int too_many(const char *program, const char *what, int max, const char *value) {
    fprintf(stderr, "Error: too many %s (at most %d): %s\n", what, max, value);
    fprintf(stderr, "Run %s --help for usage.\n", program);
    return 1;
}

// The REPL: frame-units while the machine runs, a statement from stdin as
// soon as it is complete, until quit, SIGTERM or --cycles (hl_pump_once ends
// the session when the budget is spent).
static void interactive_run(int quiet) {
    if (!quiet)
        printf("\nStarting emulation (Ctrl+C to stop)...\n\n");
    hl_cycles_start();

    while (g_running && !g_quit_requested) {
        // One frame-unit per iteration while the machine runs (the same
        // step web2's tick runs, unthrottled), then the drain; a REPL line
        // runs as a job, the loop pumping inside its wait.  Idle, the wait
        // for stdin is the loop's sleep (1 ms, so the drain keeps serving a
        // job's calls), and typed input ends it at once.
        bool busy = hl_pump_once();
        repl_poll(busy ? 0 : 1);
        hl_honour_sigterm();

        // Handle interrupt (Ctrl+C stops emulation but doesn't exit)
        if (g_interrupted) {
            g_interrupted = 0;
            hl_interrupt(HL_CLIENT_STDIN);
            printf("\n[Interrupted]\n");
            print_prompt();
        }
    }
}

int main(int argc, char *argv[]) {
    debug_set_failure_hook(headless_failure_hook);

    // Configuration from arguments
    const char *rom_file = NULL;
    const char *hd_files[HL_MAX_HD] = {NULL};
    int hd_count = 0;
    const char *cdrom_files[HL_MAX_CDROM] = {NULL}; // cdrom=<file> arguments
    int cdrom_count = 0;
    const char *fd_files[FLOPPY_NUM_DRIVES] = {NULL};
    int fd_count = 0;
    const char *fd_explicit[FLOPPY_NUM_DRIVES] = {NULL}; // fd0= and fd1= explicit drive assignments
    const char *script_file = NULL;
    const char *speed_mode = "paced";
    uint32_t ram_kb = 0;
    const char *model_override = NULL;
    const char *video_card_arg = NULL;
    const char *slots_arg = NULL;
    const char *monitor_arg = NULL;
    const char *config_arg = NULL; // config=: a JSON document, or a file holding one
    const char *drive_args[HL_MAX_DRIVES] = {NULL}; // drive=bay:type[:image]
    int drive_count = 0;
    int quiet = 0;
    int script_stdin = 0;
    int kill_daemon = 0;
    int daemon_mode = 0; // --daemon
    int daemon_port = DAEMON_DEFAULT_PORT;
    int script_rc = 0; // the exit status script= and --script-stdin leave
    int rc = 1; // main's own exit status on the failure paths below
    int no_prompt = 0;
    const char *checkpoint_dir = NULL; // explicit --checkpoint-dir=
    const char *var_defs[HL_MAX_VARS] = {NULL}; // --var NAME=VALUE definitions
    int var_count = 0;
    const char *record_path = NULL; // --record=: record from the first frame
    int recorder_inline = 0; // --recorder=inline

    // Parse arguments
    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        const char *value;

        if (strcmp(arg, "--help") == 0 || strcmp(arg, "-h") == 0) {
            print_usage(argv[0]);
            return 0;
        }

        // --calibrate: the host yardstick of the CPU benchmarks (calibrate.c)
        if (strcmp(arg, "--calibrate") == 0)
            return hl_calibrate();

        if (strcmp(arg, "--quiet") == 0 || strcmp(arg, "-q") == 0) {
            quiet = 1;
            continue;
        }

        if (strcmp(arg, "--daemon") == 0) {
            daemon_mode = 1;
            quiet = 1; // suppress banner in daemon mode
            continue;
        }

        if (strcmp(arg, "--script-stdin") == 0) {
            script_stdin = 1;
            continue;
        }

        if (strcmp(arg, "--io=sync") == 0) {
            g_io_sync = 1; // no I/O worker: writes run inline, byte-identical (a bisecting aid)
            continue;
        }

        if (strcmp(arg, "--jobs=inline") == 0) {
            // Accepted and ignored: scripts always run on the emulator
            // thread now (job/job.h); older bench drivers still pass it.
            continue;
        }

        if (strncmp(arg, "--record=", 9) == 0) {
            record_path = arg + 9;
            continue;
        }

        if (strcmp(arg, "--recorder=inline") == 0) {
            recorder_inline = 1; // the coder on the emulator thread (the unit tier, debugging)
            continue;
        }

        if (strcmp(arg, "--framed") == 0) {
            g_framed = 1; // core events as `@event` lines, `@end` after each statement
            continue;
        }

        if (strcmp(arg, "--kill") == 0) {
            kill_daemon = 1;
            continue;
        }

        if (strcmp(arg, "--no-prompt") == 0) {
            no_prompt = 1;
            continue;
        }

        if (strncmp(arg, "--port=", 7) == 0) {
            daemon_port = atoi(arg + 7);
            if (daemon_port <= 0 || daemon_port > 65535) {
                fprintf(stderr, "Error: Invalid port number: %s\n", arg + 7);
                return 1;
            }
            continue;
        }

        if (strncmp(arg, "--speed=", 8) == 0) {
            speed_mode = arg + 8;
            // An unknown mode is an error, not a silent paced run.
            // The daemon's pacing is host state: every machine it builds or
            // restores runs under it (platform_pacing).
            if (!scheduler_mode_from_string(speed_mode, &s_pacing.mode)) {
                fprintf(stderr, "Error: unknown --speed '%s' (paced, accelerated or turbo)\n", speed_mode);
                return 1;
            }
            continue;
        }

        if (strncmp(arg, "--cycles=", 9) == 0) {
            s_max_cycles = strtoull(arg + 9, NULL, 10);
            continue;
        }

        if (strncmp(arg, "--shared-dir=", 13) == 0) {
            snprintf(g_shared_dir, sizeof(g_shared_dir), "%s", arg + 13);
            continue;
        }
        if (strncmp(arg, "--print-dir=", 12) == 0) {
            snprintf(g_print_dir, sizeof(g_print_dir), "%s", arg + 12);
            continue;
        }
        if (strncmp(arg, "--checkpoint-dir=", 17) == 0) {
            checkpoint_dir = arg + 17;
            continue;
        }

        // --var NAME=VALUE: set a shell variable before script execution
        // (exactly --var or --var=: a longer option such as --variant is not this one)
        if (strcmp(arg, "--var") == 0 || strncmp(arg, "--var=", 6) == 0) {
            const char *def = NULL;
            if (arg[5] == '=') {
                def = arg + 6;
            } else if (i + 1 < argc) {
                def = argv[++i];
            }
            if (!def || !strchr(def, '=')) {
                fprintf(stderr, "Error: --var requires NAME=VALUE\n");
                return 1;
            }
            if (var_count >= HL_MAX_VARS)
                return too_many(argv[0], "--var definitions", HL_MAX_VARS, def);
            var_defs[var_count++] = def;
            continue;
        }

        if ((value = parse_arg(arg, "rom")) != NULL) {
            rom_file = value;
            continue;
        }

        if ((value = parse_arg(arg, "hd")) != NULL) {
            if (hd_count >= HL_MAX_HD)
                return too_many(argv[0], "hd= images", HL_MAX_HD, value);
            hd_files[hd_count++] = value;
            continue;
        }

        if ((value = parse_arg(arg, "cdrom")) != NULL) {
            if (cdrom_count >= HL_MAX_CDROM)
                return too_many(argv[0], "cdrom= images", HL_MAX_CDROM, value);
            cdrom_files[cdrom_count++] = value;
            continue;
        }

        if ((value = parse_arg(arg, "fd0")) != NULL) {
            fd_explicit[0] = value;
            continue;
        }

        if ((value = parse_arg(arg, "fd1")) != NULL) {
            fd_explicit[1] = value;
            continue;
        }

        if ((value = parse_arg(arg, "fd")) != NULL) {
            if (fd_count >= FLOPPY_NUM_DRIVES)
                return too_many(argv[0], "fd= images", FLOPPY_NUM_DRIVES, value);
            fd_files[fd_count++] = value;
            continue;
        }

        if ((value = parse_arg(arg, "ram")) != NULL) {
            ram_kb = (uint32_t)strtoul(value, NULL, 10);
            continue;
        }

        if ((value = parse_arg(arg, "model")) != NULL) {
            model_override = value;
            continue;
        }

        if ((value = parse_arg(arg, "video_card")) != NULL) {
            video_card_arg = value;
            continue;
        }

        if ((value = parse_arg(arg, "slots")) != NULL) {
            slots_arg = value;
            continue;
        }

        if ((value = parse_arg(arg, "config")) != NULL) {
            config_arg = value;
            continue;
        }
        if ((value = parse_arg(arg, "drive")) != NULL) {
            if (drive_count >= HL_MAX_DRIVES)
                return too_many(argv[0], "drive= arguments", HL_MAX_DRIVES, value);
            // Split twice below (bay:type, then the image): refused whole
            // rather than cut short in either pass
            if (strlen(value) >= HL_DRIVE_ARG_MAX) {
                fprintf(stderr, "Error: drive=%s: longer than %d characters\n", value, HL_DRIVE_ARG_MAX - 1);
                return 1;
            }
            drive_args[drive_count++] = value;
            continue;
        }
        if ((value = parse_arg(arg, "monitor")) != NULL) {
            monitor_arg = value;
            continue;
        }

        if ((value = parse_arg(arg, "script")) != NULL) {
            script_file = value;
            continue;
        }

        fprintf(stderr, "Unknown argument: %s\n", arg);
        print_usage(argv[0]);
        return 1;
    }

    // Validate required arguments
    if (!rom_file) {
        fprintf(stderr, "Error: ROM file is required\n\n");
        print_usage(argv[0]);
        return 1;
    }

    // The ROM path is not checked here: it may run through an image or an
    // archive (roms.zip/Plus.rom), which only the core's VFS resolves.  The
    // loader reports a path that does not open.

    // Line-buffer stdout when output is redirected or piped
    if (script_file || !isatty(STDOUT_FILENO)) {
        setvbuf(stdout, NULL, _IOLBF, BUFSIZ);
    }

    // Setup signal handlers
    install_signal(SIGINT, sigint_handler);
    install_signal(SIGTERM, sigterm_handler);
    // Ignore SIGPIPE: in daemon mode stdout/stderr are dup2'd to the
    // client socket, so any printf after the client disconnects would
    // otherwise kill the daemon.  With SIG_IGN, write() returns -1 /
    // EPIPE, and daemon_client_gone (in hl_run_statement)
    // notices the failed write and cancels the run.
    signal(SIGPIPE, SIG_IGN);

    if (!quiet) {
        printf("Granny Smith - Headless Macintosh Emulator\n");
        printf("==========================================\n");
        printf("ROM:    %s\n", rom_file);
        if (ram_kb > 0)
            printf("RAM:    %u KB\n", ram_kb);
        for (int i = 0; i < hd_count; i++)
            printf("HD[%d]:  %s\n", i, hd_files[i]);
        for (int i = 0; i < cdrom_count; i++)
            printf("CD[%d]:  %s\n", i, cdrom_files[i]);
        for (int i = 0; i < fd_count; i++)
            printf("FD[%d]:  %s\n", i, fd_files[i]);
        if (script_file)
            printf("Script: %s\n", script_file);
        printf("Speed:  %s\n", speed_mode);
        if (s_max_cycles > 0)
            printf("Cycles: %llu\n", (unsigned long long)s_max_cycles);
        printf("\n");
    }

    // Initialize the process core (shell, object root, singletons)
    if (core_init() != 0) {
        fprintf(stderr, "Error: core initialisation failed\n");
        return 1;
    }

    // The mailbox this process is a client of.  Its scripts run as tasks
    // the drain steps (job/job.h); a tree call that cannot suspend waits
    // for its mode by running frames here.
    hl_mailbox_init();
    job_set_frame_runner(hl_frame_runner);
    // Recordings: no real time to protect, so a full ring waits (and the
    // output is a function of the guest alone); a recording needs a path
    recorder_set_platform_defaults(true, NULL);
    recorder_settings()->threaded = !recorder_inline;
    if (!g_io_sync && !io_worker_start(256u << 10))
        fprintf(stderr, "headless: I/O worker could not be started; writes run inline\n");

    // Apply --var definitions (after core_init): `vars.NAME` in a script.
    for (int i = 0; i < var_count; i++) {
        // Split NAME=VALUE at first '=' (validated when parsed); the value is
        // used in place, so a long one is not cut short
        const char *eq = strchr(var_defs[i], '=');
        size_t name_len = (size_t)(eq - var_defs[i]);
        char *name = malloc(name_len + 1);
        if (!name) {
            fprintf(stderr, "Error: out of memory applying --var\n");
            return 1;
        }
        memcpy(name, var_defs[i], name_len);
        name[name_len] = '\0';
        // A name `vars.NAME` could not spell is a startup error, not a
        // variable that silently never matches.
        bool ident = name_len > 0 && (isalpha((unsigned char)name[0]) || name[0] == '_');
        for (size_t k = 1; ident && k < name_len; k++)
            ident = isalnum((unsigned char)name[k]) || name[k] == '_';
        if (!ident) {
            fprintf(stderr, "Error: --var '%s' is not an identifier\n", name);
            free(name);
            return 1;
        }
        gs_lua_var_set(name, eq + 1);
        free(name);
    }

    system_init();

    // Apply --no-prompt default so every client connection inherits it
    if (no_prompt)
        debug_set_prompt_default(false);

    // $GS_SHARED_DIR is the fallback for --shared-dir, so a CI job can turn the
    // default volume on without touching every invocation.
    if (!g_shared_dir[0]) {
        const char *env_dir = getenv("GS_SHARED_DIR");
        if (env_dir && *env_dir)
            snprintf(g_shared_dir, sizeof(g_shared_dir), "%s", env_dir);
    }
    system_set_default_share(g_shared_dir); // the network publishes it now, for every machine

    // $GS_PRINT_DIR is the fallback for --print-dir.  A directory without the
    // interpreter linked would never receive anything; say so up front.
    if (!g_print_dir[0]) {
        const char *env_dir = getenv("GS_PRINT_DIR");
        if (env_dir && *env_dir)
            snprintf(g_print_dir, sizeof(g_print_dir), "%s", env_dir);
    }
    if (g_print_dir[0] && !atalk_printer_has_interpreter())
        fprintf(stderr,
                "warning: --print-dir set but this build has no PostScript interpreter (build with PLATEN=1)\n");

    // If a --checkpoint-dir was given, point the machine layer at it
    // verbatim so writable image deltas and quick checkpoints land there.  No
    // id/timestamp suffix — headless callers manage the directory themselves.
    // It is also the root a machine.register'ed identity nests under, as
    // /opfs/checkpoints is in the browser (the default root does not exist
    // on a host).
    if (checkpoint_dir && *checkpoint_dir) {
        if (checkpoint_machine_set_dir(checkpoint_dir) != 0) {
            fprintf(stderr, "Error: cannot create --checkpoint-dir %s: %s\n", checkpoint_dir, strerror(errno));
            goto out;
        }
        checkpoint_machine_set_root(checkpoint_dir);
    }

    // Probe the ROM to find compatible machines, then explicitly boot one.
    // ROM identity does not pick the machine — multiple Mac models share the
    // same ROM (Universal IIx/IIcx/SE/30), so the user picks via model=.
    rom_file_info_t rom_fi = {0};
    if (rom_probe_file(rom_file, &rom_fi) != 0 || !rom_fi.info) {
        fprintf(stderr, "Error: ROM file %s could not be identified\n", rom_file);
        goto out;
    }
    // A known ROM for a machine that is not emulated has no model to boot.
    if (!rom_is_supported(rom_fi.info)) {
        fprintf(stderr, "Error: ROM file %s is the %s, for a machine Granny Smith does not emulate\n", rom_file,
                rom_fi.info->family_name);
        goto out;
    }

    // Resolve target machine: model= overrides; else use the first entry in
    // the ROM's compatible list (the family default, e.g. SE/30 for Universal).
    const char *target_model = model_override;
    if (!target_model) {
        target_model = rom_fi.info->compatible[0];
    } else {
        // Validate that the override is in the compatibility list.
        bool ok = false;
        for (const char *const *p = rom_fi.info->compatible; *p; p++) {
            if (strcmp(*p, target_model) == 0) {
                ok = true;
                break;
            }
        }
        if (!ok) {
            fprintf(stderr, "Error: model=%s is not compatible with this ROM (%s).\n", target_model,
                    rom_fi.info->family_name);
            fprintf(stderr, "Compatible models:");
            for (const char *const *p = rom_fi.info->compatible; *p; p++)
                fprintf(stderr, " %s", *p);
            fprintf(stderr, "\n");
            goto out;
        }
    }

    const hw_profile_t *profile = machine_find(target_model);
    if (!profile) {
        fprintf(stderr, "Error: machine model '%s' is not registered\n", target_model);
        goto out;
    }

    // Offer the ROM's sibling *.vrom files to the content-addressed registry
    // BEFORE the boot so the card factories can match them during machine
    // bring-up (offers persist across machine.boot).
    offer_sibling_card_roms(rom_file);

    // Startup is the same boot-document path scripts use (machine.boot):
    // CLI args fill the document, and machine_boot_apply validates and
    // constructs.
    //
    // config= is the whole document (a file, or JSON inline); drive= adds to
    // its storage, and fd1= / two fd= ask for the second floppy position.
    char *config_text = NULL;
    if (config_arg && *config_arg && *config_arg != '{') {
        // A machine configuration document is a few KB
        // config=<(...) and other pipes are streamed, not refused
        if (read_text_stream(config_arg, 1u << 20, &config_text, NULL) != 0) {
            fprintf(stderr, "Error: cannot read config=%s\n", config_arg);
            goto out;
        }
    }
    char drives_spec[1024] = "";
    for (int i = 0; i < drive_count; i++) {
        // bay:type -- the image, a third field, is attached below.
        char one[HL_DRIVE_ARG_MAX];
        snprintf(one, sizeof one, "%s", drive_args[i]);
        char *c1 = strchr(one, ':'), *c2 = c1 ? strchr(c1 + 1, ':') : NULL;
        if (c2)
            *c2 = '\0';
        size_t at = strlen(drives_spec);
        snprintf(drives_spec + at, sizeof drives_spec - at, "%s%s", at ? ";" : "", one);
    }
    boot_config_t boot_doc = {
        .model = target_model,
        .ram_kb = ram_kb,
        .rom = rom_file,
        .video_card = video_card_arg,
        .slots = slots_arg,
        .monitor = monitor_arg,
        .video_sense = -1,
        .config = config_text ? config_text : config_arg,
        .drives = drives_spec,
        .floppies_wanted = (fd_explicit[1] || fd_count > 1) ? 2 : 0,
    };
    value_t boot_err = machine_boot_apply(&boot_doc);
    free(config_text);
    if (val_is_error(&boot_err)) {
        fprintf(stderr, "Error: %s\n", boot_err.err ? boot_err.err : "boot failed");
        value_free(&boot_err);
        goto out;
    }

    // machine_boot_apply built the new machine: system_config() is it.

    // In daemon mode the scheduler stays stopped (a machine is built stopped):
    // the agent sends "run" or "s" commands to control execution.
    if (daemon_mode) {
        scheduler_t *s = system_scheduler();
        if (s)
            scheduler_stop(s);
    }

    // Hard disks, one per hd=, into the model's hard-disk bays in attach
    // order -- the boot bay first, then the rest as declared -- on whatever
    // bus each bay is on (a SCSI bus, an ATA channel, or the Lisa's ProFile).
    // The web frontend attaches through the same bays (each bay's insert), so
    // the two front ends put a disk in the same place.  This used to put hd=N
    // at SCSI id N on the first bus whatever the model: on a Lisa that handed
    // a NULL bus to the SCSI layer and crashed, on a Network Server it put the
    // first disk beside the boot bay, and a fourth disk on a Mac landed on the
    // CD bay.  A disk that cannot be placed stops the
    // run: a test must not go on against a machine it did not ask for.
    const hw_profile_t *active = profile; // the model machine_boot_apply just built
    media_bay_t bays[MEDIA_HD_BAYS_MAX];
    int n_bays = profile_hd_bays(active, bays, MEDIA_HD_BAYS_MAX);
    char attach_err[256];
    for (int i = 0; i < hd_count; i++) {
        if (i >= n_bays) {
            fprintf(stderr, "Error: %s has %d hard-disk bay(s); none left for hd=%s\n", active->name, n_bays,
                    hd_files[i]);
            goto out;
        }
        if (!system_bay_insert(system_config(), &bays[i], false, hd_files[i], attach_err, sizeof(attach_err))) {
            fprintf(stderr, "Error: hd=%s: %s\n", hd_files[i], attach_err);
            goto out;
        }
        if (!quiet)
            printf("Attached HD[%d]: %s (%s)\n", i, hd_files[i], bays[i].label);
    }

    // drive=bay:type:image -- the image into the drive the document now has
    // in that bay.
    for (int i = 0; i < drive_count; i++) {
        char one[HL_DRIVE_ARG_MAX];
        snprintf(one, sizeof one, "%s", drive_args[i]);
        char *bay_path = one, *type = strchr(one, ':');
        char *image = type ? strchr(type + 1, ':') : NULL;
        if (!image)
            continue;
        *type++ = '\0';
        *image++ = '\0';
        char *model = strchr(type, '@'); // "cd@<model>": the drive's model, already built
        if (model)
            *model = '\0';
        bool cd = strcmp(type, "cd") == 0;
        media_bay_t bay;
        snprintf(attach_err, sizeof attach_err, "%s has no bay %.160s", active->name, bay_path);
        if (!machine_storage_media_bay(active, bay_path, &bay) ||
            !system_bay_insert(system_config(), &bay, cd, image, attach_err, sizeof(attach_err))) {
            fprintf(stderr, "Error: drive=%s: %s\n", drive_args[i], attach_err);
            goto out;
        }
        if (!quiet)
            printf("Attached %s: %s (%s)\n", cd ? "CD-ROM" : "HD", image, bay_path);
    }

    // The CD, into the model's CD bay (profile_cdrom_bay: its cdrom_id -- 3 on
    // every Macintosh, 0 on the Network Servers), on a model that has one.
    // There is one bay, so one cdrom=.
    if (cdrom_count > 1) {
        fprintf(stderr, "Error: %s has one CD-ROM bay; got %d cdrom= arguments\n", active->name, cdrom_count);
        goto out;
    }
    if (cdrom_count == 1) {
        media_bay_t cd;
        if (!profile_cdrom_bay(active, &cd)) {
            fprintf(stderr, "Error: %s has no CD-ROM bay for cdrom=%s\n", active->name, cdrom_files[0]);
            goto out;
        }
        if (!system_bay_insert(system_config(), &cd, true, cdrom_files[0], attach_err, sizeof(attach_err))) {
            fprintf(stderr, "Error: cdrom=%s: %s\n", cdrom_files[0], attach_err);
            goto out;
        }
        if (!quiet)
            printf("Attached CD-ROM: %s (%s)\n", cdrom_files[0], cd.path);
    }

    // Insert explicit fd0=/fd1= floppy images into their designated drives
    for (int i = 0; i < FLOPPY_NUM_DRIVES; i++) {
        if (!fd_explicit[i])
            continue;
        int rc = system_fd_insert(fd_explicit[i], i, FD_WRITABLE_DEFAULT);
        if (rc == 0) {
            if (!quiet)
                printf("Inserted FD[%d]: %s\n", i, fd_explicit[i]);
        } else {
            fprintf(stderr, "Warning: Cannot open floppy image for drive %d: %s\n", i, fd_explicit[i]);
        }
    }

    // Insert sequential fd= floppy images into first available drives
    // (writable by default, matching the legacy `fd insert` default, unless
    // the medium records its own write protection).
    for (int i = 0; i < fd_count; i++) {
        int rc = system_fd_insert(fd_files[i], -1, FD_WRITABLE_DEFAULT);
        if (rc == 0) {
            if (!quiet)
                printf("Inserted FD[%d]: %s\n", i, fd_files[i]);
        } else {
            fprintf(stderr, "Warning: Cannot open floppy image: %s\n", fd_files[i]);
        }
    }

    // --record: from the first frame, before any script runs the machine
    if (record_path) {
        char err[300];
        if (recorder_start(record_path, err, sizeof err) < 0) {
            fprintf(stderr, "Error: --record=%s: %s\n", record_path, err);
            goto out;
        }
    }

    // Startup order: script= runs first, then --script-stdin, then the
    // daemon or the REPL.  A `quit` in either script, or a script= that
    // fails, ends the process there: neither the daemon nor the REPL starts.
    if (script_file) {
        if (!quiet)
            printf("Running script: %s\n", script_file);
        script_rc = run_script_file(script_file);
    }

    // Run commands from stdin if --script-stdin
    if (script_stdin && !g_quit_requested) {
        int stdin_rc = run_script_stdin();
        if (stdin_rc)
            script_rc = stdin_rc;
    }

    if (daemon_mode) {
        // Daemon mode: the shell on a TCP socket (headless_daemon.c); the
        // scheduler stays stopped until a client runs it.  After a `quit`
        // above it prints READY and returns at once.
        if (daemon_run(daemon_port, kill_daemon) != 0)
            goto out;
    } else {
        // Interactive mode: the REPL on stdin/stdout
        if (!g_quit_requested)
            interactive_run(quiet);
        if (!quiet)
            printf("\nShutting down...\n");
    }
    rc = headless_exit_code(script_rc);

out:
    system_destroy(system_config()); // NULL-safe; clears the active machine
    return rc;
}
