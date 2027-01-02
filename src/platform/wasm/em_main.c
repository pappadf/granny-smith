// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// em_main.c
// Main Emscripten platform implementation - handles main loop, input, checkpointing, and filesystem commands

// ============================================================================
// Includes
// ============================================================================

#include "breadcrumb.h"
#include "em.h"
#include "io/io_worker.h"
#include "job/job.h"

#include <assert.h>
#include <ctype.h>
#include <emscripten.h>
#include <emscripten/atomic.h>
#include <emscripten/emscripten.h>
#include <emscripten/html5.h>
#include <emscripten/threading.h>
#include <emscripten/version.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <termios.h>
#include <unistd.h>

#include <emscripten/stack.h>
#include <emscripten/wasmfs.h>

#include "api.h"
#include "appletalk.h"
#include "checkpoint.h"
#include "checkpoint_machine.h"
#include "core_init.h"
#include "cpu.h"
#include "host_input.h"
#include "host_keys.h"
#include "json_escape.h"
#include "keyboard.h"
#include "laserwriter_job.h"
#include "laserwriter_transport.h"
#include "log.h"
#include "log_wire.h"
#include "machine.h"
#include "media.h"
#include "memory.h"
#include "mouse.h"
#include "platform.h"
#include "platform_hooks.h"
#include "ppc_jit.h"
#include "predecode.h"
#include "printer_sink.h"
#include "prom.h"
#include "scheduler.h"
#include "shell.h"
#include "status.h"
#include "system.h"
#include "vbuf.h"
#include "vrom.h"
#include "watch.h"
#include "record/record.h"

// ============================================================================
// Forward Declarations
// ============================================================================

static void em_assertion_callback(const char *kind, const char *expr, const char *file, int line, const char *func);

// The always-present AppleShare volume.  The path literal lives here, in the
// platform layer, because core never fabricates or interprets a path;
// the AppleTalk network publishes it once, at startup
// (system_set_default_share), for every machine that plugs in.
// Under OPFS the directory — and the AppleDouble sidecars the AFP server
// writes beside each file — persist across page reloads for free.
#define GS_DEFAULT_SHARE_PATH "/opfs/shared"

// ============================================================================
// Pointer-lock and Input Handling
// ============================================================================

static volatile int pointer_locked = 0;
static bool mouse_button_down = false;
// An exit_pointerlock has been asked for and its change event is pending.
static bool pointer_lock_releasing = false;

// True while the machine executes: only then can the guest read the
// pointer's deltas and the keys, so only then is a grab of either useful.
static bool machine_running(void) {
    scheduler_t *s = system_scheduler();
    return s && scheduler_is_running(s);
}

// The host keys held down, and the keys they were delivered as (host_keys.c:
// one path for every machine, by ADB raw keycode).
static host_keys_t s_host_keys;

// Where host key transitions go: the machine's own keyboard, through its
// machine (a Mac's ADB or M0110A, a Lisa's COPS).  0 = taken, <0 = refused.
static int host_key_sink(int adb_code, bool down) {
    return system_input_key(adb_code, down) < 0 ? -1 : 0;
}

// Focus or pointer lock lost: the key-ups (and the button-up) will land
// elsewhere, so let go of everything now -- except Caps Lock, which the web
// frontend owns (app/web2 lib/capslock.ts).
static void host_release_all(void) {
    host_keys_release_all(&s_host_keys, host_key_sink);
    if (mouse_button_down) {
        mouse_button_down = false;
        system_input_mouse_button(false, "relative");
    }
}

// Forward declarations for input callbacks
static void setup_pointer_lock(void);
static EM_BOOL mouse_down_cb(int, const EmscriptenMouseEvent *, void *);
static EM_BOOL mouse_up_cb(int, const EmscriptenMouseEvent *, void *);
static EM_BOOL plock_change_cb(int, const EmscriptenPointerlockChangeEvent *, void *);
static EM_BOOL mouse_move_cb(int, const EmscriptenMouseEvent *, void *);
static EM_BOOL key_down_cb(int, const EmscriptenKeyboardEvent *, void *);
static EM_BOOL key_up_cb(int, const EmscriptenKeyboardEvent *, void *);

// Pointer-lock deltas, on every machine through the machine's relative
// operation (the Mac's hardware deltas, the Lisa's COPS reports), with no
// special case by model id.
static void emulator_mouse_move(int dx, int dy) {
    if (!pointer_locked || (!dx && !dy))
        return;
    system_input_mouse_move(dx, dy, "relative");
}

// Mouse button down callback
static EM_BOOL mouse_down_cb(int type, const EmscriptenMouseEvent *e, void *ud) {
    (void)type;
    (void)ud;
    // The click that grabs the pointer is not the guest's: the page asks for
    // the lock on the main thread, inside the click (ScreenView.svelte), since
    // a request proxied from here arrives without the click's user gesture
    // and Safari refuses it.  This callback only follows the lock.
    if (!pointer_locked)
        return EM_TRUE;
    mouse_button_down = true;
    system_input_mouse_button(true, "relative");
    emulator_mouse_move(e->movementX, e->movementY);
    return EM_TRUE;
}

// Mouse button up callback
static EM_BOOL mouse_up_cb(int type, const EmscriptenMouseEvent *e, void *ud) {
    (void)type;
    (void)ud;
    if (mouse_button_down) {
        mouse_button_down = false;
        system_input_mouse_button(false, "relative");
    }
    emulator_mouse_move(e->movementX, e->movementY);
    return EM_TRUE;
}

// Pointer lock change callback
static EM_BOOL plock_change_cb(int type, const EmscriptenPointerlockChangeEvent *e, void *ud) {
    (void)type;
    (void)ud;
    pointer_locked = e->isActive;
    pointer_lock_releasing = false;
    if (!e->isActive)
        host_release_all(); // lock lost (Esc, a browser dialog stealing focus) → strand nothing
    return EM_TRUE;
}

// Window blur: the page lost focus (tab switch, OS accelerator, alt-tab), so any
// key-up will land elsewhere.  Release everything we're holding down.
static EM_BOOL blur_cb(int type, const EmscriptenFocusEvent *e, void *ud) {
    (void)type;
    (void)e;
    (void)ud;
    host_release_all();
    return EM_FALSE; // observe only; don't consume the blur
}

// Mouse move callback
static EM_BOOL mouse_move_cb(int type, const EmscriptenMouseEvent *e, void *ud) {
    (void)type;
    (void)ud;
    if (!pointer_locked)
        return EM_FALSE;
    emulator_mouse_move(e->movementX, e->movementY);
    return EM_TRUE;
}

// ============================================================================
// Keyboard: one path for every machine
// ============================================================================
//
// DOM code -> ADB raw keycode (host_keys.c) -> the machine's keyboard, with
// one held-key set, so a key-up the browser keeps (an accelerator, a focus
// change) does not leave a key down on any machine.

