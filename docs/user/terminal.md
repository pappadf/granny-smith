# The terminal

The **Terminal** panel is a command shell into the emulator. Everything
the interface can do — and a good deal more — can be done by typing
commands: inserting disks, saving screenshots, changing settings, saving
checkpoints. You never *need* it, but it is the quickest way to do many
things, and the only way to do some.

## 1. Basics

- Type a command at the `gs>` prompt and press **Enter**. The prompt shows
  the running model (`gs iici>`); when the machine is stopped it also shows
  the processor's position (`gs iici @00401F6E>`).
- The right-hand side of the panel is a **command browser**: every command
  and setting as a tree, with a one-line description. Click an entry to
  see its usage.
- Results print below the command. A command that only does something,
  such as `echo`, `ls` or `mkdir`, prints nothing more when it succeeds;
  `log.set` prints a summary line for each class it changed. When a command
  fails, the reason is printed.

| Keys | Does |
|---|---|
| **↑** / **↓** | Previous / next command from history |
| **Tab** | Complete the command or path; with a list of choices showing, take the highlighted one |
| **Ctrl-L** | Clear the terminal |
| **Ctrl-C** | Copy the selection; with nothing selected, interrupt the running command. If that stops a run started with `run` in the Terminal, it prints `^C  break (paused)` |
| **Ctrl-F** (**⌘-F** on a Mac) | Find in the output (next, previous, match case) |
| **Ctrl-Shift-Space** | Show the usage of the command being typed |
| **Ctrl-V** | Paste |

Right-click the output for **Copy**, **Copy output**, **Copy as commands**,
**Copy value as JSON**, **Paste**, **Select all** and **Clear**.

Pasting several lines puts them all in the input; **Enter** runs them in
turn, as if each had been typed and entered, and stops at the first one
that fails. A Lua block that spans lines (`for … do` up to its `end`) counts
as one. So the output of **Copy as commands**, or an example of several
lines from these pages, can be pasted back and run.

The output keeps the last 5 000 lines. Past that the oldest go, and the
first line says how many: `[1234 earlier lines no longer shown: …]`. Log
lines that come faster than the Terminal can take are skipped the same way,
with a line saying how many (see [Logs](logs.md)); the Logs panel receives
every record, and `log.set … file=` writes them all to a file.

## 2. Finding your way

Everything is a path of names separated by dots, rooted at a few objects:
`machine` (the emulated computer, with its `machine.scheduler`,
`machine.debug`, `machine.input` and `machine.screen`), `files`,
`checkpoint`, `recorder`, `pacing`, `predecode`, `jit`, `log`,
`appletalk`, `catalog`, `shell`.

```
help                         what is at the top level
objects machine              the parts of the machine
methods files                what files can do
attributes machine.screen    the values machine.screen has
help files.create            usage, arguments and an example
```

Reading and changing a value:

```
print(machine.screen.source.width)       → 640 (Lua: the framebuffer the screen shows)
machine.printer.paper = "a4"         change a setting
```

Calling a method: arguments after the name, separated by spaces, or in
parentheses:

```
files.create /opfs/images/hd/work.img hd 80mb
machine.screen.save("/opfs/upload/screen.png")
```

Text with spaces goes in double quotes. The System panel shows the same
tree; right-click a row there and **Copy path** to get the name to type.

## 3. Everyday commands

### 3.1 Files

| Command | Does |
|---|---|
| `ls [dir]`, `cd <dir>`, `pwd` | List, change and show the current folder |
| `mkdir <dir>`, `cp <src> <dst>`, `mv <src> <dst>`, `rm <path>` | Make a folder; copy, move/rename, delete |
| `cat <file>` | Print a file |
| `files.list <path>` | List a folder, and also the inside of disk images and archives, as a table of name, kind, size, date and whether it opens as a folder |
| `files.download <path>` | Download a file to your computer |
| `files.identify <image>` | Say what a file is: whether it opens as a disk image (and why not), its archive and wrapper layers, size, floppy layout, partition map, Mac OS volumes (numbered as the machine numbers its partitions once attached, behind the GSDisk map when the disk has no driver), and which kinds of drive take it (`fits`) |
| `files.partmap <image>` | Print a disk's partition map |
| `files.convert <in> <out>` | Write a compact `.dmg`; add `codec=xz` for one about 15% smaller (slower to read; opens in macOS 10.15 and later, not in 7-Zip or `dmg2img`), or `format=raw` for a plain image |
| `files.archive.extract <archive> [dir]` | Unpack a `.sit`, `.cpt`, `.zip`, … |
| `files.create <path> <kind> <size>` | Make a blank image: `hd` (`80mb`, `HD230SC`, `100m`; a `.dmg` name makes a compact UDIF), `floppy` (`400k`, `800k`, `720k`, `1440k`) or `profile` (data bytes, `4980736` for the 5 MB ProFile); then put it in a drive with its `insert` |

