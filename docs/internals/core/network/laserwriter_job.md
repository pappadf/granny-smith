# LaserWriter job bridge (`laserwriter_job.c`)

The PostScript side of the emulated LaserWriter. Everything about *acting
like* a LaserWriter lives in Granny Smith; the PostScript-to-PDF mechanism
is EfterScript's `platen` library — a printer that keeps its interpreter
between jobs, with a C ABI (`platen.h`). This module maps one PAP job onto
one platen job on the emulated machine's printer and moves bytes between
the two, asynchronously, through a *transport*
(`laserwriter_transport.h`). `appletalk_printer.c` owns the PAP session and
calls in here; `src/core/network/laserwriter_job.h` is the interface.

The interpreter is linked only with `PLATEN=1` (`-DGS_PLATEN=1`, see
[`laserwriter-session.md`](../../../reference/protocols/laserwriter-session.md)). Without it the same entries are a
spooler's ([below](#35-the-spool-only-printer-platen0)), with the same
events, so `appletalk_printer.c` has one PAP path for both builds;
`laserwriter_job_available()` returns false.

## 1. Responsibilities & design

The bridge never calls the library itself. It issues five requests through
`laserwriter_transport` — **open** (a job on a named printer), **feed**,
**finish**, **abandon**, **printer_free** — and receives four results as
callbacks — **opened** / **open_failed**, **fed**, **finished** — always
later, never from inside the request call. Printers are named by the
bridge (below); a transport creates a printer's interpreter on the first
open for its id and keeps it until printer_free.
One implementation is linked per build:

- **direct** (`laserwriter_transport_direct.c`, headless): the platen
  library is linked into the process, and printers are `platen_printer`
  objects in a small table keyed by id. Each request is queued and executed
  from a scheduler event 1 ms of guest time later
  (`LASERWRITER_DIRECT_DELAY_NS`), and its result is delivered from that
  event. The finished document's bytes ride in the `finished` result and
  go to the platform sink.
- **ring** (`laserwriter_transport_ring.c`, browser): the interpreter runs
  in a Web Worker with its own non-threaded module; the two sides share a
  control block and two byte rings in the wasm heap
  ([`laserwriter_ring_protocol.h`](../../../../src/core/network/laserwriter_ring_protocol.h)
  documents every word and record). Requests are records in the outbound
  ring; results are records the bridge drains from the inbound ring in
  `laserwriter_transport_poll()`. The worker keeps one `platen_printer` per
  id. The PDF never enters the ring: the worker posts it to the page, which
  announces it with a notice that opens it in the viewer dialog. The platform provides the attach hook
  (`laserwriter_ring_attach_requested`, a weak no-op in the transport,
  overridden in `em_main.c` to fire `Module.onPrinterAttach`); the worker is
  woken through the core's one wake primitive, `platform_wake`
  (`emscripten_futex_wake` in the browser). The FINISH
  record carries the bridge's `%%Title:` name so the worker can name the
  download; the browser side is
  "The browser path" below.

So the headless acceptance row exercises the same asynchronous bridge the
browser runs: the shape of the conversation is identical, only the
turnaround differs.

While a request is outstanding the bridge runs a 1 ms guest-time tick
(`LASERWRITER_POLL_NS`) that calls `laserwriter_transport_poll()` — the
ring transport delivers from it; the direct one has already delivered from
its own event — and enforces the deadlines, in **host** time, since what
they wait for is host work and guest time runs far faster at turbo speed:
an OPEN unanswered for `LASERWRITER_OPEN_TIMEOUT_MS` (120 s; the browser
fetches the interpreter module on the first print job) fails the job with
"the interpreter did not start", and a FEED or FINISH unanswered for
`LASERWRITER_REQUEST_TIMEOUT_MS` (10 minutes) with "the interpreter stopped
answering", so a worker that stops without saying so cannot leave a job --
a detached one included -- holding the printer busy.

A failure (`lw_fail`: an OPEN refused, a feed or finish the transport
refuses or that fails, a deadline) drops the job at once and tells the PAP
layer `LASERWRITER_EVENT_FAILED` from the next poll tick, never from inside
the begin, feed or finish call that failed.

