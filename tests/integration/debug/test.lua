-- Integration test: Debug tooling — `find` family, breakpoint entries,
-- the probes, disasm and step (the first test written in Lua).
--
-- `find.{str|bytes|word|long}` return a list of match addresses (a 1-based
-- Lua sequence); failures raise.  This script asserts on the typed results
-- and echoes stable markers that run.sh greps.

-- === find: introspection ================================================

-- methods("machine.debug.find") lists the four sub-command methods this script
-- exercises.
echo(table.concat(methods("machine.debug.find"), ", "))

-- === machine.debug.find.str: ASCII search =============================================

-- "Apple" appears in the Plus ROM (which is mirrored at 0x400000).
-- Restrict the scan to the primary mirror so the expected hit count is
-- stable.
local hits = machine.debug.find.str("Apple", 0x400000, 0x440000)
assert(#hits > 0, "machine.debug.find.str should locate 'Apple' in the ROM mirror")
echo(F"str-first=${hits[1]:08x}")
echo(F"str-count=${#hits}")

-- Bounded scan (start + count window).
local windowed = machine.debug.find.str("Apple", 0x400000, 0x400000 + 0x40000 - 1)
assert(#windowed == #hits, "windowed scan should see the same hits")

-- Empty pattern is a typed error, not a silent no-op.
assert(not gs.ok(function() return machine.debug.find.str("", 0x400000, 0x440000) end), "empty pattern must error")

-- === machine.debug.find.bytes: hex-byte-sequence search ===============================

-- Search for NOP (4E 71) in the mapped address range.
local nops = machine.debug.find.bytes("4E 71", 0x400000, 0x440000)
assert(#nops > 0, "machine.debug.find.bytes should hit 68K NOPs")
echo(F"nop-count=${#nops}")

-- Non-hex token is rejected.
assert(not gs.ok(function() return machine.debug.find.bytes("ZZ") end), "non-hex byte token must error")

-- === machine.debug.find.word / machine.debug.find.long: big-endian value search =====================

-- "Apple" begins with bytes 41 70 ('A','p'), so word 0x4170 hits where
-- "Apple" starts — same location the str test already asserts.
-- Probe a window pinned at the known str hit so the first word/long
-- match is exactly that address (0x4170 also occurs elsewhere in ROM).
local w = machine.debug.find.word(0x4170, hits[1], hits[1] + 3)
assert(w[1] == hits[1], "machine.debug.find.word should hit at the str offset")
echo(F"word-first=${w[1]:08x}")

local l = machine.debug.find.long(0x4170706C, hits[1], hits[1] + 7)
assert(l[1] == hits[1], "machine.debug.find.long should hit at the str offset")
echo(F"long-first=${l[1]:08x}")

-- Values exceeding 16 bits must be rejected — not silently truncated.
assert(not gs.ok(function() return machine.debug.find.word(0x10000, 0x400000, 0x440000) end), "16-bit overflow must error")

-- Backwards range is rejected.
assert(not gs.ok(function() return machine.debug.find.str("Apple", 0x500000, 0x400000) end), "backwards range must error")

-- === format specs in F"${expr:fmt}" =======================================
--
-- These exercises pin down the supported specs (decimal, hex,
-- width-padded hex, force-string) so we don't regress them.

echo(F"${0xab:x}")
echo(F"${0xab:08x}")
echo(F"[${0xab:8X}]")
echo(F"${0xab:d}")
echo(F"[${42:5d}]")
echo(F"${'hello':s}")
echo(F"fmt-marker[${0xab:08x}]")

-- === indexed-child access ===============================================
--
-- Reading an empty indexed slot raises (and aborts the script when not
-- caught); reading the index-less collection yields the entries list.

machine.debug.breakpoints.clear()
assert(not gs.ok(function() return machine.debug.breakpoints[42] end), "empty slot read must error")
assert(#machine.debug.breakpoints.entries == 0, "cleared collection reads as empty list")

-- === breakpoint entries: dedupe, enumerate, enable, remove ==============
--
-- What web2's Breakpoints panel relies on.  Ids are stable and never
-- reused, so a list is walked with meta.indices, never with count; a second
-- add at one address returns the existing entry; a disabled entry stays
-- listed but does not fire.

machine.debug.breakpoints.clear()
machine.debug.breakpoints.add(0x400100)
machine.debug.breakpoints.add(0x400100)
assert(machine.debug.breakpoints.count == 1, "a duplicate add must not stack")
machine.debug.breakpoints.add(0x400200)
assert(machine.debug.breakpoints.count == 2, "two addresses, two entries")
local first = machine.debug.breakpoints.meta.indices("entries")[1]
assert(machine.debug.breakpoints.entries[first].enabled == true, "enabled by default")
machine.debug.breakpoints.entries[first].remove()
assert(machine.debug.breakpoints.count == 1, "remove by id")
assert(#machine.debug.breakpoints.meta.indices("entries") == 1, "indices follow the removal")

-- A disabled breakpoint on a PC the ROM keeps passing does not fire;
-- re-enabled, it stops the machine there.
machine.debug.breakpoints.clear()
machine.scheduler.run(200000)
local loop_pc = machine.cpu.pc
machine.debug.breakpoints.add(loop_pc)
local bp = machine.debug.breakpoints.meta.indices("entries")[1]
machine.debug.breakpoints.entries[bp].enabled = false
machine.scheduler.run(200000)
assert(machine.debug.breakpoints.entries[bp].hit_count == 0, "a disabled breakpoint must not fire")
machine.debug.breakpoints.entries[bp].enabled = true
machine.scheduler.run(200000)
assert(machine.debug.breakpoints.entries[bp].hit_count == 1, "re-enabled, it fires")
assert(machine.cpu.pc == loop_pc, "and stops the machine at its address")
machine.debug.breakpoints.clear()
echo("bp-contract-ok")

-- === probes on an interrupt handler's first instruction ===============
--
-- The probes ran after each instruction, at the next PC, while a pending
-- interrupt was taken at the sprint's entry: the handler's first instruction
-- executed before any probe saw its address, so a breakpoint or PC logpoint
-- there almost never fired (#173).  The Plus ROM's level-1 autovector ($64)
-- is its VIA handler, entered at least once per VBL; Ticks counts the VBLs.
-- The ROM's RAM test runs for the first ~20 M instructions; the vector and
-- Ticks are live once it idles at the disk icon.
machine.debug.logpoints.clear()
machine.scheduler.run(25000000)
local lvl1 = machine.memory.peek.l(0x64)
assert(lvl1 >= 0x400000 and lvl1 < 0x420000, F"the level-1 vector points into the ROM (${lvl1:08x})")
local t0 = machine.debug.mac.globals.read("Ticks")
machine.debug.logpoints.add{addr = lvl1, message = "lvl1"}
machine.scheduler.run(1000000)
local vbls = machine.debug.mac.globals.read("Ticks") - t0
assert(vbls > 10, F"VBLs during the run (${vbls})")
local lp = machine.debug.logpoints.meta.indices("entries")[1]
local lp_hits = machine.debug.logpoints.entries[lp].hit_count
assert(lp_hits >= vbls, F"the handler's first instruction is probed on every entry (${lp_hits} hits, ${vbls} VBLs)")
machine.debug.logpoints.clear()
machine.debug.breakpoints.add(lvl1)
machine.scheduler.run(1000000)
assert(machine.cpu.pc == lvl1, "a breakpoint on the handler's first instruction stops there")
machine.debug.breakpoints.clear()
echo("irq-entry-probe-ok")

-- === setting the PC past a breakpoint ===================================
--
-- A breakpoint hit arms a one-shot skip so resuming runs the instruction it
-- stopped on.  Moving the PC past that instruction left the skip armed, and
-- it swallowed the next legitimate hit at the address (#474).  The Plus
-- ROM's delay loop at the disk icon is SUBQ.L #1,D0 ($4007BA) / BNE.S
-- ($4007BC): stop on the SUBQ, step the PC onto the BNE, and the next
-- iteration must stop on the SUBQ again before it executes (D0 unchanged).
local delay_subq, delay_bne = 0x4007BA, 0x4007BC
machine.debug.breakpoints.add(delay_subq)
machine.scheduler.run(2000000)
assert(machine.cpu.pc == delay_subq, F"stopped in the delay loop (${machine.cpu.pc:08x})")
machine.cpu.d0 = 100
machine.cpu.pc = delay_bne
machine.scheduler.run(100000)
assert(machine.cpu.pc == delay_subq, F"the next iteration stops at the breakpoint (${machine.cpu.pc:08x})")
assert(machine.cpu.d0 == 100, F"before the SUBQ runs (d0=${machine.cpu.d0})")
machine.debug.breakpoints.clear()
echo("pc-past-bp-ok")

-- === machine.debug.disasm with explicit address =================================
--
-- `machine.debug.disasm` accepts an optional starting address. The two-arg form
-- `disasm(addr, count)` lets you disassemble at an arbitrary address
-- without first moving PC. The address below is in the Plus ROM that
-- this test boots against.

machine.debug.disasm(0x400090, 3)

-- === machine.debug.step runs through the frame loop =============================
--
-- N stepped instructions must be N run ones: machine.debug.step arms the same budget
-- machine.scheduler.run does, so VBL pulses while stepping.  Before, stepping ran the
-- guest with the VBL line dead and the two diverged within a few frames.
-- 600000 Plus instructions span several
-- VBLs.  (Last in the script: it boots the machine again -- both runs must
-- start from the same constructed machine, instruction counter included, which
-- a machine.restart (a power cycle of the SAME machine) does not give.)

machine.boot{model = "plus", rom = "../../data/roms/plus-v3-4d1f8172.rom"}
machine.rtc.time = 3000000000
machine.scheduler.run(400000)
machine.debug.step(600000)
local step_pc = machine.cpu.pc
local step_n = machine.cpu.instr_count
machine.boot{model = "plus", rom = "../../data/roms/plus-v3-4d1f8172.rom"}
machine.rtc.time = 3000000000
machine.scheduler.run(400000)
machine.scheduler.run(600000)
assert(machine.cpu.instr_count == step_n, "same instruction count")
assert(machine.cpu.pc == step_pc, "machine.debug.step N must end where machine.scheduler.run N does")
echo("step-matches-run-ok")

-- A log file that cannot be opened reports fopen's own reason.  shell.run
-- prints the error and fails without ending this script.
local log_probe = gs.try(function() return shell.run("log.set class=m68000 file=/nonexistent-gs-dir/cpu.log") end, false)
echo("log-file-probe-done")

-- The active stack pointer is A7: in supervisor mode ssp reads (and writes)
-- it, not the stale shadow kept for the mode switch.
assert((machine.cpu.sr & 0x2000) ~= 0, "the Plus runs in supervisor mode here")
assert(machine.cpu.ssp == machine.cpu.a7, "ssp follows A7 in supervisor mode")
local saved_a7 = machine.cpu.a7
machine.cpu.a7 = saved_a7 - 8
assert(machine.cpu.ssp == saved_a7 - 8, "ssp reads a new A7")
machine.cpu.ssp = saved_a7 - 4
assert(machine.cpu.a7 == saved_a7 - 4, "writing ssp in supervisor mode moves A7")
machine.cpu.ssp = saved_a7
echo("ssp-follows-a7-ok")

-- === No ADB on a Plus (#415) ================================================

-- The Plus's keyboard hangs off the VIA and its mouse off the SCC/VIA: the
-- machine has no ADB transceiver, so no ADB object is in its tree.
assert(machine.id == "plus", "the harness booted a Plus")
assert(not gs.ok(function() return machine.adb end), "machine.adb must not resolve on a Plus")
assert(not gs.ok(function() return machine.adb_transceiver end), "no ADB transceiver on a Plus")
echo("plus-no-adb-ok")

-- peek.bytes returns the whole count up to its limit and refuses more,
-- rather than silently trimming the result.
assert(#machine.memory.peek.bytes(0, 0x10000, "physical") == 0x10000, "peek.bytes: 64 KB in one call")
assert(gs.try(function() return machine.memory.peek.bytes(0, 0x10001) end, "refused") == "refused",
       "peek.bytes: over the limit is an error")
echo("peek-bytes-limit-ok")

-- A logpoint template's literal `$` (#416 F): a `$` before neither a name
-- nor `{` is text; `${"$"}` writes one before a name.
local D = string.char(36) -- written out so the terminal grammar leaves it alone
assert(gs.expand("entry " .. D .. D .. "{addr:04x}", {addr = 0x1234}) == "entry " .. D .. "1234",
       "template: a $ before ${...} is literal")
assert(gs.expand("cost " .. D .. "5", {}) == "cost " .. D .. "5", "template: $5 is literal")
assert(gs.expand(D .. '{"' .. D .. '"}value=' .. D .. "value", {value = 5}) == D .. "value=0x5",
       "template: ${\"$\"} escapes a name")
echo("template-dollar-ok")

-- log.set truncate=true empties the file it sets; without it a file is
-- appended to.  (The machine above runs: a pc logpoint where it is writes lines.)
local trunc_path = "../../../build/log-truncate-test.log"
log.set{class = "logpoint", file = trunc_path, stdout = false, truncate = true}
local trunc_lp = machine.debug.logpoints.add{addr = machine.cpu.pc, message = "lp"}
machine.scheduler.run(200000)
log.set{class = "logpoint", file = "off"}
local trunc_a = files.path_size(trunc_path)
assert(trunc_a > 0, "the logpoint wrote lines")
log.set{class = "logpoint", file = trunc_path, stdout = false}
log.set{class = "logpoint", file = "off"}
assert(files.path_size(trunc_path) == trunc_a, "without truncate the file is kept")
log.set{class = "logpoint", file = trunc_path, stdout = false, truncate = true}
assert(files.path_size(trunc_path) == 0, "truncate=true empties the file")
log.set{class = "logpoint", file = "off"}
assert(not gs.try(function() return log.set{class = "logpoint", truncate = true} end, false),
       "truncate=true without file= is refused")
files.rm(trunc_path)
echo("log-truncate-ok")

quit()
