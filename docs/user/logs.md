# Logs

The emulator can tell you, record by record, what each part of the emulated machine is doing: every SCSI
command and its phases, every LocalTalk frame and AppleTalk transaction, every processor exception and
interrupt, your own clicks and key presses, and any guest address you ask about. The **Logs** panel keeps
these records and shows them as a table, a timeline, a sequence ladder and a pivot table. You can save them
for other tools.

This page is how to *use* logging. How it is built is in the developer documentation
(`docs/internals/core/debug/log.md`).

**Contents.** §1 Overview · §2 Getting started · §3 How to… · §4 The Logs panel · §5 Setting levels ·
§6 The Table · §7 The Timeline · §8 The Sequence view · §9 The Pivot · §10 Profiles · §11 Storage ·
§12 Logpoints · §13 Exporting and files · §14 Alerts and the status line · §15 In the headless emulator ·
§16 What can log · §17 Troubleshooting

## 1. Overview

### 1.1 Terms

| Term | Meaning |
|---|---|
| **record** | One thing that happened: its guest time, its class, its source, its level, and its text or fields |
| **class** | A kind of emulated part that can log: `scsi_bus`, `via6522`, `ncr53c96`, `m68030` |
| **role** | The job a class does on any model: `scsi_controller`, `floppy_controller`, `via` |
| **path** | A place in the machine's object tree: `machine.scsi`, `machine.via1`, `appletalk.atp` |
| **level** | How much a class records, 0 (errors only) to 9 |
| **event** | A named kind of record with typed fields, such as a SCSI `cmd` with `op`, `lba` and `blocks` |
| **source** | The object a record is about, such as `machine.scsi.bus.device[0]` |
| **store** | Where the page keeps the records it receives, up to a memory budget (§11) |
| **stream** | The records of one event from one source, such as the `cmd`s of `device[0]` (§11) |
| **scope control** | The **● Live · last 10 s** button in the panel's tab strip: the time every view covers (§4.1) |

### 1.2 Classes, roles and paths

Every kind of emulated part that can log is a *class*: one for the SCSI bus (`scsi_bus`), one for each SCSI
controller chip (`ncr53c96`, `mesh`, `sym53c825`), one for the 6522 VIA (`via6522`), and so on. Each class is
quiet until you raise its level. The level applies to every part of that class in the machine: setting
`via6522` turns on both VIAs of a Macintosh II.

Many classes do the same job on different models. A *role* names the job, so one setting works on any
machine:

- `scsi_controller` is the 53C96 on a Quadra, the MESH on a Power Mac 7500 and the 53C825 on a Power Mac
  9600.
- `floppy_controller`, `ethernet`, `serial`, `via` and `rtc` work the same way.

A class's own setting wins over its role's. Not every machine has a class for every role: the 5380 of a
Plus or an SE/30 is part of `scsi_bus`, so on those machines raise `scsi_bus` instead.

Everything in the machine has a place in its object tree. Setting a level by *path* sets it on every class
that has an object under that place.

### 1.3 Levels

The same scale holds in every class:

| Level | What you get |
|---|---|
| 0 | Errors only (the default) |
| 1 | Warnings too |
| 2 | State changes: a reset, a mode switch, a key or mouse button |
| 3 | One record per command or transaction: a SCSI command, a LocalTalk frame, an exception |
| 4 and up | Detail: bus phases, every byte transferred, register accesses |

A SCSI controller chip at level 3 makes one record per chip operation, which is several per SCSI command.

Higher levels on busy parts (the processor, memory) produce a great deal of output and slow the machine
down. Set them back to 0 when you are done.

### 1.4 Records, events and sources

Most records are *events* with named, typed fields: a SCSI `cmd` has `op`, `target`, `lun`, `lba` and
`blocks`. Events come in four kinds:

- a **span** begins with one event and ends with another (a SCSI `cmd` … `done`);
- a **state** holds until the next change (the bus `phase`);
- a **counter** is a number that goes up and down;
- an **instant** happens once (a selection).

Older parts of the emulator log free text instead; their records show as a message with no fields.
`log.events` in the Terminal lists every event with its class, level, kind and fields.

Each record carries its *source*, the object it is about: `machine.via2`, or for a SCSI command the bay of
its target, `machine.scsi.bus.device[0]`. Two parts of the same class are told apart by their source.

### 1.5 Settings, records and machines

- Levels belong to the emulator, not to a machine. You can set them before booting, and they hold on the
  machine you boot.
- **Restart** keeps the levels, the records collected so far and the loaded profile.
- Loading a checkpoint keeps the levels and the profile. It empties the store, clears the panel's filters
  and the `log.filter` paths, and removes the logpoints you added in the Terminal.
- Booting another machine does the same: it empties the store, clears all filters and starts with no
  logpoints of your own.
- **Shut down** (in the toolbar, or `machine.shutdown`) puts every level back to its default, turns
  **Terminal** printing back on and unloads the profile, so the next machine starts quiet.

## 2. Getting started

1. Boot a machine.
2. Open the **Logs** tab in the bottom panel.
3. Click **Levels…**. The Levels drawer opens on the right.
4. Find **scsi_bus** (or **scsi_controller** on a machine that has one) and click **3** in its row.
   In the Terminal, `log.set class=scsi_bus level=3` does the same.
5. Watch the **Table**: every selection and every SCSI command the Mac issues appears as it happens.
6. When you are done, click **0** in the same row.

## 3. How to…

### 3.1 Watch what the SCSI bus does

1. Click **Profile:** ▾ and choose **scsi-stack**. It raises the SCSI bus to level 4 and the SCSI
   controllers to level 3. On a 68K Mac it also adds a logpoint on the guest's `_SCSIDispatch` call.
2. Use the Mac: open a folder, launch an application.
3. Click **Timeline**. Each disk has a lane of command bars (`READ(10) 2869`); the **Bus phase** lane shows
   the phases, and **Guest SCSI calls** shows the guest's calls with the bus commands they caused nested under
   them.
4. Click **Sequence** to see the same commands as arrows between the Mac and its disks.
5. Click **Pivot** to count the commands by operation and target.
6. To stop recording, choose **Profile:** ▾ → **Unload**.

### 3.2 Time a guest call with a logpoint

1. Find the entry address of the routine you want to time, for example in the Debug panel's disassembly
   ([Debugger](debugger.md)).
2. In the Terminal, add a logpoint that records each call as a span:

   ```
   machine.debug.logpoints.add addr=0x40a2c8 name=my_call call=true
   ```

3. Use the Mac so that the routine runs.
4. Click **Timeline**. The calls are bars on a lane named `my_call`.
5. Shift-drag across the bars. The table under the lanes shows the number of calls (**Spans**) and their
   **Mean span**.
