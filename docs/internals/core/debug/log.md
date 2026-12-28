# Logging

Granny Smith's log is a stream of **records**. Every record carries guest
time, the instruction count, the pc, its **class** (the class of its
site's gate, the one levels are set on), the path of the object it was
emitted on when the site names one, its **site**
and level, and either free text or the typed fields of a declared
**event**. The core only generates records; it formats text for the
console and files, writes JSON lines, and sends flat binary records to the
web UI, whose Logs panel keeps them in a store and draws the table, the
Timeline, the Sequence view and the Pivot.

Logging is set by **class** (the object model's class: `scsi_bus`,
`via6522`), by **role** (what a class is on any model: `scsi_controller`,
`via`) or by **path** (every class with an object under
`machine.scsi`). There are no separate log categories. The logger is
`src/core/debug/log.c` (`log.h`) and its siblings in `src/core/debug/`
(§2).

## 1. Responsibilities & design

The logger is a leaf: it knows nothing of machines or classes beyond the
gates the code declares beside them, and reaches the rest of the emulator
only through context hooks (instruction count, guest time, pc, source
paths). A site costs one load and one compare while its gate is below its
level (§3.7), so logging stays in the code. The core only produces
records; drawing them is the web UI's (§3.6).

### 1.1 Terms

| Term | Meaning |
|---|---|
| **gate** | a small struct beside the class it logs for: the level its sites compare against, and its sinks |
| **class** | the object-model class a gate logs for; one `log.set class=` takes |
| **role** | a tag on a gate naming what the class is on any machine (`scsi_controller`) |
| **site** | one `LOG(...)` call, or one declared event; numbered per epoch the first time it emits |
| **source** | the object a record was emitted on (`LOG_OBJ`, `log_event(..., obj, ...)`); numbered per epoch |
| **event** | a declared record type: a name, a kind, typed fields and a text template (`LOG_EVENT`) |
| **kind** | how a view draws an event: `instant`, `begin`/`end` (a span), `state`, `counter` |
| **span** | the id a `begin` takes and its `end` repeats; any record may name a **parent** span it runs inside |
| **epoch** | one machine's life, from start-up or a machine replacement to the next |

- **Shared gates.** Code serving several classes (the floppy controller for `iwm`, `swim`, `swim3` and
  `new_age`) has one *shared* gate carrying all their names.
- **A record's class** is a class of the gate it passed: its source's class when that is one of the
  gate's classes (a `ppc604` on the shared `ppc601`/`ppc604`/`ppc750` gate), else the gate's first. The
  source's own class never names a record: the bus logs `select`, `cmd` and `done` on the SCSI target's
  bay (class `scsi_device`), and the records are `scsi_bus`'s.
- **Roles.** `scsi_controller` is carried by the 53C96 (`ncr53c96`), the MESH (`mesh`) and the 53C825
  (`sym53c825`). The 5380 has no gate of its own: `scsi.c` logs as `scsi_bus` (`LOG_USE_CLASS(scsi_bus)`).
- **Epochs.** A new epoch starts at start-up and at each machine replacement (`system_replace_begin`):
  a boot, and a `checkpoint.load` too, which builds the saved machine in place of the running one. A
  restart is not a replacement. Site and source ids restart with each epoch, and the web UI clears its
  store.

## 2. Key types & files

- `src/core/debug/log.h` — gates, sites, events, records, settings, sinks.
- `src/core/debug/log.c` — the gate registry, settings resolution, epochs,
  span ids, rendering, the text and JSON-lines sinks, dispatch to the
  record sink, alerts.
- `src/core/debug/log_class.c` — the root `log` object (`log.set`,
  `log.filter`, `log.levels`, `log.events`, ...).
- `src/core/debug/log_context.c` — the context hooks (instruction count,
  guest time, pc, source paths and classes, the filter mark); the logger
  itself is a leaf.
- `src/core/debug/log_wire.c` — the binary encoder; `em_main.c` installs it
  on the event ring.
- `app/web2/src/logstore/` — the decoder, the store, its worker and the
  profiles; `app/draw/` and `app/pivot/` — the drawing surface and the
  pivot, standalone packages.

## 3. Behaviour

### 3.1 Declaring a class's gate

Each logging file names its gate once, near the top:

```c
LOG_CLASS(via6522, .role = "via");            // defines the gate; the file's default
LOG_USE_CLASS(scsi_bus);                      // logs as a class another file defines
LOG_SHARED(floppy, .role = "floppy_controller", .classes = {"iwm", "swim", "swim3", "new_age"});
LOG_GATE(host_mouse);                         // a further gate of this file
```

`LOG_CLASS` defines `log_gate_<id>` and registers it from a constructor,
so every gate is known before any machine exists and a setting made then
holds on the first boot. The identifier is the class name. A shared
gate's file uses `LOG_OBJ` at every site, so each record has one class --
except where no object exists yet (an allocation failure, a static
checkpoint check): such a site passes `NULL`, and its record is
attributed to the gate's first class.

The class-and-role test (`tests/integration/log-class-role`) boots every
model in the catalog, walks the object tree and fails when a gate names a
class that no machine has, or when a gate's role differs from its
classes'.

### 3.2 Sites

```c
LOG(2, "reset");                              // the file's gate, no instance
LOG_OBJ(via->object, 3, "IFR write %02x", v); // with the emitting instance
LOG_CLASS_OBJ(adb_transceiver, obj, 3, "..."); // another gate of the file
LOG_WITH(gate_ptr, 4, "...");                 // a gate passed in (a mechanism logging for its caller)
LOG_HEX(4, "frame", buf, len, 0);             // a hex dump, formatted only when enabled
if (LOG_ENABLED(4)) { /* expensive preparation */ }
```

A site expands to one load of the gate's level and one compare; when the
compare fails nothing else runs, no argument is evaluated. A multi-instance
device (two VIAs, two SCC channels, seven SCSI targets) logs with
`LOG_OBJ`, so records say which instance and `log.filter` can select one.

### 3.3 Declared events

Records worth drawing or counting are declared events. The declaration
gives the event's class, level, name, kind, text template and fields:

```c
LOG_EVENT_EX(scsi_ev_cmd, scsi_bus, 3, "cmd", LOG_BEGIN,
             (.from = "initiator", .to = "target", .doc = "A command block arrived; ends with done"),
             "{op} target={target} lun={lun} lba={lba} blocks={blocks}", F_U8(initiator), F_U8(target), F_U8(lun),
             F_ENUM(op, s_op_names), F_U32(lba), F_U32(blocks), F_BYTES(cdb))
LOG_EVENT_EX(scsi_ev_done, scsi_bus, 3, "done", LOG_END,
             (.from = "target", .to = "initiator", .doc = "The command ended with its status"),
             "status={status} sense={sense_key}/{asc} in={bytes_in} out={bytes_out}", F_U8(target), F_U8(initiator),
             F_X8(status), F_X8(sense_key), F_X8(asc), F_U32(bytes_in), F_U32(bytes_out))

uint32_t span = log_event_in(&scsi_ev_cmd, bus_obj, op_span, initiator, target, lun, op, lba, blocks, cdb, cdb_len);
...
log_event_end(&scsi_ev_done, bus_obj, span, target, initiator, status, key, asc, in, out);
```

- **Fields:** `F_U8/U16/U32`, `F_X8/X16/X32` (rendered hex), `F_I32`,
  `F_U64`, `F_I64`, `F_F64`, `F_BOOL`, `F_ENUM(name, table)` (an index into
  a NULL-terminated name table), `F_STR`, `F_BYTES` (a pointer then a
  `size_t` length). Values follow in declaration order.
- **Options** (`LOG_EVENT_EX`): `.value` — the field a `state` or
  `counter` holds; `.duration` — a field holding a duration in ns, which
  the Timeline draws as a bar from the record's time; `.from`/`.to` — the
  fields naming the sender and receiver of a message, which the Sequence
  view draws as an arrow; `.doc`. A `.duration` must be guest time:
  `atalk_llap frame`'s `wire_ns` (the frame's time on the wire) is one.
  `scsi_bus data`'s `host_ns` is *host* time spent in storage, so it is a
  plain field, not the event's duration.
