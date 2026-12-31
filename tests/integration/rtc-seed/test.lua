-- RTC seeding and continuity -- see config.mk.

local PIN = 0xE0000000
local pdm_rom = "../../data/roms/pm6100-pm7100-pm8100-9feb69b3.rom"
local plus_rom = "../../data/roms/plus-v3-4d1f8172.rom"

-- The clock advanced by the simulated seconds a run took, and by nothing else.
local function advanced_by_simulated_time(model, n)
    find{role = "rtc"}[1].time = PIN
    local c0 = machine.scheduler.cycles
    machine.scheduler.run(n)
    local secs = (machine.scheduler.cycles - c0) // machine.scheduler.frequency
    local dt = find{role = "rtc"}[1].time - PIN
    assert(secs >= 1, F"${model}: the run was too short to cross a second")
    assert(dt >= secs and dt <= secs + 1, F"${model}: the pinned clock moved ${dt}s in ${secs} simulated seconds")
end

-- --- positive control: a 68k board and a PDM ---------------------------------
machine.boot{model = "se30", ram = 8192, rom = vars.ROM}
advanced_by_simulated_time("se30", 60000000)
machine.boot{model = "pm7100", ram = 16384, rom = pdm_rom}
advanced_by_simulated_time("pm7100", 150000000)

-- --- negative control: a pin does not leak into the next machine ------------
machine.boot{model = "se30", ram = 8192, rom = vars.ROM}
find{role = "rtc"}[1].time = 3000000000
machine.boot{model = "se30", ram = 8192, rom = vars.ROM}
assert(find{role = "rtc"}[1].time > 3700000000, "a pinned clock leaked into the next machine (a staged seed is back)")

-- --- continuity: reset and restart keep the counter ticking ------------------
find{role = "rtc"}[1].time = PIN
machine.scheduler.run(60000000)
local t1 = find{role = "rtc"}[1].time
assert(t1 > PIN, "the pinned clock did not tick")
machine.reset()
assert(find{role = "rtc"}[1].time == t1, "machine.reset restarted the clock")
machine.restart()
assert(find{role = "rtc"}[1].time == t1, "machine.restart restarted the clock")
machine.scheduler.run(60000000)
assert(find{role = "rtc"}[1].time > t1, "the clock stopped across machine.restart")
machine.boot{model = "se30", ram = 8192, rom = vars.ROM}
assert(find{role = "rtc"}[1].time > 3700000000, "a new machine kept the old RTC instead of building a new one")

-- --- determinism: a pinned boot run twice is byte-identical ------------------
machine.boot{model = "plus", ram = 4096, rom = plus_rom}
find{role = "rtc"}[1].time = PIN
machine.floppy.drive[0].insert("../../data/systems/System_6_0_5.dsk", false)
machine.scheduler.run(60000000)
local frame1 = machine.screen.checksum()
machine.boot{model = "plus", ram = 4096, rom = plus_rom}
find{role = "rtc"}[1].time = PIN
machine.floppy.drive[0].insert("../../data/systems/System_6_0_5.dsk", false)
machine.scheduler.run(60000000)
assert(machine.screen.checksum() == frame1, "a pinned boot run twice drew different frames")

-- --- the configuration's AppleTalk choice, in SPConfig's port B ----------------
-- In use by AppleTalk (1) or by a serial driver (2) -- never by nobody (0),
-- which System 7 takes as leave to open AppleTalk.
for choice, use in pairs{active = 1, inactive = 2} do
    machine.boot{model = "plus", ram = 4096, rom = plus_rom, config = '{"options":{"appletalk":"' .. choice .. '"}}'}
    local spconfig = find{role = "rtc"}[1].pram.peek(0x13)
    assert(spconfig & 0x0F == use, F"${choice}: SPConfig is ${spconfig}")
end

echo("rtc-seed ok")
quit()
