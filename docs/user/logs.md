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

Open the **Logs** tab in the bottom panel. The panel has four parts.

**In the panel's tab strip**, beside the tabs, the actions that hold for
every view. In a narrow panel **Export** moves into **⋯** first, then the
time control shortens (**● Live**, or a held range such as
`21.5–23.4 s` with its **✕**); it never folds away, since it says what
every view covers.

| Control | What it does |
|---|---|
| **● Live · last 10 s** ▾, or a time range | Which stretch of guest time every view (the Table, the Timeline, the Sequence view and the Pivot) and every export covers. While the views follow the newest records it reads **● Live** and how much they follow (**last 10 s** at first, or **everything**); its menu offers **Last 1 s**, **Last 2 s**, **Last 10 s**, **Last minute** and **Everything** (every record held). Once you zoom or pan the Timeline it shows the window held instead, in seconds with its length: `215.04 – 241.10 s (26.1 s)`; hover it for the exact times. Its **✕**, **Back to live** in its menu, or **Back to live** in the status line follows the newest records again |
| **Export** ▾ | Saves the records the filters select, over the time shown, as CSV, JSON lines or a Perfetto trace (section 11) |
| **⋯** | **Storage…** (how much is kept, section 9) and **Clear records…** (and, in a narrow panel, the export formats) |

**Along the top of the panel** (in a wide panel the filters share this
row; otherwise they are on the row under it):

| Control | What it does |
|---|---|
| **Table**, **Timeline**, **Sequence**, **Pivot** | The four views of the same records (a list to choose from in a narrow panel) |
| **Profile:** *name* ▾ | Loads a ready-made set of levels, logpoints and view rules for one question; shows the loaded profile, or *none* |
| **Levels…** | Opens and closes the Levels drawer on the right (section 3.1); the number in the badge beside it counts the classes of this machine set above 0 |

**The filters** hold for every view and for the exports:

| Control | What it does |
|---|---|
| **Filter…** | Text matched against each record's text |
| **All classes**, **All sources**, **All events** | One class, one source (an object path) or one event. The lists offer what the store actually holds, the sources and events narrowed to the class chosen |
| **Any level** | Only records at or below a level (**≤ 3 · Commands**) |
| **Clear** | Shown while any filter is set: clears them all |

The controls shrink rather than wrap onto a second line.

A filter that is set is drawn in the accent colour. In a narrow panel the
text field stays and the four lists move behind a **Filter** ▾ button
(with the number set beside it).

**The status line**, at the foot of every view, says how much the view
shows over the time it covers (`1,234 records in the last 10 s` while
live, `652 records in window` with a window held, `… in all` under
**Everything**; the Sequence view counts arrows, `400 of 546 arrows` when
it draws only some, the Timeline the records it draws; a `+` means the view
holds no more), how many records the store holds (`22,576 held`), how
much memory they take (`0.8 MB`), and anything the view adds (the Table
*holding still*). While a window is held it also offers **Back to
live**. **Storage** opens the Storage dialog.

The fastest way to see something:

1. Boot a machine.
2. Click **Levels…**, find **scsi_bus** (or **scsi_controller** on a
   machine that has one) and click **3** in its row. (Or type
   `log.set class=scsi_bus level=3` in the Terminal.)
3. Watch the **Table**: every selection and every SCSI command the Mac
   issues appears as it happens.

## 3. Setting levels

### 3.1 The Levels drawer

**Levels…** opens the levels in a drawer on the right of the panel, with
its search field ready for typing. The views stay in sight beside it (in a
narrow panel the drawer covers them), so you can watch records arrive as
you change a level. Its **✕**, **Levels…** again, or **Esc** close it (in
a menu opened from the drawer, **Esc** closes only the menu).

The drawer is one list, grouped by part (the roles of section 1). Each
part is a row with the part's own level, and under it the number of its
classes and how many of them have a level of their own; click the part's
name to open or close it. Its classes are listed under it, indented, each
with its level and a **Terminal** tick. Classes that belong to no part are
under **Other**. Parts with a level above 0 come first and start open. A
part whose only class has the part's name (**scsi_bus**) is one row, the
class's, whose **⋯** menu also clears the part's level. Long names wrap
rather than being cut.

The list shows what the running machine has (before a machine is booted it
is empty); tick **All models** to list every class the emulator knows. The
search field narrows it to the parts and classes whose names match;
**Raised (*n*)** shows only those set above 0.

A level is chosen by clicking **0**, **1**, **2** or **3**; **4+** opens a
menu of levels 4 to 9. Hover a level for its name: **0 · Errors only**,
**1 · Warnings**, **2 · State changes**, **3 · Commands**, **4 · Detail**,
**5 · Full detail**, and above that **6 · Full detail+** and so on, each
with yet more.