A path that does not start with `/` starts at the current folder (`cd`).
The browser storage is `/opfs`; your images are in `/opfs/images/<kind>/`.
`/tmp` is temporary and is lost when the page reloads.

### 3.2 Drives and disks

| Command | Does |
|---|---|
| `machine.floppy.drive[0].insert "<image>"` | Insert a floppy into drive 0 (`[1]` for the second) |
| `machine.floppy.drive[0].eject` | Eject it |
| `<bay>.insert "<image>"`, `<bay>.eject` | Put a medium into a bay, or take it out. A bay is a drive's place in the machine, named by its path: `machine.scsi.bus.device[0]` (the SCSI disk at ID 0 on most 68K Macs), `machine.floppy.drive[0]`; `find role=scsi_device` (or `floppy_drive`, `ata_device`, `disk`) lists the bays of the running machine. A hard disk is not ejected once the machine has started (the Mac may be using it); `<bay>.eject true` pulls it anyway, as pulling its cable would, and the Mac may crash |
| `machine.attach_hd "<image>" [n]` | Attach a hard disk to the machine's n-th hard-disk position (0 is the startup disk), wherever the model has it |
| `machine.attach_cdrom "<image>"` | Put a CD into the CD-ROM drive |
| `machine.ejected` | The writable disks ejected with their writes: inserting the same file again continues it |
| `machine.export_ejected <source> <dest>` | Save an ejected disk to a file, as it was ejected |

### 3.3 The machine

| Command | Does |
|---|---|
| `run`, `stop` | Run and stop the machine (as the toolbar's run/pause) |
| `machine.shutdown` | Shut the machine down, as the toolbar's **Shut down**: nothing of it is left |
| `machine.restart` | Power-cycle the machine: memory is cleared; PRAM, the clock and disks stay |
| `reset` (`machine.reset`) | Press the reset switch: keeps memory, PRAM and disks |
| `machine.interrupt_switch`, `machine.interrupt_switch false` | Hold the interrupt switch down, and let it go (Power Macintosh 7200–9600, the Network Servers and the beige G3; it enters the installed debugger) |
| `recorder.snapshot "<file>.png"` | Save a screenshot of the Mac's screen, in the colours the monitor shows |
| `machine.screen.save("<file>.png")` | Save the picture in the colours the Mac sends to its monitor. The 16″ and 21″ Color Displays correct them, so white is cream in this file |
| `pacing.mode = "paced"` | Speed mode: `paced` (Real), `accelerated` (Faster), `turbo` (Max) |
| `checkpoint.save "<file>"` | Save the whole machine to a file in storage (one saved into `/opfs/checkpoints/` is listed in the Checkpoints tab) |
| `checkpoint.load "<file>"` | Restore it |
| `checkpoint.auto = false` | Stop the automatic background checkpoints (`true` to resume) |
| `recorder.start "/opfs/recordings/demo.mkv"`, `recorder.stop` | Record the screen and sound, as the toolbar's **Record** button ([Sound and video](sound-and-video.md) §5); a name without a folder (`recorder.start "demo.mkv"`) goes to `/opfs/recordings` too |

A command that leaves a running machine paused as a side effect says so
with `machine paused — run to continue`; `run` (or the toolbar's Run)
continues it.  After the Mac has switched itself off (**Special › Shut
Down** on a Mac that can), the Terminal prints `machine powered off`, and
`machine.restart` (or the toolbar's **Power on**) starts it again.

### 3.4 Input, printing, network, logs

| Command | Does |
|---|---|
| `machine.input.keyboard.type "text"` | Type into the Mac ([Mouse and keyboard](mouse-and-keyboard.md) §4) |
| `machine.input.mouse.move x y "global"`, `machine.input.mouse.click true` | Move the Mac's pointer, press the button |
| `machine.printer.connection = "serial-b"` | Connect the ImageWriter ([Printing](printing.md)) |
| `appletalk.afp.volumes.add "<name>" "<folder>"` | Share another folder with the Mac as an AppleShare volume |
| `log.set class=scsi_bus level=3` | Raise a class's log level (or a role's, or a path's) ([Logs](logs.md) §5.2) |

To have the Mac's own applications do things (open a document, rename a disk,
list a folder), see [Scripting the Mac](scripting-the-mac.md).

## 4. Saving a screenshot to your computer

```
recorder.snapshot "/opfs/upload/screen.png"
files.download /opfs/upload/screen.png
```
