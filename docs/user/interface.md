# The interface

The emulator window has four parts: the **toolbar** at the top, the
**display** with the Mac's screen, a **panel** of tools (at the bottom by
default), and the **status bar** along the bottom edge.

![The emulator window](images/overview.png)

## 1. Toolbar

From left to right:

| Control | What it does |
|---|---|
| **Run** / **Pause** | Pause the machine, or let it run again. A paused machine keeps its state; the Debug panel can inspect it. When the Mac has switched itself off (see **Powered off** below), the button is **Power on**: it starts the machine again, like its power key. |
| **Shut down** | Turn the machine off for good and return to the Home screen. A dialog asks first, and says what goes: the machine's automatic checkpoint and everything it wrote to its disks (the stored images are never written to). It asks every time. A reload then offers no **Resume**; to keep the machine, use **Save State** or **Create Checkpoint** first. |
| **Real · Faster · Max** | The speed mode — see §2. |
| **Zoom out**, zoom level, **Zoom in**, **Fit** | Scale the screen, from 50 % to 300 % in steps of 10 % (a button is greyed at its limit). You can also type a value into the zoom field. Until you choose a zoom, the screen is fitted to the display area (§3); **Fit** (shown pressed while it applies) goes back to that after you chose one. Where each Mac pixel covers a whole number of your display's pixels (100 % or 200 % on most displays) the picture is drawn sharp; at other zooms, such as 150 %, it is smoothed, because sharp pixels of two widths would show fine patterns as stripes. |
| **Save State** | Download the whole machine — memory, devices and disks — as one file you can open again later. See [Saving and resuming](saving-and-resuming.md). |
| **Record** (●) | Its menu starts a recording of the screen and sound (**Start Recording**) and holds the options for the next one: the frame rate (**Full Rate (60 fps)**, **Half Rate (30 fps)**, **Quarter Rate (15 fps)**) and **Record Sound**. While recording it is a red stop button; click it to finish. See [Sound, camera and 3D](sound-and-video.md) §5. |
| Camera, microphone | Shown only on machines with video and sound inputs (the AV Quadras). See [Sound, camera and 3D](sound-and-video.md). |
| **Appearance** | Choose the look of the emulator (§5). |
| **Screen Mode** | **Normal**, **Full Screen**, or **Full Screen, Hide Toolbar and Status Bar** (§6). |
| **Panel Left · Panel Bottom · Panel Right** | Where the tool panel sits. |

![Shut down asks first](images/shutdown-dialog.png)

The speed and zoom controls are active while there is a machine, running or
paused; a change made while it is paused applies when it runs on.

When the toolbar is too narrow for all of them (a phone, or a display
squeezed by the panel), the controls that do not fit move, from the right,
into the **More** (**…**) menu at its end, with the recording options and
the choice of microphone; Run and Shut down always stay.

## 2. Speed modes

| Mode | Behaviour |
|---|---|
| **Real** | Runs at the original Mac's speed. If your computer cannot keep up, the processor is slowed down (as far as 0.25×) so that the clock, sound and animations stay at the correct speed; the status bar shows the factor, and it goes back to 1× once the computer keeps up again. |
| **Faster** | Runs the processor faster while keeping games, sound and animations at the correct speed — like adding a CPU accelerator card. The status bar shows the factor (1.5× … 8×). Slows down the same way as Real when your computer cannot keep up. Run hardware tests such as Apple's MacTest in **Real**: in Faster they can report faults that are not there. |
| **Max** | Runs everything as fast as possible to skip ahead: not only the processor but the Mac's interrupts and clocks run fast too. The status bar shows how much faster than the original the machine is going (for example **12×**). Useful for long installs and boots. See below for what to expect. |

In **Max** the Mac lives in fast motion, so expect:

- An ordinary key press lasts long enough, in the Mac's time, for the key
  to repeat (`aaaa…`), and a double-click is too slow to count as one.
  Switch to **Faster** to type a name or click through a dialog.