- A **part**'s level holds for each of its classes that has no level of
  its own. A part with no level of its own has no level chosen (its
  classes are at the default, 0). Its row's **⋯** menu has **Back to
  default (0)**, which removes the part's setting.
- A **class**'s level, set on the class, is marked *own level*; one that
  comes from its part, *from its part*, and is drawn outlined rather than
  filled. The row's **⋯** menu has **Follow its part again**, which clears
  the class's own level (**Back to default (0)** for a class of no part).
- **Terminal** (on by default) also prints a class's records in the
  Terminal as text lines. Untick it to keep the Terminal for commands;
  the Logs panel still collects everything.
- **Reset all** puts every class and part back to its default level, turns
  **Terminal** back on everywhere and clears the `log.filter` paths
  (`log.reset`), once you confirm.
- **Path**, at the foot, sets a level on everything under a place in the
  machine: type the path (`machine.scsi`; the field suggests the places
  seen so far), choose the level and click **Set**. Every class with an
  object under it gets that level as its own.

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

- The panel's **filters** (section 2) choose the records it lists.
- **Choose one event** (for example `cmd`) and the table shows that
  event's fields as columns instead of a text column.
- **Click a row** to select it, or use **↑**/**↓**, **Page Up**/**Page
  Down**, **Home** and **End** (the newest record) once the table has the
  focus. The selection is shared with the Timeline and the Sequence view.
  While live, a selected row holds the table still, so it stays in view;
  **Jump to newest** follows the newest records again.
- The table covers the time the scope control shows, like every view:
  while live, the newest stretch it follows (**last 10 s** at first, or
  every record held under **Everything**); with a time range held, that
  range. It shows up to 20,000 records of it at a time (the newest while
  live, the earliest of a held range). The status line says how many are
  shown (counts are written `2,394`), and *holding still* while a
  selected row or a scroll keeps the table where it is.
- When nothing shows in the time covered, the table says why: *Nothing
  was recorded in this stretch*, *No records match the filters*, or, when
  the store dropped records of that time to stay within its budget
  (section 9), that they were dropped. **Back to live** (with a range
  held) and **Fit** (every record held) are offered beside it.

## 5. The Timeline

The Timeline draws the records over guest time, one lane per source,
grouped by where the sources sit in the machine:

- an event that begins and ends (a SCSI command, a guest call) is a
  **bar** from its beginning to its end;
- a **state** (the bus phase, the interrupt level, the running task) is a
  run of colour that lasts until the next change, and the newest value
  lasts until now;
- a **counter** is a line graph;
- a one-off event is a **tick**, or a bar as long as its duration when it
  has one (a SCSI data phase);
- your mouse clicks and key presses are **markers** across every lane;
- the **Screen** lane marks each video frame.

A source with more than one lane names each by its events: a disk's
commands on `device[0] · cmd` and its one-off events (selections, data
phases) on `device[0] · data, select` just under it, the bus's phase on
`bus · phase`. A profile can name lanes itself (scsi-stack's **Bus
phase**). States are drawn in quiet colours, and only a value whose name
reads as an error (a `timeout`, a `failed` status, as the profile names
it) is drawn in red. A bar wide enough carries a label: the profile's
label for it (`READ 2869`), else its event and main field (`cmd READ`).
The colours' key is under **Legend** ▾, open when it has eight entries or
fewer.

Zoomed out, a lane that has too many records to draw one by one shows
their density instead, from counts the store keeps for the whole run
(not while a level or text filter is set: see **Filters** below).
Lanes with nothing in the stretch shown are hidden; tick **Show idle
lanes** to see them all.

**Filters.** The panel's filters apply here too: only the sources and
events the class, source and event filters let through have lanes, and
only the records matching the level and text filters are drawn. The text
filter finds a record by its text as the core wrote it or as the Table
shows it, with the loaded profile's names (`SCSIRead` and `5` alike).
While a level or text filter is set, no lane shows density (the store's
counts cannot be searched by text or level): every lane draws its
matching records one by one, a state's runs included, the earliest first.
When more match than the Timeline draws at once, a note says so above
the lanes (`Showing the first 4,812 matching records`): zoom in to see
the rest. Clicks, key presses and the Screen lane stay, as landmarks.

To move around:

| Action | How |
|---|---|
| Zoom | The mouse wheel, **+** and **−** (buttons or keys) |
| Pan | Drag, the arrow keys, or a sideways scroll |
| Show everything held | **Fit** (while live, it goes on following) |
| Measure a range | Shift-drag; a table under the lanes totals each lane's records and time. **Esc** clears it |
| Follow the newest again | **✕** on the time range in the panel's tab strip |

**?** lists these. Once you zoom or pan, the Timeline holds that stretch
of time and the scope control in the panel's tab strip shows it
instead of **● Live**. The other
views use it too: the Table shows that stretch's records, and the
Sequence view and the Pivot cover the same time. The status line counts
the records drawn: each bar, tick, state run and counter point once, and
the records a density bin stands for (never more than the filters let
through).