6. Remove the logpoint when you are done: `machine.debug.logpoints.clear` removes all of them, or see §12.4
   to remove one.

For a Toolbox or OS trap, write the logpoint into a profile with `"addr": {"trap": "0xA815"}` (§10.3): the
profile finds the trap's handler itself and follows the system's patches to it.

### 3.3 Follow an AppleShare session through the layers

1. Before booting, click **Profile:** ▾ and choose **appletalk-stack**. It raises everything under
   `appletalk` to level 3.
2. Boot a Mac with AppleTalk and connect to the shared folder ([Sharing files](sharing-files.md) §1.1).
3. Click **Sequence**. At depth 0 each arrow is an AFP call (Login, GetSrvrParms, OpenVol…).
4. Click **+** beside **Depth** to see the ASP commands that carry each call, then the ATP transactions,
   then the LocalTalk frames. Click one arrow to open or fold only that call.
5. Click **Timeline**. The **LocalTalk medium** lane shows each frame for its time on the wire. AFP calls,
   ASP commands and ATP transactions are bars from the request going out to its response completing.
6. Click **Pivot** to count the AFP calls by command.

### 3.4 Save a log to your computer

From the panel (records already collected):

1. Choose the stretch of time with the scope control (**Everything** for every record held), or zoom the
   Timeline to the part you want.
2. Set filters if you want only some records (§4.3).
3. Click **Export** (the download icon) and choose **CSV**, **JSON lines** or **Perfetto trace** (§13.1). The
   browser downloads the file.

As they happen, into a file (§13.2):

1. In the Terminal, send a class to a file in browser storage:

   ```
   log.set class=scsi_bus level=3 file=/opfs/upload/scsi.jsonl format=jsonl
   ```

2. Use the Mac.
3. Close the file: `log.set class=scsi_bus file=off`.
4. Download it from the **Filesystem** panel, or type `files.download /opfs/upload/scsi.jsonl`.

### 3.5 Compare two runs

1. Load the same profile (or set the same levels) for both runs, so both record the same things.
2. Make the first run, then export it as JSON lines (§3.4) under **Everything**.
3. Boot the machine again (this empties the store) and make the second run.
4. Export it the same way.
5. Compare the two files with your own tools. Each record's `ev` and `f` fields are the event and its
   values; the times differ from run to run, so match records by event and fields.

To repeat a comparison on another model, use roles or a profile rather than classes: they name the job,
not the chip.

### 3.6 Record while the panel is hidden

The store collects records whether or not the Logs panel is shown.

1. Set the levels, or load a profile. Raise `screen` to 3 if you want screen pictures in the Timeline.
2. Turn off **>_** (Terminal) for busy classes (§5.1), so the Terminal stays usable. A profile does this for you.
3. Switch to another panel, or close the panel, and use the Mac.
4. Come back to the **Logs** tab and choose **Everything** in the scope control to see the whole run.

For a long run, open **⋯** → **Storage…** and raise the budget, or tick **Keep counts only** for streams you
need only as a rate (§11).

### 3.7 Hear only one part of a kind

1. Raise the class: `log.set class=via6522 level=3`.
2. Add a filter on the part's path: `log.filter machine.via1`.
3. Clear it when you are done: `log.filter` with no path.

To narrow the views only, without changing what is recorded, choose the part in **All sources** (§4.3).

### 3.8 Follow a value over time

A *state* logpoint turns a memory location into a lane that shows its value over time. This one watches the
Mac OS global `CurApName` at `$0910`, where the system writes the name of the running application, and
records the four bytes written there as text:

```
machine.debug.logpoints.add 0x910 mode=write width=l name=task kind=state field=task fields={task="${gs.fourcc(value)}"}
```

1. Add the logpoint in the Terminal.
2. Launch and switch applications on the Mac.
3. Click **Timeline**. The `task` lane shows a run of colour per value.
4. Click **Pivot**: the state is joined to every record as **task (as of)**, so you can count records per
   application.

`field=` names the field that holds the state's value. It must be one of the `fields=` names, or one every
logpoint record has, such as `value` (the value written). Here it is `task`, which `fields=` defines; a
`field=` that names neither is refused (§12.5).

## 4. The Logs panel

### 4.1 The tab strip

Beside the panel's tabs are the actions that hold for every view:

| Control | What it does |
|---|---|
| Scope control | Which stretch of guest time every view and every export covers |
| **Export** (download icon) | Saves the records the filters select, over that stretch (§13.1) |
| **⋯** | **Storage…** (§11) and **Clear records…** |

The scope control:

- While the views follow the newest records it reads **● Live** and how much they follow: **last 10 s**
  at first. While the machine is paused it reads **Paused** instead of **Live**.
- Its menu offers **Last 1 s**, **Last 2 s**, **Last 10 s**, **Last minute** and **Everything** (every
  record held).
- Once you zoom or pan the Timeline it shows the window held instead, in seconds with its length:
  `215.04 – 241.10 s (26.1 s)`. Hover it for the exact times.
- Its **✕**, **Back to live** in its menu, or **Back to live** in the status line follow the newest records
  again.

In a narrow panel **Export** moves into **⋯** first, then the scope control shortens (**● Live**, or
`21.5–23.4 s` with its **✕**). It never folds away, since it says what every view covers.

### 4.2 The top row

| Control | What it does |
|---|---|
| **Table**, **Timeline**, **Sequence**, **Pivot** | The four views of the same records; a list in a narrow panel |
| **Profile:** *name* ▾ | Loads a ready-made setup for one question (§10); shows the loaded profile, or *none* |
| **Levels…** | Opens and closes the Levels drawer (§5.1) |

The badge beside **Levels…** counts the classes of the running machine raised above 0, by their own level
or by their part's. Classes that share one setting, such as the floppy controller's `iwm` and `swim`, count
once.

### 4.3 The filters

The filters hold for every view and for the exports:

| Control | What it does |
|---|---|
| **Filter…** | Text matched against each record's text |
| **All classes** | One class only |
| **All sources** | One source (an object path) only |
| **All events** | One event only |
| **Any level** | Only records at or below a level (**≤ 3 · Commands**) |
| **Clear** | Shown while any filter is set: clears them all |

- The lists offer what the store holds; the sources and events are narrowed to the class chosen.
- A filter that is set is drawn in the accent colour.
- In a wide panel the filters share the top row; otherwise they are on the row under it. In a narrow panel
  the text field stays and the four lists move behind a **Filter** ▾ button, with the number set beside it.
- The filters are cleared when another machine boots or a checkpoint is loaded.

