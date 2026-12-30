-- One machine of the debugger-instrument comparison (run.sh): the same
-- commands from the same checkpoint, once with no instrument and once per
-- kind of one, each run ending in a checkpoint of its own.
local START = F"${vars.OUT}-start.gs"
local RUN = tonumber(vars.RUN)

machine.boot{model = vars.MODEL, ram = tonumber(vars.RAM), rom = vars.ROM}
local PPC = gs.try(function() return machine.cpu.msr end) ~= nil
-- Pinned after the boot, which seeds it from the host clock
find{role = "rtc"}[1].time = 3000000000
if vars.DISK ~= "" then -- the A/UX hard disk, and a PRAM that starts it (tests/bench/iici-aux.lua)
    machine.rtc.pram.validate()
    machine.rtc.pram.poke(0x56, gs.bytes(0x001f838600000000, 8))
    machine.attach_hd(vars.DISK, 0)
end
machine.scheduler.run(tonumber(vars.BEFORE))
assert(vars.DISK == "" or machine.cpu.mmu.enabled, "A/UX has turned translation on")
assert(checkpoint.save(START), "the starting checkpoint saves")

-- An instruction this code executes often, for the instruments that are hit
local seen, hot, hot_n = {}, nil, 0
for _ = 1, 5000 do
    machine.debug.step(1)
    local pc = machine.cpu.pc
    seen[pc] = (seen[pc] or 0) + 1
    if seen[pc] > hot_n then hot, hot_n = pc, seen[pc] end
end
-- And one it executes now and then, whose return address a call span awaits
local rare, rare_n = nil, math.huge
for pc, n in pairs(seen) do
    if n > 1 and (n < rare_n or n == rare_n and pc < rare) then rare, rare_n = pc, n end
end
-- The hot one's physical address, in the CPU state it runs in
checkpoint.load(START)
machine.debug.breakpoints.add(hot)
machine.scheduler.run(RUN)
assert(machine.cpu.pc == hot, "the hot instruction runs")
local xlate = gs.try(function() return machine.cpu.mmu.translate(hot, {fetch = true}) end)
local hot_phys = xlate and xlate.phys or hot
machine.debug.breakpoints.clear()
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
    {"physical-condition", function()
        return dbg.breakpoints.add(hot_phys, "(function() inert_calls = inert_calls + 1 return false end)()", "physical")
    end},
    {"call-logpoint", function() return dbg.logpoints.add{addr = rare, call = true, level = 1, message = "call"} end, 1},
    {"hot-logpoint", function() return dbg.logpoints.add{addr = hot, level = 5, message = "hot"} end, 1},
    {"every-logpoint",
        function() return dbg.logpoints.add{addr = 0, ["end"] = 0xFFFFFFFF, level = 5, message = "all"} end, 1},
    vars.RAM_LOGPOINT == "no" and {} or {"ram-logpoint", -- every access to the RAM
        function() return dbg.logpoints.add{addr = 0, ["end"] = tonumber(vars.RAM) * 1024 - 1, mode = "rw", space = "physical", level = 5, message = "ram"} end, 1},
}

