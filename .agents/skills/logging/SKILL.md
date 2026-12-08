---
name: logging
description: >
  Structured logging in the Granny Smith emulator, headless and in the web
  UI: what the emulator can record (SCSI, AppleTalk, CPU exceptions and
  interrupts, input, screen frames, logpoints on code and memory), how to
  record it to JSON-lines files from a headless script, and what the Logs
  panel can draw from it (Timeline, Sequence ladder, Pivot tables and
  charts, images, Perfetto traces). Points to docs/ for the exact steps.
triggers:
  - log.set
  - log.filter
  - log.events
  - logging
  - structured log
  - jsonl
  - trace a SCSI command
  - AppleTalk trace
  - time a guest call
  - logpoint
  - timeline
  - sequence diagram
  - pivot
  - perfetto
  - log profile
  - draw a graph of
  - Logs panel
---

# Logging and log visualisation

The emulator logs *records*: typed events with fields (a SCSI `cmd` with its
`op`, `lba` and `blocks`), stamped with guest time, the instruction count, the
PC and the object they are about. Many records are *spans*: a begin and an
end sharing an id, nested under a parent span. The same records reach a
headless script's files and the browser's Logs panel, so a question can be
answered with Python over a file, or drawn in the panel.

Where to read the details:

| What | Where |
|---|---|
| User guide: levels, the panel, its four views, profiles, logpoints, exports, troubleshooting | `docs/user/logs.md` |
| How-to procedures (SCSI, timing a call, AppleShare, saving, comparing runs, a value over time) | `docs/user/logs.md` §3 |
| Every event that exists, with its level | `docs/user/logs.md` §16, or `log.events` in the shell |
| Developer reference: declaring classes and events, sinks, the wire format, cost | `docs/internals/core/debug/log.md` |
| Headless shell, launching, other logpoint options | `.agents/skills/headless-debug/SKILL.md` |

**The model describes itself.** When this file and the emulator disagree,
trust `help log.set`, `log.events`, `log.classes`, `log.roles` and
`log.levels`.

## What can be recorded

- **SCSI**, on any model:
  - `scsi_bus` at 2 gives resets, at 3 selections and commands
    (`cmd` … `done` spans with op, LBA, blocks, status and sense), at 4 the
    bus phases and data transfers, at 5 the signals.
  - The controllers (53C96, MESH, 53C825) log their own operations, with the
    bus commands nested under them.
- **AppleTalk** (LocalTalk):
  - The `atalk_llap` frames carry their time on the wire.
  - The layers nest by span: AFP call ⊃ ASP command ⊃ ATP transaction ⊃
    DDP / frames. A transaction runs from its first frame on the wire to
    the end of its answer.
  - Also NBP, ADSP and printer jobs.
- **CPU**:
  - Every exception, named: A-traps by name, autovectors, `TRAP #n`. Bus
    and address errors are separate `fault` records.
  - The interrupt level, as a state (`irq`).
  - The 68K classes are `m68000` … `m68040`. The three PowerPC classes
    share one setting.
- **Input and video**: mouse buttons and moves, keys, screen frames.
  They put click and key markers and screen pictures in the Timeline.
- **Anything else, with a logpoint.**
  - A logpoint fires on a PC, or on a read or write of an address or range.
  - It makes a record with fields computed from templates
    (`fields={task="${gs.fourcc(value)}"}`).
  - `call=true` makes each call of a routine a span, so you get its
    duration.
  - `kind=state` makes a value a lane over time; `kind=counter` makes it a
    line.
  - `sample=n` keeps every n-th hit.
- **Older code** logs free text at the same levels. It shows as a message
  with no fields.

You choose *what* by class, by role (the job, the same on every model:
`scsi_controller`, `via`…) or by object path (`machine.scsi`,
`machine.scsi.bus.device[0]`). You choose *how much* by level: 0 errors,
1 warnings, 2 state changes, 3 one record per command or transaction, 4+
detail. `log.filter <path>` keeps only one object's records.

## Headless: record to a file, analyse with your own code

The usual loop:

1. Write a Lua script.
2. Set the levels with a JSON-lines sink and `stdout=false`.
3. Add any logpoints.
4. Run the machine for a budget of instructions.
5. `quit()`.
6. Analyse the file in Python.

`tests/integration/log-records/` is a complete example: `test.lua`,
`run.sh` and `check.py`.

