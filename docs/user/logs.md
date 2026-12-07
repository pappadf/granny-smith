# Logs

The emulator can tell you, record by record, what each part of the
emulated machine is doing: every SCSI command and its phases, every
LocalTalk frame and AppleTalk transaction, every processor exception and
interrupt, your own clicks and key presses, and any guest address you ask
about. The records are kept in the page and shown in the **Logs** panel as
a table, a timeline, a sequence ladder and a pivot table, and can be saved
for other tools.

This page is how to *use* logging. How it is built is in the developer
documentation (`docs/internals/core/debug/log.md`).

## 1. How logging works

**Classes.** Every kind of emulated part that can log is a *class*: one
for the SCSI bus (`scsi_bus`), one for each SCSI controller chip
(`ncr53c96`, `mesh`, `sym53c825`), one for the 6522 VIA (`via6522`), and
so on. Each class is quiet until you raise its *level*. The level applies
to every part of that class in the machine: setting `via6522` turns on
both VIAs of a Macintosh II.

**Roles.** Many classes do the same job on different models. A *role*
names the job, so one setting works on any machine: `scsi_controller` is
the 53C96 on a Quadra, the MESH on a Power Mac 7500 and the 53C825 on a
Power Mac 9600; `floppy_controller`, `ethernet`, `serial`, `via` and `rtc`
work the same way. A class's own setting wins over its role's. Not every
machine has a class for every role: the 5380 of a Plus or an SE/30 is part
of `scsi_bus`, so on those machines raise `scsi_bus` instead.

**Paths.** Everything in the machine has a place in its object tree
(`machine.scsi.bus`, `machine.via1`, `appletalk.atp`). Setting a level by
path sets it on every class that has an object under that place.

**Levels.** The same scale in every class:

| Level | What you get |
|---|---|
| 0 | Errors only (the default) |
| 1 | Warnings too |
| 2 | State changes: a reset, a mode switch, a key or mouse button |
| 3 | One record per command or transaction: a SCSI command, a LocalTalk frame, an exception (a SCSI controller chip: one per chip operation, several per SCSI command) |
| 4 and up | Detail: bus phases, every byte transferred, register accesses |

Higher levels on busy parts (the processor, memory) produce a great deal
of output and slow the machine down. Set them back to 0 when you are done.

**Events.** Most records are *events* with named, typed fields (a SCSI
`cmd` has `op`, `target`, `lun`, `lba`, `blocks`). Some events begin a
span that a later event ends (a SCSI `cmd` ... `done`); some are states
that hold until the next (the bus `phase`); some are counters. Older
parts of the emulator log free text instead; their records show as a
message with no fields. `log.events` in the Terminal lists every event,
its class, level, kind and fields.

**Sources.** Each record carries its *source*: the object it is about
(`machine.via2`; for a SCSI command, the bay of its target,
`machine.scsi.bus.device[0]`). Two parts of the same class are told apart
by their source.

**Settings and machines.** Levels belong to the emulator, not to a
machine. You can set them before booting, and they hold on the machine
you boot. Shutting the machine down (**Shut down** in the toolbar, or
`machine.shutdown` in the Terminal) puts them all back to their defaults
(the **Print in the Terminal** choices included) and unloads the profile,
so the next machine starts quiet. Restarting the machine and loading a
checkpoint keep them, and a restart keeps the records collected so far.

## 2. The Logs panel at a glance

Open the **Logs** tab in the bottom panel. The bar along its top holds:

| Control | What it does |
|---|---|
| **Table**, **Timeline**, **Sequence**, **Pivot** | The four views of the same records |
| **Profile:** *name* ▾ | Loads a ready-made set of levels, logpoints and view rules for one question; shows the loaded profile, or *none* |
| **Levels…** | Opens the levels, under the button, while the records stay in view; the number beside it counts the classes of this machine set above 0 |
| **● Live**, or a time range | Which stretch of guest time every view shows: **● Live** while they follow the newest records, or the Timeline's window (`31.51–32.85 s`) once you zoom or pan; its **✕** goes back to Live |
| **Exports & Pivot: …** | Shown outside the Table when its filters are set, naming them: the exports and the Pivot follow them (with a profile loaded, only the exports: **Exports: …**). The Timeline and the Sequence view show every record. **✕** clears them |
| **Export** ▾ | Saves the records as CSV, JSON lines or a Perfetto trace |
| **⋯** | **Storage…** (how much is kept, section 9) and **Clear records…** |

The fastest way to see something:

