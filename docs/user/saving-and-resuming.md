# Saving and resuming

A Granny Smith machine can be put away and picked up later exactly where
it was — memory, screen, open windows, disk contents and all. This happens
automatically, and you can also save a machine to a file.

## 1. Automatic checkpoints

While a machine runs, the emulator saves its complete state in the
background about every 15 seconds of real time — however fast or slow the
machine runs — and again when you pause it, when the Mac switches itself
off (Special › Shut Down), and when you switch to another browser tab. A
paused machine comes back paused, and one that is off comes back off. The **CP** light in the status bar
flashes each time; hover over it to see when the last one was taken.

**Machines with more than 128 MB of memory** start with automatic
checkpoints off: each one would copy and write all of the machine's memory
every 15 seconds. A message says so when the machine starts, and the **CP**
light's tooltip repeats it. Keep such a machine with **Create Checkpoint**
(§4) or **Save State** (§5), which work for any memory size; a reload
without one starts fresh. To turn automatic checkpoints on for it anyway,
type `checkpoint.auto = true` in the Terminal (again after each start or
Resume).

If an automatic checkpoint cannot be saved (the browser's storage is full,
or the machine's memory is too large to copy), a message says so once, and
the **CP** light stays red until a checkpoint works again; its tooltip
gives the reason. The emulator tries again every 15 seconds, for a paused
machine too, so deleting something you no longer need is enough. Until then a reload resumes an older state.

A checkpoint holds the machine's memory and devices, and the changes the
Mac has made to its disks. It is stored in the browser, in
`/opfs/checkpoints/`.

## 2. Coming back: Resume

When you open or reload the emulator page and a saved machine exists, it
asks:

![Continue from saved checkpoint?](images/resume-prompt.png)

- **Resume** — the machine continues from its last checkpoint, as if it had
  never stopped.
- **Start fresh** — the saved machine is deleted, with everything the Mac
  wrote to its disks, and you get the Home screen. The images in the
  **Images** tab stay as they were loaded.

A machine you **Shut down** is not offered: shutting down discards its
automatic checkpoint along with the machine. To come back to it later, use
**Save State** (§5) or **Create Checkpoint** (§4) before you shut it down.

A page opened from a link with a `rom=` parameter boots that link's
machine instead and does not ask.

**Two tabs.** Each browser tab runs its own machine. If the emulator is
already open in another tab, the new tab notes that it runs a separate
machine, and starts without that
tab's machine: it does not offer to resume it, and nothing it does (Start
fresh included) changes the other tab's saved state. The new tab keeps an
automatic checkpoint of its own, which a reload of that tab resumes. The
Checkpoints panel (§4) lists the other tab's autosave too, but will not
load or delete it while that tab runs it. In the same way, an image or a
ROM that a machine in another tab is using can't be renamed, moved or
deleted until you shut that machine down or close its tab.

**Shared folder.** A resumed machine is not connected to the shared
folder any more, even though the **Shared** icon is still on its desktop:
the Mac removes the volume the first time it is used. Connect it again
from the Chooser ([Sharing files](sharing-files.md) §1.4). The same goes
for a checkpoint you load (§4) or a saved-state file you open (§5).

**Printing.** A page that was on its way to the LaserWriter is not printed
after a resume: the Mac says that the connection or the printing failed.
Print it again.

**Camera and microphone.** When a machine saved with the camera or the
microphone connected (an AV Macintosh) is resumed, the emulator connects
them again if the browser already lets the page use them; otherwise a
message asks you to click **Connect camera** / **Connect microphone** in
the toolbar.

## 3. Recent machines

The Home screen lists up to eight machines you have started, under
**RECENT** — from New Machine, a dropped ROM or a link — with their model,
memory, first disk and how many more it has (`+2 more disks`); hold the
pointer over one to see its whole configuration. Click one to start a *new*
machine with the same configuration and disks (from the disks as stored,
not with the old machine's changes; a link's machine uses the disks the
link downloaded, from Images). A disk that has since been deleted is marked
*missing*. The **×** removes an entry.