```lua
log.set{class = "scsi_bus", level = 3, stdout = false,
        file = F"${vars.WORK_DIR}/scsi.jsonl", format = "jsonl"}
log.set{role = "scsi_controller", level = 3, stdout = false,
        file = F"${vars.WORK_DIR}/scsi.jsonl", format = "jsonl"}
machine.debug.logpoints.add{addr = 0x40a2c8, name = "my_call", call = true}
machine.scheduler.run(200000000)      -- instructions
log.set{class = "scsi_bus", file = "off"}
quit()
```

```bash
./build/headless/gs-headless rom=... hd=... script=run.lua \
    --var WORK_DIR=$PWD/tmp --speed=turbo > tmp/run.log 2>&1
```

What a JSON-lines record holds:

```json
{"t":20643940206.3,"i":16171637,"pc":"0x00417394","src":"machine.scsi.bus.device[3]","cls":"scsi_bus",
 "site":"core/peripherals/scsi_bus.c:137","ev":"done","lv":3,"span":1,"f":{"target":3,"status":"0x02"}}
```

| Key | Meaning |
|---|---|
| `t` | Guest time, in ns |
| `i` | The instruction count |
| `src` | The object path |
| `cls` | The class |
| `ev` | The event (`msg` for a free-text record) |
| `f` | The event's fields |
| `span` | The span the record begins, ends or belongs to |
| `parent` | Its parent span |

`{"epoch":n}` lines separate machines.

Analysis recipes:

- **Spans**: group the records by `span`. The begin is the event `log.events`
  gives as `begin`, the end the one it gives as `end` (`cmd`/`done`,
  `treq`/`tresp`, `trel` or `tclose`). Duration is end `t` − begin `t`.
- **Nesting**: follow `parent` upwards, for example to find the guest call
  that caused each bus command, or the AFP call each frame carried.
- **Rates and totals**: count by `ev`, `f.op` or `src` over time bins of `t`.
- **Comparing two runs**: match records by event and fields, not by time
  (logs.md §3.5).
- **Discovery**: `log.events` gives every event's class, level, kind, fields
  and template. Run it before writing analysis code, so you don't guess
  field names.

Pitfalls:

- **Levels cost time.** Level 4+ on busy parts (the CPU, memory) floods.
  Use `stdout=false` and a file, raise only what you need, and use
  `sample=` on hot logpoints.
- **Files are buffered.** They are written out every 500 ms and at
  `file=off`, a new epoch or exit. Close the file, or quit, before reading
  it.
- **A failed `log.set` changes nothing.** Read its returned summary line.
- **Settings outlive a machine.** They belong to the process: unchanged by
  `checkpoint.load` and a reboot (`log.reset()` clears them).
- **No hang watchdog headless.** The headless emulator does not print status
  lines or alerts on its own (logs.md §14–§15).
- **`host_ns` is host time.** Fields such as `host_ns` on SCSI `data` are
  host time. Every `t` and every duration is guest time.

## The web UI: what the Logs panel can show

The browser keeps every record in a store (256 MB by default; per-stream
"keep counts only"). The **Logs** tab shows the store in four views. One
scope control (Live and the last N seconds, Everything, or a held window)
and one filter row (class, source, event, level, text) apply to all four
views and to every export.

| View | What it shows | Good for |
|---|---|---|
| **Table** | Every record, newest last, with the chosen event's fields as columns | Reading exact values, following the newest records live |
| **Timeline** | Lanes per source and event, against guest time: span bars (`READ(10) 2869`), instants as ticks, states as runs of colour, counters as lines, density when zoomed out. Also click and key markers, a Screen lane with thumbnails, and a range measure (shift-drag) with counts, mean span and time per value | Seeing where time goes, overlaps, gaps, what the guest did on screen at that moment |
| **Sequence** | A ladder: one column per participant (an initiator and its targets, AppleTalk nodes), one arrow per message, nested by depth (AFP → ASP → ATP → frames). A profile's guest calls sit on a **Guest calls** column with the bus commands they caused nested under them | Protocol exchanges, who talks to whom, request and response pairs |
| **Pivot** | Counts, sums, averages, minimums and maximums by any fields, as a table or a chart. Time bins from 1 ms to 1 s; states joined to every record as "*field* (as of)" | Distributions: commands per op and target, blocks per 100 ms, records per running application |