1. Boot a machine.
2. Click **Levels…**, find **scsi_controller** or **scsi_bus** under
   **Parts**, and choose **3 · Commands**. (Or type
   `log.set class=scsi_bus level=3` in the Terminal.)
3. Watch the **Table**: every selection and every SCSI command the Mac
   issues appears as it happens.

## 3. Setting levels

### 3.1 The Levels popover

**Levels…** opens the levels just under the button (or above it, when
there is more room there), with the search field ready for typing. The
panel stays usable while it is open, so you can watch records arrive as
you change a level. **Tab** moves around inside it; click outside it or
press **Esc** to close it (in a row's **⋯** menu, **Esc** closes only the
menu). Each level is chosen by name: **0 · Errors only**, **1 ·
Warnings**, **2 · State changes**, **3 · Commands**, **4 · Detail**, **5 ·
Full detail**, and above that **6 · Full detail+** and so on, each with
yet more.

It has three tabs. **Parts** and **Classes** list what the running machine
has (before a machine is booted they are empty); tick **All models** to
list every class the emulator knows. Rows with a level above 0 come
first, and the search field narrows the list.

- **Parts** lists the roles (section 1). A part's level, shown in its
  row, holds for each of its classes that has no level of its own
  (**Default (0)** when the part has none); under its name the row says
  how many classes the part has and how many of them have their own
  level. **Default (0)** removes the part's setting.
- **Classes** lists every class, one row each (classes that share one
  setting share a row), with the part it belongs to when that is named
  differently. A level set on the class is marked *own level*; one that
  comes from its part, *level from its part*.
  The row's **⋯** menu holds **Print in the Terminal** and **Follow its
  part again** (which clears the class's own level).
- **Path** sets a level on everything under a place in the machine: type
  the path (`machine.scsi`; the field suggests the places seen so far),
  choose the level and click **Set**. Every class with an object under it
  gets that level as its own.

**Print in the Terminal** (on by default) also prints a class's records
in the Terminal as text lines. Turn it off to keep the Terminal for
commands; the Logs panel still collects everything.

### 3.2 From the Terminal

```
log.set class=scsi_bus level=3
log.set role=scsi_controller level=3
log.set path=machine.scsi level=4
log.set class=via6522 stdout=false
log.set class=scsi_bus level=inherit
log.levels
log.reset
```

- `log.set` takes exactly one of `class=`, `role=` or `path=`, and any of
  `level=`, `stdout=`, `file=`, `format=`, `ts=` and `pc=`. An unknown
  class or role is an error, and so is naming two of them.
- `level=inherit` removes a class's (or role's) own level, so it follows
  its role (or the default, 0) again.
- `stdout=false` stops printing the records in the Terminal; the Logs
  panel still receives them.
- `log.levels` shows the classes that have a setting or a level above 0:
  each one's level, where it came from, and its sinks. `log.levels all=true`
  shows every class.
- `log.reset` puts every class and role back to its default and clears the
  filters.
- `log.classes`, `log.roles` and `log.events` list what exists;
  `log.epoch` counts the machines booted so far (a restart is the same
  machine). The Terminal shows a list or a table as a tree: click a
  line to open it.

The Terminal takes the shell's `name=value` form above. A Lua script
(run with `dofile` or the headless emulator's `script=`) calls the same
methods with a table: `log.set{class = "scsi_bus", level = 3}`.

### 3.3 One part only: filters

`log.set` reaches every object of a class. To hear only one of them, add a
filter by path:

```
log.set class=via6522 level=3
log.filter machine.via1
```

Every class with an object under `machine.via1` now logs only records
from under that path; other classes are unaffected. `log.filter` can be
given several times. With no path it clears all filters. Booting another
machine clears them too.

### 3.4 Writing to a file

```
log.set class=scsi_bus level=3 file=/opfs/upload/scsi.log
log.set class=scsi_bus file=/opfs/upload/scsi.jsonl format=jsonl
log.set class=scsi_bus file=off
```

A file receives the class's records as text lines, or with `format=jsonl`
one JSON object per record: `t` the guest time in nanoseconds, `i` the
instruction count, `pc`, `src` the source, `cls` the class, `site` the
place in the emulator's source that logged it, `ev` the event, `lv` the
level, `span` and `parent` when it has them, and `f` its fields (a
free-text record has `msg`, its text, in place of `f`). Several classes can write to one file. `format=`
stays with the class until you change it. `ts=true` and `pc=true` stamp
text lines with the instruction count and the guest pc.

In the browser, give a path under `/opfs` (the browser's storage for the
emulator) and download the file from the **Filesystem** panel; a path
without a folder goes to the emulator's root, which the panel does not
show. In the headless emulator the path is a file on disk.

## 4. The Table

The Table lists the records, oldest at the top and newest at the bottom,
with the guest time in seconds, the source, the level, the event and the
record's text, in columns that line up in every row (in a narrow panel
the table scrolls sideways, its header with it). Errors show in red and
warnings have their level marked; everything else is plain. A long source is cut at its start, so
its end (`device[3]`) stays visible; hover it for the whole path.