- The Mac's clock gains time, and stays ahead when you leave Max: set it
  again in the Mac if it matters. Screen savers and screen blanking (an
  idle Linux console goes black) start much sooner.
- The sound does not run fast: at more than a few times the original's
  speed it is silent.

None of this is a fault, and apart from the clock it is back to normal
once you leave Max.

Every machine starts in **Faster**, except the Lisa and the Macintosh XL,
which start in **Real** (see [Machines](machines.md)).  Once you pick a mode
on the toolbar, or with the `speed=` [URL parameter](url-parameters.md),
every machine you start in that page runs in it.

The mode applies to every machine you run in this page; a link can preset
it with `speed=` ([URL parameters](url-parameters.md) §4).

**A/UX must be started in Real or Max.** Its kernel measures the processor's
speed as it starts, and stops for good at "Launching…" if the processor is
several times faster than the original (about 4× on a IIci, 6× on a IIx), which
**Faster** can reach. Instead of changing the mode you can limit Faster: type
`pacing.max_speed = 3` on the Terminal.

## 3. Display

- The Mac's screen is fitted to the display area at the largest whole
  zoom that fits — 100 %, 200 % or 300 %, so every Mac pixel stays sharp —
  or at 50 % for a screen much bigger than the area at 100 % — until you
  choose a zoom yourself; **Fit** in the toolbar turns the fitting back on. A
  screen that misses 100 % by an eighth or less stays at 100 %, so that its
  text can be read, and scrolls, as one does that is too large even at 50 %;
  or use full screen.
- **Click the screen** to give the Mac the mouse and keyboard; press
  **Esc** to get them back. See [Mouse and keyboard](mouse-and-keyboard.md).
- **Drop files** onto the display: a ROM boots a machine (when none is
  running), a floppy goes into the next empty floppy drive, a CD into the
  CD-ROM drive, and a saved-state file restores that machine. "Drop to
  open" is shown while you drag.
- The Home screen and the New Machine dialog appear here when no machine
  is running.
- A machine with no screen at all (one configured with no display card,
  or whose card could not be fitted, for example a PCI graphics card whose
  ROM you have not loaded) shows **No display** here, with the reason
  when there is one. The machine still runs; clicking there does not take
  the mouse.

## 4. Status bar

