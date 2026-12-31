---
name: headless-debug
description: >
  Interactive debugging of the Granny Smith emulator through the headless
  daemon's TCP shell: launch, the object-model shell grammar, breakpoints,
  logpoints, stepping, memory/disasm/find, Mac globals, screen, scheduler,
  checkpoints, devices and input, and the pitfalls that bite.
triggers:
  - single step
  - set a breakpoint
  - examine memory
  - examine registers
  - debug the boot
  - disassemble
  - gs-headless
  - daemon
  - logpoint
  - check global variable
  - object model
---

# Headless daemon debugging

The daemon exposes the emulator's shell on a TCP port. The shell is a typed
object-model REPL: every subsystem is a dotted path (`machine.cpu.pc`,
`machine.debug.breakpoints`, `machine.scheduler.run`). **The model is self-describing — when
this file and the daemon disagree, trust `objects` / `attributes` / `methods`
/ `help`.**

## Build and launch

```bash
# needs gcc, make, and binutils-m68k-linux-gnu (m68k-linux-gnu-as)
make -f Makefile.headless                       # -> build/headless/gs-headless
./build/headless/gs-headless --daemon --kill --speed=turbo --no-prompt \
    rom=tests/data/roms/plus-v3-4d1f8172.rom "fd=path/to/floppy.image" &
# wait for the line READY on stdout; PID file: /tmp/gs-headless-<port>.pid
```

- Test media lives in `tests/data/` (a copy of the private `gs-test-data`
  repo at the revision pinned in `tests/data-version`; `scripts/fetch-test-data.sh`).
  Large images ship as `.7z` — extract with `7z e -o<dir> <file>.7z`.
- CLI args: `rom=` (required), `model=` (e.g. `iicx`; the universal
  IIx/IIcx/SE/30 ROM otherwise boots as `se30`), `ram=<KB>`, `hd=` (repeatable),
  `cdrom=`, `fd=` / `fd0=` / `fd1=`, `drive=<bay>:<hd|cd>[:image]` (a drive in
  a bay named by its path, e.g. `drive=machine.scsi.bus.device[4]:hd:data.img`),
  `config=` (a whole configuration document: a JSON file, or JSON inline),
  `video_card=`, `slots=`, `monitor=`, `script=<file>` (Lua), `--var NAME=VAL`
  (`vars.NAME` in a script). `--help` lists them all.
- Flags: `--port=N` (default 6800), `--kill` (replace a daemon on that port:
  SIGTERM, then SIGKILL after 5 s; the daemon holds an flock on its PID file,
  so only a live daemon is signalled),
  `--no-prompt` (no status line after each reply), `--speed=turbo|paced|accelerated`
  (`max` = `turbo`), `--script-stdin`.
- The machine sits at the reset vector until you run it.
- Startup order: `script=` first, then `--script-stdin`, then the daemon. A
  `quit` in a script (or a failing `script=`) ends it there: the daemon prints
  `READY` and exits at once.
- More than 8 `hd=`, 1 `cdrom=`, 2 `fd=`, 16 `drive=` or 64 `--var` is an error.
- **Security:** the daemon binds 127.0.0.1 with no authentication. Any local
  process can run any statement as your user, host file reads and writes
  (`files.cp`, `checkpoint.save` to any path) included. While a client is
  served, the daemon's stdout *and* stderr go to it -- every line printed,
  logs and warnings too. Run it only where local users are trusted.
- Non-daemon `script=` runs keep free-running after the script ends: finish
  the script with `quit`.
- If the daemon never prints `READY`, the bind was blocked (sandbox) or the
  port is held by a stale daemon — try another `--port`, and launch from a
  standalone `.sh` rather than an inline multi-line background command.

## Talking to it

```bash
echo 'machine.cpu.pc' | nc -w 3 localhost 6800
printf 'machine.debug.step\nmachine.cpu.pc\n' | nc -w 3 localhost 6800
```

- Use `nc -w <secs>`; give long runs a long `-w`. **Disconnecting cancels an
  in-flight run** (within a second or two); half-closing (`nc -N`, `nc -q`)
  does not — the daemon keeps running and answering.
- Each statement runs the moment it is complete (newline, balanced braces),
  however the input is chunked; pipelined statements wait their turn. The
  daemon closes 500 ms after the client goes quiet with nothing running. An
  unclosed block at the end is reported (`error: incomplete chunk at end of
  input; not run`).
- During `machine.scheduler.run` the daemon prints `# running... N instructions`
  heartbeats; filter with `grep -v '^#'`.
