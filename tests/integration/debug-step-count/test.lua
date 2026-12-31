-- machine.debug.step(n) runs exactly n instructions, paced and at every
-- accelerated speed (see config.mk).
local cpu, step = machine.cpu, machine.debug.step

-- Runs `body` paced and at each accelerated speed
local function each_speed(body)
    for _, speed in ipairs{0, 1, 2, 4, 8} do
        machine.scheduler.mode = speed == 0 and "paced" or "accelerated"
        if speed > 0 then machine.scheduler.speed = speed end
        body(speed == 0 and "paced" or speed .. "x")
    end
    machine.scheduler.mode = "paced"
end

-- The counter: ROM code, stalls included
local function check_count(speed)
    machine.scheduler.run(1000000)
    for _, n in ipairs{1, 1, 1, 1, 10, 100, 1000, 100003} do
        local before = cpu.instr_count
        step(n)
        local ran = cpu.instr_count - before
        assert(ran == n, F"${machine.id} ${speed}: step(${n}) ran ${ran}")
    end
end

-- The PC: `code` maps each address of a loop to the next one executed.
-- Single steps follow it, and step(n) lands where n single steps do.
local function check_path(label, start, code)
    cpu.pc = start
    local at = start
    for _, n in ipairs{1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 2, 3, 10, 101, 1000} do
        for _ = 1, n do at = code[at] end
        step(n)
        assert(cpu.pc == at, F"${machine.id} ${label}: step(${n}) ends at ${cpu.pc:08x}, not at ${at:08x}")
    end
end

-- SE/30: the ROM's first instructions touch the VIA, and a loop in RAM
each_speed(check_count)
cpu.sr = 0x2700
local base = 0x10000
machine.memory.poke.w(base, 0x5280) -- addq.l #1,d0
machine.memory.poke.w(base + 2, 0x4E71) -- nop
machine.memory.poke.w(base + 4, 0x60FA) -- bra.s base
each_speed(function(speed)
    check_path(speed, base, {[base] = base + 2, [base + 2] = base + 4, [base + 4] = base})
end)
echo("se30: every step exact")

-- 6100: the ROM's memory timing loop, each load of which stalls
-- (lwz, add, lwz, add, ...)
machine.boot{model = "pm6100", rom = F"${vars.TEST_DATA}/roms/pm6100-pm7100-pm8100-9feb69b3.rom"}
local LOADS = 0x403037F8
machine.debug.breakpoints.add(LOADS)
machine.scheduler.run(12000000)
machine.debug.breakpoints.clear()
assert(cpu.pc == LOADS, "the ROM reaches its timing loop")
for i = 1, 8 do
    step(1)
    assert(cpu.pc == LOADS + 4 * i, F"pm6100: step ${i} of the timing loop ends at ${cpu.pc:08x}")
end

-- Alternating adds and branches, which a run folds
each_speed(check_count)
cpu.msr = cpu.msr & ~0x8000 -- no interrupts
base = cpu.r1 & ~0xFFF -- mapped RAM: the page the stack is in
local code = {}
for i = 0, 3 do
    machine.memory.poke.l(base + 8 * i, 0x38630001) -- addi r3,r3,1
    machine.memory.poke.l(base + 8 * i + 4, i < 3 and 0x48000004 or 0x4BFFFFE4) -- b next, or back to base
    code[base + 8 * i] = base + 8 * i + 4
    code[base + 8 * i + 4] = i < 3 and base + 8 * i + 8 or base
end
each_speed(function(speed) check_path(speed, base, code) end)
echo("pm6100: every step exact")
quit()
