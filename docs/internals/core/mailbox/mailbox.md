# The mailbox — requests, events and jobs between the page and the core

`src/core/mailbox/mailbox.c`, `mailbox.h`, `mailbox_ring.c` and `mailbox_ring.h` implement the channel every request from the browser page to the emulator core travels on, and every event from the core to the page; the page's side is `app/web2/src/bus/mailbox.ts` and `bus/mailboxRing.ts`. The browser build around it is [guide/web.md](../../../guide/web.md).

## 1. Responsibilities & design

Every JS↔C request travels through the mailbox: a control block and two
record rings in the wasm heap (`src/core/mailbox/mailbox.h`; mirrored in
[`app/web2/src/bus/mailbox.ts`](../../../../app/web2/src/bus/mailbox.ts), on the
record-ring primitive `mailbox_ring.h` / `bus/mailboxRing.ts` the platen and
Voodoo2 GPU transports share). The page writes `REQ_EVAL` records into the
request ring and wakes the worker; the emulator thread drains them at every
tick — all of them, under a 2 ms budget — and writes an `EVT_RESULT` per
request into the event ring; a reader loop on the page resolves the promise
whose id it carries. Any number of requests may be in flight; a late answer
can never be mistaken for another call's.

```
control block, 32 × uint32, 64-byte aligned (`_get_mailbox()`)
  [0]  MAGIC 'GSMB'   [1] VERSION (GS_MAILBOX_VERSION)
  [2]  REQ_OFF  [3] REQ_SIZE  256 KB   request ring, page → core
  [4]  EVT_OFF  [5] EVT_SIZE  1 MB     event ring,   core → page
  [6]  REQ_HEAD (page)  [7] REQ_TAIL (core)   free-running byte counts
  [8]  EVT_HEAD (core)  [9] EVT_TAIL (page)
  [10] STATUS  [11] HEARTBEAT  [12] READY  [13] GPU_AVAILABLE
  [14..19] statistics: requests, events, stalls, longest drain µs, refused,
           events dropped
records: {u32 kind, u32 len} + payload; len a multiple of 8; PAD to the end
  REQ_EVAL      {id, client, deadline_ms, path_len, args_len} + path + args
  REQ_SCRIPT    {id, client, deadline_ms, src_len} + src          (a job)
  REQ_CANCEL    {id, client, target_id}     REQ_MODE_STOP {id, client, owner}
  REQ_ACK_BUF   {id, client, handle}        (a transfer buffer was consumed)
  EVT_RESULT    {id, ok, json_len, out_len} + json + output
  EVT_PROGRESS  {json_len} + {"id":request,"done":n,"total":n}
  EVT_STATE / EVT_NOTIFY / EVT_LOG {json_len} + json      (events from the core)
  EVT_LREC      {len} + bytes      a binary log record message (log_wire.h)
```

`EVT_LREC` carries the Logs panel's records; the message format is in
[log.md](../../../internals/core/debug/log.md), "The binary messages".

Limits: a path of up to 1023 bytes and an arguments document of up to
128 KB (the page refuses larger ones before writing); a result of up to
256 KB (`GS_MBX_RESULT_MAX`), on every client. A larger result is an error
that names its size and the limit — never truncated, never routed some
other way; data that can be larger is a download (§3.2) or is asked for
in bounded pieces, as `memory.peek.bytes` is. A result the event ring has
no room for is held back and delivered once the page has read; the core
never blocks on the page.