**Profiles** turn the panel to one job with one click:

- **What one can hold:**
  - levels to set;
  - logpoints, including trap logpoints (`"addr": {"trap": "0xA815"}`) that
    find the handler and follow the OS's patches;
  - lane definitions: names, the field to colour by, span lanes;
  - markers, display names, and the Sequence's depth and time mode;
  - the Pivot's streams, as-of joins and starting layout.
- **Built-in:** `scsi-stack` and `appletalk-stack`
  (`app/web2/src/logstore/profiles/`).
- **Your own:** write a JSON profile (schema in logs.md §10.3) and load it
  with **Profile** → **Load from file…**. This is how to make the panel draw
  exactly the chart you want.

**Outputs**:

- **Images.** The Timeline and Sequence have **Image** (SVG or PNG), with
  **Dark**, **Transparent background** and **Title and legend** options.
  The Pivot saves its table as CSV and its chart as SVG or PNG.
- **Export** (the download icon) saves what the scope and filters select:
  - **CSV**, with field columns;
  - **JSON lines**, the same format as the file sink;
  - **Perfetto trace**, to open in <https://ui.perfetto.dev>: tracks per
    source, spans as slices, states and counters.

To have the panel draw something:

1. Choose the classes and levels, or a profile, before the activity happens.
   A new boot empties the store.
2. Make the guest do the thing.
3. Pick the scope: **Everything**, or zoom the Timeline to the stretch.
4. Pick the view and filter.
5. Save an image, or export.

Step-by-step versions are in logs.md §3. Lanes, markers, the Screen lane and
saving pictures are in §7, the Sequence in §8, the Pivot in §9, exports in
§13.

### Driving the panel from an agent (Playwright)

There is no headless renderer for these views: to get a picture, drive the
web UI. The pieces already exist in the e2e suite:

- **Build and serve:**

  ```bash
  make -j8 ui2
  python3 scripts/dev-server.py --root app/web2/dist --port <p>
  ```

  Chromium and Playwright are preinstalled.
- **Boot and set levels without typing:**
  - `tests/e2e/helpers/recorder.ts` `bootPlus(page, beforeRun)` stages a ROM
    and boots a Plus.
  - `tests/e2e/helpers/web2-eval.ts` `gsCallInPage(page, "log.set", {class:
    "scsi_bus", level: 3})` calls the object model through
    `window.__gsEvalForTests`. Any shell command works the same way,
    logpoints included.
- **Open the panel and pick a view:** click `button.ptab[data-tab="logs"]`,
  then the view by role and name (`Timeline`, `Sequence`, `Pivot`).
- **Save an image or export:** open the view's **Image** menu, or **Export**,
  and catch the download with `page.waitForEvent("download")`. See
  `tests/e2e/web2-specs/logs-panel.spec.ts`.
- **Screenshot the view:** use `deviceScaleFactor: 2` for a picture a person
  will see. Enlarge the panel first, because the default bottom panel is
  280px tall.
- **Load a profile:** **Profile** → a built-in one, or **Load from file…**
  with `setInputFiles` on its file input.

Pitfalls in the browser:

- **Shut down clears the levels.** Shutting the machine down resets the
  levels (`log.reset`) and unloads the profile. A new boot or
  `checkpoint.load` empties the store and clears the filters.
- **A view can be empty for a reason.** Usually the scope or a filter
  excludes everything, or the class was never raised. Each view's empty
  message offers **Clear filters** / **Back to live**.
- **Terminal printing is slow.** Turn it off for busy classes: the `>_`
  toggle in **Levels…**, or `stdout=false`. Profiles do this for you.
- **File sinks under `/opfs` work** (download them from the Filesystem
  panel), but exporting from the store is usually simpler.
- **The store has a budget.** Past it, records are dropped and the views
  say so; **⋯** → **Storage…** shows the budget and what was dropped.

## Adding logging to emulator code

Declare a class gate and typed events (`LOG_USE_CLASS`, `LOG_EVENT`,
`log_event`, `log_event_in`, `log_event_end`) as described in
`docs/internals/core/debug/log.md`. An event with `.from`/`.to` fields draws
as Sequence arrows. One with `.duration` (in guest ns) draws as a Timeline
bar. A `state` or `counter` needs `.value`. Add new events to the table in
logs.md §16.