// Key down callback
static EM_BOOL key_down_cb(int type, const EmscriptenKeyboardEvent *e, void *ud) {
    (void)type;
    (void)ud;
    // Keyboard goes to the machine only while the screen has grabbed input
    // (pointer lock) -- otherwise keys belong to the web2 UI (config dialog,
    // debug fields, the gs terminal).  Gate on the C-side pointer_locked flag,
    // NOT on document.activeElement: these html5 input callbacks run on the
    // emscripten worker thread (PROXY_TO_PTHREAD), where `document` is
    // undefined.
    if (!pointer_locked)
        return EM_FALSE;
    int k = host_keymap_dom_to_adb(e->code);
    // Caps Lock (0x39) is a mechanically LOCKING key, and only the DOM layer
    // can see the host's true caps state (getModifierState) -- the emscripten
    // C callback cannot.  So the C side never touches it: the event is left
    // unconsumed for the web2 frontend, which mirrors the host caps state into
    // the guest latch and the ⇪ indicator, and re-asserts it across
    // boot/restart (app/web2 lib/capslock.ts).
    if (k < 0 || k == 0x39)
        return EM_FALSE;
    // Control is retried as Command where the keyboard has no Control (the
    // Lisa: SCO Xenix reads Apple-D as Control-D).  The return value only
    // reports whether the machine took the key: this callback is proxied to
    // the emulator pthread, so Emscripten never acts on it with
    // preventDefault().  While the screen has the keyboard, the browser's
    // defaults are suppressed on the main thread instead (app/web2
    // lib/screenKeys.ts), whether the machine took the key or not.
    return host_keys_down(&s_host_keys, k, e->repeat != 0, host_key_sink) ? EM_TRUE : EM_FALSE;
}

// Key up callback
static EM_BOOL key_up_cb(int type, const EmscriptenKeyboardEvent *e, void *ud) {
    (void)type;
    (void)ud;
    // Always deliver the up for a key we sent down -- even if focus moved to a
    // web2 field meanwhile, or pointer lock was lost -- otherwise the key sticks
    // down and the guest typematic-repeats it forever.
    int k = host_keymap_dom_to_adb(e->code);
    if (k < 0 || k == 0x39)
        return EM_FALSE;
    return host_keys_up(&s_host_keys, k, host_key_sink) ? EM_TRUE : EM_FALSE;
}

// Setup pointer lock callbacks
//
// Called on the emulator pthread: Emscripten registers each DOM listener on
// the browser main thread and proxies every event back to this thread as a
// queued call (drained by the main loop and mailbox_idle_wait), so the
// callbacks run here, beside the machine they drive.
static void setup_pointer_lock(void) {
    emscripten_set_mousedown_callback("#screen", NULL, EM_TRUE, mouse_down_cb);
    emscripten_set_mouseup_callback("#screen", NULL, EM_TRUE, mouse_up_cb);
    emscripten_set_pointerlockchange_callback(EMSCRIPTEN_EVENT_TARGET_DOCUMENT, NULL, EM_TRUE, plock_change_cb);
    emscripten_set_mousemove_callback(EMSCRIPTEN_EVENT_TARGET_DOCUMENT, NULL, EM_TRUE, mouse_move_cb);
    emscripten_set_keydown_callback(EMSCRIPTEN_EVENT_TARGET_DOCUMENT, NULL, EM_TRUE, key_down_cb);
    emscripten_set_keyup_callback(EMSCRIPTEN_EVENT_TARGET_DOCUMENT, NULL, EM_TRUE, key_up_cb);
    // Release any held keys if the page loses focus, so a key-up that lands
    // elsewhere (browser accelerator, tab switch) can't strand a key down.
    emscripten_set_blur_callback(EMSCRIPTEN_EVENT_TARGET_WINDOW, NULL, EM_TRUE, blur_cb);
}

// ============================================================================
// Main Loop Timing and Execution
// ============================================================================

#define PERF_UPDATE_INTERVAL   60 // Calculate performance every X ticks
#define CHECKPOINT_INTERVAL_MS 15000.0 // background checkpoint every 15 s of host time while running

// Forward declaration

// Global state variables
static int tick_counter = 0;
static double checkpoint_last_ms = -1.0; // host time of the last background checkpoint (-1: not yet counted)
// checkpoint.auto.  Plain, not atomic: its only writer (platform_checkpoint_auto_set,
// an object_eval served by the drain) and its readers (the tick, the visibility
// callback) all run on this, the emulator thread.
static bool checkpoint_auto_enabled = true; // Can be disabled for tests
// The running machine has more RAM than CHECKPOINT_LARGE_RAM_BYTES: its
// automatic checkpoints are off until checkpoint.auto is set true.  Each
// autosave of such a machine would copy and write all its memory every
// 15 s.  Settled when a machine attaches.
static bool checkpoint_auto_large_off = false;

// Whether automatic checkpoints are on for the running machine.
static bool checkpoint_auto_on(void) {
    return checkpoint_auto_enabled && !checkpoint_auto_large_off;
}

// Tell the page whether automatic checkpoints are on, and whether a large
// machine is why they are off (the CP light says so); `attached`: a machine
// has just attached (the page says it once then).
static void checkpoint_auto_announce(bool attached) {
    event_emitf(GS_EVENT_NOTIFY,
                "{\"event\":\"checkpoint_auto\",\"on\":%s,\"large_ram\":%s,\"limit_mb\":%u,\"attached\":%s}",
                checkpoint_auto_on() ? "true" : "false", checkpoint_auto_large_off ? "true" : "false",
                CHECKPOINT_LARGE_RAM_BYTES / (1024u * 1024u), attached ? "true" : "false");
}
static double last_time = 0;
// The machine was stopped by request (Pause, or it switched itself off) and
// the autosave that keeps what it did last is still to be taken.
static bool stop_save_due = false;
// The page's pacing (the toolbar, ?speed=, scheduler.mode / speed /
// max_speed): host state, so it outlives every machine, is never in a
// checkpoint, and reaches the machine only as the run loop's argument.
static host_pacing_t s_pacing = HOST_PACING_DEFAULT;

host_pacing_t *platform_pacing(void) {
    return &s_pacing;
}

// The instruction count at the last perf sample (MIPS is the delta), the
// host time the run loop has taken since (run_ms), and the scheduler's sleep
// meter then: MIPS is instructions per host second the CPU spent awake -- the
// host's rate, beside the speed figure that says how the machine compares
// with the original (docs/internals/core/scheduler/scheduler.md §3.8.6) -- so
// a guest that dozes most of the window (Mac OS X idling at the desktop)
// still shows the rate the host runs it at while it runs.
static uint64_t last_instr = 0;
static double run_ms = 0;
static double last_sleep_ms = 0;
static uint64_t last_jit_insns = 0; // the translation tier's instruction total at the last sample
// The activity lights' state and the counter baselines they compare against.
static drive_activity_t lights;
static double ticks_per_second = 0;

// Per-tick wall-clock samples for the last PERF_UPDATE_INTERVAL ticks: the
// whole em_main_tick, and the part of it spent inside shell_poll serving a
// bridge request.  The MIPS/ticks-per-second figures above are rates
// averaged over the window and cannot show a single long tick -- a 300 ms
// checkpoint or a slow bridge request inside an otherwise 60 Hz window --
// which is exactly what a frame stutter is.  Pushed with the perf update as
// the window's max and median (microseconds) so the status bar can show
// them and a spec can assert on them.
static double tick_wall_ms[PERF_UPDATE_INTERVAL];
static double tick_poll_ms[PERF_UPDATE_INTERVAL];
static double tick_poll_ms_current; // set by em_main_tick, read by em_timed_tick()

// max and median of `n` samples, without disturbing the ring
static void perf_window_stats(const double *samples, int n, double *max_out, double *p50_out) {
    double sorted[PERF_UPDATE_INTERVAL];
    memcpy(sorted, samples, sizeof(double) * n);
    // insertion sort: n is 60
    for (int i = 1; i < n; i++) {
        double v = sorted[i];
        int j = i - 1;
        while (j >= 0 && sorted[j] > v) {
            sorted[j + 1] = sorted[j];
            j--;
        }
        sorted[j + 1] = v;
    }
    *max_out = sorted[n - 1];
    *p50_out = sorted[n / 2];
}