These filters choose what the views show. `log.filter` (§5.3) chooses what is recorded.

### 4.4 The status line

The status line at the foot of every view says, from left to right:

1. How much the view shows over the time it covers:
   - `1,234 records in the last 10 s` while live, `652 records in window` with a window held, and
     `… in all` under **Everything**;
   - the Sequence view counts arrows: `400 of 546 arrows` when it draws only some;
   - a `+` after a count means there are more than the view shows (the Table shows at most 20,000).
2. How many records the store holds (`22,576 held`) and the memory they take (`0.8 MB`).
3. The view's own note, such as the Table's *holding still*.
4. **Back to live**, while a window is held.
5. **Storage**, which opens the Storage dialog (§11).

### 4.5 When a view is empty

A view with nothing to show says why: nothing was recorded in the stretch shown, no record matches the
filters, or the store dropped the records of that time to stay within its budget. Where they help, it
offers **Clear filters** and **Back to live**.

## 5. Setting levels

### 5.1 The Levels drawer

1. Click **Levels…**. The drawer opens on the right with its search field ready for typing. The views stay
   in sight beside it (in a narrow panel the drawer covers them), so you can watch records arrive as you
   change a level.
2. Type part of a name to narrow the list, or tick **Raised (*n*)** to see only what is set above 0.
3. Click **0**, **1**, **2** or **3** in a row, or **4+** for a menu of levels 4 to 9.
4. Close the drawer with its **✕**, **Levels…** again, or **Esc**. In a menu opened from the drawer,
   **Esc** closes only the menu.

How the list is laid out:

- It is grouped by part (the roles of §1.2). Each part is a row with the part's own level; under it, the
  number of its classes and how many have a level of their own. Click the part's name to open or close it.
- Its classes are listed under it, indented, one line each: the name, a **>_** toggle (print in the
  Terminal) and its level. Classes set above 0 come first.
- Classes that belong to no part are under **Other**. Parts with a level above 0 come first and start open.
- A part whose only class has the part's name (**scsi_bus**) is one row, the class's. Its **⋯** menu also
  clears the part's level.
- The list shows what the running machine has, and is empty before a machine boots. Choose **All models**
  in the drawer's **⋯** menu to list every class the emulator knows.
- Hover a level for its name: **0 · Errors only**, **1 · Warnings**, **2 · State changes**,
  **3 · Commands**, **4 · Detail**, **5 · Full detail**, and above that **6 · Full detail +1** and so on.

What the settings do:

- A **part**'s level holds for each of its classes that has no level of its own. A part with no level of
  its own has no level chosen, and its classes are at the default, 0. Its **⋯** menu has **Back to default
  (0)**, which removes the part's setting.
- A **class**'s own level is drawn bold and underlined (hover: *own level*). One that comes from its part
  (*from its part*) or the default is drawn muted, with a dotted underline. The class's **⋯** menu has
  **Follow its part again**, which clears its own level (**Back to default (0)** for a class of no part).
- **0** gives a class a level of its own only while its part is above 0; otherwise it takes the class (or the
  part) back to the default, so a profile loaded later can raise it. (`log.set … level=0` always sets an own 0.)
- **>_** (Terminal, on by default) also prints the class's records in the Terminal as text lines. Turn it
  off to keep the Terminal for commands; the Logs panel still collects everything. When records come
  faster than the Terminal can show them (a busy logpoint at Max speed), it skips some and says so in
  place, with a line such as `[52 log lines dropped: more output than the Terminal could take; the Logs
  panel still has the records]`. The Logs panel still receives every record.
- **Reset all…**, in the drawer's **⋯** menu, puts every class and part back to its default level, turns
  **Terminal** back on everywhere and clears the `log.filter` paths (`log.reset`), once you confirm.
- **Set by path**, at the foot (click it to open), sets a level on everything under a place in the
  machine. Type the path (`machine.scsi`, or one part such as `machine.scsi.bus.device[0]`; the field
  suggests the places seen so far), choose the level and click **Set**. Every class with an object under
  it gets that level as its own. If the path names nothing that logs, or no machine is running, a note
  under the field says so.
- While `log.filter` paths are set, a note above **Set by path** lists them.

### 5.2 From the Terminal

```
log.set class=scsi_bus level=3
log.set role=scsi_controller level=3
log.set path=machine.scsi level=4
log.set class=via6522 stdout=false
log.set class=scsi_bus level=inherit
log.levels
log.reset
```

- `log.set` takes exactly one of `class=`, `role=` or `path=`, and any of `level=`, `stdout=`, `file=`,
  `format=`, `ts=` and `pc=`. An unknown class or role is an error, and so is naming two of them. A
  `log.set` that fails changes nothing.
- It prints a summary line for each class it changed:
  `scsi_bus role=scsi_bus level=3 (class) stdout=on file=off format=text ts=off pc=off`. The word in
  brackets says where the level comes from: `class`, `role` or `default`.
- `level=inherit` removes a class's (or role's) own level, so it follows its role (or the default, 0)
  again.
- `stdout=false` stops printing the records in the Terminal; the Logs panel still receives them.
- `log.levels` shows the classes that have a setting or a level above 0: each one's level, where it came
  from, and where its records go. `log.levels all=true` shows every class. The Terminal shows a list or a
  table as a tree: click a line to open it.
- `log.reset` puts every class and role back to its default and clears the filters.
- `log.classes`, `log.roles` and `log.events` list what exists.
- `log.epoch` numbers the machines: it is 1 before the first boot, and goes up by one at each boot and each
  checkpoint load. A restart keeps it.

The Terminal takes the shell's `name=value` form above. A Lua script (run with `dofile` or the headless
emulator's `script=`) calls the same methods with a table: `log.set{class = "scsi_bus", level = 3}`.

### 5.3 One part only: `log.filter`

`log.set` reaches every object of a class. To record only one of them, add a filter by path:

```
log.set class=via6522 level=3
log.filter machine.via1
```

- Every class with an object under `machine.via1` now logs only records from under that path; other
  classes are unaffected.
- A path may name one part of a collection, such as `machine.scsi.bus.device[0]`.
- `log.filter` can be given several times. With no path it clears all filters.
- Booting another machine or loading a checkpoint clears the filters too.

## 6. The Table

The Table lists the records, oldest at the top and newest at the bottom. Its columns are the guest time in
seconds, the source, the level, the event and the record's text.

- Errors show in red and warnings have their level marked; everything else is plain.
- A long source is cut at its start, so its end (`device[3]`) stays visible. Hover it for the whole path.
- Hover a row for its class, its kind and its pc. This is the only place the Table shows the class.
- In a narrow panel the table scrolls sideways, its header with it.