## 2. Key types & files

| File | Holds |
|---|---|
| `src/core/network/laserwriter_job.c`, `laserwriter_job.h` | the job bridge: one PAP job onto one platen job, status, the document sink, the spooler of a `PLATEN=0` build |
| `src/core/network/laserwriter_transport.h`, `laserwriter_transport_direct.c`, `laserwriter_transport_ring.c` | the transport and its two implementations (§1) |
| `src/core/network/laserwriter_ring_protocol.h` | the ring's message layout, shared with the browser's worker |
| `src/core/network/laserwriter_prelude.ps`, `laserwriter.mk` | the prelude and the build of the interpreter |
| `src/core/network/appletalk_printer.c` | the PAP session that calls in here |

## 3. Behaviour

### 3.1 One PAP job, one platen job

The LaserWriter serves one connection at a time, and the driver ends each
unit of work with a PAP EOF, so the bridge holds exactly one job, in one of
five states: idle, opening, ready, feeding, finishing.

- **begin** (`laserwriter_job_begin`) — at PAP OpenConn for the first job,
  and on the first data of each later EOF-delimited job on the same
  connection. Issues OPEN with the configuration: the identity entries
  (product/version/revision), the prelude, compression on, embed-all off,
  and the execution budget. The job is *opening* until **OPENED**
  (`LASERWRITER_EVENT_OPENED`); an **OPEN_FAILED** raises
  `LASERWRITER_EVENT_FAILED` with the library's reason.
- **feed** (`laserwriter_job_feed`) — one SendData transaction's data, at
  most one flow quantum, with the SendData sequence it answered. The
  interpreter handles piece boundaries (it suspends mid-token and resumes
  on the next feed), so the bridge never reframes the stream. Each feed
  also scans for the driver's `%%Title:` comment (MacRoman; kept as is for
  the status string, converted to UTF-8 once for the log, the sink and
  the page). FED must answer the feed outstanding (its sequence is
  checked). The job is *feeding*
  until **FED** (`LASERWRITER_EVENT_FED`), which carries that feed's
  replies (standard output) and error reports (standard error, already in
  `%%[ Error: … ]%%` form), the page count so far, and the feed's status
  (waiting, ended early, failed).
- **read output** (`laserwriter_job_read_output`) — the PAP layer drains
  what a FED or FINISHED queued and hands it to the workstation's read
  credits. A PostScript *query* is just a job whose program prints its
  answer; there is no query heuristic here.
- **finish** (`laserwriter_job_finish`) — at the workstation's EOF. The
  job is *finishing* until **FINISHED** (`LASERWRITER_EVENT_FINISHED`):
  the outcome, the pages, the completion's output, and (direct only) the
  document, which goes to the platform sink; the counters move; the job is
  freed. An error or budget outcome still keeps its document (the pages
  shown before the error are in it) and is logged with the error name and
  offending command. A finish that *failed* (the document could not be
  closed, the worker was lost) is not FINISHED: it raises
  `LASERWRITER_EVENT_FAILED`, so the job is not counted as printed.
- **abort** (`laserwriter_job_abort`) — a connection torn down mid-job
  issues ABANDON: the job is freed without finishing — its printer reverts
  it, keeping only what it had already made permanent — no document is
  produced, and any result still on its way for that job id is dropped.
  A connection closed cleanly *after* its EOF is not mid-job: the PAP
  layer keeps the job (`laserwriter_job_finishing()` says the FINISH is
  out) and lets it finish detached, dropping its output with
  `laserwriter_job_discard_output()` (see
  [`pap.md`](../../../reference/protocols/pap.md), Appendix A.3).

One request is outstanding at a time. The PAP layer asks
`laserwriter_job_ready()` before reading more data, and answers the
driver's read credits only with the job's output (see
[`pap.md`](../../../reference/protocols/pap.md), Appendix A.3, for the PAP rules
this gives).

### 3.2 The printer

