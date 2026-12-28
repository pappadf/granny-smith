-- One machine of the debugger-instrument comparison (run.sh): the same
-- commands from the same checkpoint, once with no instrument and once per
-- kind of one, each run ending in a checkpoint of its own.
local START = F"${vars.OUT}-start.gs"
local RUN = 10000000

machine.boot{model = vars.MODEL, ram = tonumber(vars.RAM), rom = vars.ROM}
-- Pinned after the boot, which seeds it from the host clock
find{role = "rtc"}[1].time = 3000000000
machine.scheduler.run(tonumber(vars.BEFORE))
assert(checkpoint.save(START), "the starting checkpoint saves")

-- An instruction this code executes often, for the instruments that are hit
local seen, hot, hot_n = {}, nil, 0
for _ = 1, 5000 do
    machine.debug.step(1)
    local pc = machine.cpu.pc
    seen[pc] = (seen[pc] or 0) + 1
    if seen[pc] > hot_n then hot, hot_n = pc, seen[pc] end
end
checkpoint.load(START)

-- The logpoints below record nothing (their level is above the class's), so
-- what runs is the check at each instruction or access.
log.set{class = "logpoint", level = 1}
local dbg = machine.debug
_G.inert_calls = 0
local NEVER = 0x10000000 -- a physical page past the end of memory
local trials = {
    {"none"},
    -- Never hit
    {"breakpoint", function() dbg.breakpoints.add(0x4) end, 0},
    {"pc-logpoint", function() return dbg.logpoints.add{addr = 0x4, level = 5, message = "never"} end, 0},
    {"write-logpoint",
        function() return dbg.logpoints.add{addr = NEVER, mode = "write", space = "physical", level = 5, message = "never"} end, 0},
    {"watchpoint", function() return dbg.watchpoints.add{addr = NEVER, mode = "rw", space = "physical"} end, 0},
    -- Hit
    {"condition", function() return dbg.breakpoints.add(hot, "(function() inert_calls = inert_calls + 1 return false end)()") end},
    {"hot-logpoint", function() return dbg.logpoints.add{addr = hot, level = 5, message = "hot"} end, 1},
    {"every-logpoint",
        function() return dbg.logpoints.add{addr = 0, ["end"] = 0xFFFFFFFF, level = 5, message = "all"} end, RUN},
    {"ram-logpoint", -- every access to the RAM
        function() return dbg.logpoints.add{addr = 0, ["end"] = tonumber(vars.RAM) * 1024 - 1, mode = "rw", space = "physical", level = 5, message = "ram"} end, 1},
}

local kinds, pc_none = {}, nil
for _, t in ipairs(trials) do
    local kind, arm, least = t[1], t[2], t[3]
    checkpoint.load(START)
    local lp = arm and arm()
    -- A step of a few slots, some of whose instructions fold, and a long run
    dbg.step(3)
    local pc3 = machine.cpu.pc
    pc_none = pc_none or pc3
    assert(pc3 == pc_none, F"${kind}: a 3-slot step ends at ${pc3:08x}, not at ${pc_none:08x}")
    machine.scheduler.run(RUN)
    local hits = lp and lp.hit_count or 0
    if least then
        assert(least == 0 and hits == 0 or least > 0 and hits >= least, F"${kind}: ${hits} hits")
    end
    echo(F"trial ${kind}: pc=${machine.cpu.pc:08x} instr=${machine.cpu.instr_count} hits=${hits}")
    if kind == "condition" then
        assert(inert_calls > 0, "the condition ran")
        echo(F"trial ${kind}: evaluated ${inert_calls} times")
    elseif kind == "hot-logpoint" then
        assert(hits == inert_calls, F"the logpoint and the condition on one address agree: ${hits}, ${inert_calls}")
    end
    dbg.breakpoints.clear()
    dbg.logpoints.clear()
    dbg.watchpoints.clear()
    assert(checkpoint.save(F"${vars.OUT}-${kind}.gs"), "saves")
    if kind ~= "none" then table.insert(kinds, kind) end
end

-- A hit stops the machine at the address, before its instruction, however the
-- run got there; and resuming runs on to the next one.
checkpoint.load(START)
local bp = dbg.breakpoints.add(hot)
for n = 1, 5 do
    machine.scheduler.run(RUN)
    assert(machine.cpu.pc == hot and bp.hit_count == n, F"stop ${n}: at ${machine.cpu.pc:08x}, ${bp.hit_count} hits")
end
dbg.breakpoints.clear()

-- A watchpoint stops right after the instruction that made the access: the
-- one before the PC is a load or a store (opcodes 31 to 55).
checkpoint.load(START)
local wp = dbg.watchpoints.add{addr = 0, ["end"] = tonumber(vars.RAM) * 1024 - 1, mode = "rw", space = "physical"}
for n = 1, 20 do
    local before = wp.hit_count
    machine.scheduler.run(RUN)
    assert(wp.hit_count > before, F"watch stop ${n}: no hit")
    local op = machine.cpu.mmu.peek(machine.cpu.pc - 4, 4) >> 26
    assert(op >= 31 and op <= 55, F"watch stop ${n}: at ${machine.cpu.pc:08x}, after opcode ${op}")
end

echo("kinds " .. table.concat(kinds, " "))
quit()