The Table follows the newest records as they arrive while it is scrolled
to the bottom. Scroll up and it holds still where you are, while the
records go on collecting: a **↓ *n* new · Jump to newest** button counts
what arrived meanwhile, and takes you back (as does scrolling to the
bottom again).

- **Filters** above the table: the class, the source (an object path),
  the event, a highest level, and text (matched against the record's
  text). The class, source and event lists offer what the store actually
  holds.
- **Choose one event** (for example `cmd`) and the table shows that
  event's fields as columns instead of a text column.
- **Click a row** to select it, or use **↑**/**↓**, **Page Up**/**Page
  Down**, **Home** and **End** (the newest record) once the table has the
  focus. The selection is shared with the Timeline and the Sequence view.
  While live, a selected row holds the table still, so it stays in view;
  **Jump to newest** follows the newest records again.
- The table shows up to 20,000 records at a time: the newest, or, when
  the bar shows a time range instead of **● Live**, that range's. The line
  at its foot says how many are shown, how many the store holds (counts
  are written `2,394`) and how much memory they take (click it for
  **Storage**).

## 5. The Timeline

The Timeline draws the records over guest time, one lane per source,
grouped by where the sources sit in the machine:

- an event that begins and ends (a SCSI command, a guest call) is a
  **bar** from its beginning to its end;
- a **state** (the bus phase, the interrupt level, the running task) is a
  run of colour that lasts until the next change;
- a **counter** is a line graph;
- a one-off event is a **tick**;
- your mouse clicks and key presses are **markers** across every lane;
- the **Screen** lane marks each video frame.

Zoomed out, a lane that has too many records to draw one by one shows
their density instead, from counts the store keeps for the whole run.
Lanes with nothing in the stretch shown are hidden; tick **Show idle
lanes** to see them all.

To move around:

| Action | How |
|---|---|
| Zoom | The mouse wheel, **+** and **−** (buttons or keys) |
| Pan | Drag, the arrow keys, or a sideways scroll |
| Show everything held | **Fit** (while live, it goes on following) |
| Measure a range | Shift-drag; a table under the lanes totals each lane's records and time. **Esc** clears it |
| Follow the newest again | **✕** on the time range in the panel's bar |

**?** lists these. Once you zoom or pan, the Timeline holds that stretch
of time and the bar shows it instead of **● Live**. The other views use it
too: the Table shows that stretch's records, and the Sequence view and the
Pivot cover the same time.

Hover a bar or tick to see its record; click it to select it.
**Image** ▾ saves the visible window as SVG or PNG.

## 6. The Sequence view

The Sequence view draws who sent what to whom, as a ladder: a column per
participant (a SCSI initiator and its targets, the AppleTalk nodes on the
cable) and an arrow per message, top to bottom in time. It covers the same
stretch of time as the Timeline.

- Messages nest: an AppleTalk AFP call contains the ASP command that
  carries it, which contains ATP transactions, which contain LocalTalk
  frames. The **depth** control (− and +) chooses how many levels down to
  draw. Click an arrow
  to expand or fold the arrows inside it alone, and to select it.
- A reply (the end of a span, such as a SCSI command's `done`) is a
  dashed arrow back; arrows are coloured by their event, not by success.
- **Time** can be **To scale** (gaps between arrows show real time) or
  **Compressed** (arrows evenly spaced).
- A profile's guest calls (scsi-stack's `_SCSIDispatch`) appear on a
  **Guest calls** column as self-messages, with the bus commands each call
  caused nested under it.
- While live, if the stretch shown holds no messages, the view shows the
  newest 100 instead and says so.
- If the stretch holds too many arrows to draw, the view asks you to zoom
  the Timeline in first.
- **Image** ▾ saves the ladder as SVG or PNG.

## 7. The Pivot

