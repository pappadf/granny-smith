-- Past the ROM's RAM test, into its idle at the disk icon, where Ticks
-- advances once per VBL.
machine.scheduler.run(25000000)
local t0 = machine.debug.mac.globals.read("Ticks")
machine.scheduler.run(1000000)
assert(machine.debug.mac.globals.read("Ticks") > t0, "Ticks advances at the ROM's idle")

-- A write watchpoint on Ticks stops the machine long before the budget ends.
machine.debug.watchpoints.add{addr = 0x16A, mode = "write", width = "l"}
assert(machine.debug.watchpoints.count == 1, "one watchpoint")
assert(#machine.debug.logpoints.entries == 0, "a watchpoint is not listed as a logpoint")
local wid = machine.debug.watchpoints.meta.indices("entries")[1]
assert(machine.debug.watchpoints.entries[wid].mode == "write", "mode reads back")
assert(machine.debug.watchpoints.entries[wid].addr == 0x16A, "addr reads back")
assert(machine.debug.watchpoints.entries[wid].end_addr == 0x16D, "width=l widens to the longword")
assert(machine.debug.watchpoints.entries[wid].enabled, "enabled by default")
-- The two collections share one id counter: a watchpoint's id is no
-- logpoint child either.
assert(gs.try(function() return machine.debug.logpoints.entries[wid].addr end, -1) == -1, "a watchpoint id does not resolve under machine.debug.logpoints")

local i0 = machine.cpu.instr_count
machine.scheduler.run(5000000)
local ran = machine.cpu.instr_count - i0
assert(ran < 1000000, F"the machine stopped at the write, not at the budget (ran ${ran})")
assert(machine.debug.watchpoints.entries[wid].hit_count == 1, "one hit")

-- Resuming runs to the next write and stops again.
local i1 = machine.cpu.instr_count
machine.scheduler.run(5000000)
assert(machine.cpu.instr_count - i1 < 1000000, "stopped again at the next write")
assert(machine.debug.watchpoints.entries[wid].hit_count == 2, "two hits")

-- Disabled: kept, listed, and the machine runs the whole budget.
machine.debug.watchpoints.entries[wid].enabled = false
local i2 = machine.cpu.instr_count
machine.scheduler.run(2000000)
assert(machine.cpu.instr_count - i2 >= 1999000, "a disabled watchpoint does not stop the machine")
assert(machine.debug.watchpoints.entries[wid].hit_count == 2, "and does not count")
assert(machine.debug.watchpoints.count == 1, "still listed")

-- Removed: gone from the collection, and the machine runs freely.
machine.debug.watchpoints.entries[wid].remove()
assert(machine.debug.watchpoints.count == 0, "removed")
local i3 = machine.cpu.instr_count
machine.scheduler.run(2000000)
assert(machine.cpu.instr_count - i3 >= 1999000, "no watchpoint, no stop")

-- clear empties the collection and leaves the logpoints alone.
machine.debug.logpoints.add{addr = 0x16A, width = "l", mode = "write", message = "ticks"}
machine.debug.watchpoints.add{addr = 0x16A}
machine.debug.watchpoints.add{addr = 0x16E, mode = "rw"}
assert(machine.debug.watchpoints.count == 2, "two watchpoints")
machine.debug.watchpoints.clear()
assert(machine.debug.watchpoints.count == 0, "clear removed the watchpoints")
assert(#machine.debug.logpoints.entries == 1, "and kept the logpoint")
machine.debug.logpoints.clear()

echo("watchpoints-ok")
quit()