local kinds, pc_none, cond_calls = {}, nil, 0
for _, t in ipairs(trials) do if t[1] then
    local kind, arm, least = t[1], t[2], t[3]
    checkpoint.load(START)
    inert_calls = 0
    local lp = arm and arm()
    -- A step of a few slots, some of whose instructions fold, and a long run
    dbg.step(3)
    local pc3, instr3 = machine.cpu.pc, machine.cpu.instr_count
    pc_none = pc_none or pc3
    assert(pc3 == pc_none, F"${kind}: a 3-slot step ends at ${pc3:08x}, not at ${pc_none:08x}")
    machine.scheduler.run(RUN)
    local hits = lp and lp.hit_count or 0
    if least then
        assert(least == 0 and hits == 0 or least > 0 and hits >= least, F"${kind}: ${hits} hits")
    end
    echo(F"trial ${kind}: pc=${machine.cpu.pc:08x} instr=${machine.cpu.instr_count} hits=${hits}")
    if kind == "every-logpoint" then -- (an interrupted instruction is probed again)
        assert(hits >= machine.cpu.instr_count - instr3, F"${kind}: ${hits} hits, fewer than the instructions run")
    end
    if kind == "condition" or kind == "physical-condition" then
        assert(inert_calls > 0, "the condition ran")
        echo(F"trial ${kind}: evaluated ${inert_calls} times")
    elseif kind == "hot-logpoint" then
        assert(hits == cond_calls, F"the logpoint and the condition on one address agree: ${hits}, ${cond_calls}")
    end
    if kind == "condition" then cond_calls = inert_calls end
    if kind == "physical-condition" then
        assert(inert_calls >= cond_calls, F"by physical address: ${inert_calls} evaluations, ${cond_calls} by logical")
    end
    dbg.breakpoints.clear()
    dbg.logpoints.clear()
    dbg.watchpoints.clear()
    assert(checkpoint.save(F"${vars.OUT}-${kind}.gs"), "saves")
    if kind ~= "none" then table.insert(kinds, kind) end
end end

-- A hit stops the machine at the address, before its instruction, however the
-- run got there; and resuming runs on to the next one.
checkpoint.load(START)
local bp = dbg.breakpoints.add(hot)
for n = 1, 5 do
    machine.scheduler.run(RUN)
    assert(machine.cpu.pc == hot and bp.hit_count == n, F"stop ${n}: at ${machine.cpu.pc:08x}, ${bp.hit_count} hits")
end
dbg.breakpoints.clear()

-- Exactly once per execution: a logpoint on every address counts what each
-- instruction ran, and then a logpoint on each of those addresses alone must
-- count the same.
checkpoint.load(START)
local ran, addrs = {}, {}
_G.inert_ran = function()
    local pc = machine.cpu.pc
    if not ran[pc] then ran[pc] = 0; table.insert(addrs, pc) end
    ran[pc] = ran[pc] + 1
    return ""
end
dbg.logpoints.add{addr = 0, ["end"] = 0xFFFFFFFF, level = 1, message = "${inert_ran()}"}
machine.scheduler.run(20000)
local ends = machine.cpu.pc
dbg.logpoints.clear()
checkpoint.load(START)
local lps = {}
for i, a in ipairs(addrs) do
    if i <= 400 then lps[a] = dbg.logpoints.add{addr = a, level = 5, message = "one"} end
end
machine.scheduler.run(20000)
assert(machine.cpu.pc == ends, F"trace: ends at ${machine.cpu.pc:08x}, not at ${ends:08x}")
for a, lp in pairs(lps) do
    assert(lp.hit_count == ran[a], F"trace: ${a:08x} ran ${ran[a]} times, its logpoint fired ${lp.hit_count}")
end
echo(F"trace: ${#addrs} addresses, the counts agree")
dbg.logpoints.clear()

-- A watchpoint stops right after the instruction that made the access: on a
-- PowerPC the one before the PC is a load or a store (opcodes 31 to 55).
checkpoint.load(START)
local wp = dbg.watchpoints.add{addr = 0, ["end"] = tonumber(vars.RAM) * 1024 - 1, mode = "rw", space = "physical"}
for n = 1, 20 do
    local before = wp.hit_count
    machine.scheduler.run(RUN)
    assert(wp.hit_count > before, F"watch stop ${n}: no hit")
    if PPC then
        local op = machine.cpu.mmu.peek(machine.cpu.pc - 4, 4) >> 26
        assert(op >= 31 and op <= 55, F"watch stop ${n}: at ${machine.cpu.pc:08x}, after opcode ${op}")
    end
end

echo("kinds " .. table.concat(kinds, " "))
quit()