Every job runs on the network's **printer**: an interpreter
(`platen_printer`) built once from the identity and prelude and kept
between jobs. Each job starts from the printer's state and is reverted at
its end, except what it made permanent with `exitserver` or `startjob`,
which every later job inherits — the way a LaserWriter keeps a downloaded
procset until it is switched off. The classic driver relies on it: it asks
whether PatchPrep is resident and uploads it with `exitserver` only when
not, so from the second print on the upload is skipped.

The LaserWriter is a node on the AppleTalk network, not part of the Mac
(`appletalk.h`, "Lifecycle"). It lives as long as the Mac it serves stays
on the cable; a change of machine restarts it, so no job runs on from one
machine into the next:

| Event | Printer |
|---|---|
| `machine.boot` (a new machine) | new |
| `machine.restart` (the same machine power-cycled; nothing torn down) | kept |
| `machine.reset` (warm reset) | kept |
| `checkpoint.load` that succeeds | new (the printer is never in a checkpoint) |
| `checkpoint.load` refused by its check (before anything changes) | kept: the running machine never left the cable |
| `checkpoint.load` that fails after the running machine was destroyed | gone with the machine; no machine is on the cable |
| `appletalk.printer.restart()` | new; the machine is untouched |
| an interpreter wedged by an earlier job | replaced, logged |

A new printer is what `appletalk.printer.restart()` makes
(`atalk_printer_link_unplug`, when the machine whose session last held the
printer leaves the cable): the PAP session goes, any job in flight is abandoned -- one finishing after its
connection closed included -- and what earlier jobs made permanent goes
with the interpreter. The printer's name, enabled state and capture setting
are the host's configuration and stay.

The bridge names printers with a process-unique id (`s_lw.printer_id`,
never reused; 0 until the first job) and passes it with every OPEN, so the
interpreter itself is created on the printer's first job and a printer
that never prints costs nothing. `laserwriter_printer_retire()` abandons
the job, sends PRINTER_FREE, and the next job gets a new id
(`laserwriter_job.h`, "The printer"); it runs at
`appletalk.printer.restart()` and whenever the machine on the cable
changes (`atalk_printer_link_unplug`, above).

The job runs on the clock of the connection whose session began it
(`laserwriter_job_begin(conn, job_id)`): the poll tick and the direct
transport's delivery event arm on that connection's timers
(`laserwriter_job_conn`), and `laserwriter_job_unplug` forgets the
connection when its machine leaves the cable.

A printer whose `platen_printer_job` fails is *wedged*: an earlier job
kept its interpreter (a document that could not be closed, a panic). The
bridge holds one job at a time, so this is never contention; the
transport replaces the printer once, as a device restart would, and says
so in OPENED (`printer_restarted`), which the bridge logs.

### 3.3 Status and observability

`laserwriter_job_status` composes the PAP status string from the job's
facts: `status: idle` with no job, `status: starting up` while the open is
unanswered (an OpenConn is acknowledged at once, before the interpreter
is), `status: busy …; job: <name>` once a job is running, and `status:
printing …; page: <n>` once the acknowledged page count advances. The PAP
layer answers SendStatus with this string; the workstation's reads (read
credits) are answered only with the program's output and EOF, never with
status text (above). A read past the flow quantum's credits is left
unanswered for its retry, and its ATP exactly-once entry is dropped
(`atp_xo_forget`), so the retry reaches the printer as a new read rather
than being swallowed as a duplicate until the entry's release timer. A disabled printer reads `status: offline`; it is
not advertised and leaves an OpenConn unanswered, so a workstation that
still has its address times out instead of retrying a `PrinterBusy`
forever.

### 3.4 The document sink

