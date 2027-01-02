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
| **Step Over** | On a subroutine call (`JSR`, `BSR`; on a Power Mac a branch that sets the link register, such as `bl` or `bctrl`), a Toolbox or OS trap (`_GetResource`), a `TRAP` or an `sc`, run until the instruction after it; on any other instruction, the same as **Step Into**. It stops sooner at any breakpoint the call reaches |
| **Stop** | Stop the machine |
| **Restart** | Restart the machine |

The right side lists the **disassembly** around the current instruction,
which is highlighted; the header line shows the model and the program
counter (logical and physical address). The disassembly appears only while
the machine is paused; while it runs, the header line shows the program
counter, updated four times a second.

## 2. Sections

The left side has collapsible sections:

| Section | Shows |
|---|---|
| **Registers** (Control) | The processor registers: PC, status register, stack pointers, data and address registers on 68K; the PowerPC registers on Power Macs |
| **FPU** | The floating-point registers, on machines that have an FPU |
| **Memory** | A hex and text view of memory at an address you enter, by logical or physical address (on a Lisa, logical addresses in the context you choose, shared with the MMU section) |
| **MMU** | On machines with a memory-management unit: its **State**, the address **Map**, the translation **Descriptors**, and **Translate** (look up one address), for supervisor or user mode. **State** keeps updating while the machine runs. On a Lisa, choose one of the MMU's four contexts instead (**0 OS** is the operating system's, **1**–**3** user programs'; **Now** is whichever the processor uses, and a dot marks the one selected for user programs); **Translate** can show one address in **All four contexts** at once |
| **Breakpoints** | Stop when the processor reaches an address. Click **+** to add one, optionally with a condition — an expression such as `machine.cpu.d0 == 0`, so it stops only when that is true. A condition that is not a valid expression is refused, with the reason; one that fails when it is evaluated (a name that does not exist, say) stops the machine, and the Terminal says why |
| **Watchpoints** | Stop when memory at an address is read or written. Click **+** to add one |
| **Call stack** | The chain of subroutine calls leading to the current instruction |
| **DSP** | On the Quadra 840AV and Centris 660AV, the DSP3210 signal processor beside the main processor: its state, registers and disassembly |

**What they cost.** A breakpoint slows the machine only at its own address: each time the processor gets
there the debugger looks at it, and evaluates the condition if there is one. Everything else runs at full
speed, so a breakpoint that is never reached costs nothing you would notice. A condition on an address that
runs hundreds of thousands of times a second does show; if you can, put the breakpoint somewhere rarer. A
watchpoint slows the accesses to the 4 KB pages it covers, not the rest.

A breakpoint does not change what the Mac does either: until it stops, the machine runs through the same
instructions, at the same emulated time, as it would without it.

## 3. From the terminal

The same functions are available as commands, with more options:

```
stop                      pause the machine
step                      run one instruction (step 100: a hundred)
disasm                    disassemble from the current instruction
run                       continue
```

`help machine.debug` lists breakpoints, logpoints (make a record when an address
is reached or accessed, without stopping: [Logs](logs.md) §12), watchpoints and
memory search.

## 4. The Logs panel

The emulator can report in detail what each part of the emulated hardware
is doing: the SCSI bus, the floppy controller, the network, and so on.
Each part is quiet until you raise its level (**Levels…** in the Logs
panel, or `log.set class=scsi_bus level=3` in the Terminal). The records
collect in the **Logs** panel, which shows them as a table, a timeline, a
sequence ladder and a pivot table, and exports them.

[Logs](logs.md) describes all of it: step-by-step tasks, classes, roles
and levels, the four views, profiles, logpoints, exports, the store, alerts
and troubleshooting.