**Following and holding still.** While it is scrolled to the bottom, the Table follows the newest records
as they arrive. Scroll up and it holds still where you are, while the records go on collecting. A
**↓ *n* new · Jump to newest** button counts what arrived meanwhile. To follow again, click it, scroll to
the bottom, or press **Esc**.

**Choosing records.**

- The panel's filters (§4.3) choose the records it lists.
- Choose one event in **All events** (for example `cmd`) and the table shows that event's fields as
  columns. The **Event** and **Message** columns are then left out.
- The table covers the stretch of time the scope control shows. It shows up to 20,000 records of it at a
  time: the newest while live, the earliest of a held window.

**Selecting.** Click a row to select it, or use **↑**/**↓**, **Page Up**/**Page Down**, **Home** and
**End** (the newest record) once the table has the focus. The selection is shared with the Timeline and the
Sequence view. While live, a selected row holds the table still, so it stays in view.

## 7. The Timeline

### 7.1 What it draws

The Timeline draws the records over guest time, one lane per source, grouped by where the sources sit in
the machine:

- a span (a SCSI command, a guest call, an AFP call) is a **bar** from its beginning to its end;
- a **state** (the bus phase, the interrupt level, the running task) is a run of colour that lasts until
  the next change; the newest value lasts until now;
- a **counter** is a line graph;
- an instant is a **tick**, or a bar when it has a length of its own (a LocalTalk frame's time on the
  wire);
- clicks and key presses are **markers** across every lane (§7.2);
- the **Screen** lane marks each video frame (§7.2).

A SCSI `data` record is a moment. Its `host_ns` field says how long the emulator spent reading or writing
the disk image on your computer: host time, not guest time.

**Lanes.** A source with more than one lane names each by its events: a disk's commands on
`device[0] · cmd` and its instant events on `device[0] · data, select` just under it; the bus's phase on
`bus · phase`. A profile can name lanes itself (scsi-stack's **Bus phase**).

**Colours and labels.**

- States are drawn in quiet colours. Only a value whose name reads as an error (a `timeout`, a `failed`
  status, as the profile names it) is drawn in red.
- A bar wide enough carries a label: the profile's label for it (`READ(10) 2869`), else its event and main
  field (`cmd READ(10)`).
- The colours' key is under **Legend** ▾. It starts open when it has eight entries or fewer.

**Density.** Zoomed out, a lane with too many records to draw one by one shows their density instead,
from counts the store keeps for the whole run. This does not happen while a level or text filter is set
(§7.4). A state's bars are split by the share of time each value held, an event's by its count, and the
colours mean what they mean zoomed in: by the lane's `colorBy` field when it has one (§10.3), else a
state's by its value. A `colorBy` the counts cannot answer (a number field, or `colorFrom: end`, as the
counts do not know how each run ended) leaves the density in the lane's own colour.

**Idle lanes.** Lanes with nothing in the stretch shown are hidden. Tick **Show idle lanes** to see them
all (it is greyed out when no lane is idle).

**Spans with no end.** A span whose end never arrived runs to the newest time. Once a later span on the same
lane has begun and ended, the open one is taken as lost: it is drawn faded and dashed, up to where the later
span began, and its tooltip says *no end recorded*.

**Odd characters.** Control characters in a text value show as escapes (`Sinder\x01`). Exports and the text
filter keep the raw text.

**Keyboard.** Click the lanes (or Tab to them), then **↑**/**↓** step through the bars, ticks and markers
in time order, and **Esc** clears the range, then the selection. The **?** popover lists the keys.

### 7.2 Markers and the Screen lane

These appear only when their records are collected:

| To see | Raise |
|---|---|
| Click markers | `host_mouse` to level 2 |
| Key markers | `host_keyboard` to level 2 |
| The **Screen** lane, and the screen picture when you hover a mark | `screen` to level 3 |

A profile with its own `markers` (§10.3) draws those instead of the click and key markers. A profile can
also ask for the Screen lane with `timeline.frames`.

### 7.3 Moving around

| Action | How |
|---|---|
| Zoom | The mouse wheel (about the pointer), or **+** and **−** (buttons or keys) |
| Pan | Drag, **←**/**→**, or a sideways scroll |
| Scroll the lanes | The mouse wheel over the lane labels, or the scroll bar at the right |
| Fold a group | Click the group's heading; click again to unfold it |
| Show everything held | **Fit** (while live, it goes on following) |
| Measure a range | Shift-drag (§7.5); **Esc** clears it |
| Select a mark | Click it; the selection is shared with the Table and the Sequence view |
| Follow the newest again | **✕** on the scope control |

**?** lists these. Once you zoom or pan, the Timeline holds that stretch of time and the scope control shows
it instead of **● Live**. The other views cover the same stretch.

Hover a bar or tick to see its record, and the screen at that time when it was recorded. Anywhere over the
lanes, the time under the pointer shows on the axis.

The status line counts the records drawn: each bar, tick, state run and counter point once, and the
records a density bin stands for (never more than the filters let through).

### 7.4 Filters in the Timeline

- Only the sources and events the class, source and event filters let through have lanes.
- Only the records matching the level and text filters are drawn.
- The text filter finds a record by its text as the emulator wrote it or as the Table shows it, with the
  loaded profile's names (`SCSIRead` and `5` alike).
- While a level or text filter is set, no lane shows density, since the store's counts cannot be searched
  by text or level. Every lane draws its matching records one by one, the earliest first.
- When more records match than the Timeline draws at once, a note above the lanes says so (`Showing the
  first 4,812 matching records`). Zoom in to see the rest.
- Clicks, key presses and the Screen lane stay, as landmarks.

### 7.5 Measuring a range

Shift-drag across the lanes. A table under them shows the range's start, end and length, and one row per
lane:

| Column | What it says |
|---|---|
| **Lane** | The lane's name |
| **Records** | The lane's records in the range |
| **Spans** | The bars in the range |
| **Mean span** | Their average length |
| **Time per value** | For a state: the share of the range each value held |

Click **Clear** or press **Esc** to remove the range.

### 7.6 Saving a picture

**Image** ▾ saves the visible window as **SVG** or **PNG**, every lane drawn, the **Screen** lane's
thumbnails included (an SVG carries them inside the file). Its options apply to the next save:

- **Dark**: draw in dark colours;
- **Transparent background**: leave the background out;
- **Title and legend**: add the profile, the time range and the colours' key.

In a narrow panel **Show idle lanes** and **Image** move into the toolbar's **⋯** menu.

## 8. The Sequence view

The Sequence view draws who sent what to whom, as a ladder: a column per participant (a SCSI initiator and
its targets, the AppleTalk nodes on the cable) and an arrow per message, top to bottom in time.