**Output.** What a leaf prints while it runs (every stdout site in the core
goes through the sink `out.h`) travels with its answer: `EVT_RESULT`'s
`output` text, which the page hands to the terminal, so a page leaf's
printout reads as it did when stdout reached the terminal directly. A
job's output (§3.2) arrives as `EVT_LOG {"event":"output","id":request,
"client":c,"text":...}` records in the order the job produced it, before
the job's result. Outside any request — boot messages, a breakpoint hit —
text still goes to stdout and `Module.print`, except log lines, which come
as `log:print` events (§3.1).

**Transfer buffers.** Bulk data reaches the page through a buffer in the
core's heap that an I/O job owns: the job publishes it under a handle,
an event names it as `{handle, ptr, len}`, the page reads the bytes
through the memory as it is at that moment (`Module.wasmMemory.buffer`,
never a cached view: the heap grows) and acknowledges it with
`REQ_ACK_BUF {handle}`, and the core hands it back to the job to refill.
Every buffer has an owner, the job, which releases its handle when it
ends. Downloads (§3.2) take this road; uploads go through the transfer
window (`files.xfer_buffer`, 2 MB, static), a shared buffer the page
fills, whose `xfer_write` / `xfer_read` run as I/O jobs.

## 2. Key types & files

| File | Holds |
|---|---|
| `src/core/mailbox/mailbox.h` / `mailbox.c` | the control block, the request drain, results, events, jobs, transfer buffers |
| `src/core/mailbox/mailbox_ring.h` / `mailbox_ring.c` | the record-ring primitive (shared with the platen and Voodoo2 GPU transports) |
| `src/core/event/event.h` | `event_emit`, events from the core |
| `app/web2/src/bus/mailbox.ts`, `bus/mailboxRing.ts` | the page's side |

## 3. Behaviour/algorithms

### 3.1 Events from the core

The core also speaks first. `event_emit` (`src/core/event/event.h`)
takes a kind and a small JSON object and, in the browser, writes it as an
`EVT_STATE` / `EVT_NOTIFY` / `EVT_LOG` record on the event ring at once,
waking the page — from a leaf, from the tick, from anywhere on the emulator
thread; an event never blocks (no room: dropped and counted). The page's
reader loop runs for as long as anyone listens and hands each event to
`onCoreEvent` subscribers in `bus/emulator.ts` as `{kind, event, data}`;
the last 64 are on `window.__gsCoreEvents` for automation.

The scheduler is the first emitter. Every run is a **mode** with an owner
(the client whose request started it) and, once it stops, a reason:

```
EVT_STATE {"event":"mode_started","mode":N,"owner":C,"budget":I}
EVT_STATE {"event":"mode_ended","mode":N,"owner":C,"reason":R,"pc":P,"instr_count":I}
  R ∈ budget | breakpoint | stop_request | cancelled | assert
