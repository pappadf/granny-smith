-- Reset-level conformance -- see config.mk.
--
-- levels(model, ram_kb, rom, budget, ticks): `budget` instructions are enough
-- for a fresh machine of this model to reach the Mac OS start-up (Ticks
-- counting) when `ticks` is true; otherwise the row checks the vector and the
-- stores only (Open Firmware ROMs, a 601 whose start-up is far longer).

-- A store's snapshot, or none on a machine that does not have that store.
local function pram() return gs.try(function() return find{role = 'rtc'}[1].pram.snapshot() end, nil) end
local function nvram() return gs.try(function() return find{class = 'nvram8k'}[1].snapshot() end, nil) end
local function ticks() return machine.debug.mac.globals.read("Ticks") end

-- Run `budget` instructions in tenths and report whether the machine really
-- rebooted: Ticks must fall below `before` at some point (the ROM re-ran and
-- cleared it) and be counting again at the end.  A machine that kept running
-- instead only ever reads more than `before`.  (Comparing the final count with
-- a fresh boot's is not enough: a warm start skips the RAM test and reaches
-- the OS sooner.)
local function rebooted(budget, before)
    local lowest = 0xFFFFFFFF
    local i = 0
    while i < 10 do
        machine.scheduler.run(budget // 10)
        local t = ticks()
        if t < lowest then lowest = t end
        i = i + 1
    end
    local t = ticks()
    return lowest < before and t >= 0x10 and t < 0x10000
end

-- The reset vector: the PowerPC's fixed one, else the 68k's long at $4,
-- read while the ROM overlay is armed (a new machine's, before it runs).
local function reset_vector()
    if gs.try(function() return machine.cpu.msr end, nil) ~= nil then return 0xFFF00100 end
    return machine.memory.peek.l(4)
end

local function levels(model, ram_kb, rom, budget, check_ticks)
    machine.boot{model = model, ram = ram_kb, rom = F"../../data/roms/${rom}"}
    -- A new machine's CPU takes its reset when it first runs: power_on
    -- leaves it pending (machine.cpu.reset_pending) and fetches nothing.
    -- (Asked first: reading a register settles a pending reset.)
    assert(machine.cpu.reset_pending, F"${model}: a new machine's CPU has no reset pending")
    local pc0 = reset_vector()
    local pram_fresh = pram()
    local nv_fresh = nvram()
    machine.scheduler.run(budget)
    local t_fresh = 0
    if check_ticks then
        t_fresh = ticks()
        assert(t_fresh >= 0x10 and t_fresh < 0x10000, F"${model}: a fresh machine did not reach the start-up in the budget")
    end

    -- --- level 2: machine.reset.  The CPU at its vector, the stores kept.
    local pram1 = pram()
    local nv1 = nvram()
    if model ~= "lisa" and model ~= "macxl" then
        local t_before = 0
        if check_ticks then t_before = ticks() end
        machine.reset()
        assert(machine.cpu.pc == pc0, F"${model}: machine.reset did not land on the reset vector")
        assert(pram() == pram1, F"${model}: I2: PRAM lost on machine.reset")
        assert(nvram() == nv1, F"${model}: I2: NVRAM lost on machine.reset")
        if check_ticks then
            assert(rebooted(budget, t_before), F"${model}: machine.reset did not reboot the machine")
        else
            machine.scheduler.run(budget)
        end
    end

    -- --- level 3: machine.restart.  The same, cold; nothing is rebuilt -- the
    -- stores below are the same chips.
    local pram2 = pram()
    local nv2 = nvram()
    local t_before2 = 0
    if check_ticks then t_before2 = ticks() end
    machine.restart()
    assert(machine.cpu.reset_pending, F"${model}: machine.restart left no reset pending")
    assert(pram() == pram2, F"${model}: I2: PRAM lost on machine.restart")
    assert(nvram() == nv2, F"${model}: I2: NVRAM lost on machine.restart")
    if check_ticks then
        assert(rebooted(budget, t_before2), F"${model}: machine.restart did not reboot the machine")
    else
        machine.scheduler.run(budget)
    end

    -- --- A new machine, from the same document, inherits no store (R1).
    machine.boot{model = model, ram = ram_kb, rom = F"../../data/roms/${rom}"}
    assert(machine.id == model, F"${model}: machine.boot built another model")
    assert(machine.cpu.reset_pending, F"${model}: a new machine's CPU has no reset pending")
    assert(pram() == pram_fresh, F"${model}: R1: a new machine inherited PRAM")
    assert(nvram() == nv_fresh, F"${model}: R1: a new machine inherited NVRAM")
    echo(F"reset-levels ${model}: ok")
end

levels("plus", 4096, "plus-v3-4d1f8172.rom", 30000000, true)
levels("se30", 8192, "iix-iicx-se30-97221136.rom", 20000000, true)
levels("iicx", 8192, "iix-iicx-se30-97221136.rom", 20000000, true)
levels("iix", 8192, "iix-iicx-se30-97221136.rom", 20000000, true)
levels("iifx", 8192, "iifx-4147dd77.rom", 40000000, true)
levels("iici", 8192, "iici-368cadfe.rom", 35000000, true)
levels("iisi", 9216, "iisi-36b7fb6c.rom", 30000000, true)
levels("q700", 8192, "q700-q900-420dbff3.rom", 70000000, true)
levels("q900", 8192, "q700-q900-420dbff3.rom", 70000000, true)
-- The 700/900/950 carry the EASC, and their ROM plays the start-up chime to
-- its end (about 1.5 s of CD-XA through the sample-rate converter) before
-- POST goes on: the 950 reaches the Mac OS start-up after ~85 M instructions
-- (~55 M with the discrete ASC it was built with before).
levels("q950", 8192, "q950-3dc27823.rom", 100000000, true)
-- The AVs' start-up waits on Cuda, which answers at the real part's ~65 us per
-- byte: the 840AV reaches the Mac OS start-up after ~125 M instructions.
levels("q840av", 8192, "q840av-q660av-5bf10fd1.rom", 160000000, true)
levels("q660av", 8192, "q840av-q660av-5bf10fd1.rom", 100000000, true)
levels("pm6100", 16384, "pm6100-pm7100-pm8100-9feb69b3.rom", 2000000, false)
levels("pm7100", 16384, "pm6100-pm7100-pm8100-9feb69b3.rom", 250000000, true)
levels("pm8100", 16384, "pm6100-pm7100-pm8100-9feb69b3.rom", 2000000, false)
levels("pm7500", 32768, "pm7500-pm8500-pm9500-96cd923d.rom", 2000000, false)
levels("pm8500", 32768, "pm7500-pm8500-pm9500-96cd923d.rom", 2000000, false)
levels("pm9500", 32768, "pm7500-pm8500-pm9500-96cd923d.rom", 2000000, false)
levels("ans500", 32768, "ans500-ans700-962f6c13.rom", 2000000, false)
levels("ans700", 49152, "ans500-ans700-962f6c13.rom", 2000000, false)
levels("pmg3dt", 65536, "pmg3dt-pmg3mt-78f57389.rom", 2000000, false)
levels("pmg3mt", 65536, "pmg3dt-pmg3mt-78f57389.rom", 2000000, false)
levels("lisa", 2048, "lisa2-revh-098917b2.rom", 2000000, false)
levels("macxl", 2048, "macxl-3a-094c82f0.rom", 2000000, false)
quit()