// ============================================================================
// The mailbox (every JS -> C request)
// ============================================================================
//
// THREADING MODEL -- read docs/guide/web.md ("Threading model" and "The
// rule: no direct calls into the core") before changing anything here.
//
// With -sPROXY_TO_PTHREAD, main() and the main loop run on a worker pthread
// that owns every piece of emulator state.  An exported function called from
// the page would run on the browser main thread, racing that pthread.  So JS -> C
// goes only through the mailbox below: the page writes a request record and
// wakes the worker, whose shell_poll() (from em_main_tick, and the idle wait
// on a stopped machine) drains the ring and writes each result into the
// event ring.  The Makefile exports no ccall/cwrap.
//
// The region is static so its address is fixed for the process lifetime
// (shared memory grows in place, em_audio.c).  It is laid out by a
// constructor, before main() and before the page can see it, so the MAGIC
// and VERSION words are valid from the first read.  READY stays 0 until
// main() has run core_init/system_init.
static mailbox_t s_mailbox;
static uint8_t s_mailbox_region[GS_MBX_ALIGN + GS_MBX_CTRL_WORDS * 4u + GS_MBX_REQ_BYTES + GS_MBX_EVT_BYTES];

__attribute__((constructor)) static void mailbox_construct(void) {
    if (!mailbox_init(&s_mailbox, s_mailbox_region, GS_MBX_REQ_BYTES, GS_MBX_EVT_BYTES, object_eval))
        abort();
    // Answers to the page carry what the leaf printed (out.h); the
    // terminal shows it with the result.
    mailbox_set_capture_output(&s_mailbox, true);
}

// The emulator thread's breadcrumbs (breadcrumb.h): the page reads them
// when the thread stops answering
EMSCRIPTEN_KEEPALIVE uint32_t get_breadcrumbs(void) {
    return (uint32_t)(uintptr_t)crumb_block();
}

EMSCRIPTEN_KEEPALIVE uint32_t *get_mailbox(void) {
    return (uint32_t *)s_mailbox.ctrl;
}

// Core events (event.h) go out as records on the event ring.
void event_emit(event_kind_t kind, const char *json) {
    uint32_t k = kind == GS_EVENT_STATE ? GS_MBX_EVT_STATE : kind == GS_EVENT_LOG ? GS_MBX_EVT_LOG : GS_MBX_EVT_NOTIFY;
    mailbox_emit(&s_mailbox, k, json);
}

uint32_t platform_current_client(void) {
    return mailbox_current_client(&s_mailbox);
}

// A bare `machine.scheduler.run` typed in the browser's terminal returns at once
// and the machine runs on (Ctrl-C stops it); only a budgeted run holds
// the line.  The script suites' "run until stopped" is headless's.
bool job_glue_unbounded_waits(uint32_t client) {
    (void)client;
    return false;
}

// The host's one wake primitive (platform_hooks.h): every waiter on
// `word` -- a page worker's Atomics.waitAsync, or a pthread's futex wait.
void platform_wake(volatile uint32_t *word) {
    emscripten_futex_wake(word, INT_MAX);
}

// Blocks the calling pthread until *word != expect or the timeout
// (platform_hooks.h): 0 when woken, negative otherwise.
int platform_wait(volatile uint32_t *word, uint32_t expect, uint32_t timeout_ms) {
    return emscripten_futex_wait(word, expect, (double)timeout_ms);
}

static double mailbox_now_us(void) {
    return emscripten_get_now() * 1000.0;
}

// Host microseconds one drain may spend serving a burst of requests before
// giving the tick back; a leaf that is running when it expires still
// completes (leaves are bounded by their data, not by this).  Set from
// the tick instrumentation once it has been measured.
#define GS_MAILBOX_DRAIN_US 2000.0

// On a stopped machine the tick parks here between frames so a request is
// served at once instead of at the next RAF.  Bounded, in slices, with the
// pthread's proxied tasks (keyboard, mouse, pointer lock: all delivered as
// tasks to this thread) drained between slices -- a plain futex wait would
// hold them until the next request arrived.  Returns to the event loop
// after GS_MAILBOX_IDLE_MS whatever happened.
#define GS_MAILBOX_IDLE_SLICE_MS 4.0
#define GS_MAILBOX_IDLE_MS       12.0

// A checkpoint.load or .save of a machine with a disk is one synchronous
// request that can run for many seconds; the page's stall watchdog would
// take that for a dead core.  Every block it reads or writes bumps
// the heartbeat, so a slow but healthy request keeps proving it is alive.
void checkpoint_busy_heartbeat(void) {
    mailbox_heartbeat(&s_mailbox);
}

// A GPU wait on the emulator thread (platform_hooks.h,
// platform_gpu_keepalive): the core is busy, not dead.
void platform_gpu_keepalive(void) {
    mailbox_heartbeat(&s_mailbox);
}

int shell_poll(void) {
    int n = mailbox_drain(&s_mailbox, GS_MAILBOX_DRAIN_US, mailbox_now_us);
    if (n > 0)
        platform_wake(&s_mailbox.ctrl[GS_MBX_C_EVT_HEAD]);
    return n;
}

// The idle wait of a stopped machine: serve requests as they arrive for up
// to GS_MAILBOX_IDLE_MS, then return to the event loop.  Returns the
// number of results written.
static int mailbox_idle_wait(void) {
    double t0 = emscripten_get_now();
    int served = 0;
    while (emscripten_get_now() - t0 < GS_MAILBOX_IDLE_MS) {
        if (mailbox_has_requests(&s_mailbox)) {
            served += shell_poll();
            continue;
        }
        uint32_t seen = mbx_load(s_mailbox.ctrl, GS_MBX_C_REQ_HEAD);
        platform_wait(&s_mailbox.ctrl[GS_MBX_C_REQ_HEAD], seen, GS_MAILBOX_IDLE_SLICE_MS);
        emscripten_current_thread_process_queued_calls();
        mailbox_heartbeat(&s_mailbox);
    }
    return served;
}

// A machine that stopped by request in this tick is saved once: a pause, or
// its own power-off, is where the user leaves it, and the periodic autosave
// only runs with the machine.  A save still being written comes first; the
// next tick tries again.
static void save_when_stopped(scheduler_t *sched, bool was_running) {
    if (was_running && scheduler_stopped_by_request(sched))
        stop_save_due = checkpoint_auto_on();
    // A save that failed (a full storage) is tried again while it is stopped:
    // no periodic save follows it
    static double last_ms;
    double now = emscripten_get_now();
    if (sched && !scheduler_is_running(sched) && system_quick_checkpoint_failed() &&
        now - last_ms >= CHECKPOINT_INTERVAL_MS)
        stop_save_due = checkpoint_auto_on();
    if (!sched || !stop_save_due || checkpoint_quick_in_flight())
        return;
    last_ms = now;
    stop_save_due = false;
    crumb_enter(CRUMB_CHECKPOINT);
    if (system_quick_checkpoint("stopped", false, false) != STATUS_OK)
        printf("[checkpoint] the save of the stopped machine failed\n");
}

