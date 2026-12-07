# Debugger and logs

For the curious and for software developers: Granny Smith can stop the
emulated processor, show what it is doing, and step through it one
instruction at a time. The **Logs** panel shows what the emulated hardware
is doing behind the scenes.

## 1. The Debug panel

![The Debug panel with a paused IIci](images/panel-debug.png)

The panel's header has the debug controls:

| Control | Does |
|---|---|
| **Pause** / **Continue** | Stop the processor, or let it run on |
| **Step Into** | Execute one instruction, entering subroutines and traps |
| **Stop** | Stop the machine |
| **Restart** | Restart the machine |

The right side lists the **disassembly** around the current instruction,
which is highlighted; the header line shows the model and the program
counter (logical and physical address). The disassembly appears only while
the machine is paused.

## 2. Sections

The left side has collapsible sections:

| Section | Shows |
|---|---|
| **Registers** (Control) | The processor registers: PC, status register, stack pointers, data and address registers on 68K; the PowerPC registers on Power Macs |
| **FPU** | The floating-point registers, on machines that have an FPU |
| **Memory** | A hex and text view of memory at an address you enter, by logical or physical address (on a Lisa, logical addresses in the context you choose, shared with the MMU section) |
| **MMU** | On machines with a memory-management unit: its **State**, the address **Map**, the translation **Descriptors**, and **Translate** (look up one address), for supervisor or user mode. **State** keeps updating while the machine runs. On a Lisa, choose one of the MMU's four contexts instead (**0 OS** is the operating system's, **1**–**3** user programs'; **Now** is whichever the processor uses, and a dot marks the one selected for user programs); **Translate** can show one address in **All four contexts** at once |
| **Breakpoints** | Stop when the processor reaches an address. Click **+** to add one, optionally with a condition — an expression such as `machine.cpu.d0 == 0`, so it stops only when that is true. A condition that is not a valid expression is refused, with the reason |
| **Watchpoints** | Stop when memory at an address is read or written. Click **+** to add one |
| **Call stack** | The chain of subroutine calls leading to the current instruction |

## 3. From the terminal

The same functions are available as commands, with more options:

```
stop                      pause the machine
step                      run one instruction (step 100: a hundred)
disasm                    disassemble from the current instruction
run                       continue
```

`help debug` lists breakpoints, logpoints (print a message when an address
is reached, without stopping), watchpoints and memory search.

## 4. The Logs panel

The emulator can report in detail what each part of the emulated hardware
is doing: the SCSI bus, the floppy controller, the video, the network,
and so on. Each part is quiet until you turn it up.

1. Click **Levels** and set a level for a part. **Classes** lists each
   kind of chip or device (`scsi_bus`, `via6522`, `swim`); **Roles** sets
   the same part on any model at once (`scsi_controller` is the 5380 on a
   Plus and the 53C96 on a Quadra); **Path** sets everything under a place
   in the machine (`machine.scsi`). Level 0 reports only errors, 1
   warnings, 2 state changes, 3 one record per command or transaction,
   4 and up every byte. From the terminal:
   `log.set class=scsi_bus level=3`, `log.set role=scsi_controller level=3`.
2. Records appear in the **Table** as they happen, with the guest time,
   the part that sent them and their level. Filter by class, source, event,
   level or text; choose one event (`cmd`) and its fields become columns.
   **pause** holds the table still while records go on collecting.
3. The **Timeline** draws the records as lanes over guest time: one lane
   per part, commands as bars, states as runs, counters as graphs, and
   your clicks and key presses as markers; zoom with the wheel, drag to
   pan, and click **Live** to follow the newest again. The **Sequence**
   view draws who sent what to whom (a SCSI initiator and its targets,
   AppleTalk nodes) as a ladder, and the **Pivot** counts and sums records
   in a table or chart.
4. **Profile** loads a ready-made set of levels, logpoints and view rules
   for a question: `scsi-stack` shows each SCSI command under the guest
   call that issued it, `appletalk-stack` the AppleTalk layers. Load your
   own from a JSON file, and save the loaded one to edit it.
5. **Export** saves the records shown as CSV, JSON lines, or a Perfetto
   trace to open in <https://ui.perfetto.dev>. The Timeline, Sequence and
   Pivot export their charts as SVG or PNG.
6. **Clear** empties the store. The panel keeps up to 256 MB of records
   (change it under **Levels**, **Store**); beyond that it drops the
   oldest, but counts over the whole run stay in the Timeline and Pivot.

Logpoint records appear here too, each as an event named after the
logpoint. A part's records are also printed in the Terminal while its
**Terminal** box in **Levels** is ticked (the default; the same as
`log.set class=<name> stdout=true`); untick it to keep the Terminal for
commands.

High levels on busy parts (the processor, memory) produce a great deal of
output and slow the machine down; set them back to 0 when done.