A finished document goes to `printer_sink_document` (`printer_sink.h`, the
ImageWriter's sink too) as printer `LaserWriter` with no file-name prefix,
and a capture (`appletalk.printer.capture`) to `printer_sink_capture` as
`<job>.ps`; both are weak symbols the platform overrides:

- **headless** (`headless_main.c`) writes `<print-dir>/<job>-<title>.pdf`
  (named by `printer_file_name`) under `--print-dir` / `$GS_PRINT_DIR` and
  logs pages and any error.
- **wasm**: `em_main.c` overrides the sink (the ImageWriter uses it), but
  the LaserWriter never reaches it with bytes: the ring result carries no
  PDF — the interpreter worker posts the PDF to the page, which offers it in
  the viewer dialog (a "Printed:" notice; "Printed only in part" or "Not
  printed", with the error, when one ended the job)
  ("The browser path" below). The document count still moves.
- the default (no platform override) logs and drops the document.

### 3.5 The spool-only printer (`PLATEN=0`)

Without the interpreter the printer is a spooler: it cannot run a job's
program, so it answers the driver's queries itself and keeps each job's
PostScript, which the PAP layer captures (the capture is on by default in
this build), as the job's only output. It implements the same
`laserwriter_job_*` entries with the same contract: begin, feed and finish
are answered by OPENED, FED and FINISHED 1 ms of guest time later, from the
poll tick (`laserwriter.transport_poll`), never from inside the call; an
answer is the job's output, read by the PAP layer at the FED of the feed
that completed the query; and FINISHED ends the job, so the PAP layer
answers its last read with EOF and a close straight after the last write
leaves the job to finish detached, exactly as with the interpreter.

It reads the job line by line and finds the queries by the comments DSC
frames them with (`%%?Begin…Query` … `%%?End…Query: <default>`). At the
`%%?End` line it answers:

| Query | Answer |
|---|---|
| font list (`%%?BeginFontListQuery`) | the 13 resident fonts, one per line, then `*` |
| fonts (`%%?BeginFontQuery: <names>`, `%%+` continuations) | `/<name>:Yes` or `:No` for each, then `*` |
| procset (`%%?BeginProcSetQuery: <procset>`) | `1` when a job on this printer installed it permanently, else `0` — the LaserWriter 7 driver's PatchPrep query for `(AppleDict md)` reads them as installed and absent |
| any other (`Query`, `FeatureQuery`, `ResourceQuery`, …) | its default, the value of its `%%?End` comment — what DSC asks of a spooler; LaserWriter 8 asks whether it talks to one (`ADOSpooler`) and is told `spooler` |

An exitserver section (`%%BeginExitServer` … `%%EndExitServer`) is
acknowledged as a LaserWriter acknowledges it (`%%[exitserver: permanent
state may be changed]%%`), and the procsets the job defines
(`%%BeginProcSet:`) stay installed until the printer is retired (a new
machine on the cable). A finished job is a *document* when its header
(`%!…`) does not name a `Query` or `ExitServer` file, or, without a header,
when it has program text outside any query; `documents`, `last_pages` (its
`%%Page:` comments) and `last_outcome` count it as they count the
interpreter's. `status` reads `status: print spooler processing job` while
a job is held. The interpreter's counters (`interpreter_jobs`,
`interpreter_permanent_jobs`) stay 0, and `restart()` is refused.

The `appletalk-print-spool`, `-spool-71` and `-spool-lw8` integration rows
print with the three drivers against a `PLATEN=0` binary and check the PAP
conversation from a pcapng capture
("The rows that print, and CI" above).

The emulated LaserWriter answers PatchPrep as a real one does: the upload runs on the machine's printer, `exitserver` makes it permanent, and the next print's query finds PatchPrep resident and skips the upload. The printer keeps PatchPrep across `machine.restart`, as a LaserWriter on a desk does when the Mac beside it is restarted. `appletalk.printer.restart()` (the printer's power switch), a change of machine (`machine.boot`, `checkpoint.load`) or a new emulator process (on the web, a page reload) starts a fresh printer, and the driver uploads again, as it would after a LaserWriter was switched off (`appletalk-print-persist`).

### 3.6 The platen bridge (`PLATEN=1`) and the build

The driver's side of a print is
[laserwriter-session.md](../../../reference/protocols/laserwriter-session.md).
What the emulated printer does with the PostScript it receives depends on the build:

* **Default (`PLATEN=0`).** The printer is a spooler: it captures each
  job's PostScript and hands it to the platform when the job ends (headless
  writes `<job>.ps` in `--print-dir`, the browser downloads it), and
  answers the driver's queries itself, from the DSC comments that frame
  them: the PatchPrep `0`/`1`, the resident fonts, and for any other query
  the default its `%%?End` comment names, as DSC asks of a spooler
  ([`laserwriter_job.md`](laserwriter_job.md), "The spool-only printer"). Its jobs, their
  output and their EOFs follow the same PAP path as the interpreter's. No
  PDF is produced. This keeps `main` builds free of any Rust toolchain.
* **`PLATEN=1`.** EfterScript's `platen` library — a per-job PostScript
  interpreter that produces a PDF — is linked in. Every PAP job becomes one
  interpreter job (`src/core/network/laserwriter_job.c`,
  [`laserwriter_job.md`](laserwriter_job.md)): the driver's bytes are fed
  in as they arrive, a query is answered by the program's own output, and
  the finished document goes to the platform (headless writes a `.pdf`,
  the browser downloads one — §5.5). The placeholder query answers are gone
  — a query is just a job whose program prints its answer.

`PLATEN` defaults to **1 for the browser build** (`Makefile`) and **0 for
headless** (`Makefile.headless`, until EfterScript publishes a host archive
for every host the tree is built on).

#### 3.6.1 The identity the printer reports

`statusdict`'s `product` is `EfterScript LaserWriter`, and it deliberately
does not *begin* with `LaserWriter`. Apple's drivers compute

```
LW = statusdict/product get (LaserWriter) anchorsearch …
```

and a non-zero `LW` makes them download 68000 code for the printer's own
processor (`eexec` + `cexec`) instead of plain PostScript — System 7.1's
LaserWriter 7.1.2 does this for its smoothing procedures. A software
interpreter has no such processor, so we answer `LW = 0` and get the
generic path. The AppleTalk entity type advertised over NBP is still
`LaserWriter`, so the Chooser lists the printer as before. `version` is
`47.0` and must stay a number a driver can `cvr`.

#### 3.6.2 Building with the interpreter

The library comes prebuilt from EfterScript's releases; no Rust toolchain is
needed. Every EfterScript tag `v<version>` attaches to its GitHub release a
host archive (`libplaten-<version>-<host triple>.a`), an Emscripten archive
named after the SDK it was built with
(`libplaten-<version>-wasm32-unknown-emscripten-<emsdk>.a`), the header
(`platen-<version>.h`) and `SHA256SUMS`. `src/core/network/laserwriter.mk`
pins the release in `PLATEN_VERSION` and, on the first `PLATEN=1` build,
`scripts/fetch-platen.sh` downloads what that build needs into
`local/platen/<version>/` and verifies it against the checksum file (a
present file is re-verified, never re-downloaded):

```sh
make -f Makefile.headless PLATEN=1     # fetches the host archive + header
make                                   # wasm (PLATEN=1 by default): the main module,
                                       #   then `platen-module` fetches the Emscripten
                                       #   archive and links build/platen-<version>.{js,wasm}
make PLATEN=0                          # wasm without the printer bridge or the module
make -f Makefile.headless PLATEN=1 PLATEN_VERSION=0.0.3   # another release
```

The two builds reach the library differently
([`laserwriter_job.md`](laserwriter_job.md)): headless links the host
archive into the emulator and calls it directly; the browser build is a
threaded module and the archive's Rust standard library is not, so there
the interpreter runs in its own Web Worker with its own module, and the
main module compiles only a shared-memory ring transport — the main link
names no archive. The Emscripten archive is what `make platen-module`
builds that worker module from (§5.5).

Two rules follow from how the archives are built. The Emscripten archive
links only with the SDK version in its name, so `PLATEN_EMSDK` follows
`EMSDK_REQUIRED_VERSION` and a newer EfterScript release that names a newer
SDK means bumping this tree's SDK in step. And Rust compiles that target
with WebAssembly exceptions on, so the wasm link passes `-fwasm-exceptions
-sWASM_LEGACY_EXCEPTIONS=1` (`PLATEN_WASM_LDFLAGS`); without it the
archive's exception tag is undefined at link time.

The host archive is published for `x86_64-unknown-linux-gnu`; a build on
another host (an arm64 devcontainer, macOS) needs either an EfterScript
release that adds that triple or a checkout: `PLATEN_DIR=/path/to/efterscript`
uses that checkout's `cargo build -p platen --release [--target
wasm32-unknown-emscripten]` outputs instead of the release.

The link adds the archive after the objects, followed (native only) by
exactly the system libraries a Rust staticlib reports needing on Linux
(`-lgcc_s -lutil -lrt -lpthread -lm -ldl -lc`). Toggling `PLATEN` rebuilds
the tree (a stamp prerequisite), so a switched value never mixes objects
compiled either way.

#### 3.6.3 Headless options

* `--print-dir=DIR` (or `$GS_PRINT_DIR`) — write each finished job as
  `DIR/<job>-<title>.pdf`. Without it a finished job is logged and dropped.
  A `PLATEN=0` binary warns that it has no interpreter.
* `appletalk.printer.capture = true` — also hand each job's raw PostScript to
  the platform: headless writes `DIR/<job>.ps` beside the PDF (the job number
  matches), the browser downloads it (off by default with the interpreter
  linked, on without it since the capture is then the only output). The core
  keeps it in memory, never in a file of its own; a job larger than 32 MB is
  aborted rather than captured in part.
* `appletalk.printer` observability: `interpreter`, `status`, `documents`,
  `last_pages`, `last_outcome`, and the machine's printer:
  `interpreter_jobs`, `interpreter_permanent_jobs` (jobs `exitserver` made
  permanent).
* `appletalk.printer.restart()` — power-cycle the printer: a job in progress
  is cut off, and what jobs downloaded permanently is lost. The machine and
  the printer's configuration are untouched.

#### 3.6.4 Identity and prelude

The interpreter is seeded with the product/version/revision identity and a
host prelude that makes `statusdict` look like a LaserWriter. It is the
machine's printer: built on the first job and kept for the machine's
lifetime (kept across `machine.restart`, new on `machine.boot` and on a
checkpoint load), so what a job makes permanent with `exitserver` — the
classic driver's PatchPrep — is there for every later job, as on a real
LaserWriter. The prelude
lives in the repository as `src/core/network/laserwriter_prelude.ps`,
embedded at build time; see [`laserwriter_job.md`](laserwriter_job.md).

#### 3.6.5 Acceptance and a known fidelity gap

`tests/integration/appletalk-print/` drives the Chooser + Finder "Print
Directory" flow and asserts `appletalk.printer.documents == 1`,
`last_pages == 1`, `last_outcome == "ok"`, and an idle status. It is gated
on `appletalk.printer.interpreter`, so it skips on the harness's default
`PLATEN=0` build; run it against a `PLATEN=1` binary to exercise the bridge.

The prelude registers the 13 resident faces in `FontDirectory`, so the driver's font-list query reports them and the driver substitutes the printer's outline faces instead of downloading bitmap fonts; text in the PDF is then the resident Type 1 faces. (The registration was left out at first because the shorter substitute-font job tripped a link-layer fault; that fault is fixed, see the bridge note.)

#### 3.6.6 The browser path: the module, the worker, the download

In the browser the interpreter runs in its own Web Worker, and the bridge
in the core reaches it through a shared-memory ring
(`src/core/network/laserwriter_ring_protocol.h`, mirrored in
`app/web2/src/printer/platenProtocol.ts`; the two carry
`LWRING_PROTOCOL_VERSION` and the worker refuses a control block of another
version). The pieces:

* **The module** — `make platen-module` (a prerequisite of `all` with
  `PLATEN=1`) links the released Emscripten archive into a standalone,
  non-threaded ES6 module, `build/platen-<version>.js` + `.wasm`, with
  every `platen_*` entry of `platen.h` exported and the link flags the
  embedding guide gives (`-fwasm-exceptions -sWASM_LEGACY_EXCEPTIONS=1`,
  memory growth). It is served beside `main.mjs`: the Vite dev middleware
  reads it from `build/`, `make ui2` copies it into `dist/`. The main module
  learns the version at compile time (`GS_PLATEN_VERSION`, from
  `PLATEN_VERSION` in `laserwriter.mk`) so the page fetches the matching
  file, cache-busted like `main.mjs`.
* **The attach** — on the first print job the bridge allocates the ring and
  `laserwriter_ring_attach_requested` (`src/platform/wasm/em_main.c`) fires
  `Module.onPrinterAttach(ctrl, version)` on the main thread.
  `app/web2/src/printer/platen.ts` starts the worker then — the module is
  fetched only now, and a first print waits for it like a printer warming
  up (the bridge's open timeout is 120 s of host time) — and posts the
  wasm memory and the control block's address. `platform_wake`
  wakes the worker with `emscripten_futex_wake` after every publish.
* **The worker** — `app/web2/src/printer/platen.worker.ts` loads the module
  (`platenLib.ts` wraps the C ABI: the `platen_config` is built in the
  module's own memory from the OPEN record, identity pairs included) and
  runs the loop in `platenRing.ts`: `Atomics.waitAsync` on `OUT_HEAD`,
  OPEN / FEED / FINISH / ABANDON / PRINTER_FREE consumed in order, OPENED / OPEN_FAILED /
  FED / FINISHED written back with the 8-byte record framing (a PAD before
  the ring's end, text fields cut at `LWRING_TEXT_MAX` with the truncation
  flag), the STAT words counting jobs and feeds. A failed module load, a
  version mismatch, a framing violation or a library exception sets the
  STATUS word to LOST, after which the core fails whatever it was waiting
  on and the session aborts with the reason in the status string. The page
  sets LOST itself for a worker that could not load, and shows the reason;
  the next job's open resets the rings and asks for a new worker.
* **The download** — the PDF never enters the core. At FINISH the worker
  posts `{jobId, title, name, pages, pdf}` to the page (the PDF
  transferred), and the page downloads it at once through a Blob and an
  anchor click, as `<job id, 5 digits>-<title>.pdf` — the title is the
  bridge's `%%Title:` name, carried in the FINISH record and made
  file-safe the way the headless print directory names its files
  (`00003-Macintosh_HD.pdf`); a query job that shows no page produces no
  download. A toast names each document. `em_main.c`'s document sink (the
  ImageWriter's) is not reached: the ring result carries no bytes.

The loop is testable without a browser: `app/web2/tests/unit/platenRing.test.ts`
loads the built module under Node, lays the rings out in a
`SharedArrayBuffer`, plays the core, and checks the answers' framing and
the posted PDF (it skips with a warning when `build/platen-*.js` is
absent, so `npm test` still runs in a checkout that has not built).

### 3.7 The prelude and identity

The interpreter is seeded from [`laserwriter_prelude.ps`](../../../../src/core/network/laserwriter_prelude.ps),
embedded at build time as a C array (`laserwriter.mk` → `bin2c.py` →
`build/laserwriter/laserwriter_prelude.h`), and three `statusdict` identity
entries derived from the same product/version/revision values, so
`statusdict` and `systemdict` agree. Both travel in every OPEN request
(the ring transport copies them into the record; the direct one into its
own buffers), so the browser's worker needs nothing baked in; they are
used when the OPEN creates the printer and ignored after, so the prelude
runs once per printer, not per job. The prelude
defines the `statusdict` timeouts, the Level 1 page-size procedures, and
the userdict page-type names a LaserWriter provides; it is written from the
published language reference, not from any driver.  It also makes
`languagelevel` 2: the interpreter says 3 but refuses `ImageType` 3 and 4
with a rangecheck, and LaserWriter 8.7 (Mac OS 9) sends its icons as masked
images to a Level 3 printer.  For the oldest drivers (LaserWriter 3.1, System 3.2) it
redefines two operators. `flush` leaves a mark in the output, at which the
PAP layer (`pap_try_deliver_pending_reply`) ends the message: such a driver
reads its font list one message per name, and a list sent in one piece left it
waiting for the rest. `file` answers `(%stdin)` with the job's own stream,
from which that driver's bitmaps are read. It originally lived in
gs-test-data; it now lives in the repository as the emulator's own asset.

## 4. Object-model / shell surface

`appletalk.printer` exposes `interpreter` (is the
interpreter linked), `status`, `capture` (also hand each job's PostScript
to the platform's capture sink, below), `documents`, `last_pages`, and `last_outcome` (`ok`, `error:
<name> in <command>`, `budget`, or `failed: <reason>`), and for the
printer: `interpreter_jobs` (jobs it has served since it was created) and
`interpreter_permanent_jobs` (of those, the jobs whose replies carried
`exitserver`'s acknowledgement, `%%[exitserver: permanent state may be
changed]%%`; `startjob` writes none and is not counted). `restart()` is
the printer's power switch: a PAP session in progress is closed and its
job abandoned (a job finishing detached goes too), the printer is retired,
and the counters start again. It leaves the name, the enabled state, the
capture setting and the advertisement alone, and refuses on a `PLATEN=0`
build.

## 5. Checkpointing

Nothing of the job is saved. The printer and its interpreter belong to the
network, which no machine checkpoints, and a restored connection has no
PAP sessions ([appletalk_server.md](appletalk_server.md) §5), so a job in
flight at a save does not go on after a load. The connection's block does
name the PAP connection that was open (`atalk_printer_link_connection`): at
the workstation's first Tickle or SendData on it after the load, the printer
sends it a CloseConn (`pap_close_stale`). Without that the driver, which
tickles a socket that is still there, would show its last status and wait
without end.

## 6. Testing

`tests/integration/appletalk-print` (System 6.0.8, a Plus, LaserWriter
7.0), `tests/integration/appletalk-print-71` (System 7.1, a IIcx,
LaserWriter 7.1.2) and `tests/integration/appletalk-print-lw8` (System
7.5, a IIci, LaserWriter 8.1.1) drive a real print from the Chooser to a
PDF. The LaserWriter 8 row also bounds how long the print takes and how
much the driver sends: that driver acts on its query's answers, and a
status line on the read channel once cost it a 330 KB detour (`pap.md`
Appendix A.3). `tests/integration/appletalk-print-persist` prints five times on
the first row's machine, across a `machine.restart`, an
`appletalk.printer.restart()` and a `machine.boot`, and checks the
PatchPrep upload happens exactly when the printer is new. All four are
gated on the interpreter: a `PLATEN=0` binary makes them log a skip
and pass, so CI runs the integration tiers with `PLATEN=1`: otherwise
they would be green without printing anything.

`tests/integration/appletalk-print-spool`, `-spool-71` and `-spool-lw8`
are their counterparts for the spooler: the same three driver flows
against a `PLATEN=0` binary (a `PLATEN=1` one makes them skip). Each takes
a pcapng capture of the network and checks that every job the driver
sends finishes and is captured, that each job it ends is answered with
EOF before the close, that the read channel carries no status line, and
that the last capture is the one document.

They exist separately because the driver versions differ in what they
send; see the bridge note for the defects only the 7.1.2 path reached.

## 7. Known debts

- The fidelity gap of §3.6.5.
- **CI runs only `PLATEN=1`**, so the spool-only rows
  (`appletalk-print-spool*`) skip there and run only on a `PLATEN=0`
  build. The browser always links the interpreter; headless is the only
  `PLATEN=0` build, and it is a test tool.

## 8. See also

- [laserwriter-session.md](../../../reference/protocols/laserwriter-session.md) (reference): what a workstation and a LaserWriter say to each other.
- [pap.md](../../../reference/protocols/pap.md) (reference): the Printer Access Protocol.
- [iw_printer.md](../printer/iw_printer.md): the network's ImageWriter.