- It covers the same stretch of time as the other views (while live, **Last 2 s** shows the last two
  seconds).
- The panel's filters apply: arrows only for the events they let through, and only the records matching
  the level and text filters.
- Only the participants with an arrow in the stretch get a column.
- The status line counts the arrows drawn (`57 arrows`, `400 of 3,211 arrows`).

**Nesting.** Messages nest: an AppleTalk AFP call contains the ASP command that carries it, which contains
ATP transactions, which contain LocalTalk frames.

- **Depth** − and + choose how many levels down to draw.
- Click an arrow to open or fold the arrows inside it alone, and to select it.

**Reading the arrows.**

- A reply (the end of a span, such as a SCSI command's `done`) is a dashed arrow back.
- Arrows are coloured by their event, not by success.
- A bar on the receiver's line runs from a span's beginning to its end. When the end is not drawn (a filter
  left it out), the bar stops at the next arrow on that line.

**Guest calls.** A profile's guest calls (scsi-stack's `_SCSIDispatch`) appear on a **Guest calls** column
as self-messages, with the bus commands each call caused nested under it. A call whose return comes next,
with nothing drawn between, is one row with the time it took (`scsi_call SCSIRead · 17 µs`). Hover it for
the return.

**Options and limits.**

- **Time** is **To scale** (gaps between arrows show real time) or **Compressed** (arrows evenly spaced).
- While live, if the stretch shown holds no messages and no guest calls, the view shows the newest 100
  messages instead and says so above the ladder.
- If the stretch holds more than 400 arrows, the view draws the newest 400, and the status line says so
  (`400 of 3,211 arrows`). Zoom in, or reduce the depth, to see the earlier ones.