The Pivot counts, sums and averages records, as a table or a chart. It
reads the loaded profile's records (or, without a profile, the records
the Table's filters select) in the Timeline's stretch of time (the whole
store while live).

- It opens counting the records by event (rows) and class (columns).
- Drag attributes (the time, class, source, event, level, and every
  field) to **Columns** and **Rows**, and choose what to show and of
  what (**Count**, a sum or average of a numeric field).
- **Time bin** (1 ms, 10 ms, 100 ms, 1 s) chooses the width of a time
  bucket when time is a row or a column.
- A profile can join a state to each record as an attribute ("the task
  that was running"), so you can count SCSI commands per application, for
  example.
- **Save table** ▾ saves the table as CSV, or the table or chart as SVG or
  PNG.

## 8. Profiles

A profile is a ready-made setup for one question: the levels to set,
logpoints to install, display names for codes, and rules for how the
views draw and group the records. **Profile** ▾ lists the built-in ones:

- **scsi-stack**: SCSI from the guest's call down to the bus. It raises the
  `scsi_bus` and `scsi_controller` roles, and on 68K machines installs a
  logpoint on the `_SCSIDispatch` trap so each guest call becomes a bar
  with the bus commands it caused nested under it.
- **appletalk-stack**: AppleTalk layer by layer. LocalTalk frames with
  their time on the wire, datagrams, ATP transactions, ASP commands and AFP
  calls, nested by which carried which.

Loading a profile unloads the one loaded before. **Unload** removes its
logpoints and returns its levels to what they inherit. **Save loaded
profile…** writes it as a JSON file; edit it and load it back with
**Load from file…**. A rule that matches nothing draws nothing, so a
profile written for another model does no harm.

A profile is a JSON object:

```json
{
  "v": 1,
  "name": "my-question",
  "doc": "What it shows",
  "levels": [{ "role": "scsi_controller", "level": 3 }],
  "logpoints": [
    { "addr": { "trap": "0xA815" }, "name": "scsi_call", "call": true, "models": ["plus", "se30"] }
  ],
  "names": { "op": { "READ_10": "Read" } },
  "timeline": {
    "lanes": [{ "match": { "cls": "scsi_bus", "event": "cmd" }, "label": "{op} {lba}", "colorBy": "op" }],
    "markers": [{ "match": { "cls": "host_mouse" }, "label": "{action}" }],
    "contain": [{ "inner": { "cls": "scsi_bus" }, "outer": { "event": "scsi_call" } }]
  },
  "sequence": { "depth": 2, "time": "compressed" }
}
```

- `levels`: each with exactly one of `class`, `role` or `path`, and a
  `level`.
- `logpoints`: what `machine.debug.logpoints.add` takes (section 10). `addr`
  is an address, or `{"trap": n}` for the handler a trap dispatches to;
  `models` limits one to some machines.
- `timeline.lanes`: for the records a `match` selects (by `cls`, `event`
  and `source`, where `*` matches anything), draw them as another `kind`,
  `split` them into one lane per value of a field, name the `lane`, colour
  them by a field (`colorBy`), label bars with a template (`label`), or hide
  them (`hidden`).
- `timeline.markers` draw records of any source as markers across all
  lanes. `timeline.contain` nests one source's bars under another's that
  contain them in time.
- `pivot` chooses the records the Pivot reads, the states to join to them,
  and its starting layout.

## 9. How much is kept

The page keeps the records in a store of its own, up to a budget: 256 MB
of records and 32 MB of counts by default. Change them under **⋯** →
**Storage…** (or click the size at the foot of the Table). When the store is full it drops the oldest records (or, if you
choose, keeps the oldest and drops new ones), fairly across the streams
so one busy part cannot push out the rest. The counts behind the
Timeline's density and the Pivot's time bins cover the whole run even
after the records themselves are gone.

**Storage** also lists each stream (one source's records of one event; a
free-text stream is named by the place in the emulator that logged it)
with how many records it sent, how many are held, how many were dropped
to stay within the budget. Tick **Keep counts only** on a stream you only
want counted (the video frames, say): its records are not kept, only
their counts; the number beside the tick is how many were counted that
way.

**⋯** → **Clear records…** empties the store, once you confirm. Booting
another machine clears it too.

## 10. Logpoints

A logpoint makes a record whenever the processor reaches an address, or
reads or writes one, without stopping the machine. Its records appear in
the Logs panel like any other event, named after the logpoint.

```
machine.debug.logpoints.add addr=0x40a2c8 name=scsi_call call=true
machine.debug.logpoints.add addr=0x0910 mode=write width=l name=task kind=state field=task message="${gs.fourcc($value)}"
```

- `name=` names its event (`logpoint` by default).
- `fields={name="${expr}"}` adds fields, each a template evaluated at the
  hit: `${...}` is Lua, `$value`, `$addr` and `$size` are the hit's own,
  and `gs.fourcc`, `gs.pstr`, `gs.cstr` and `gs.mem` read guest memory.
- `kind=state` or `kind=counter` with `field=` makes a state or counter
  lane in the Timeline (above, the task that is running).
- `call=true` on an address logpoint turns a guest call into a bar: it
  begins at the address and ends when the call returns.
- `sample=n` records only every n-th hit (n from 1); `level=` sets its
  level (0 to 99; 3 by default).

A logpoint records as soon as it is added, and prints its line in the
Terminal too; `log.set class=logpoint level=2` silences every logpoint
above level 2, and `log.set class=logpoint stdout=false` keeps them out of
the Terminal. Each logpoint is an entry under
`machine.debug.logpoints.entries`, whose `mode` is what it watches (pc,
read, write) and whose `kind` is the kind of record it makes.

From the Terminal, `fields={selector="${gs.mem(machine.cpu.a7 + 4, 2)}"}`
gives a map; its values stay templates until each hit.

See [Debugger](debugger.md) for logpoints in general.

## 11. Exporting

**Export** ▾ saves the records the Table's filters select (the menu says
*(filtered)* when some are set), over the stretch of time the bar shows
(or everything the store holds while live):