// Main tick function called by the Emscripten main loop
static void em_main_tick(void) {
    tick_counter++;
    crumb_enter(CRUMB_TICK);
    // The worker's event loop between two ticks (asynchronous compiles land
    // there, and the browser may hold the worker back)
    static double s_tick_end_ms;
    double tick_t0 = emscripten_get_now();
    if (s_tick_end_ms > 0)
        watch_note_phase("between", tick_t0 - s_tick_end_ms);

    // Calculate performance metrics every PERF_UPDATE_INTERVAL ticks and
    // push them to the UI (MIPS from instr_count deltas —
    // without this, nothing in web2 would reveal a throughput drop).
    if (tick_counter % PERF_UPDATE_INTERVAL == 0) {
        double current_time = emscripten_get_now();
        uint64_t instr_now = cpu_instr_count();
        scheduler_t *perf_sched = system_scheduler();
        double sleep_now = scheduler_sleep_host_ms(perf_sched);

        if (last_time > 0) {
            double elapsed_ms = current_time - last_time;
            ticks_per_second = (PERF_UPDATE_INTERVAL * 1000.0) / elapsed_ms;
            // The run loop's host time less its sleeping: the time the CPU
            // was executing.  Not the emulated awake share of the wall time:
            // a doze is fast-forwarded, so above 1x its emulated seconds
            // cost next to no host time, and that scaling reported the
            // speed multiple times the clock rate (2000 MIPS at 8x).
            double slept_ms = sleep_now - last_sleep_ms;
            double awake_ms = run_ms - slept_ms;
            double mips =
                awake_ms > 0 && instr_now > last_instr ? (double)(instr_now - last_instr) / (awake_ms * 1000.0) : 0;
            double tick_max, tick_p50, poll_max, poll_p50;
            perf_window_stats(tick_wall_ms, PERF_UPDATE_INTERVAL, &tick_max, &tick_p50);
            perf_window_stats(tick_poll_ms, PERF_UPDATE_INTERVAL, &poll_max, &poll_p50);
            // The engine the status bar names: the switch cores with predecode
            // off (the translation tier runs only from the predecoded loop),
            // the tier on a PowerPC with it on, the predecoded cores
            // otherwise; with the tier, the share of the interval's
            // instructions that ran translated
            ppc_jit_status_t js;
            ppc_jit_status(&js);
            const char *engine = !predecode_enabled()             ? "interpreter"
                                 : (js.on && system_cpu_is_ppc()) ? "jit"
                                                                  : "predecoded";
            double jit_pct = 0;
            if (engine[0] == 'j' && instr_now > last_instr && js.insns >= last_jit_insns) {
                jit_pct = 100.0 * (double)(js.insns - last_jit_insns) / (double)(instr_now - last_instr);
                if (jit_pct > 100)
                    jit_pct = 100;
            }
            event_emitf(GS_EVENT_STATE,
                        "{\"event\":\"perf\",\"mips\":%.2f,\"tps\":%.1f,\"tick_max_ms\":%.3f,\"tick_p50_ms\":%.3f,"
                        "\"poll_max_ms\":%.3f,\"engine\":\"%s\",\"jit_pct\":%.1f,\"jit_sup\":%s,"
                        "\"jit_regions\":%llu,\"jit_kb\":%llu,\"ppc\":%s}",
                        mips, ticks_per_second, tick_max, tick_p50, poll_max, engine, jit_pct,
                        js.supervisor ? "true" : "false", (unsigned long long)js.regions,
                        (unsigned long long)(js.bytes / 1024), system_cpu_is_ppc() ? "true" : "false");
        }

        ppc_jit_status_t js_now;
        ppc_jit_status(&js_now);
        last_jit_insns = js_now.insns;
        last_time = current_time;
        last_instr = instr_now;
        run_ms = 0;
        last_sleep_ms = sleep_now;
    }

    // Execute based on emulation state
    scheduler_t *sched = system_scheduler();
    bool was_running = sched && scheduler_is_running(sched);
    if (was_running) {
        double now = emscripten_get_now(); // milliseconds

        // A background checkpoint every CHECKPOINT_INTERVAL_MS of host time
        // while running (if enabled): counted in milliseconds, not ticks, so
        // the interval does not shrink on a 120 or 144 Hz display
        if (checkpoint_auto_on()) {
            if (checkpoint_last_ms < 0)
                checkpoint_last_ms = now;
            if (now - checkpoint_last_ms >= CHECKPOINT_INTERVAL_MS) {
                checkpoint_last_ms = now;
                crumb_enter(CRUMB_CHECKPOINT);
                double cp_t0 = emscripten_get_now();
                system_quick_checkpoint("tick-auto", false, true);
                watch_note_phase("checkpoint", emscripten_get_now() - cp_t0);
                crumb_enter(CRUMB_TICK);
            }
        }

        // The active machine is read plainly: every writer (machine.boot,
        // checkpoint.load) is a request served on this thread.
        double run_t0 = emscripten_get_now();
        crumb_enter(CRUMB_RUN);
        scheduler_main_loop(system_config(), now, &s_pacing); // Pass milliseconds
        double run_dt = emscripten_get_now() - run_t0;
        run_ms += run_dt;
        watch_note_phase("run", run_dt);

        // Update video if framebuffer changed
        double video_t0 = emscripten_get_now();
        crumb_enter(CRUMB_VIDEO);
        em_video_update();
        watch_note_phase("video", emscripten_get_now() - video_t0);
    }

    // Poll for pending shell commands every tick.  This must run regardless
    // of running state so that drag-and-drop media inserts, checkpoint
    // commands, etc. execute while the emulator is running.
    //
    // While paused nothing above repaints, yet a served request can change
    // what is on screen: a debug.step, a memory.poke into the framebuffer, a
    // CLUT write, a media change.  So repaint after a served request -- and
    // only then: an idle paused tick costs nothing, and em_video_update
    // compares before uploading, so a request that changed nothing uploads
    // nothing.
    // Re-fetch the scheduler: the request may have booted or restarted the
    // machine, freeing the one fetched above.
    mailbox_heartbeat(&s_mailbox);
    // The machine watch: the periodic status line and the perf lines
    crumb_enter(CRUMB_WATCH);
    watch_poll(emscripten_get_now());
    double poll_t0 = emscripten_get_now();
    crumb_enter(CRUMB_REQUESTS);
    int served = shell_poll();
    // A stopped machine has nothing to do until the next request: wait for
    // one here (bounded) instead of at the next RAF.  The poll may have
    // swapped the machine, so ask for the scheduler again.
    sched = system_scheduler();
    if (!(sched && scheduler_is_running(sched))) {
        save_when_stopped(sched, was_running);
        crumb_enter(CRUMB_IDLE);
        served += mailbox_idle_wait();
        crumb_enter(CRUMB_REQUESTS);
    }
    tick_poll_ms_current = emscripten_get_now() - poll_t0;
    watch_note_phase("requests", tick_poll_ms_current);
    if (served) {
        scheduler_t *after = system_scheduler();
        if (!(after && scheduler_is_running(after)))
            em_video_update();
    }

    // The machine stopped (pause, breakpoint, the end of a step) while the
    // screen held the pointer: hand the pointer and the keys back to the page.
    if (pointer_locked && !pointer_lock_releasing && !machine_running()) {
        pointer_lock_releasing = true;
        emscripten_exit_pointerlock(); // proxied to the main thread by Emscripten (sync: a short wait)
    }

    // The run state and the floppy drives are the core's to announce now
    // (mode_started / mode_ended from the scheduler, floppy from the
    // controller): nothing is diffed here.

    // The HD / FD / CD activity lights (a drive_activity event) on a
    // state edge only: the counters are sampled here, once per tick, and
    // drive_activity_update holds a light on for its minimum visible time.
    {
        uint64_t reads[DRIVE_KIND_COUNT], writes[DRIVE_KIND_COUNT];
        system_drive_io_counts(reads, writes);
        unsigned changed = drive_activity_update(&lights, reads, writes, emscripten_get_now());
        for (int k = 0; k < DRIVE_KIND_COUNT; k++) {
            if (!(changed & (1u << k)))
                continue;
            event_emitf(GS_EVENT_NOTIFY, "{\"event\":\"drive_activity\",\"kind\":%d,\"state\":%d}", k,
                        (int)lights.light[k]);
        }
    }
    // Back to the worker's event loop (asynchronous compiles land there)
    s_tick_end_ms = emscripten_get_now();
    watch_note_phase("tick", s_tick_end_ms - tick_t0);
    crumb_enter(CRUMB_EVENT_LOOP);
}