- While live, the ladder keeps the newest arrows in sight until you scroll away from them.
- **Keyboard:** click the ladder (or Tab to it), then **↑**/**↓**, **Home** and **End** move the selection,
  **Enter** opens or folds the selected arrow, and **Esc** clears the selection.
- **Image** ▾ saves the ladder as SVG or PNG, with the same **Dark**, **Transparent background** and
  **Title and legend** options as the Timeline (§7.6).

## 9. The Pivot

The Pivot counts, sums and averages records, as a table or a chart.

- It reads the loaded profile's records (without a profile, every record) that the panel's filters let
  through, over the stretch of time the other views show. **Everything** covers the whole store.
- The status line counts the records it read.
- It opens counting the records by event (rows) and class (columns).

To lay it out:

1. Open **Fields**. It lists the attributes: the time, class, source, event and level, every field, and the
   joined states (below).
2. Drag fields to **Columns** and **Rows**, or use their **Add…** pickers.
3. Choose what to show (**Show**: a table or a chart) and of what (**Count**, or a sum, average, minimum or
   maximum of a numeric field).
4. Click the sort button beside **Columns** or **Rows** (A→Z, 9→1…) to change the order; its tooltip says
   how it sorts.

In a short panel, **Fields**, **Columns** and **Rows** fold behind one **Layout** ▾ button, which names the
current layout.

More:

- **Add field…** makes a field from another: a time bin, or values mapped to names.
- **Time bin** (1 ms, 10 ms, 100 ms, 1 s) chooses the width of a time bucket. It shows while the time bin is
  a row or a column. Time-binned counts come from the counts the store keeps for the whole run, unless a
  level or text filter is set; then only the records still held are counted.
- **Joined states.** Every state event in the store is joined to each record as an attribute named after its
  value, such as **phase (as of)**: the value it had at the record's time. So you can count SCSI commands
  per bus phase, or, with a state logpoint (§3.8), per application. A profile can choose its own joins
  instead (§10.3). The joined state is not filtered.
- In a panel narrower than 700 pixels **Fields** folds, and sits above the table when unfolded. A table
  wider than the panel scrolls sideways.
- **Save table** ▾ saves the table as CSV, or the table or chart as SVG or PNG.

## 10. Profiles

A profile is a ready-made setup for one question: the levels to set, logpoints to install, display names
for codes, and rules for how the views draw and group the records.

### 10.1 Using a profile

**Profile:** ▾ lists the built-in profiles:

- **scsi-stack**: SCSI from the guest's call down to the bus. It raises the `scsi_bus` role to level 4 and
  the `scsi_controller` role to level 3. On 68K machines it installs a logpoint on the `_SCSIDispatch` trap,
  so each guest call becomes a bar with the bus commands it caused nested under it.
- **appletalk-stack**: AppleTalk layer by layer. LocalTalk frames with their time on the wire, datagrams,
  ATP transactions, ASP commands and AFP calls, nested by which carried which.

The same menu has **Load from file…**, **Save loaded profile…** (writes it as a JSON file to edit and load
back) and **Unload**.

### 10.2 What loading and unloading do

When you load a profile:

- Any profile loaded before is unloaded first.
- Its levels are set at once, with **Terminal** printing off for them. If it has logpoints, Terminal
  printing is turned off for the `logpoint` class too.
- Its logpoints are installed on the running machine, and again on every new machine (a boot, a checkpoint
  load), for the models it names.
- A logpoint on a trap waits until the guest OS has set up its trap table, then goes on the trap's handler.
  When the system patches the trap later, the logpoint moves to the new handler.
- A message says what was loaded: `Loaded scsi-stack: 2 levels; 1 logpoint`. Another says when a logpoint
  waits: `scsi-stack: scsi_call will be installed once the guest OS has set up its traps`.
- A file that is not a valid profile is refused, and a message says why.

When you unload it:

- Its logpoints are removed.
- Each level it set goes back to what it was before: the level that class or role had of its own (or none),
  and its earlier **Terminal** setting. A path's levels are cleared.

Shutting the machine down unloads the profile. A rule that matches nothing draws nothing, so a profile
written for another model does no harm.

### 10.3 Writing a profile

A profile is a JSON object. The easiest start is a built-in one: load it, choose **Save loaded profile…**,
edit the file and load it back with **Load from file…**.

```json
{
  "v": 1,
  "name": "my-question",
  "doc": "What it shows",
  "levels": [{ "role": "scsi_controller", "level": 3 }],
  "logpoints": [
    { "addr": { "trap": "0xA815" }, "name": "scsi_call", "call": true, "models": ["plus", "se30"] }
  ],
  "names": { "op": { "READ(10)": "Read" }, "source": { "machine.scsi.bus.device[0]": "Boot disk" } },
  "timeline": {
    "lanes": [
      { "match": { "cls": "scsi_bus", "event": "cmd" }, "label": "{op} {lba}", "colorBy": "status",
        "colorFrom": "end" }
    ],
    "markers": [{ "match": { "cls": "host_mouse", "event": "mouse" }, "label": "{action}", "color": "#c00" }],
    "contain": [{ "inner": { "cls": "scsi_bus" }, "outer": { "event": "scsi_call" } }],
    "frames": true
  },
  "pivot": {
    "streams": [{ "cls": "scsi_bus", "event": "cmd" }],
    "asOf": [{ "name": "phase then", "match": { "cls": "scsi_bus", "event": "phase" }, "field": "phase" }]
  },
  "sequence": { "depth": 2, "time": "compressed" }
}
```

**Top level.**

| Key | What it holds |
|---|---|
| `v` | Always `1` |
| `name` | The profile's name, shown in **Profile:** ▾ |
| `doc` | A sentence on what it shows (the menu's tooltip) |
| `levels` | Level settings: each with exactly one of `class`, `role` or `path`, and a `level` |
| `logpoints` | Logpoints to install (below) |
| `names` | Display names for values, per field (below) |
| `timeline`, `pivot`, `sequence` | Rules for the views (below) |

**`logpoints`.** Each takes what `machine.debug.logpoints.add` takes (§12.2). In addition:

- `addr` is an address (a number, or hex text), or `{"trap": "0xA815"}` for the handler that trap
  dispatches to;
- `end` (a range's last address) and `value` may be numbers or hex text, as `addr`;
- `models` lists the machines to install it on (`plus`, `se30`, `q800`…); without it, every machine.

**`names`.** Per field, a map from a value to the name to show: `"op": {"READ(10)": "Read"}`. The key
`source` names sources by path. Names show in the Table, the tooltips, the lanes and the Pivot, and the text
filter finds them.

**Matching records.** Every rule selects records with a `match` of `cls` (the class), `event` and `source`
(a path, where `*` matches anything). Every part given must match.

**`timeline.lanes`.** Each rule changes how the records it matches are drawn:

| Key | What it does |
|---|---|
| `kind` | Draw them as `instant`, `state`, `span` (a span's beginning) or `counter` |
| `field` | With `state` or `counter`: the field holding the value |
| `split` | One lane per value of this field |
| `lane` | The lane's name |
| `colorBy` | Colour by this field, zoomed in and in density alike (a number field only zoomed in; §7.1) |
| `colorFrom` | For a span: colour by the `begin` record (the default) or by the record that ended it (`end`) |
| `label` | Text inside a bar, a template such as `{op} {lba}` |
| `hidden` | `true` hides the records |

**`timeline.markers`.** Each draws the records it matches as markers across all lanes, with a `label`
template and an optional `color`. A profile's markers replace the default click and key markers.

**`timeline.contain`.** Each nests the bars an `inner` match selects under the bars of an `outer` match that
contain them in time, where the emulator cannot know the link (a guest call around a bus command).

**`timeline.frames`.** `true` shows the Screen lane even before any frame is recorded.

**`pivot`.**

| Key | What it holds |
|---|---|
| `streams` | Matches choosing the records the Pivot reads; every record when absent |
| `asOf` | Joined states, which replace the automatic joins of §9 |
| `config` | The Pivot's starting layout |

Each `asOf` entry is `{name, match, field}`: the attribute's name, a match for the state records, and their
value field. `config` holds `rows` and `cols` (lists of attributes), `aggregator` (`{"name": "count"}`),
`sort` and `renderer` (`table`, `table-heatmap`, `bars-stacked`, `bars-grouped`, `line` or `heatmap`); the
built-in profiles show complete ones.

**`sequence`.** `depth` is the starting depth; `time` is `scaled` (**To scale**) or `compressed`
(**Compressed**).

## 11. Storage

The page keeps the records in a store of its own, up to a budget. Open it with **⋯** → **Storage…** in the
panel's tab strip, or **Storage** at the right of the status line.

| Setting | Choices | Default |
|---|---|---|
| **Records** | 32, 64, 128, 256, 512 or 1,024 MB | 256 MB |
| **Counts** | 8, 16, 32, 64 or 128 MB | 32 MB |
| **When full, keep** | **the newest** or **the oldest** | the newest |

- When the store is full it drops the oldest records, or with **the oldest** keeps the oldest and drops new
  ones. It drops fairly across the streams, so one busy part cannot push out the rest.
- The counts behind the Timeline's density and the Pivot's time bins cover the whole run, even after the
  records themselves are gone.
- The line under the settings says how much memory the records and the counts take and how many records
  arrived this run. If some could not be read, it adds how many were *unreadable*.

**Streams.** The dialog lists each stream with how many records it **Sent**, how many are **Held** and how
many were **Dropped** to stay within the budget.

- A free-text stream is marked *(text)* and named by the place in the emulator's source that logged it,
  `(text) scsi_bus.c:123`. A long name is cut in its middle; hover it for the whole.
- Tick **Keep counts only** on a stream you only want counted (the video frames, say). Its records are not
  kept, only their counts; the number beside the tick is how many were counted that way.

**Clearing.** **⋯** → **Clear records…** empties the store, once you confirm. Booting another machine or
loading a checkpoint empties it too.

## 12. Logpoints

A logpoint makes a record whenever the processor reaches an address, or reads or writes one, without
stopping the machine. Its records appear in the Logs panel like any other event, named after the logpoint.

### 12.1 Adding one

```
machine.debug.logpoints.add addr=0x40a2c8 name=scsi_call call=true
machine.debug.logpoints.add addr=0x16a mode=write width=l name=ticks message="Ticks=${value:08x}" sample=60
machine.debug.logpoints.add 0x910 mode=write width=l name=task kind=state field=task fields={task="${gs.fourcc(value)}"}
```

A logpoint records as soon as it is added, and prints its line in the Terminal too.
`log.set class=logpoint stdout=false` keeps logpoints out of the Terminal; `log.set class=logpoint level=2`
silences every logpoint above level 2.

### 12.2 Options

What it watches:

| Option | Meaning |
|---|---|
| `addr=` | The address, or the start of a range |
| `mode=` | `pc` (the processor reaches it; the default), `read`, `write` or `rw` |
| `width=` | For memory modes: `b`, `w` or `l`; the logpoint covers every access overlapping that many bytes |
| `end=` | The last address of a range, inclusive |
| `value=` | For memory modes: only when the value read or written equals this |
| `space=` | `logical` (the default) or `physical` |
| `sample=n` | Record only every n-th hit (n from 1) |
| `call=true` | For `pc` logpoints: record the call as a span, from the address to the return |

What it records:

| Option | Meaning |
|---|---|
| `name=` | The event's name, which also names its lane (`logpoint` by default) |
| `message=` | The record's text, a template (§12.3); without it, a one-line report of the hit |
| `fields={…}` | Fields of your own, each a template: `fields={task="${…}", n=…}` |
| `kind=` | `instant` (the default), `state` or `counter`: how the views draw it |
| `field=` | With `state` or `counter`: the field holding the value (a `fields=` name, or `value`) |
| `level=` | Its records' level, 0 to 99 (3 by default) |

Every logpoint record also has the fields `access`, `addr`, `value`, `size`, `pc` and `message`, so
`fields=` cannot use those names.

### 12.3 Templates

`message=` and each `fields=` value are templates, filled in at each hit:

- `${…}` is a Lua expression: `${machine.cpu.d0}`, `${gs.mem(machine.cpu.a7 + 4, 2)}`.
- `${value:08x}` formats a value: eight hex digits with leading zeros.
- `value`, `addr` and `size` are the hit's own: the value read or written, the address, and the access size.
  They can also be written `$value`, `$addr` and `$size`.
- A `$` followed by neither a name nor `{` is plain text: `message="entry $${addr:04x}"` prints
  `entry $0400`, and `$5` prints `$5`. To print a `$` right before a name, write it as `${"$"}`:
  `${"$"}value` prints `$value`.
- `gs.fourcc`, `gs.pstr`, `gs.cstr` and `gs.mem` read guest memory as a four-character code, a Pascal
  string, a C string or a number. They read the address as the running code sees it, through the
  CPU's translation, on a PowerPC machine too (where a plain `machine.memory.peek` reads physical
  memory). An address with no translation at that moment reads `error: <why>`.

A template that does not compile is refused when you add the logpoint. One that fails only when it runs
reads `error: <why>` in that field.

### 12.4 Listing and removing

- `machine.debug.logpoints.entries` lists them as a table: address, mode, kind, level, name, message,
  hits and `id`.
- `machine.debug.logpoints.entries[<id>].remove` removes one.
- `machine.debug.logpoints.clear` removes them all.

In the Logs panel a logpoint's source reads `machine.debug.logpoints[<id>]`, with the same id.

Logpoints belong to the machine: booting another machine or loading a checkpoint removes the ones you added.
A profile's logpoints are installed again on each machine (§10.2).

**What a logpoint costs.** Only its hits. The code it is not on runs at full speed, so a logpoint on a system
call (as in the scsi-stack profile) is not noticeable, and one that is never reached costs nothing. A hit that
is recorded evaluates the `message=` and `fields=` templates; with `sample=`, only the hits it
keeps do. A hit above the class's level is only counted. An address that runs hundreds of thousands of times a
second, or a range over much of the memory, does slow the machine down. A `read`, `write` or `rw` logpoint
slows every access to the 4 KB pages it covers.

### 12.5 When it is refused

| Message | Fix |
|---|---|
| `field='task' is not one of the logpoint's fields` | Name a `fields=` entry or `value` in `field=` |
| `kind=state and kind=counter need field=` | Add `field=` |
| `field 'pc' is one every logpoint record has` | Give your field another name |
| `field 'a' does not compile: …`, `message= does not compile: …` | Fix the template |
| `call=true is for pc logpoints`, `a call span has no kind=` | Use `call=true` alone, on a `pc` logpoint |
| `value filter is only supported on memory logpoints` | Use `value=` with `read`, `write` or `rw` |
| `sample must be >= 1`, `level must be 0..99` | Give a value in range |

See [Debugger](debugger.md) for the Debug panel.

## 13. Exporting and files

### 13.1 Export

**Export** (the download icon), in the panel's tab strip (under **⋯** in a narrow panel), saves the
records the panel's filters select, over the stretch of time the scope control shows. The menu says
*(filtered)* when filters are set. While live, that is the newest stretch it follows up to the moment you export; under
**Everything**, every record the store holds; with a window held, that window.

- **CSV**: one line per record: the instruction count, the time in seconds, the class, the source, the
  event, its kind, the level, the pc, the span and its parent, the message, then one column per field of
  the events included.
- **JSON lines**: one JSON object per record, in the same form a file written with `format=jsonl` has
  (§13.2), the time in nanoseconds.
- **Perfetto trace**: a trace to open in <https://ui.perfetto.dev>, with bars, states, counters and
  instants on tracks per source (Perfetto counts time in microseconds).

Up to two million records are exported at a time; narrow the window for more. The Timeline and the
Sequence view save pictures with **Image** ▾, and the Pivot its table or chart with **Save table** ▾.

### 13.2 Writing to a file as you go

```
log.set class=scsi_bus level=3 file=/opfs/upload/scsi.log
log.set class=scsi_bus file=/opfs/upload/scsi.jsonl format=jsonl
log.set class=scsi_bus file=off
```

- The file receives the class's records as text lines, or with `format=jsonl` one JSON object per record.
  `format=` stays with the class until you change it.
- Several classes can write to one file.
- `ts=true` and `pc=true` stamp text lines with the instruction count and the guest pc.
- Lines are written in batches: from time to time, and when the file is closed (`file=off`) or the
  machine stops. Close the file before you download it.

A text line reads:

```
[scsi_bus machine.scsi.bus.device[0]] 3 READ(10) target=0 lun=0 lba=1372 blocks=62
```

A JSON line has `t` (the guest time in nanoseconds), `i` (the instruction count), `pc`, `src` (the source),
`cls` (the class), `site` (the place in the emulator's source that logged it), `ev` (the event), `lv` (the
level), `span` and `parent` when it has them, and `f` (its fields). A free-text record has `msg`, its text,
in place of `ev` and `f`:

```json
{"t":44672658803.1,"i":34750649,"pc":"0x00417394","src":"machine.scsi.bus.device[0]","cls":"scsi_bus",
 "site":"core/peripherals/scsi_bus.c:127","ev":"cmd","lv":3,"span":788,
 "f":{"initiator":7,"target":0,"lun":0,"op":"READ(10)","lba":271,"blocks":1,"cdb":"28000000010f00000100"}}
```

(In the file this is one line.)

In the browser, give a path under `/opfs` (the browser's storage for the emulator) and download the file
from the **Filesystem** panel. A path without a folder goes to the emulator's root, which the panel does
not show. In the headless emulator the path is a file on disk.

## 14. Alerts and the status line

Some problems are the reason a machine gets stuck, and you need to see them without knowing which class to
raise. The emulator reports these as *alerts*, whatever the levels:

- a disk image that cannot be read, or a change to it that cannot be written;
- a medium error returned to the guest;
- a background checkpoint that fails;
- the screen's renderer failing (a black screen).

A crash of the Mac itself (the bomb box, a frozen pointer) is not an alert: it shows on the screen. The status
line below says whether the machine still runs.

An alert prints a banner in the Terminal that starts with `!!! ALERT:` and says where the machine was. It is
also a record of class `log` in the Logs panel. A repeated alert is printed only now and then, with the
number of times it was seen.

The *status line* is a summary of what the machine is doing: run state, pc, speed, disk reads and writes,
the Mac OS `Ticks`, the running application and its last system error, the screen, and the alerts so far:

```
t+0s stopped, PC=00000000, 0.0 MIPS (jit off 0%), 0 instr; disk r/w hd 0/0 cd 0/0 fd 0/0; not Mac OS; …
```

| Command | Does |
|---|---|
| `log.status` | Print the status line now |
| `log.status_every = 10` | Print it every 10 seconds (0, the default, turns it off) |
| `log.perf_every = 10` | Print a performance line every 10 seconds (0, the default, turns it off) |
| `log.alerts` | How many alerts were raised since the emulator started |

The status and performance lines are records of class `log` too.

## 15. In the headless emulator

The headless emulator takes the same commands in its shell and scripts. Its records print on the console
and go to any `file=`. For a script:

```
log.set class=scsi_bus level=3 stdout=false file=scsi.jsonl format=jsonl
```

Each new machine adds `{"epoch":n}` to every JSON-lines file, so the records of separate machines in one
file can be told apart. The headless emulator does not print status lines on its own, and does not watch
for a hung guest.

## 16. What can log

`log.classes` and `log.events` give the full lists. The events, by area, with their levels:

| Area | Class | Events (level) |
|---|---|---|
| Processor | `m68000`, `m68020`, `m68030`, `m68040` | `exception`, `fault` (3), `irq` (3, a state: the irq level) |
| Processor | `ppc601`, `ppc604`, `ppc750` | `exception` (3), `irq` (3) |
| SCSI | `scsi_bus` | `reset` (2); `select`, `cmd` … `done` (3); `phase`, `data` (4); `signal` (5) |
| SCSI controllers | `ncr53c96`, `mesh` | `op` … `op_end` (3) |
| SCSI controllers | `sym53c825` | `run` … `halt` (3) |
| LocalTalk | `atalk_llap` | `frame`, `drop`, `rts_timeout` (3) |
| AppleTalk | `appletalk` | `ddp` (3) |
| AppleTalk | `atalk_atp` | `treq` … `tresp`, `trel`, `tclose` (3) |
| AppleTalk | `atalk_nbp` | `lookup`, `reply`, `register` (3) |
| AppleTalk | `adsp` | `open`, `close`, `data`, `ack` (3) |
| AppleTalk | `atalk_asp` | `open`, `close`, `cmd` … `reply`, `tickle`, `attention` (3) |
| AppleTalk | `atalk_afp` | `call` … `done` (3) |
| Printers | `imagewriter` | `job_begin` … `job_end` (3) |
| Printers | `atalk_printer` (the LaserWriter) | `job_begin` … `job_end` (3), in a build with the PostScript interpreter (`PLATEN=1`); the default headless build lists the class with no events |
| You | `host_mouse` | `mouse` (2: a button, where the pointer is), `move` (3: each pointer move) |
| You | `host_keyboard` | `key` (2: its name, down or up) |
| Video | `screen` | `frame` (3) |

- `a` … `b` is a span: it begins with `a` and ends with `b`.
- A 68K `exception` names its vector (an A-trap's name, `Level 1 autovector`, `TRAP #2`). A bus or address
  error is a `fault` record instead, which also carries the frame format and the access that faulted.
- An ATP transaction runs from its first frame on the wire to the end of the frame that answers or
  releases it. `tclose` ends one that gets no answer: a one-way request such as an ASP tickle, a timeout
  or a cancel (its `reason` says which).
- The three PowerPC classes share one setting: raising any of them raises all three. `log.events` lists
  their events under each class, marked `shared`; each record carries the class of the processor it came from.
- Every other class logs free text at the levels of §1.3.

## 17. Troubleshooting

**Nothing appears.**

1. Check that a machine is running and the badge beside **Levels…** shows a raised class.
2. If filters are set, click **Clear**. If the scope control shows a time range, click its **✕**.
3. The class may not exist on this model. Raise the role instead, or choose **All models** under the drawer's
   **⋯** to see the names (a Plus's 5380 is `scsi_bus`).
4. For a logpoint, check `machine.debug.logpoints.entries`: its hits should rise. If they do and nothing is
   recorded, an earlier `log.set class=logpoint level=…` silences it; `log.set class=logpoint level=inherit`
   undoes that.

**The Terminal is flooded with lines.**

1. Turn off **>_** (Terminal) for the busy class in the Levels drawer, or type `log.set class=<class> stdout=false`.
2. Press **Ctrl-L** to clear the Terminal.

Loading a profile turns Terminal printing off for its levels.

**The Table does not move.** It is holding still because you scrolled up or selected a row. Click **Jump to
newest**, scroll to the bottom, or press **Esc**. If the scope control shows a time range, click its **✕**.

**Records were dropped, or a view shows only some.**

- The store drops records to stay within its budget. **Storage…** shows the **Dropped** counts. Raise the
  budget, choose **the oldest**, or tick **Keep counts only** on busy streams such as frames and interrupts.
- The Timeline's `Showing the first … matching records`: too many records match the level or text filter.
  Zoom in, or clear the filter.
- The Sequence view's `400 of …`: zoom the Timeline in, or reduce **Depth**.
- The Table shows at most 20,000 records and an export at most two million: hold a narrower window.

**A profile's logpoint is waiting.** The message `… will be installed once the guest OS has set up its
traps` means the system has not started yet. Let the Mac boot to the desktop; the logpoint goes in by
itself. If it never does, the profile's `models` may leave this model out.

**The emulator is slow while logging.**

1. Lower the levels of busy classes (the processor, memory), or set them back to 0.
2. Turn off **>_** (Terminal) for them: printing is slower than collecting.
3. When writing to a file, write fewer classes, or collect in the Logs panel and export instead (§3.4).
4. Look for a logpoint that is hit very often: `machine.debug.logpoints.entries` lists the hits. See the cost
   of a logpoint in §12.4.

**A file written with `file=` looks incomplete.** It is written in batches. Close it with `file=off` before
you download it.

**`log.set` or `log.filter` says a path does not resolve.** The path names nothing in the running machine.
Check it in the **System** panel, or boot the machine first.

**A view is empty after a boot or a checkpoint load.** Both empty the store, and so does **Clear
records…**. Records collect again as the machine runs.