## 4. The Checkpoints panel

![The Checkpoints panel](images/panel-checkpoints.png)

The **Checkpoints** tab lists the saved machines in this browser, with
name, machine, date and size (click a column heading to sort). It holds two
kinds:

- **Autosave** entries — each machine's automatic checkpoint (§1), always
  its latest state; the name and the date are when it was last saved.
  Resuming (§2) continues from it. **Shut down** deletes it.
- **Checkpoints you create** — click **Create Checkpoint** (top right) to
  keep the running machine's state as it is now, under a name of its own.
  Each is a complete, self-contained copy (memory and disks), so you can
  return to it later however much the machine changes; it takes about as
  much space as a saved-state file (§5).
- **Checkpoint files** saved into `/opfs/checkpoints/` from the Terminal
  (`checkpoint.save "/opfs/checkpoints/<name>"`) are listed under their
  file name, and can be loaded, renamed, saved to the computer and deleted
  like the ones you create.

What you can do with them:

- **Double-click** an entry, or right-click → **Load**, to restore it.
  With a machine on, running or paused, the page asks first: that machine
  is discarded, with its automatic checkpoint and what it wrote to its
  disks. Use **Create Checkpoint** or **Save State** before if you want to
  keep it. It takes with it any breakpoints, watchpoints
  and logpoints you had set: the message that confirms the load says how
  many were removed.
- Right-click → **Rename** to give it a meaningful name, or **Delete** to
  remove it.
- Right-click → **Save to computer…** downloads it as a file you can open
  again with **Open Checkpoint...** (§5). For an autosave this saves the
  running machine (as **Save State** does); another machine's autosave has
  to be loaded first.

## 5. Saving a machine to a file

To keep a machine outside the browser — as a backup, to move it to another
computer, or to share it:

1. Click **Save State** in the toolbar (the download arrow).
2. The browser downloads `saved-state-<date>-<time>.bin`. It is
   self-contained: it includes the machine's ROM, the ROMs of its expansion
   cards and its disks in full, so it can be large (a Power Mac with a
   500 MB disk makes a file of a few hundred MB), and it opens in a browser
   that holds none of them.

To restore it:

1. Shut down any running machine (toolbar power button).
2. On the Home screen, click **Open Checkpoint...** and choose the file —
   or drop the file onto the display.
3. The machine continues where it was saved. A machine saved while it was
   paused (in the debugger, say) comes back paused. A file that is not a
   Granny Smith checkpoint, or one made by another version of the
   emulator (§6), is refused with a message saying so; a machine already
   running (a checkpoint loaded from the Checkpoints panel) is left as it
   was.
4. If this browser did not have the machine's ROM, it is now stored too
   (the message says so): it appears in the **Images** tab, and New Machine
   can use it. The machine's automatic checkpoints keep working, so a
   reload resumes it as usual.

## 6. What is kept, and for how long

- **Kept between visits:** stored ROMs and images, checkpoints, the shared
  folder — everything under `/opfs` — plus your preferences (appearance,
  panel layout, recent machines). The zoom is not kept: after a reload the
  screen is fitted to the display area again.
- **Lost** when you clear the site's data in the browser settings, or in a
  private window when it closes. A private window can also forget everything
  while it is open, when the browser suspends the page for a while. Use an
  ordinary window for work you want to keep.
- **Checkpoints belong to one version of the emulator.** A checkpoint or
  saved-state file can only be restored by the same build that made it
  (the build date is the first line in the terminal). After the emulator
  page is updated, older checkpoints cannot be resumed — the machine has to
  be started again from its disks. The older version's automatic checkpoint
  is kept all the same, and a message says so once: open that version of the
  page to go on with it, or delete it in the Checkpoints panel. Keep anything important on a disk image
  or in the shared folder, not only in a checkpoint.