```

`mode_ended` goes out from `scheduler_run_frame` at the point where the
run stops, whichever path stopped it — the instruction budget, a
breakpoint, `machine.scheduler.stop`, an assertion — so a `machine.debug.step` emits it
before its own result. The page's run/paused state follows these events.

The rest of what the tick used to diff and push through `Module.on*`
callbacks is emitted at its source too; the page's subscribers handle each
(`routeCoreEvent` in `bus/emulator.ts` for most; `state:breakpoint_hit` in
`bus/memberStore.ts`; the assert events only reach tests, through
`__gsCoreEvents`):

| Event | Emitted by | Payload |
|---|---|---|
| `state:power` | soft power (`system_power_off`): off when the guest switches the machine off (Shut Down on a soft-power Mac, the Lisa's COPS), on when a power cycle switches it back on, and which of the two when a machine is attached (a checkpoint of a machine that was off leaves it off); the status bar says "Powered off" and the toolbar's Run button is Power on meanwhile | `{state}`, `on` or `off` |
| `state:perf_every` | `log.perf_every` when it is set; the page's own monitor follows it | `{seconds}` |
| `state:pacing` | `pacing.mode` was set, by whoever: the toolbar follows it | `{mode}` (`paced`, `accelerated`, `turbo`) |
| `state:speed` | the scheduler, whenever the effective speed changes (governor step, pin, mode switch) | `{x256}` |
| `state:breakpoint_hit` | the debugger, at the hit | `{pc, addr}` |
| `state:assert_failed`, `state:assert_expr` | the failure hook | `{where}`, `{expr}` |
| `state:perf` | the tick, ~1 Hz; the sample that would straddle a machine change is skipped | `{mips, tps, tick_max_ms, tick_p50_ms, poll_max_ms, engine, jit_pct, jit_sup, jit_regions, jit_kb, ppc}`: `engine` is `interpreter` (predecode off), `predecoded` or `jit` (the PowerPC translation tier on, a PowerPC machine); `jit_pct` the share of the sample's instructions that ran translated |
| `state:renderer` | the core thread's display update, once, after the render thread gave up: no WebGL 2 context, one lost while it came up, one lost later (checked every animation frame, before any GL call), or display shaders the driver would not build; the page replaces the UI with the graphics error page | `{status, detail}`, `status` one of `no_context`, `context_dead`, `context_lost`, `shader_failed` |
| `state:screen` | the renderer, where it consumes a shape change, once when a machine is attached (boot or restore, before any frame), and when a running machine gains or loses its display | `{present: true, width, height, par_w, par_h}`; for a display whose mode is not set yet, `{present: true}` alone; for a machine with no display at all, `{present: false, why}` -- `why` the boot's note on a display card's seat it left empty (`system_display_note`), or `""`. The page shows a "No display" placeholder in the canvas's place and does not grab the pointer |
| `state:machine_replacing` | `system_replace_begin`: a `machine.boot` or `checkpoint.load` that passed validation is about to destroy the running machine; exactly one of `machine_booted` or `machine_shut_down` follows | `{}` |
| `state:machine_booted` | the install step (`system_install`): `machine.boot`, `checkpoint.load` (not `machine.restart`, which builds nothing); the page re-reads the machine's name, RAM and capabilities on it (`followMachineChanges`, `bus/boot.ts`), so a machine replaced from the Terminal shows too | `{model, restored}` |
| `state:machine_shut_down` | `system_shut_down` (`machine.shutdown`), or a replace whose build failed (`system_replace_failed`): the machine is gone and none replaces it | `{}`, or `{"failed":true}` for the failed replace |
| `state:recorder` | the screen recorder (`record.c`): a recording `started`, at most once a host second while `recording`, a new file (`segment`), the file closed while the page is hidden (`suspended`), an `error` (then `stopped`), `stopped`; `state/recorder.svelte.ts` keeps the page's copy (see "Screen recording" below) | `{state, path, segment, frames, seconds, bytes, dropped, external}`, `message` with `error` |
| `notify:floppy` | the floppy controller, on insert, eject (guest or host) and restore | `{drive, present, path}`, `path` the controller's object path, wherever the model puts it |
| `notify:media` | the SCSI bus, when a device's medium is inserted or ejected (guest or host) | `{bus, id, present, path}`, `path` the bus's object path |
| `notify:checkpoint_failed` | `system_quick_checkpoint`, when a background checkpoint could not be written | `{error}` |
| `notify:drive_activity` | the tick, on a light's edge; a machine change turns lit lights off and re-bases | `{kind, state}` |
| `notify:checkpoint_saved` | `system_quick_checkpoint` | `{elapsed_ms}` |
| `notify:printer_status` | the PAP layer, when the LaserWriter's status string changes; an ImageWriter, when its status changes (`printer_sink_status`) | `{status}`; an ImageWriter's adds `printer` |
| `notify:download_chunk` | the download job, per 4 MB chunk | `{id, handle, ptr, len, last, name}`; a printed document adds `kind: "document", printer, job, pages, title` |
| `notify:afp_remote_request` | a remote AFP volume, when a command needs a folder's listing or a file's data (docs/internals/core/network/afp_remote.md §3.2); `bus/remoteAfp.ts` answers with `appletalk.remote.complete` | `{id, op, uri, dest}`, `op` `list` or `fetch` |
| `log:print` | the log's stdout sink, every line of a class with `stdout` on (in place of stdout, whose one-`postMessage`-per-line road could bury the page); lines the ring has no room for are counted, and the next line that fits, or the tick once there is room, is preceded by one saying `[N log lines dropped: …]` (`mailbox_emit_print`) | `{line}` |
| `log:output` | the job layer, a job's printed text | `{id, client, text}` |

What still crosses as a `Module.on*` callback is a platform transport
handing the page a handle or a buffer (the Voodoo2 and
printer rings, camera and microphone rings): not an event about the
machine.

### 3.2 Jobs: scripts as tasks on the emulator thread

A terminal line is not a `shell.run` call any more. The page posts it as a
`REQ_SCRIPT` record (`{id, client, deadline_ms, src_len} + src`) and the
core queues it as a **job** ([job.md](../../../internals/core/job/job.md)): a Lua
coroutine running the line (a command line or a Lua chunk,
[lua.md](../../../internals/core/lua/lua.md), "The terminal") that the emulator
thread's drain resumes one step at a time. Its reads, writes and calls of
the object tree (`node_get` / `node_set` / `node_call`, and the REPL's
printing of a result) are plain C calls on that thread; the task suspends
after a call that started a mode the client waits for, while an I/O
leaf's answer is outstanding, and when its 4 ms time slice is spent, so a
computing script leaves the machine running. A leaf that starts a
*bounded* mode (`machine.scheduler.run N`, `machine.debug.step N`) holds the job until
that mode ends, so `machine.scheduler.run N` inside a script means "run N"; a bare
`machine.scheduler.run` from the terminal returns at once (the machine runs on;
Ctrl-C stops it), while a headless script's bare `machine.scheduler.run` waits for
the machine to stop (`job_glue_mode_waits`). The job's answer is an
`EVT_RESULT` carrying the shell's new prompt, or `{"error"}` when the
script failed or was cancelled.

A `REQ_EVAL` of a method that runs a script (`shell.run`, `shell.eval`,
`shell.lua`, `shell.script_run`) is served as a job as well: its `EVT_RESULT`
is deferred to the script's end, so a headless script with run budgets
(`machine.scheduler.run(N)`) behaves the same through `gsEval`.

Scripts are FIFO — one runs at a time per process; `REQ_EVAL` leaves from
any client are served alongside.

`REQ_CANCEL {id, client, target_id}` cancels a job of that client: a
queued one finishes at once, a running one unwinds at its next instruction-count hook
(`{"error":"cancelled"}`), and the mode it started, if
one is running, is stopped. `REQ_MODE_STOP {id, client, owner}` stops a
running mode by owner (0: any); both answer `true` / `false`.

**I/O jobs.** A leaf whose cost is the size of a file rather than of the
machine — `files.cp`, `files.mv`, `files.rm`, `files.import`,
`files.export_raw`, `files.create`, `files.xfer_write`
/ `xfer_read`, `files.archive.extract`, every drive's `image.export`
(floppy, SCSI, ATA, the Lisa's diskette and ProFile alike),
`files.download`, and the quick checkpoint's publish — runs on
the **I/O worker** (`src/core/io/io_worker.h`), a second thread created
at boot. `meta.method_info` reports such a method with `io: true`
(`MM_IO`), as it does the few that may take long but answer when done
(`files.identify`, `files.path_compare`, `files.find_media`,
`files.partmap`, `files.download`). The leaf takes its request off the drain's answer path
(`mailbox_result_defer`) and returns at once; the worker does the work in
1 MB chunks (`GS_IO_CHUNK_KB`), yielding between them and reporting
progress (`io_progress` → `EVT_PROGRESS {id, done, total}`; `gsEvalWithProgress`
on the page); the completion, reported at a later drain, writes the
request's `EVT_RESULT` (`mailbox_result_complete`), so the page's promise
settles when the file is done and the emulator thread served frames
throughout. A script's call is held the same way and a failure is the
call's error. `REQ_CANCEL` of the request — or of the script whose call it
is — cancels the job at its next chunk (`io_cancelled`); a cancelled copy
leaves no partial destination. Writing over, moving or removing a path a
device has open answers `E_BUSY`; reading inside it (`files.ls`, `files.cat`,
a copy out) reads the disk as the guest has written it, read-only. An `image.export` snapshots the disk's
read side (its own handles, a copy of the modification bitmap) on the
emulator thread and write-locks the device until the file is written: a
guest write to it fails meanwhile, as a drive being copied does. Without
a worker (`--io=sync`) the same work runs inline, with the same hooks.

**Downloads.** `files.download path` is an I/O job that reads the file 4 MB at
a time into a transfer buffer and announces each chunk as
`notify:download_chunk`; the page copies the bytes into a Blob part,
acknowledges the buffer (the worker refills it), and on the last chunk
saves the Blob through a transient anchor (`bus/download.ts`). Neither
thread waits on the other; a page that never acknowledges times the job
out after 30 s, not the machine. The LaserWriter's PostScript capture
(`appletalk.printer.capture`) takes the same road, and so does every
document the ImageWriter prints (`printer_sink_document` in `em_main.c`):
its chunks carry `kind: "document"` and the printer's name, job, pages and
title, and the page keeps the finished bytes for the print viewer instead of
saving them, announcing them with a "Printed:" notice (Open, Save) rather
than opening the viewer over the running machine (or saves them where the browser shows no PDF inline). The
ImageWriter's status changes are `notify:printer_status` events like the
LaserWriter's, with a `printer` field naming it.

**Ctrl-C, exactly.** The terminal is client 2 (the rest of the page is
client 1). Ctrl-C cancels the terminal's foreground job if it has one;
else stops a run *the terminal* started (`REQ_MODE_STOP {owner: 2}`);
else prints `^C  (nothing to interrupt; Pause stops the machine)` — a
machine running because the toolbar or a resume started it is not the
terminal's to stop. `shell.interrupt` remains as a leaf with the same
meaning for the client that calls it.

### 3.3 Wake-ups and the idle wait

The page stores `REQ_HEAD` and `Atomics.notify`s it; the core stores
`EVT_HEAD` and wakes the page's `Atomics.waitAsync`. While the machine runs,
a request is served at the next tick (≤ one frame). While it is **stopped**
the tick parks in a bounded futex wait on `REQ_HEAD` — 4 ms slices, 12 ms in
all, draining the pthread's proxied input events between slices — so a
request on an idle machine is served in about a millisecond.

### 3.4 Liveness

`HEARTBEAT` is bumped once per tick and once per idle slice. The page samples
it every second while visible: three seconds without a change while requests
are pending marks the emulator dead (every pending request fails with a
transport error, the crash banner shows). A wasm trap or `abort()` does the
same through `Module.onAbort`. An ordinary request past 120 s fails for its
own caller only; known-long requests (`checkpoint.*`, `files.cp`, …) have
no deadline.

## 4. Object-model / shell surface

Every request names an object-model path and its arguments (`REQ_EVAL`); the mailbox adds no surface of its own.

## 5. Checkpointing

None: the mailbox is host-side state and outside checkpoint scope.

## 6. Testing

The browser end-to-end suite (`tests/e2e/web2-specs/`) runs every page request through it.

## 7. Known debts

None recorded.

## 8. See also

- [guide/web.md](../../../guide/web.md) — the browser build
- [debug/log.md](../debug/log.md) — the binary log records `EVT_LREC` carries