- **Emitting:** `log_event(ev, src, ...)` (a `begin` returns its new span
  id); `log_event_in(ev, src, parent, ...)` inside a parent span;
  `log_event_end(ev, src, span, ...)`; `log_event_span(ev, src, span,
  parent, ...)` for a `begin` that repeats a span (a retransmission keeps
  its id) or an `instant` inside one. Each gates first: a disabled event
  costs three loads (its level, its gate pointer, the gate's level) and
  one compare, and returns 0 (`log_event_span` returns
  `span`). `log_span_new()` gives a span id to code that opens a span
  itself.
- **Text** is the template filled in (`{name}` is a field), rendered only
  when a text sink wants it.

`log.events` lists every declared event with its class, level, kind,
template and fields; a shared gate's events are listed under each of its
classes, with `gate` and `shared` set. Events exist today for CPU exceptions and interrupt
levels, host input (`host_keyboard`, `host_mouse`), screen frames, SCSI
(bus selections, commands, phases, data, status, signals, and each
controller's operations, with commands nested under the operation that
started them) and AppleTalk (LLAP frames with their wire time, DDP, ATP
transactions, ASP sessions, AFP calls, printer jobs, nested by parent
span from the call down to the frames). Prose sites elsewhere stay free
text.

- SCSI: every selection attempt is one `select` (`ok` or `timeout`) on
  either path, a 5380's or a controller's that selects through
  `scsi_external_select` (53C96, MESH, the 53C8xx); `done`'s `bytes_in`
  and `bytes_out` are what the data phase actually moved on the bus (a
  READ that fails in storage reports 0; an initiator that stops early, as
  the Plus ROM does after 256 bytes of block 0, fewer), while a `data`
  record is what the target staged from or to storage.
- AppleTalk, the fields: AFP `call` and `done` carry `src`/`dst` (the
  workstation's node and the server's, as ASP's do).
- AppleTalk, the nesting. Spans nest from the top: an AFP `call` is the
  outermost; the ASP `cmd` carrying it names it as parent; the ATP
  transactions carrying the command (its request's `treq`, a write's
  WriteContinue) name the `cmd`; the frames and datagrams of a
  transaction, both ways, name the `treq`.
- AppleTalk, the durations. A transaction runs on the wire's time: its
  `treq` opens the span with the first frame of its dialog (its lapRTS, or
  the datagram itself), and a `tresp`, a `trel` (an END record) or a
  `tclose` ends it once the frame carrying it has finished on the wire
  (the `atp.log_end` timer, a microsecond after the frame). The server
  answers in the instant a request arrives, so the end records of the
  layers above (an ASP reply, an AFP `done`) are held
  (`atalk_log_answering`, `atalk_log_answered`, `atalk_log_end`) until the
  response carrying their answer is through. Every span thus has its real
  length and its frames fall inside it in time.
- AppleTalk, `tclose`. A transaction that gets no response ends with a
  `tclose` whose `reason` is `one_way` (a request none answers, such as an
  ASP tickle, once its frame is through), `timeout` or `aborted`.
- AppleTalk, the ids. A lower layer's record comes first on the wire, so
  its parent's id is taken before the upper span opens:
  - an inbound frame takes its new request's span when the frame is
    logged;
  - before the `treq` is written, ATP asks the socket's handler
    (`atp_socket_handler_t.log_parent`), and ASP takes the `cmd`'s id for
    a Command or Write;
  - when ASP opens the `cmd`, its client (AFP) gives the `call`'s id
    (`asp_client_t.call_span`), and AFP opens its call with it
    (`asp_call_t.call_span`, handed to the command), a refused one
    included.

  A child can thus precede its parent in the stream; consumers match by
  id. A deferred command's replays repeat its call's id.
- AppleTalk, RTS and CTS. A lapRTS and its lapCTS name the transaction of
  the frame they clear when that transaction is already open: ours, or a
  node's frame answering a request of ours or releasing a response. A
  node's RTS before a new request has no parent: the request does not
  exist yet.
- `host_mouse`: `mouse` is a button (`down`/`up`, level 2) at the
  pointer's position: the guest's cursor (`MTemp`) while Mac OS runs,
  else where the host's moves put it; `known` is false (x, y 0) when
  neither is had. `move` (level 3) is a move: `x`,`y` where it takes the
  pointer (an absolute move's target, a relative one's start plus its
  delta, before the guest's acceleration) and `dx`,`dy` by how much.
  A move is relative in the `relative`/`hw` modes, and on a machine with
  an input controller (the Lisa's COPS) in every mode but `global`.
- `host_keyboard`: `key` names the key (`host_keymap_adb_to_name`:
  `return`, `a`, `F8`), with its ADB `code` and `action` `down` or `up`.

### 3.4 Levels

A site emits when its level is at or below its gate's. Every site follows
one scale:

| level | meaning |
|---|---|
| 0 | an error: an unrecoverable or degraded condition |
| 1 | a warning, or a request the model refuses |
| 2 | a state change: mode set, device attached, reset |
| 3 | one record per transaction, command or host event |
| 4 and up | detail: per byte, per register access, per sample |

A gate's level starts at 0, so level-0 sites always emit; that is
deliberate (out of memory while building a machine, a table overflowing).
A message that should be suppressible is level 1. The one exception is
the `logpoint` gate, whose default is `LOG_LEVEL_ALL` (99): see Logpoints.

For a controller (the `scsi_controller` role) level 3 is one record per
operation (the `op`/`op_end` and `run`/`halt` events) and the bus's
`select`/`cmd`/`done`; the chip's register-level and per-step free text
(commands written, interrupts posted, pseudo-DMA counts, SCRIPTS moves) is
level 4, register accesses 5.

#### 3.4.1 Alerts and the status line

Some conditions are the reason a machine gets stuck, and the person staring
at a black screen needs to see them without knowing which class to turn
up. Those sites use `LOG_ALERT(fmt, ...)`:

- an image or delta read that fails (`source.c` host reads, `storage.c`
  block reads, a compressed chunk that cannot be read or decoded by the
  chunk-map engine, `image_chunkmap.c`), a delta or journal write that fails or is refused;
- a MEDIUM ERROR returned to the guest by the SCSI layer;
- a background checkpoint that fails to serialise or to be written;
- the renderer or the Rage 128's WebGPU path failing (the black-screen causes).

An alert is not gated and cannot be turned off. `log_alert` prints a
banner on the console (the browser's Terminal through the stdout sink;
stderr natively, and from a thread other than the emulator's) and one
level-0 record of class `log`, with the site's file:line, the pc and the
instruction count. `LOG_ALERT` keeps a per-site count and emits only the
first `LOG_ALERT_BURST` and then every `LOG_ALERT_EVERY`-th, so a failing
disk in a retry loop cannot flood the console. `log.alerts` counts them.

The machine watch (`watch.c`, polled from the browser's main loop) adds
`log_status` lines: once every `log.status_every` seconds (0 by default,
which is off; it is opt-in, like `log.perf_every`) it prints run state,
PC, MIPS and the JIT's share, disk reads/writes per drive kind, the Mac OS
`Ticks`, `CurApName` and `DSErrCode` (or "not Mac OS"), the screen's
geometry and whether it is one flat colour, `checkpoint.auto` and the
alert count. `log.status()` prints the line now. The line's Mac OS part
applies only while the guest runs Mac OS (`debug_mac_os_running`,
`machine.debug.mac.os`: ROMBase points at the machine's ROM, whose first
longword is its checksum, and on a 68K the line-A vector leads to Mac OS's
trap dispatcher, in the ROM or the system heap; on a Lisa, MacWorks). A/UX
keeps the boot's page 0, ROMBase included, but not the vector. A Macintosh
model is not enough: the ROM's tests, A/UX, and the Lisa's own systems
leave those globals as arbitrary memory. A poll more than 3 s late
says the emulator thread was blocked that long. The headless build does
not poll the watch, so script output is unchanged there.

The watch raises no alerts of its own. Until 2026-12 it had three
detectors (a Mac OS system error, `Ticks` frozen for 15 s while the CPU
runs, a CPU that retires nothing for 15 s); in the browser they only
repeated what the screen already shows, as a banner in the Terminal. A
script that needs to know checks for itself: the integration tests'
`mac.no_system_error` (`tests/integration/lib/mac.lua`) reads `DSErrCode`,
and a ceiling on every wait catches a hang.

### 3.5 Sinks

A record that passes its gate goes to:

1. **The console** (when `stdout`): a text line
   `[class path] level [@instr] [PC=...] text`, e.g.
   `[scsi_bus machine.scsi.bus.device[0]] 3 READ(10) target=0 lun=0 lba=1372 blocks=62`.
   In the browser the line travels on the event ring (`log:print`) to the
   Terminal.
2. **A file** (`file=`): the same text line, or one JSON object per
   record with `format=jsonl`. A `cmd` is logged on the target's bay, so
   its `src` is `device[n]`:

   ```json
   {"t":44672658803.1,"i":34750649,"pc":"0x00417394","src":"machine.scsi.bus.device[0]","cls":"scsi_bus",
    "site":"core/peripherals/scsi_bus.c:127","ev":"cmd","lv":3,"span":788,
    "f":{"initiator":7,"target":0,"lun":0,"op":"READ(10)","lba":271,"blocks":1,"cdb":"28000000010f00000100"}}
   ```

   (one line in the file). A free-text record has `"msg"` in place of
   `"ev"` and `"f"`. Strings, integers, hex fields and non-finite floats
   follow the core's one JSON wire form
   ([object-model.md](../object/object-model.md), "The JSON wire form"):
   bytes that are not UTF-8 as `\u00XX`, integers as bare numbers, a hex
   field as a `"0x…"` string, NaN and infinity as `null`. Each new epoch writes `{"epoch":n}` to every
   JSON-lines file. Each file writes through its own 1 MiB buffer, written
   out when it fills, every 500 ms (`log_files_poll`, from the watch poll in
   the browser and the pump in headless), at every `log.set`, at a new
   epoch, when the file closes and at exit.
3. **The record sink** (`log_set_record_sink`): in the browser,
   `log_wire.c` encodes each record as flat binary messages on the mailbox's
   event ring, defining each site and source once per epoch before their
   first record. When the ring is full the emulator waits for the page to
   drain it rather than drop records.

#### 3.5.1 The binary messages

Little-endian, each a multiple of 4 bytes; a string is `{u32 len}` plus
its bytes padded to 4 (`log_wire.h`):

| Message | Layout |
|---|---|
| EPOCH | `{type=1, epoch}` |
| SITE | `{type=2, id, level, kind, nfields, line}` + strings, fields and classes (below) |
| SOURCE | `{type=3, id}` + path, class |
| RECORD | `{type=4, site, source, span, parent, level, pc, instr lo, instr hi, time_ns (f64)}` + values |

- **SITE** strings: file, class, event, template, value, duration, from, to. Then per field
  `{type, flags | width << 8, nnames}` + name + the enum names; then `{nclasses}` + the gate's class
  names. A free-text site has kind 255 and no fields. Its class is the gate's first class.
- **SOURCE**: its class is the source object's own (`scsi_device` for a target's bay), which may differ
  from the class of the records emitted on it; it describes the object, not the records.
- **RECORD** values: a free-text record's text, or one value per field: numbers 8 bytes, STR and BYTES as
  strings.

A record's class, as the text and JSON-lines sinks give it and as the
page computes it: the SOURCE's class when it is one of the SITE's
classes, else the SITE's class (also with no source). So a 604's
exceptions are `ppc604`'s and the bus's records on a target's bay are
`scsi_bus`'s.

### 3.6 The web UI

The page batches the binary messages and transfers them to a worker
(`app/web2/src/logstore/`), which acknowledges each batch once stored.
With more than about 4 MB unacknowledged the page stops reading log
records from the ring (`Mailbox.onRecord`'s hold) until the worker is back
under 2 MB, so the core waits on a full ring instead of the page's memory
growing; events after a held record wait with it.  The worker keeps:

- **streams**, one per (source, site), each in column chunks sealed and
  compressed when full, strings dictionary-coded;
- **rollups** at 1 ms, 100 ms and 10 s: counts per category value, numeric
  sums and time held per state, so the whole run stays drawable after raw
  records are evicted;
- a **span table** from begin/end pairs, state runs and parents;
- budgets for raw records and rollups (256 MB and 32 MB by default),
  evicting fairly across streams and keeping the newest or the oldest;
  count-only streams keep only rollups. The store is cleared on each epoch.

The Logs panel shows it as a **table** (fields as columns, filters by
class, source, event, level and text), a **Timeline** (lanes per source,
drawn by kind; density from rollups when zoomed out; markers; a frame
lane), a **Sequence** view (participants from `from`/`to`, nesting by
parent span) and a **Pivot**. **Profiles** (JSON, in
`app/web2/src/logstore/profiles/`) carry the levels, logpoints, display
names and view rules a question needs (`profile.ts`,
`state/logProfiles.svelte.ts`):

- Loading sets the levels at once with `stdout=false` (and the `logpoint`
  class's too when the profile has logpoints), and installs the logpoints
  for the running model; on each new epoch they are installed again.
- A `{trap}` logpoint waits until `machine.debug.mac.os` is true and the
  trap has a handler, then goes on the handler; a later patch of the trap
  moves it. A sync every 2 s catches both.
- Unloading removes the logpoints it installed (on the epoch it installed
  them on) and gives each level setting back its earlier own level (or
  `inherit`) and its earlier `stdout`.
- Loads, waits and failures are reported as toasts.

Exports: CSV, JSON lines, Perfetto trace JSON, and SVG/PNG of any chart.
The panel's own filters are cleared at each new epoch.

### 3.7 Cost

- Disabled: one load and one compare for a `LOG` site (three loads for an
  event: its level, its gate pointer, the gate's level), no call, no
  argument evaluated.
- Filtered out (`log.filter`): the gate's level passes, so the site still
  makes the call and starts its argument list; the filter is tested
  inside the call, before anything is rendered.
- Enabled: the record is stamped (time, instruction count, pc), its text
  rendered only when a text sink wants it, and each sink called
  synchronously on the emulator thread. A line renders into a 768-byte
  stack buffer and moves to the heap when longer; it is never clipped
  unless that allocation fails.
- Thread safety: records come from the emulator thread; settings are
  written at quiet points (`log.set` runs there too).

## 4. Object-model / shell surface

### 4.1 Settings: `log.set`, `log.filter`, `log.levels`, `log.reset`

```
log.set class=scsi_bus level=3
log.set role=scsi_controller level=4 stdout=false
log.set path=machine.scsi level=3
log.set class=via6522 file=tmp/via.jsonl format=jsonl
log.set class=scsi_bus level=inherit
log.filter machine.via1
log.levels
log.levels all=true
```

From Lua: `log.set{class = "scsi_bus", level = 3}`.

`log.set` returns its summary, a line per gate it changed
(`ncr53c96 role=scsi_controller level=3 (role) stdout=on ...`), as a
string: the terminal shows it as a command's result, and a caller through
`gsEval` (the web UI) gets it without anything printed to the Terminal.

- **One of `class=`, `role=` or `path=`.** A class setting overrides its
  role's. A path is expanded when set into class settings for every class
  with a gate under it; it may index a collection
  (`machine.scsi.bus.device[0]`). An object whose class has no gate (a
  SCSI bay) brings in the class that logs for it from above (the bus's
  `scsi_bus`), and `log.filter` then keeps only that object's records.
  An unknown class or role is an error.
- **All or nothing.** A `log.set` that fails (a bad argument, a file that
  cannot be opened) changes nothing.
- **Options:** `level=` (a non-negative integer, or `inherit` to remove
  the setting's level), `stdout=` (print to the console; on by default),
  `file=` (append to a path; `off` closes it; `truncate=true` empties it
  first), `format=text|jsonl` (the
  file's format), `ts=` (stamp text lines with the instruction count),
  `pc=` (stamp them with the pc).
- Settings belong to the process, not to a machine: made before any
  machine exists they take effect on the first boot, and they are
  unchanged by `checkpoint.load`, `machine.boot` and `machine.shutdown`.
  **`log.reset()`** returns every class and role to its default and clears
  the filters; the web UI calls it when the user shuts the machine down
  (`bus/boot.ts`), so the next machine starts quiet.
- **`log.filter(path)`** limits every class with an object under the path
  to records whose source is under it (repeatable); the path may index a
  collection (`machine.scsi.bus.device[0]`). With no path it clears every
  filter. Each machine replacement clears it.
- **`log.levels([all])`** returns `{gates, roles, filters}`. Each gate has
  `gate` (its name), `classes`, `role`, `level`, `from` (where the level
  came from: `default`, `role` or `class`), its sinks (`stdout`, `file`,
  `format`, `ts`, `pc`), `filtered` (whether a filter applies) and
  `present` (whether the running machine has an object of its classes).
  `roles` lists the role settings, `filters` the `log.filter` paths.
  Without `all`, only the gates with a setting or a level above 0.
- `log.classes`, `log.roles` and `log.epoch` list the classes with a gate,
  the roles, and the current epoch: 1 before the first machine, one more
  at each machine replacement (a boot, a `checkpoint.load`), unchanged by
  a restart.

### 4.2 Logpoints

A logpoint is an object of class `logpoint`, addressed as
`machine.debug.logpoints.entries[id]`, and each one is its own source; as a
source its path is `machine.debug.logpoints[id]` (the same id), which is
what records, the panel's Sources filter and exports show. Its records are
events whose name is the logpoint's `name` (default `logpoint`):

```
machine.debug.logpoints.add 0x40a2c8 name=scsi_call call=true fields={selector="${gs.mem(machine.cpu.a7 + 4, 2)}"}
machine.debug.logpoints.add 0x910 mode=write width=l name=task kind=state field=task fields={task="${gs.fourcc(value)}"}
```

- Fields: `access`, `addr`, `value`, `size`, `pc`, `message`, then the
  user's `fields=` (each a template, evaluated at the hit). The `gs.mem`,
  `gs.pstr`, `gs.cstr` helpers read logical addresses, through the CPU's
  translation, on PowerPC as on 68K.
- `kind=instant|state|counter`, with `field=` naming the field that holds
  the value: one of the `fields=` names, or an intrinsic one (`value`,
  `addr`, `size`, `pc`); anything else is refused with `field='x' is not
  one of the logpoint's fields`. `level=` (0..99, recorded on each
  record); `sample=n` emits every n-th hit; `call=true` makes a pc
  logpoint a `begin` and adds an `end` ("return {addr}") at the return
  address, so a guest call becomes a span. The watch options are
  `mode=pc|read|write|rw`, `width=b|w|l`, `end=` (an inclusive range),
  `value=` (memory modes: only that value) and `space=logical|physical`.
- Entries are listed by `machine.debug.logpoints.entries`, removed by
  `entries[id].remove` or `machine.debug.logpoints.clear`. They belong to
  the machine: a new epoch starts with none.
- **Logpoints record by default.** Adding one is itself the request to
  record, so the `logpoint` gate's default level is `LOG_LEVEL_ALL` (99),
  above every logpoint's own `level=`: no `log.set` is needed.
  `log.set class=logpoint level=N` still lowers it (only logpoints with
  `level=` at or below N record; `level=0` keeps level-0 ones), and
  `level=inherit` or `log.reset()` returns it to 99. Their records print
  to the console like any class's (`stdout=false` stops that).
- `fields=` is a map of templates. From the terminal it is a
  `{name="template", ...}` map literal (`fields={a="${...}", b=$d0}`;
  values are read as any argument is, a bare word ending at `,`); through
  `gsEval` a named argument may be a JSON object of primitives.
- Templates splice Lua: `${expr}`; `$value`, `$addr` and `$size` are the
  hit's own. `add` compiles each template (`gs_lua_template_check`) and
  refuses one that does not compile (`logpoints.add: field 'a' does not
  compile: ...`); what fails only when it runs (a nil index) reads as
  `error: <why>` in that field of the record. `${value:08x}` formats
  (`${$value:08x}` reads the same). `gs.fourcc`, `gs.pstr`, `gs.cstr` and
  `gs.mem` read guest structures (`docs/internals/core/lua/lua.md`).
- `machine.debug.exceptions` keeps the CPU's exception ring; with
  the CPU's class at level 3 (`log.set class=m68030 level=3`; the classes
  are `m68000` ... `m68040`, and `ppc601`, `ppc604` and `ppc750`, which
  share the `ppc_cpu` gate: setting any of them sets all three) every
  exception is also an `exception` event, and every change of the
  interrupt level an `irq` state. A 68K `exception` names its vector (an
  A-trap's name, `Level 1 autovector`, `TRAP #n`); a bus or address error
  is a `fault` record instead, which adds the frame format, the access and
  the fault address.

## 5. Checkpointing

Nothing. Settings, sinks and logpoints are host state, not machine state.
A checkpoint load replaces the machine, which starts a new epoch (§1.1),
and the debug object is rebuilt with the machine, so the previous
machine's logpoints do not survive the load.

## 6. Testing

- `log-records`, `log-class-role`, `log-appletalk-events` and
  `log-scsi-quadra` check records, class and role settings and declared
  events; `object-logpoint`, `logpoints-remap`, `checkpoint-logpoints` and
  `iicx-824gc-logpoint` check logpoints.

## 7. Known debts

None recorded.

## 8. See also

- [object-model.md](../object/object-model.md): classes and roles, which the gates are named for.
- [lua.md](../lua/lua.md): logpoint conditions and templates.
- [debug_mmu.md](debug_mmu.md): the debugger's MMU inspection.