// A new machine is the active one (platform hook, system.h).  Nothing sampled
// from the previous machine is compared with this one: the MIPS meter skips
// the sample that would straddle the change, and the activity lights go dark
// and take their baselines from the new machine's counters.
void platform_machine_attached(void) {
    last_time = 0; // the next perf sample only sets the baseline
    last_instr = cpu_instr_count();
    run_ms = 0;
    last_sleep_ms = scheduler_sleep_host_ms(system_scheduler());
    for (int k = 0; k < DRIVE_KIND_COUNT; k++) {
        if (lights.light[k] != DRIVE_LIGHT_IDLE)
            event_emitf(GS_EVENT_NOTIFY, "{\"event\":\"drive_activity\",\"kind\":%d,\"state\":%d}", k,
                        (int)DRIVE_LIGHT_IDLE);
    }
    memset(&lights, 0, sizeof(lights));
    em_video_machine_attached();
    // A large machine starts with its automatic checkpoints off
    memory_map_t *mem = system_memory();
    checkpoint_auto_large_off = mem && memory_ram_size(mem) > CHECKPOINT_LARGE_RAM_BYTES;
    checkpoint_last_ms = -1.0; // a new machine waits a full interval
    checkpoint_auto_announce(true);
}

// The Emscripten main loop's callback: em_main_tick, timed.  Records the
// whole tick, with the shell_poll share em_main_tick measured, into the
// perf window (see tick_wall_ms).
// Turbo's slice (scheduler_set_turbo_slice): host milliseconds of emulation
// per tick while the loop runs back to back.  About one display frame, so
// the screen, the mailbox and the proxied input events are still served at
// least ~60 times a second.
#define TURBO_SLICE_MS 16.0

// The loop's timing follows what the machine is doing.  Paced and
// accelerated runs, and a stopped machine, are frame-locked (RAF): their
// pacing is wall-clock time.  A running turbo machine re-enters at once
// (SETIMMEDIATE: scheduler.postTask in a worker), so the thread does not
// wait out the rest of each frame -- the core has this worker to itself,
// and returning to its event loop between ticks (input, presenting the
// canvas) costs microseconds.  Changed only on a transition.
static bool s_loop_immediate;

static void em_update_loop_timing(void) {
    scheduler_t *sched = system_scheduler();
    bool want = sched && scheduler_is_running(sched) && s_pacing.mode == schedule_unthrottled;
    if (want == s_loop_immediate)
        return;
    s_loop_immediate = want;
    if (want)
        emscripten_set_main_loop_timing(EM_TIMING_SETIMMEDIATE, 0);
    else
        emscripten_set_main_loop_timing(EM_TIMING_RAF, 1);
}

static void em_timed_tick(void) {
    double t0 = emscripten_get_now();
    tick_poll_ms_current = 0;
    em_main_tick();
    // The count of log lines the console missed, once the ring has room
    mailbox_flush_print_drops(&s_mailbox);
    int slot = tick_counter % PERF_UPDATE_INTERVAL;
    tick_wall_ms[slot] = emscripten_get_now() - t0;
    tick_poll_ms[slot] = tick_poll_ms_current;
    em_update_loop_timing();
}

// Writes one log record message (log_wire.h) to the page's event ring;
// waits while the ring is full (mailbox_emit_record)
static bool em_log_wire_write(const void *msg, size_t len, void *user) {
    (void)user;
    return mailbox_emit_record(&s_mailbox, msg, (uint32_t)len);
}

// The stdout copy of a log line (its category has stdout on), for the
// Terminal console.  On stdout each line would be one postMessage from this
// pthread to the page, unbounded: a verbose category at Max speed queued
// them faster than the page could take them and hung it for good.
// The event ring is bounded and drops what the page cannot
// keep up with -- counted, and said in the console as "N log lines
// dropped" (mailbox_emit_print), never silently.
static void js_log_stdout_sink(const char *line, void *user) {
    (void)user;
    if (!line)
        return;
    char *json = event_json_text("print", "line", line);
    if (!json)
        return;
    mailbox_emit_print(&s_mailbox, json);
    free(json);
}

// ============================================================================
// Filesystem Commands
// ============================================================================

// ============================================================================
// LaserWriter interpreter worker (the ring transport's platform hooks)
// ============================================================================
// The printer bridge runs its PostScript interpreter in the page's platen
// worker (app/web2/src/printer/), reached through a shared-memory ring
// (laserwriter_ring_protocol.h).  The finished PDF never enters the core
// here: the worker posts it to the page, which downloads it — so the
// LaserWriter never reaches printer_sink_document on this platform (the ring
// result carries no bytes).

// The bridge allocated its control block at `ctrl_addr` (emulation
// pthread): ask the page to start the worker and attach it, the way
// em_gpu.c reaches Module.onGpuAttach.  The library version names
// the module file the page fetches (platen-<version>.js, laserwriter.mk).
void laserwriter_ring_attach_requested(uintptr_t ctrl_addr) {
    static const char version[] = GS_PLATEN_VERSION;
    // clang-format off
    MAIN_THREAD_ASYNC_EM_ASM(
        { if (typeof Module.onPrinterAttach === 'function') Module.onPrinterAttach($0, UTF8ToString($1)); },
        (uint32_t)ctrl_addr, version);
    // clang-format on
}

// ============================================================================
// Downloads: a file (or a buffer) to the page, through a transfer buffer
// ============================================================================
// An I/O job (io/io_worker.h) reads the file GS_DL_CHUNK bytes at a time
// into a buffer the page can see; each chunk is announced to the page as
// EVT_NOTIFY {"event":"download_chunk","id":req,"handle":h,"ptr":p,
// "len":n,"last":0|1,"name":...} (a note the emulator thread turns into the
// event: mailbox.h, transfer buffers), the page copies the bytes into a Blob
// part and answers REQ_ACK_BUF {handle}, and the worker refills.  Neither
// the emulator thread nor the page ever waits on the other; a page that
// never acks times the JOB out (GS_DL_ACK_MS), not the machine.  This
// replaced a whole-file malloc + fread and a MAIN_THREAD_EM_ASM that
// blocked the reading thread until the page had copied everything.
#define GS_DL_CHUNK  (4u << 20)
#define GS_DL_ACK_MS 30000u

typedef struct {
    char *path; // the file to read, or NULL for `bytes`
    uint8_t *bytes; // an in-memory source (copied), or NULL
    size_t bytes_len;
    char name[256]; // the download's file name
    char meta[384]; // extra JSON members for the page (",\"kind\":\"document\",..."), or ""
    uint32_t token; // the deferral (0: answering now)
    uint32_t io_id; // the worker job
    uint32_t handle; // the transfer buffer (published on the first chunk)
    uint8_t *buf; // GS_DL_CHUNK bytes
    uint32_t req_id; // the request, named in the events
    uint64_t total;
} download_job_t;