Hover a bar or tick to see its record (and the screen at that time);
anywhere over the lanes, the time under the pointer shows on the axis.
Click a mark to select it. **Image** ▾ saves the visible window as SVG or
PNG. In a narrow panel **Show idle lanes** and **Image** move into the
toolbar's **⋯** menu.

## 6. The Sequence view

The Sequence view draws who sent what to whom, as a ladder: a column per
participant (a SCSI initiator and its targets, the AppleTalk nodes on the
cable) and an arrow per message, top to bottom in time. It covers the
same stretch of time as the other views (while live, the stretch the
scope control follows: **Last 2 s** shows the last two seconds), and the
panel's filters apply: arrows only for the events they let through, and
only the records matching the level and text filters. Only the
participants with an arrow in the stretch get a column. The status line
counts the arrows drawn (`57 arrows`, `400 of 3,211 arrows`).

- Messages nest: an AppleTalk AFP call contains the ASP command that
  carries it, which contains ATP transactions, which contain LocalTalk
  frames. The **depth** control (− and +) chooses how many levels down to
  draw. Click an arrow
  to expand or fold the arrows inside it alone, and to select it.
- A reply (the end of a span, such as a SCSI command's `done`) is a
  dashed arrow back; arrows are coloured by their event, not by success.
  A bar on the receiver's line runs from a span's beginning to its end;
  when the end is not drawn (a filter left it out), the bar stops at the
  next arrow on that line.
- **Time** can be **To scale** (gaps between arrows show real time) or
  **Compressed** (arrows evenly spaced).
- A profile's guest calls (scsi-stack's `_SCSIDispatch`) appear on a
  **Guest calls** column as self-messages, with the bus commands each call
  caused nested under it. A call whose return comes next, with nothing
  drawn between, is one row with the time it took (`scsi_call SCSIRead ·
  17 µs`); hover it for the return.
- While live, if the stretch shown holds no messages and no guest calls,
  the view shows the newest 100 messages instead and says so above the
  ladder.
- If the stretch holds more than 400 arrows, the view draws the newest 400
  and says so above the ladder (`400 of 3,211 · earlier ↑`): zoom the
  Timeline in, or reduce the depth, to see the earlier ones.
- **Image** ▾ saves the ladder as SVG or PNG.

## 7. The Pivot

The Pivot counts, sums and averages records, as a table or a chart. It
reads the loaded profile's records (without a profile, every record) that
the panel's filters let through, over the stretch of time the other views
show (while live, the stretch the scope control follows; **Everything**
for the whole store). The status line counts the records it read.

- It opens counting the records by event (rows) and class (columns).
- **Fields** lists the attributes (the time, class, source, event, level,
  and every field). In a panel narrower than 700 pixels it folds, each
  time the panel becomes that narrow, and sits above the table when
  unfolded; its button unfolds and folds it. A table wider than the panel
  scrolls sideways, and **Columns** and **Rows** wrap their fields under
  their headings. Drag fields to **Columns** and **Rows** (or use their
  **Add…** pickers), and choose what to show and of what (**Count**, a sum
  or average of a numeric field). The sort button beside each (A→Z, 9→1…)
  says in its tooltip how it sorts.
- **Add field…** makes a field from another: a time bin, or values mapped
  to names.
- **Time bin** (1 ms, 10 ms, 100 ms, 1 s) chooses the width of a time
  bucket; it shows while the time bin is a row or a column. Time-binned
  counts come from the counts the store keeps for the whole run, unless
  a level or text filter is set: the store's counts cannot be searched
  that way, so the records still held answer alone.
- A profile can join a state to each record as an attribute ("the task
  that was running"), so you can count SCSI commands per application, for
  example. The joined state is not filtered.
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
**Storage…** in the panel's tab strip, or with **Storage** at the right
of the status line, which also says how many records the store holds and
how much memory they take. When the store is full it drops the oldest
records (or, if you choose, keeps the oldest and drops new ones), fairly
across the streams so one busy part cannot push out the rest. The counts
behind the Timeline's density and the Pivot's time bins cover the whole
run even after the records themselves are gone.

**Storage** also lists each stream (one source's records of one event; a
free-text stream is marked *(text)* and named by the place in the
emulator's source that logged it, `(text) scsi_bus.c:123`, a long path
cut in its middle; hover it for the whole place)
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

**Export** ▾, in the panel's tab strip (under **⋯** in a narrow panel),
saves the records the panel's filters select (the menu says *(filtered)*
when some are set), over the time the scope control shows, as every view
does: while live, the newest stretch it follows (**last 10 s** at first),
up to the moment you export; under **Everything**, every record the store
holds; with a range held, that range:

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