- While a run is in flight, another connection accepts only `stop`,
  `machine.scheduler.stop`, `shell.interrupt` or `quit`; anything else gets
  `# busy: ...`. A `stop` also cancels a script loop around the run.
- Lua globals (`x = 5`, `function f() … end`) and aliases are daemon-global:
  they persist across connections.
- A command line prints its result as the tree formats it (hex for an
  address); a method that returns nothing prints nothing.

## Line grammar (full spec: `docs/internals/core/lua/lua.md`, "The terminal")

A line is either a **command line** (a tree path, a command word or `$alias`,
then argument-mode words or `= value`) or **Lua** (anything else).

```
machine.cpu.pc                          -- command line: bare path, read and print (hex)
machine.cpu.d0 = machine.cpu.pc + 4     -- typed write; RHS is a Lua expression
machine.scheduler.mode = turbo                  -- a bare word naming nothing is an enum label
machine.debug.disasm 0x408986 3                 -- argument mode: bare words are strings/numbers
machine.debug.breakpoints.add addr=($pc + 0x10) space=physical   -- (expr) is Lua; name=value
machine.boot model="plus" rom="${vars.ROM}"         -- "..." fills ${expr}
machine.debug.disasm(0x408986, 3)               -- Lua call (a method followed by `(`)
t0 = machine.cpu.instr_count            -- Lua: a global, kept across lines
print(F"pc=${machine.cpu.pc:08x} spent=${machine.cpu.instr_count - t0}")
assert(machine.cpu.pc ~= 0, "msg")
if machine.cpu.d0 == 0 then print("zero") end
for _, a in ipairs(machine.debug.find.str("Apple", 0x400000, 0x410000)) do print(("%08x"):format(a)) end
function where() return F"pc=${machine.cpu.pc:08x}" end
mac = dofile("tests/integration/lib/mac.lua")
```

- A Lua chunk that is not finished (`for i = 1, 3 do`) waits for more lines;
  a command line is always one line.
- Named arguments as a Lua table (`machine.debug.logpoints.add{addr = 0x400,
  message = "x"}`) are a Lua call, on a daemon line as in a script file; the
  command form takes `name=value` words
  (`machine.debug.logpoints.add addr=0x400 message=x`).
- Formats in `F"..."` and `"..."` arguments: `${x:d}`, `${x:08x}`, `${x:5d}`,
  `${x:s}` (a `string.format` spec, `%` optional).
- Library: `gs.try(fn, fallback)`, `gs.ok(fn)`, `gs.str(v)`, `#list`,
  `gs.contains`, `gs.hex(v, w)`, `gs.fmt(path)` (an attribute's text, hex
  kept). Lists read from the tree are 1-based; path indices (`drive[0]`)
  are the tree's. A tree error is a Lua error; an uncaught one aborts.
- Map results: `catalog.profile("se30").capabilities.mmu.kind`. Methods need
  a call before a key: `machine.debug.frame().regs.pc`, not `machine.debug.frame.regs`.
- Built-in aliases: `$pc $sr $ccr $sp $ssp $usp $msp $vbr $d0..$d7 $a0..$a7`, plus
  `$fp0..$fp7 $fpcr $fpsr $fpiar` when the CPU has an FPU. `shell.alias.list` shows
  all. In Lua lines `$pc` reads the alias's value.
- A Lua proxy (`d = machine.floppy.drive[0]`) holds the path, so it survives
  `machine.boot`.

## Introspection

```
objects                        # root: machine checkpoint pacing predecode jit recorder files log shell catalog appletalk
objects machine                # this machine's objects: a Plus has interrupt_router board scheduler cpu memory rom via1 debug serial rtc input floppy scsi screen ...
attributes machine.cpu
methods machine.debug
help machine.debug.disasm
```

## Execution control

```
machine.scheduler.run 1000000          # run N instructions (or until a breakpoint / stop)
machine.scheduler.run                  # unbounded
machine.scheduler.stop                 # from a second connection
machine.debug.step                     # one instruction
machine.debug.step 100
machine.cpu.instr_count
pacing.mode                    # turbo | paced | accelerated (writable; also machine.scheduler.mode)
machine.reset                  # warm reset: keeps RAM, PRAM/NVRAM, the clock and media
machine.restart                # power cycle: RAM cold, nothing rebuilt (PRAM/NVRAM, clock, media kept)
machine.boot model="iicx" rom="tests/data/roms/iix-iicx-se30-97221136.rom" ram=8192   # a new machine; media go with the old one
```

- `machine.debug.step N` runs exactly N instructions, at every speed. It runs
  through the frame loop as `machine.scheduler.run N` does: VBL and VIA timers
  keep running and `Ticks` moves.
- `machine.scheduler.run N` is a stretch of guest time N instruction slots long. It
  retires fewer than N when the guest sits in `STOP` or waits on I/O, and its end
  rounds to a whole cycle in accelerated mode; use `machine.debug.step N` for an
  exact count.
- `machine.boot` is a complete document: `model=` and `rom=` are required,
  and every other field defaults per model.
- Runs are deterministic at `--speed=turbo`: the same command sequence gives
  the same instruction counts, registers and screen checksum.

## Breakpoints

```
machine.debug.breakpoints.add 0x408988                          # returns the entry (note its id)
machine.debug.breakpoints.add 0x408988 "machine.cpu.d0 == 0"    # conditional
machine.debug.breakpoints.add 0x40802A14 "" "physical"          # physical address space
machine.debug.breakpoints.entries                               # table of all
machine.debug.breakpoints[0].hit_count
machine.debug.breakpoints[0].remove
machine.debug.breakpoints.clear
```

- A hit prints `breakpoint hit at $XXXXXXXX` when the run stops.
  Running again resumes past the current breakpoint.
- Ids are never reused; take them from the `add` result. Adding an address
  that already has a breakpoint returns that entry (with the new condition).
- In a command line a method followed by `(` is a Lua call, so
  `machine.debug.breakpoints.add ($pc + 4)` is not argument mode: name the
  argument (`addr=($pc + 4)`) or write the Lua call.
- Conditions fire on transient values; confirm with a second register if it matters.

## Logpoints (log without stopping)

```
machine.debug.logpoints.add addr=0x408988 message="pc=${machine.cpu.pc}"
machine.debug.logpoints.add addr=0x16A width=l mode=write message="Ticks=${value:08x}"
machine.debug.logpoints.add addr=0x160 end=0x170 mode=rw
machine.debug.logpoints.add addr=0x16A mode=write value=0x2800 message="hit"
machine.debug.logpoints.entries
machine.debug.logpoints.clear
```

- Args: `addr` (required), `mode` = `pc` (default) / `read` / `write` / `rw`,
  `width` = `b`/`w`/`l`, `end`, `value` (fire only on this value), `space`
  = `logical`/`physical`, `message`, `level`, `name` (the event name),
  `kind` = `instant`/`state`/`counter` with `field`, `fields={k="template"}`,
  `sample` (every n-th hit), `call=true` (a pc logpoint becomes a span to
  the return).
- `message` is evaluated each time the logpoint fires; `$value`, `$addr` and
  `$size` are bound for memory modes.
- **Level gating:** the default `level=0` always prints. A `level=N` logpoint
  prints only when class `logpoint` is at N or more:
  `log.set class=logpoint level=5`. Each record is an event of class
  `logpoint` whose source is the logpoint's entry.
- Memory logpoints see CPU accesses only (including device registers), not DMA.

## Memory, disassembly, search

```
machine.memory.peek.l 0x400            # .b .w .l
machine.memory.peek.bytes 0x40a714 8   # up to 4096 bytes
machine.memory.poke.l 0x10000 0xdeadbeef
machine.memory.dump 0x100 32           # hex + ASCII
machine.memory.read_cstring 0x40a714
machine.memory.translate 0x400         # MMU translation of a logical address
machine.debug.disasm                           # 16 instructions from PC
machine.debug.disasm 5
machine.debug.disasm 0x408986 3
machine.debug.find.str "Apple" 0x400000 0x410000     # [start, end) - end is exclusive
machine.debug.find.long 0x4170706c 0x400000 0x410000
machine.debug.find.word 0x4e75 0x408980 0x408990
machine.debug.find.bytes "4e 75" 0x408980 0x408990   # space-separated 2-digit hex
```

- The inspection commands never fault the guest or crash the daemon.
  Unmapped reads return `0xff...`, and writes to ROM or unmapped pages are
  dropped. Peeking a device register still has its side effects (FIFOs,
  clear-on-read).
- `find.*` returns every match as a list. Without a range it scans the
  whole address space, which is slow.

## Crash hunting

```
machine.debug.exceptions                       # last 256 exceptions (vector, pc, sr, fault addr)
machine.debug.exceptions filter=1              # hide routine traps/IRQs
f = machine.debug.frame()                      # regs + 32 disasm rows + MMU translation (= machine.cpu.frame)
machine.dsp.frame{count = 8}           # the same map for the AV DSP3210 (any aux core)
f.regs.pc
machine.cpu.mmu                        # tc crp srp tt0 tt1 mmusr enabled (68030)
machine.interrupt_router.pending          # the raw source bitmap (OSS/AMIC/GC/Heathrow boards: the chip routes)
machine.ipl
```

## MMU

The same five methods on every MMU kind (68030, 68040, PowerPC 601/604, the
Lisa's segment MMU); `supervisor` defaults to the CPU's current state.

```
machine.cpu.mmu.translate 0x40800000   # {phys, valid, via, access}
machine.cpu.mmu.walk 0x11004000        # + steps: TT/BAT/segment, root, each table level / PTE group
machine.cpu.mmu.walk(0x2000, false)    # the user root
machine.cpu.mmu.map                    # mapped runs {start, size, phys, via, access}, 512 at most
machine.cpu.mmu.map 0 0x10000000 supervisor=false
machine.cpu.mmu.descriptor 0x40800050 4        # 68030 short descriptors (long: add "long")
machine.cpu.mmu.descriptor 0x7fcc00 4 root     # 68040: root / pointer / page
machine.cpu.mmu.descriptor 0x4e0000 8          # PowerPC: one PTE group, with each entry's `ea`
machine.cpu.mmu.peek 0x2000 4 physical
```

- Each step is `{step, outcome, ...}`; `outcome` is miss / next / hit / fault
  and a fault carries `reason`. The last step is where the walk ended:
  `w = machine.cpu.mmu.walk(a)` then `w.steps[#w.steps]`.
- The walk never sets U/M (68K) or R/C (PowerPC) bits; it is safe mid-boot.
- PowerPC: translate / walk / map / peek follow the live MSR[IR]/MSR[DR].
  Stopped in real mode (nanokernel, an exception vector), a logical address
  IS physical: answers carry `translation = "off"`, `map` is one identity
  run, and `peek` reads physical memory. For the OS's view stop where
  translation is on, or use `machine.debug.mac.globals` for low memory.
- Field reference: `docs/internals/core/debug/debug_mmu.md`.

## Mac OS globals and traps

```
machine.debug.mac.globals.read "Ticks"         # 1/2/4-byte globals come back as ints
machine.debug.mac.globals.read "KeyMap"        # bigger ones as bytes: # = 16
machine.debug.mac.globals.address "MBState"
machine.debug.mac.globals.write "MBState" 0x80  # 1/2/4-byte globals only
machine.debug.mac.globals.list
machine.debug.mac.atrap 0xa05d                 # -> _SwapMMUMode
machine.debug.mac.active                       # do these apply here?
machine.debug.mac.mode = "on"                  # auto (default) | on | off
```

On a Lisa running its own system (LOS, Xenix) `machine.debug.mac.mode` "auto"
turns these off: `machine.debug.mac.*` refuses, and the disassembler shows a line-A
word as `LINEA $Axxx` rather than a Macintosh trap name. Under MacWorks
(ROMBase and the line-A vector point at the Mac ROM image it loaded) they
apply as on a Macintosh.

Region markers (`ScrapEnd`, ...) have no size: use `address` and peek.

## Screen

```
machine.screen.save "/tmp/now.png"          # .png only
machine.screen.checksum                     # an integer hash of the framebuffer
machine.screen.checksum 0 0 100 100         # top left bottom right
machine.screen.matches "ref.png"            # true/false, silent: use this in loops
machine.screen.match "ref.png"              # prints MATCH OK/FAILED
machine.screen.match_or_save "ref.png" "/tmp/actual.png"   # writes actual on mismatch
print(machine.screen.source)                # the selected display's framebuffer, e.g. machine.board.display.framebuffer
print(machine.screen.source.width)          # its width height depth stride format par_w par_h (Lua reads through)
```

## Logging

```
log.set class=scsi_bus level=3                  # one class
log.set role=scsi_controller level=3            # that part on any model
log.set path=machine.scsi level=3               # every class under a path
log.set class=via6522 level=4 file=tmp/via.jsonl format=jsonl stdout=false
log.set class=via6522 level=inherit             # back to its role's level
log.filter machine.via1                         # only that VIA's records
log.levels                                      # the gates with a setting
log.levels true                                 # every gate: classes, role, level
log.events                                      # every declared event and its fields
```

Levels: 0 error, 1 warning, 2 state change, 3 one record per transaction,
4+ detail. Console lines read `[class path] level text`; a JSON-lines file
has one object per record (`t`, `i`, `pc`, `src`, `cls`, `ev`, `lv`, `span`,
`parent`, and `f` fields or `msg`).

## Checkpoints

```
checkpoint.save "/tmp/a.gscp"
checkpoint.load "/tmp/a.gscp"
```

A checkpoint carries its machine: loading one saved on another model builds
that model in place of the running one. A checkpoint that cannot be restored
(one saved by another version of the emulator, say) is refused with a
message, and the running machine is left as it was.
`checkpoint.was_running` says whether the machine was running when the
restored checkpoint was saved; a load leaves it stopped.

`checkpoint.load` drops all breakpoints and logpoints. Logpoints of every
kind, memory ones included, added after a load fire (checked on the Plus
and the Lisa, RAM and the Lisa's MMU latches).

## Devices and input

```
machine.id                                  # plus, se30, iicx, ...
machine.ram                                 # KB
machine.nubus.slot[9].card.id               # what a slot seats, e.g. mdc_8_24 on a IIcx (also .card.declrom.path / .crc)
catalog.profile "se30"                      # static model description
machine.rom.identify "tests/data/roms/plus-v3-4d1f8172.rom"
files.create "/tmp/blank.dsk" "floppy" "800K"   # a blank image (won't overwrite); inserts nothing
machine.floppy.drive[0].insert "/tmp/blank.dsk"  # a drive is a bay: insert / eject
machine.floppy.drive[0].eject
files.create "/tmp/disk.img" "hd" "40M"
machine.scsi.bus.device[0].insert "/tmp/disk.img"   # the SCSI bay at ID 0
machine.scsi.bus.device[0]                      # label position type vendor product present image ...
machine.scsi.bus.phase
machine.via1                                # ifr ier acr pcr sr, .port_a/.port_b
machine.rtc.pram.peek 0x10                  # peek poke dump snapshot restore
# machine.input is the keyboard-and-mouse path on EVERY machine (a Plus's VIA
# keyboard, a Lisa's COPS); only its label says what the machine has
# (machine.input.meta.label: "ADB" | "COPS" | "Keyboard & Mouse").
machine.input.mouse.move 100 100
machine.input.mouse.click true                # press; the default is press too
machine.input.mouse.click false               # release
machine.input.keyboard.press "Return"         # names: return space esc tab delete up down left right command shift option control capslock
machine.input.keyboard.press "a"              # single characters work
machine.input.keyboard.press 0x2E             # ADB keycode
machine.input.keyboard.down "Command"         # chords: down, press, up
machine.input.keyboard.up "Command"
machine.input.keyboard.type "hello\n"         # short line, US layout
```

For guest-paced input, `mac = dofile("tests/integration/lib/mac.lua")` and use
`mac.click(x, y)`, `mac.double_click`, `mac.run_ticks(n)`,
`mac.wait_match(png, ceiling, step)`, `mac.wait_stable(ceiling)` and
`mac.wait_global(name, want, ceiling)`.

## Disk images and files (VFS)

```
files.identify "tests/data/systems/System_6_0_5.dsk"
files.ls "tests/data/systems/System_6_0_5.dsk/partition1/System Folder/Finder/rsrc/"
files.cat ".../Finder/rsrc/vers/1.info"      # {"name":"","attrs":["purgeable"],"size":50}
files.cp ".../Finder/rsrc/CODE/1" "/tmp/code1.bin"
files.cp ".../Finder/rsrc/" "/tmp/finder-rsrc/" recursive=true
```

A file's resource fork appears as `<file>/rsrc/<TYPE>/<id>`, each with a
`<id>.info` sidecar; the whole fork is at `<file>/rsrc/_raw`. Use `files.cp`
rather than `files.cat` for binary data.

## Pitfalls

- A C-level `assert()` kills the daemon without a word to the client. If
  replies stop, check `kill -0 $(cat /tmp/gs-headless-6800.pid)`.
- A bare path is not a statement inside a `script=` file (it is Lua); use
  `print(F"${...}")` to print.
- A breakpoint or pc logpoint on the **first instruction of an exception or
  interrupt handler** mostly does not fire. On a Plus, `0x8d96`, the level-1
  vector target, fired 2 times where the next instruction fired 65. Put it on
  the handler's second instruction.
- `machine.serial.a.sent()` keeps **64 KB** of what the guest transmitted since
  the last drain and drops the rest (`sent_dropped` counts). A probe that
  drains every few billion instructions sees the console "stop" mid-line
  while the guest is fine; drain every 20 M or so, as `nt_ldr` does.

## See also

- `disasm-tool` skill: static disassembly of ROMs and binaries.
- `docs/internals/core/lua/lua.md`, `docs/internals/core/object/object-model.md`, `docs/internals/core/debug/log.md`.
- Working examples: `tests/integration/object-debug`, `object-logpoint`,
  `object-expr`, `shell-terminal`, `boot-config`, and `lib/mac.lua`.