// The worker: fill the buffer, announce, wait for the page, repeat.
static int download_work(void *ud, char *err, size_t err_cap) {
    download_job_t *d = (download_job_t *)ud;
    FILE *f = NULL;
    if (d->path) {
        struct stat st;
        if (stat(d->path, &st) != 0) {
            snprintf(err, err_cap, "cannot access '%s': %s", d->path, strerror(errno));
            return -errno;
        }
        if (!S_ISREG(st.st_mode)) {
            snprintf(err, err_cap, "'%s' is not a regular file", d->path);
            return -EINVAL;
        }
        f = fopen(d->path, "rb");
        if (!f) {
            snprintf(err, err_cap, "cannot open '%s': %s", d->path, strerror(errno));
            return -errno;
        }
        d->total = (uint64_t)st.st_size;
    } else {
        d->total = d->bytes_len;
    }
    uint64_t sent = 0;
    for (;;) {
        if (io_check_cancelled()) {
            if (f)
                fclose(f);
            snprintf(err, err_cap, "cancelled");
            return -ECANCELED;
        }
        size_t n;
        if (f) {
            n = fread(d->buf, 1, GS_DL_CHUNK, f);
            if (n < GS_DL_CHUNK && ferror(f)) {
                fclose(f);
                snprintf(err, err_cap, "read error on '%s'", d->path);
                return -EIO;
            }
        } else {
            n = d->bytes_len - (size_t)sent;
            if (n > GS_DL_CHUNK)
                n = GS_DL_CHUNK;
            memcpy(d->buf, d->bytes + sent, n);
        }
        sent += n;
        bool last = sent >= d->total;
        char note[IO_NOTE_MAX];
        snprintf(note, sizeof note, "{\"chunk\":%u,\"last\":%d}", (unsigned)n, last ? 1 : 0);
        io_note(note);
        int rc = io_wait_ack(0, GS_DL_ACK_MS);
        if (rc != 0) {
            if (f)
                fclose(f);
            snprintf(err, err_cap, rc == -ECANCELED ? "cancelled" : "the page did not take the download");
            return rc;
        }
        io_report_progress(sent, d->total);
        if (last)
            break;
    }
    if (f)
        fclose(f);
    return 0;
}

// The emulator thread, per chunk: publish the buffer once, tell the page.
static void json_field(char *out, size_t cap, const char *s);

static void download_note(const char *json, void *ud) {
    download_job_t *d = (download_job_t *)ud;
    unsigned n = 0;
    int last = 0;
    sscanf(json, "{\"chunk\":%u,\"last\":%d}", &n, &last);
    if (!d->handle)
        d->handle = mailbox_transfer_publish(d->io_id);
    if (!d->handle) {
        // No room in the transfer table: the job times out on its ack.
        printf("download: no transfer buffer for '%s'\n", d->name);
        return;
    }
    // The name is the user's file's: a quote or backslash in it must not
    // break (or add to) the event's JSON
    char name[sizeof d->name * JSON_ESCAPE_MAX];
    json_field(name, sizeof name, d->name);
    event_emitf(GS_EVENT_NOTIFY,
                "{\"event\":\"download_chunk\",\"id\":%u,\"handle\":%u,\"ptr\":%u,\"len\":%u,\"last\":%d,"
                "\"name\":\"%s\"%s}",
                (unsigned)d->req_id, (unsigned)d->handle, (unsigned)(uintptr_t)d->buf, n, last, name, d->meta);
}

static void download_progress(uint64_t done, uint64_t total, void *ud) {
    download_job_t *d = (download_job_t *)ud;
    if (d->token)
        mailbox_result_progress(d->token, done, total);
}

static void download_free(download_job_t *d) {
    if (d->handle)
        mailbox_transfer_release(d->handle);
    free(d->buf);
    free(d->bytes);
    free(d->path);
    free(d);
}

static void download_done(bool ok, double ms, const char *error, void *ud) {
    (void)ms;
    download_job_t *d = (download_job_t *)ud;
    // A request's answer is its result (an error says why); nothing is
    // printed.  Only a download no request asked for (a printer's output)
    // has nobody to answer, so a failure of one is said on the console.
    if (d->token) {
        if (ok)
            mailbox_result_complete_ok(d->token);
        else
            mailbox_result_complete_error(d->token, error ? error : "download failed");
    } else if (!ok) {
        printf("download: %s\n", error ? error : "failed");
    }
    download_free(d);
}

// Starts the download job; consumes `d`.  0 when the job runs (the
// deferral answers), else a negative errno (no worker: a chunk can never be acked while
// this thread holds the buffer).
static int download_start(download_job_t *d) {
    d->buf = (uint8_t *)malloc(GS_DL_CHUNK);
    if (!d->buf) {
        printf("download: out of memory\n");
        download_free(d);
        return -ENOMEM;
    }
    d->token = mailbox_result_defer();
    d->req_id = mailbox_result_request_id(d->token);
    io_job_desc_t desc = {
        .work = download_work,
        .work_ud = d,
        .done = download_done,
        .done_ud = d,
        .progress = download_progress,
        .note = download_note,
        .observer_ud = d,
    };
    d->io_id = io_submit_job(&desc);
    if (d->io_id) {
        if (d->token)
            mailbox_result_bind_io(d->token, d->io_id);
        return 0;
    }
    if (d->token)
        mailbox_result_complete_error(d->token, "the I/O worker is not running");
    else
        printf("download: the I/O worker is not running; cannot hand '%s' to the page\n", d->name);
    download_free(d);
    return -EINVAL;
}

// `s` JSON-escaped into `out` (the body of a string literal), or "" when it
// does not fit -- a field dropped rather than a document cut short.  (File
// names are printer_file_name's, printer_sink.h.)
static void json_field(char *out, size_t cap, const char *s) {
    if (json_escape(s ? s : "", out, cap) < 0)
        out[0] = '\0';
}

// Hand a copy of `len` bytes to the page as the download `name`, with `meta`
// (JSON members after the name, or "") -- the one path under the printer
// sinks.  0, or a negative errno when out of memory or the download could not start.
static int download_bytes(const char *name, const char *meta, const void *data, size_t len) {
    download_job_t *d = (download_job_t *)calloc(1, sizeof(*d));
    if (!d)
        return -ENOMEM;
    snprintf(d->name, sizeof d->name, "%s", name);
    snprintf(d->meta, sizeof d->meta, "%s", meta ? meta : "");
    d->bytes = (uint8_t *)malloc(len ? len : 1);
    if (!d->bytes) {
        free(d);
        return -ENOMEM;
    }
    memcpy(d->bytes, data, len);
    d->bytes_len = len;
    return download_start(d);
}

// Platform sink for a document a printer rasterised in the core (the
// ImageWriter, printer_sink.h): the bytes go to the page through the
// download path, marked as a document, and the page shows them in the print
// viewer (or downloads them where the browser has no PDF viewer).
void printer_sink_document(const printer_document_t *doc) {
    char title[PRINTER_TITLE_MAX * JSON_ESCAPE_MAX + 1], printer[128], name[PRINTER_TITLE_MAX + 64];
    char meta[sizeof(((download_job_t *)0)->meta)];
    json_field(title, sizeof title, doc->title);
    json_field(printer, sizeof printer, doc->printer);
    printer_file_name(name, sizeof name, doc->slug, doc->job_id, doc->title, "pdf");
    const char *fmt = ",\"kind\":\"document\",\"printer\":\"%s\",\"job\":%u,\"pages\":%u,\"title\":\"%s\"";
    // A title too long for the members once escaped goes, not the document
    if ((size_t)snprintf(meta, sizeof meta, fmt, printer, (unsigned)doc->job_id, (unsigned)doc->pages, title) >=
        sizeof meta)
        snprintf(meta, sizeof meta, fmt, printer, (unsigned)doc->job_id, (unsigned)doc->pages, "");
    download_bytes(name, meta, doc->pdf, doc->pdf_len);
}