- **CSV**: one line per record: the instruction count, the time in
  seconds, the class, the source, the event, its kind, the level, the pc,
  the span and its parent, the message, then one column per field of the
  events included;
- **JSON lines**: one JSON object per record, in the same form a file
  written with `format=jsonl` has (section 3.4; time in nanoseconds);
- **Perfetto trace**: a trace to open in <https://ui.perfetto.dev>, with
  bars, states, counters and instants on tracks per source (Perfetto
  counts time in microseconds).

Up to two million records are exported at a time; narrow the window for
more. The Timeline and the Sequence view also save their pictures
(**Image** ▾, SVG or PNG), and the Pivot its table or chart (its own
**Save table** ▾: CSV, SVG or PNG).

## 12. In the headless emulator

The headless emulator takes the same commands in its shell and scripts.
Its records print on the console and go to any `file=`. Useful in a
script:

```
log.set class=scsi_bus level=3 stdout=false file=scsi.jsonl format=jsonl
```

Each new machine adds `{"epoch":n}` to every JSON-lines file, so the
records of separate machines in one file can be told apart.

## 13. What can log

`log.classes` and `log.events` give the full lists. The events, by area:

| Area | Class | Events |
|---|---|---|
| Processor | `m68000` ... `m68040`, `ppc601`, `ppc604`, `ppc750` | `exception` (each exception, with its fault address on a bus or address error), `irq` (the interrupt level, a state) |
| SCSI | `scsi_bus` | `select`, `cmd` ... `done`, `phase` (level 4), `data` (level 4), `reset`, `signal` (level 5) |
| SCSI controllers | `ncr53c96`, `mesh`, `sym53c825` | `op` ... `op_end` (`run` ... `halt` on the 53C825) |
| LocalTalk | `atalk_llap` | `frame`, `drop`, `rts_timeout` |
| AppleTalk | `appletalk`, `atalk_atp`, `atalk_nbp`, `adsp`, `atalk_asp`, `atalk_afp` | `ddp`; `treq` ... `tresp`, `trel`; `lookup`, `reply`, `register`; `open`, `close`, `data`, `ack`; `cmd` ... `reply`, `tickle`, `attention`; `call` ... `done` |
| Printer | `imagewriter` | `job_begin` ... `job_end` |
| You | `host_mouse`, `host_keyboard` | `mouse` (a button, where the cursor is) and `key` (its name, down or up) at level 2; `move` (each pointer move) at level 3 |
| Video | `screen` | `frame` |

Every other class logs free text at the levels in section 1.

## 14. Tips

- Start low. Level 3 on one class is usually enough. Raise one class at a
  time and watch the Table's count.
- Use roles to repeat an investigation on another model unchanged.
- Turn off **Print in the Terminal** for busy classes; the Terminal is
  slower than the Logs panel.
- Use **Keep counts only** for a stream you need only as a rate (frames,
  interrupts).
- To compare runs, export JSON lines from each and compare them with
  your own tools.