| Item | Meaning |
|---|---|
| State | **Running**, **Paused**, **Powered off**, **Stopped** or **Crashed**. **Powered off** means the guest switched the machine off: **Special › Shut Down** on a Mac that can turn itself off, such as the IIx, the IIci, the IIsi, the Power Macintosh 7500 or the G3, or the Lisa Office System's power-off. Its RAM, PRAM and disks stay as they are; **Power on** in the toolbar starts it again. A Mac that cannot turn itself off, such as the Plus, shows its "It is now safe to switch off" box instead and keeps running; so, for now, do the Centris 660AV and the Power Macintosh 6100. Use **Shut down** in the toolbar to end such a machine. |
| Speed | How fast the machine runs compared with the original: **1×** is the original's speed. In Faster mode it is the processor's speed factor (for example **3×**); when your computer cannot keep up it drops below 1× (for example **0.5×**, see §2); in Max mode it is how much faster than real time everything is running (for example **12×**). |
| MIPS | How fast your computer emulates this machine: emulated instructions, in millions, per second while the processor is awake. Time the processor spends asleep waiting for an interrupt (an idle Mac OS X, a STOP) is not counted, as the original would sleep too. It is your computer's rate, not the machine's: in Real mode the processor is held to the original's speed, so this says how fast it *could* go. An idle machine reads low because its short wake-ups cost more per instruction than steady work; the figure to compare computers or CPU engines by is a busy machine's. |
| CPU engine | How the processor is emulated: **Predecoded** (the default on 68K machines), **Interpreter**, or on a PowerPC machine **JIT** with the share of the last second's instructions that ran as translated code (for example **JIT 85%**, the default there). Click it for a menu to switch engines at any time: **Interpreter**, **Predecoded**, and on PowerPC **JIT (user code)** and **JIT + kernel code**. All give the same results; the predecoded engine and the JIT are faster, and the plain interpreter is there for comparison or to rule the faster engines out when something misbehaves. Hover over it for details. |
| Recording | While recording: a red dot, the time recorded (the Mac's own time: it stands still, marked **paused**, while the machine is paused), the file's size, and how many frames were dropped because your computer could not keep up, when any were. |
| **HD**, **FD**, **CD** | Hard disk, floppy and CD-ROM activity lights; shown only for drives the machine has. |
| **CP** | Flashes on each automatic checkpoint (every ~15 seconds of real time; off for a machine with more than 128 MB of memory); hover to see when the last one was taken. |
| **Caps Lock** (⇪) | The Mac's Caps Lock key. It follows your keyboard's Caps Lock; click it to latch Caps Lock on a keyboard without one. |
| Printer | While printing, the job and page; afterwards a button that reopens the last printed document. |
| Activity | Long operations (downloads, imports) with their progress, and a **×** to cancel when possible. |
| Model · memory | The running model and its RAM, at the right. |

## 5. Appearance

**Appearance** offers six looks: **Midnight** (the default), **Starlight**,
**Platinum**, **Aqua**, **Workbench** and **Workbench Light**. The choice
is remembered.

![The six appearances](images/skins.png)

## 6. Full screen

1. Choose **Screen Mode → Full Screen** to fill the monitor with the
   emulator, or **Full Screen, Hide Toolbar and Status Bar** to show only
   the Mac.
2. Press **Esc** (or choose **Normal**) to leave. If the Mac has the mouse,
   the one Esc releases the mouse and leaves full screen together: the
   browser handles Esc that way. To get the mouse back and stay in full
   screen, use your browser's own full screen instead (**F11** in most
   browsers on Windows and Linux): there Esc only releases the mouse.

![Screen Mode menu](images/screen-mode-menu.png)

## 7. Panels

The tool panel has seven tabs. Drag the edge between the panel and the
display to resize it. Tabs that do not fit (often with the panel at the
left or right) move into the **»** menu (**More views**) at the end of the
tab row.

| Tab | Use it to | Details |
|---|---|---|
| **Terminal** | Type commands: inspect and control the machine, manage files | [The terminal](terminal.md) |
| **System** | Browse every setting and status value of the machine and emulator as a tree; change writable ones | §7.1 |
| **Filesystem** | Browse the browser storage (`/opfs`), look inside disk images and archives, import and export files | [Disks and images](disks-and-images.md) §5 |
| **Images** | Your stored ROMs and disk images by kind; insert, eject, rename, download, delete | [Disks and images](disks-and-images.md) §4 |
| **Checkpoints** | Saved machines: create, load, rename, delete | [Saving and resuming](saving-and-resuming.md) |
| **Debug** | Pause, step, breakpoints, registers, memory | [Debugger and logs](debugger.md) |
| **Logs** | See what each part of the machine does: table, timeline, sequence, pivot | [Logs](logs.md) |

### 7.1 System

![The System panel](images/panel-system.png)

- **MACHINE** lists the running machine's components (processor, memory,
  scheduler, screen, drives, serial ports, …); **EMULATOR** the emulator's
  own parts (checkpoints, the recorder, files, logs, the shell and the
  catalog of machines); **NETWORK** the simulated AppleTalk network. With
  no machine running, MACHINE says so.
- Expand a row with its arrow (or the arrow keys); press **Enter** or
  **F2** to edit or toggle the selected value. Read-only values cannot be
  edited.
- Right-click a row to **Copy path** or **Copy value**. The path is what
  you type in the [terminal](terminal.md) to reach the same value.
- Tick **Advanced** to show more detail. Under EMULATOR it adds the
  speed governor (`pacing`) and the CPU engines' settings (`predecode`,
  `jit`).