// Platform sink for a printer job's raw input (the printer's `capture`, the
// LaserWriter's PostScript among them): downloaded as printer_file_name's
// <printer>-<job>.<ext> (the LaserWriter's <job>.ps).
void printer_sink_capture(const printer_capture_t *cap) {
    char name[64];
    printer_file_name(name, sizeof name, cap->slug, cap->job_id, NULL, cap->ext);
    download_bytes(name, "", cap->data, cap->len);
}

// A core printer's status changed: the same printer_status event the
// LaserWriter sends, naming the printer.
void printer_sink_status(const char *printer, const char *status) {
    char p[128], st[256];
    json_field(p, sizeof p, printer);
    json_field(st, sizeof st, status);
    event_emitf(GS_EVENT_NOTIFY, "{\"event\":\"printer_status\",\"printer\":\"%s\",\"status\":\"%s\"}", p, st);
}

// Platform impl of platform_download (weak default in system.c stubs out).
// Returns 0 when the download was started (the answer is deferred: it
// completes when the page has taken the last chunk), non-zero otherwise.
int platform_download(const char *path) {
    download_job_t *d = (download_job_t *)calloc(1, sizeof(*d));
    if (!d)
        return -ENOMEM;
    d->path = strdup(path);
    if (!d->path) {
        free(d);
        return -ENOMEM;
    }
    // The download's name is the last path component.  A path ending in '/'
    // leaves it empty, and the page names such a download "download.bin"
    // (bus/download.ts).
    const char *name = strrchr(path, '/');
    snprintf(d->name, sizeof d->name, "%s", name ? name + 1 : path);
    return download_start(d);
}

// ============================================================================
// Background Checkpoint System
// ============================================================================
// Per-machine layout (docs/guide/ARCHITECTURE.md):
//   /opfs/checkpoints/<machine_id>-<created>/state.checkpoint      (current)
//   /opfs/checkpoints/<machine_id>-<created>/state.checkpoint.tmp  (in-flight)
// One file per machine; tmp+rename is the atomic swap.

static bool s_background_handlers_installed = false;

// Request background checkpoint (with rate limiting).  Honours checkpoint.auto
// like the tick loop does: with automatic saving off, hiding the tab must not
// write a checkpoint either.  Explicit checkpoint.save is unaffected.
static void maybe_request_background_checkpoint(const char *reason, bool rate_limit) {
    if (!checkpoint_auto_on())
        return;
    status_t rc = system_quick_checkpoint(reason, false, rate_limit);
    if (rc != STATUS_OK) {
        printf("[checkpoint] background checkpoint failed (%s)\n", reason ? reason : "background");
    }
}

// A recording this page suspended when it was hidden, to resume when shown.
static bool s_recording_hidden = false;

// The page is hidden (or closing): a recording's file is finalised now, so
// it is whole if the page never comes back.  Shown again: the recording
// continues in the next segment.  A recording suspended from the terminal
// stays suspended.
static void recorder_visibility(bool hidden) {
    char err[200];
    if (hidden) {
        if (recorder_active() && !recorder_suspended()) {
            if (recorder_suspend(err, sizeof err) == 0)
                s_recording_hidden = true;
            else
                printf("[recorder] finalising on hide failed: %s\n", err);
        }
        return;
    }
    if (!s_recording_hidden)
        return;
    s_recording_hidden = false;
    if (recorder_suspended() && recorder_resume(err, sizeof err) < 0)
        printf("[recorder] resuming failed: %s\n", err);
}

// Visibility change callback
static EM_BOOL background_visibility_callback(int eventType, const EmscriptenVisibilityChangeEvent *event,
                                              void *userData) {
    (void)eventType;
    (void)userData;
    if (!event)
        return EM_FALSE;
    recorder_visibility(event->hidden);
    if (!event->hidden)
        return EM_FALSE;
    maybe_request_background_checkpoint("visibilitychange", true);
    return EM_FALSE;
}

// Install background checkpoint handlers.  Only visibilitychange: it is
// delivered to this (the emulator) thread, and browsers fire it -> hidden when
// a tab is closed or navigated away.  That save is asynchronous, so on an
// unload it may not finish before the page goes: a reload does not reliably
// find a checkpoint from it.  There is deliberately no beforeunload handler:
// Emscripten runs that callback on the browser main thread (it must return
// synchronously), which put a whole checkpoint -- system_checkpoint and
// WasmFS fopen/fwrite/rename -- on the main thread while the worker could be
// mid-tick.  Blocking the main thread instead, waiting for the worker, could
// stall the save itself: the worker's tick is driven by requestAnimationFrame.
static void install_background_checkpoint_handlers(void) {
    if (s_background_handlers_installed)
        return;
    // Registered from this pthread: Emscripten installs the DOM listener on
    // the main thread and proxies each event back here (as with the input
    // callbacks in setup_pointer_lock).
    emscripten_set_visibilitychange_callback(NULL, EM_FALSE, background_visibility_callback);
    s_background_handlers_installed = true;
}

// The web app's scratch area (app/web2 lib/opfsPaths.ts SCRATCH_DIR): every
// file the page writes on its way somewhere else -- an upload being probed, a
// URL download, a streamed import's .dmg.part, a Save State being downloaded
// -- lives there, in its tab's own part, and the operation that wrote it
// removes it on every exit.  The page clears what no live tab holds
// (bus/scratch.ts): the core cannot tell a closed tab's part from another
// open tab's, so it only makes sure the directory exists.  The rest of
// /opfs/upload is the user's, and is not touched.
#define SCRATCH_DIR "/opfs/upload/.scratch"

// Whether /opfs is the browser's storage (main() sets it false when it had
// to fall back to memory).
static bool s_storage_persistent = true;

// Whether the browser refused the OPFS backend its storage (opfs_root.js, on
// the backend's thread; the backend itself has no way to say so).
static _Atomic bool s_opfs_refused;

EMSCRIPTEN_KEEPALIVE void gs_opfs_root_refused(void) {
    s_opfs_refused = true;
}

// Mounts the browser's storage at /opfs; false, with nothing mounted, when it
// can't be opened.  Creating the directory is what opens it.
static bool mount_opfs(void) {
    s_opfs_refused = false;
    backend_t opfs = wasmfs_create_opfs_backend();
    if (!opfs || wasmfs_create_directory("/opfs", 0777, opfs) != 0)
        return false;
    if (s_opfs_refused)
        wasmfs_unmount("/opfs");
    return !s_opfs_refused;
}

// ============================================================================
// Exported Runtime Query Functions (for tests and diagnostics)
// ============================================================================

// ============================================================================
// Main Entry Point
// ============================================================================

