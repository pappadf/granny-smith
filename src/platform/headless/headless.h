// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// headless.h
// What headless_main.c (the loop, the REPL, startup) and headless_daemon.c
// (the TCP daemon) share.  Internal to the headless platform.

#ifndef HEADLESS_H
#define HEADLESS_H

#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// The mailbox clients this process posts statements as.
#define HL_CLIENT_STDIN  3u // the script file, --script-stdin and the REPL
#define HL_CLIENT_DAEMON 4u // a daemon connection

// The loop's flags.  Signal handlers only set g_running / g_interrupted; the
// loops act on them.  g_quit_requested is set by `quit` (platform_quit) and by the
// daemon's control connection.
extern volatile sig_atomic_t g_running; // cleared by SIGTERM: shut down
extern volatile sig_atomic_t g_interrupted; // set by SIGINT: Ctrl-C
extern volatile sig_atomic_t g_quit_requested; // `quit`

// One turn of the loop: a frame-unit if the machine runs, then the drain.
// Returns whether anything happened.
bool hl_pump_once(void);

// Start counting the --cycles budget: the REPL and the daemon call it when
// their loop starts, so a startup script does not spend it.
void hl_cycles_start(void);

// Runs one statement as a job for `client` and waits for its result, driving
// the loop meanwhile.  Returns 0 (ok), a negative errno (the script failed or was cancelled).
int hl_run_statement(uint32_t client, const char *src);

// === Statement assembler ===
// A statement is complete when it ends at a newline and is balanced
// (gs_lua_needs_continuation).  The daemon, stdin and the REPL all feed lines
// to one assembler and run each statement the moment it is complete.

#define STMT_MAX (1u << 20) // 1 MB

// A cheap scan of the Lua text so far, kept line by line, so the full
// (Lua) completeness check runs only when the statement could be complete:
// re-checking the whole buffer after every line made a block of n lines
// cost O(n^2).  It is a filter, never the authority.
typedef struct {
    int blocks; // function/do/if/repeat opened minus end/until closed
    int brackets; // ( { [ opened minus closed
    char quote; // inside a short string: its quote, else 0
    int long_level; // inside a long string or comment: its '=' count + 1, else 0
    bool long_comment; // ... and it is a comment
    int lines_since_check; // lines the full check was skipped for
} stmt_scan_t;

typedef struct stmt_asm {
    char *buf;
    size_t len, cap;
    size_t lines; // lines in the statement so far
    stmt_scan_t scan;
} stmt_asm_t;

// Feed one line (no newline).  1: a.buf holds a complete statement (run it,
// then stmt_reset); 0: more lines are needed; a negative errno: the statement would pass
// STMT_MAX (it has been discarded).
int stmt_feed_line(stmt_asm_t *a, const char *line, size_t len);
void stmt_reset(stmt_asm_t *a);
void stmt_free(stmt_asm_t *a);

// === Statements from a stream ===
// The one reader of statements from a descriptor, shared by --script-stdin,
// the REPL and each daemon client: a line reader over the descriptor, and a
// pump that assembles its lines into statements and runs each one.  What
// differs between the three is what the flags say, and nothing else.

// Newline-ended lines from `fd` (stdin, a client socket).  A line, and so
// the buffer, never grows past STMT_MAX: a longer one is dropped to its end
// and reported once.
typedef struct line_reader {
    int fd;
    char *buf;
    size_t len, cap;
    size_t taken; // bytes at the front already handed out as lines
    bool eof; // the descriptor said end of input
    bool lost; // a read failed: no more input will come
    bool skipping; // dropping the rest of a line longer than STMT_MAX
} line_reader_t;

// Wait up to `timeout_ms` (-1: until there is some) for input and read what
// there is.  Returns whether bytes arrived.
bool line_reader_fill(line_reader_t *r, int timeout_ms);

// The next line (without its newline; *line points into the reader until the
// next call): 1; at end of input the unterminated rest is the last line.
// 0: no whole line yet.  -1: a line longer than STMT_MAX was dropped.
int line_reader_next(line_reader_t *r, const char **line, size_t *len);

// Release the reader's buffer (the descriptor is the caller's)
void line_reader_free(line_reader_t *r);

// What a stream's statements get besides running
#define STMT_ECHO         0x1u // print "> statement" before running it (--script-stdin)
#define STMT_REPEAT_EMPTY 0x2u // an empty line repeats the last command (--script-stdin)
#define STMT_PROMPT       0x4u // "... " while a statement is open (the REPL)

// Lines to statements to runs.  A line starting with `#` outside a
// statement is a comment on every stream; inside one (a Lua chunk running
// on, where `#` is the length operator) it is part of the statement.
typedef struct stmt_pump {
    stmt_asm_t a;
    unsigned flags; // STMT_*
    int (*run)(void *ctx, const char *stmt); // runs one statement: 0 ok, -1 failed
    void *ctx;
    char *last; // the last command's line (STMT_REPEAT_EMPTY)
    bool failed; // a statement failed, or input was refused
} stmt_pump_t;

// Feed one line read from the stream (a statement it completes runs now)
void stmt_pump_line(stmt_pump_t *p, const char *line, size_t len);

// The reader dropped a line longer than STMT_MAX: say so, and drop the
// statement it belonged to
void stmt_pump_too_long(stmt_pump_t *p);

// End of input: a statement still open is reported, never run or dropped
// silently
void stmt_pump_end(stmt_pump_t *p);

// Release the pump's buffers
void stmt_pump_free(stmt_pump_t *p);

// === The daemon (headless_daemon.c) ===

#define DAEMON_DEFAULT_PORT 6800 // Motorola 68xx heritage

// Serve the shell on 127.0.0.1:`port` until quit or SIGTERM; `kill_existing`
// first stops a daemon already on that port.  Returns 0, or 1 when the
// listener cannot be created.
int daemon_run(int port, bool kill_existing);

// Called by hl_run_statement while a statement waits: notices a vanished
// client (and cancels its work) and answers control connections during a
// run.  A no-op unless a daemon client is connected.
void daemon_watch_statement(uint32_t client, bool running);

// === Calibration (calibrate.c) ===

// gs-headless --calibrate: times the host-yardstick kernels and prints one
// @@CALIB line.  Returns the process exit status.
int hl_calibrate(void);

#endif // HEADLESS_H