int main(void) {
    // No signal handlers: the browser delivers none (the page stops the
    // machine with gsEval('machine.scheduler.stop'), like every other JS->C call).
    gs_assert_set_failure_hook(em_assertion_callback);

    // Single OPFS mount at /opfs — everything under it persists.
    // The root stays memory-backed (wasmfs_create_opfs_backend() cannot run
    // during global constructors on the main thread).
    // The web app creates its directory structure under /opfs; users can also
    // create arbitrary paths under /opfs for their own persistent storage.
    // Tried twice: a transient refusal (suspected after a reload while the
    // origin's previous page still hung) should not cost the session its
    // storage.
    s_storage_persistent = mount_opfs();
    if (!s_storage_persistent) {
        fprintf(stderr, "OPFS backend not available, trying once more\n");
        s_storage_persistent = mount_opfs();
    }
    if (!s_storage_persistent) {
        // No OPFS (a private window, storage blocked): /opfs on memory, so
        // the page still works, but nothing it writes survives a reload.  The
        // page reads files.persistent and says so for as long as it is open,
        // so empty folders do not look like every stored file was lost.
        fprintf(stderr, "OPFS unavailable: /opfs is memory-backed, nothing will persist\n");
        backend_t fallback = wasmfs_create_memory_backend();
        if (!fallback || wasmfs_create_directory("/opfs", 0777, fallback) != 0)
            fprintf(stderr, "cannot create /opfs\n");
    }

    // Web app directory structure (regular mkdir inside the OPFS mount).
    mkdir("/opfs/images", 0777);
    mkdir("/opfs/images/rom", 0777);
    mkdir("/opfs/images/vrom", 0777);
    mkdir("/opfs/images/prom", 0777);
    mkdir("/opfs/images/fd", 0777);
    mkdir("/opfs/images/fdhd", 0777);
    mkdir("/opfs/images/hd", 0777);
    mkdir("/opfs/images/cd", 0777);
    mkdir("/opfs/checkpoints", 0777);
    mkdir("/opfs/upload", 0777);
    mkdir(SCRATCH_DIR, 0777);

    // Offer every file in the persistent vROM store to the core's content-
    // addressed registry (names are irrelevant — each offer is identified by
    // content).  The platform names the directory; core walks it and never
    // builds a path of its own.  Mid-session uploads are offered by the
    // web app's ingest path (catalog.vroms.offer), so this startup pass only
    // needs to cover what already persisted.
    vrom_offer_dir("/opfs/images/vrom", NULL);
    // ...and the same pass over the persistent PCI expansion-ROM store, for
    // the same reason: without it a .prom that persisted in an earlier
    // session is invisible after a reload, and the card it drives looks
    // uninstallable until the user uploads the file again.
    prom_offer_dir("/opfs/images/prom", NULL);

    // Volatile scratch space on memory backend (visible from all threads).
    // WasmFS already provides a /tmp in its (memory-backed) root, so the
    // mount reports -EEXIST there; only another failure is worth a word.
    backend_t membk = wasmfs_create_memory_backend();
    int tmp_rc = membk ? wasmfs_create_directory("/tmp", 0777, membk) : -ENOMEM;
    if (tmp_rc != 0 && tmp_rc != -EEXIST)
        fprintf(stderr, "cannot create the memory-backed /tmp (%d)\n", tmp_rc);
    mkdir("/tmp/upload", 0777);
    mkdir("/tmp/extract", 0777);

    // The page passes no command line: a machine is made by machine.boot and
    // the pacing is scheduler.mode, both over the bridge like everything
    // else.
    // A core that did not come up must not open the mailbox: abort, which
    // the page reports as a dead core (Module.onAbort).
    if (core_init() != 0) {
        fprintf(stderr, "core initialisation failed\n");
        abort();
    }
    system_init();
    system_set_default_share(GS_DEFAULT_SHARE_PATH);

    // Every record that passes a gate goes to the page as a flat binary
    // record (log_wire.h) for the Logs, Timeline and Sequence views.
    log_wire_install(em_log_wire_write, NULL);
    // ... and the console's copy (stdout=on) the same road, not stdout.
    log_set_stdout_sink(js_log_stdout_sink, NULL);

    // The mailbox is open for business. JS gates its first gsEval on
    // READY so requests issued during the boot window don't dispatch
    // against the empty default root class. The notify wakes any JS
    // thread parked in Atomics.waitAsync on that word.
    mailbox_set_ready(&s_mailbox);

    // The I/O worker: the checkpoint's write and rename run there, not in
    // the tick (io/io_worker.h).  Same reason to create it now.
    if (!io_worker_start(256u << 10))
        fprintf(stderr, "I/O worker could not be started; writes run inline\n");

    // Initialize subsystems (safe without a machine — video and audio handle NULL)
    em_video_init();
    em_audio_init();
    em_camera_init(); // announce the webcam frame transport to the main thread
    em_audio_in_init(); // ...and the microphone sample ring
    setup_pointer_lock();

    install_background_checkpoint_handlers();

    // RAF-driven; simulate_infinite_loop=1 unwinds main() here, so nothing
    // after this call runs (and main never returns).
    scheduler_set_turbo_slice(TURBO_SLICE_MS / 1000.0); // used once the loop re-enters at once (em_update_loop_timing)
    emscripten_set_main_loop(em_timed_tick, 0, 1);
}

// ============================================================================
// Assertion Notification for JavaScript
// ============================================================================

// Platform-specific assertion callback implementation: the failure goes
// out as an event (assert_failed) the page and its tests read off the
// event ring; nothing here blocks on the browser's main thread.
static void em_assertion_callback(const char *kind, const char *expr, const char *file, int line, const char *func) {
    if (!expr)
        expr = kind;
    char where[512];
    snprintf(where, sizeof where, "%s:%d %s", file ? file : "<unknown>", line, func ? func : "<unknown>");
    event_emit_text(GS_EVENT_STATE, "assert_failed", "where", where);
    event_emit_text(GS_EVENT_STATE, "assert_expr", "expr", expr);
}

// files.persistent: false once main() fell back to a memory-backed /opfs.
bool platform_storage_persistent(void) {
    return s_storage_persistent;
}

// Only OPFS outlives the page: a quick checkpoint names a ROM kept there.
bool platform_path_persists(const char *path) {
    return s_storage_persistent && path && strncmp(path, "/opfs/", 6) == 0;
}

// Background auto-checkpoint accessors — override the weak defaults in
// system.c so the `auto_checkpoint` attribute reads/writes the live flag.
bool platform_checkpoint_auto_get(void) {
    return checkpoint_auto_on();
}

// Either way the interval restarts: turning saving on waits a full
// CHECKPOINT_INTERVAL_MS for its first save, whatever was counted before.
// Turning it on also turns it on for a large machine (until the next
// machine attaches).
int platform_checkpoint_auto_set(bool enabled) {
    checkpoint_auto_enabled = enabled;
    if (enabled)
        checkpoint_auto_large_off = false;
    checkpoint_last_ms = -1.0; // counted from the next running tick
    checkpoint_auto_announce(false);
    return 0;
}

// ============================================================================
// Diagnostics - Host Callstack
// ============================================================================

// Print the host (Emscripten/WASM or native) callstack for debugging
static void em_print_host_callstack(void) {
    printf("\n=== Host callstack ===\n");
    // Print both C and JS stacks
    char stackbuf[8192];
    int n =
        emscripten_get_callstack(EM_LOG_C_STACK | EM_LOG_JS_STACK | EM_LOG_NO_PATHS, stackbuf, (int)sizeof(stackbuf));
    if (n > 0)
        printf("%s\n", stackbuf);
    else
        printf("(unavailable)\n");
}

// Platform-specific callstack function (exposed to core via platform.h)
void platform_print_host_callstack(void) {
    em_print_host_callstack();
}
