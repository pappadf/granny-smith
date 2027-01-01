-- The Macintosh LC suite (see config.mk).
--
-- Each row: boot, settle at the Finder, match the Finder golden, open the
-- first Apple-menu item, match it, and assert id, ROM id and BoxFlag
-- (mac.about_row) and the addressing mode the System booted in.

local mac = dofile("../lib/mac.lua")

local DATA = "../../data/"
local ssw_608 = DATA .. "systems/SSW-6.08-800K/SSW 6.0.8-800k Disk1of4"
local sys_701 = DATA .. "systems/System_7_0_1.image"
local hd_71 = DATA .. "systems/system_7_1_20mb_24ac_cd_32bit.img"
local hd_753 = DATA .. "systems/system_7_5_3_25mb_bare.img"
local lc_rom = DATA .. "roms/lc-350eacf0.rom"

-- Every row: the LC ROM, 10 MB, the clock pinned, a fixed head start then a
-- stability wait (suite-v8's settle); BoxFlag 13 (gestaltMacLC, 19).
local ROW = {suite = "suite-lc", model = "lc", rom = lc_rom, rom_id = "350eacf0", ram = 10240, box = 13,
    rtc = 3000000000, settle = {"stable", head = 250000000, ceiling = 1500000000}}

-- One Finder + About row; `addr32` the addressing mode the System must run in.
local function row(t)
    t = mac.with(ROW, t)
    if t.clock then t.finder_ex = {0, t.w - 150, 20, t.w - 60} end
    mac.row(t.label, function()
        t.check = function() mac.assert_addr(t.addr32) end
        mac.about_row(t)
    end)
end

-- System 6.0.8, the oldest System the LC runs (6.0.7 introduced it), off the
-- installer's 800K startup disk through the SWIM's GCR path.  6.0.8's About
-- the Finder box is matched whole.
row{label = "lc-608-fd", fd = ssw_608, ram = 4096, system = "6.0.8", addr32 = false, w = 640, h = 480, d = 1,
    about_layout = "whole",
    finder = "goldens/lc-608-fd-640x480x1-finder.png", about = "goldens/lc-608-fd-640x480x1-about.png"}
-- System 7.1 in 24-bit mode: the About box names the model.  The 24-bit map
-- has room for 10 MB of RAM, but the ROM gives the System 8 MB of it.
row{label = "lc-71-hd", hd = hd_71, system = "7.1", addr32 = false, w = 640, h = 480, d = 1,
    finder = "goldens/lc-71-hd-640x480x1-finder.png", about = "goldens/lc-71-hd-640x480x1-about.png"}
-- System 7.5.3 in 32-bit mode (the configuration's addressing option): the
-- V8's 32-bit map, all 10 MB in use.
row{label = "lc-753-hd-addr32", hd = hd_753, system = "7.5.3", addr32 = true, w = 640, h = 480, d = 1, clock = true,
    feature = "hd-boot about addr32", boot = {config = "{\"options\":{\"addressing\":\"32\"}}"},
    finder = "goldens/lc-753-hd-addr32-640x480x1-finder.png", about = "goldens/lc-753-hd-addr32-640x480x1-about.png"}

-- System 7.5.3 in the default 24-bit mode, where the ROM's SwapMMUMode writes
-- the sound chip's interrupt status back to it at every switch of the map:
-- an audible alert (a click outside the Finder's Find dialog) plays and the
-- Mac runs on, and a restart without a shutdown, which puts up an alert of
-- its own, reaches the Finder again.
mac.row("lc-753-hd-beep", function()
    mac.boot_finder(mac.with(ROW, {label = "lc-753-hd-beep", hd = hd_753, w = 640, h = 480, d = 1}))
    mac.assert_addr(false)
    local function ticks() return machine.debug.mac.globals.read("Ticks") end
    machine.input.keyboard.down("Command")
    machine.scheduler.run(2000000)
    machine.input.keyboard.press("f")
    machine.scheduler.run(2000000)
    machine.input.keyboard.up("Command")
    machine.scheduler.run(90000000) -- the dialog opens; its caret blinks, so the screen never settles
    machine.sound.capture.start()
    for i = 1, 3 do
        local t0 = ticks()
        machine.input.mouse.move(40, 440, "global")
        machine.scheduler.run(1000000)
        machine.input.mouse.click(true)
        machine.scheduler.run(600000)
        machine.input.mouse.click(false)
        mac.wait_until(function() return ticks() > t0 + 60 end, 1000000, 100000000,
            F"lc-753-hd-beep: the Mac froze at alert ${i}")
    end
    machine.sound.capture.stop()
    assert(machine.sound.capture.peak > 0, "lc-753-hd-beep: the alerts made no sound")
    machine.restart()
    machine.scheduler.run(50000000)
    mac.wait_until(function() return mac.finder_current() and ticks() > 600 end, 5000000, 1500000000,
        "lc-753-hd-beep: the Finder did not come back after the restart")
    local back = ticks()
    mac.wait_until(function() return ticks() > back + 60 end, 1000000, 100000000,
        "lc-753-hd-beep: the restarted Mac stands still")
    mac.report_perf("suite-lc/lc-753-hd-beep", machine.scheduler.instr_count)
end)

-- The LC on the 12" RGB (sense 010, 512x384) at 6 MB (4 MB of SIMMs below
-- the soldered 2 MB), then a checkpoint round-trip: save, boot an LC II,
-- load, re-match.  Covers the RAM decode with SIMMs, the restored monitor
-- strap and the restored 24-bit map select.
mac.row("lc-12in-checkpoint", function()
    mac.boot_finder(mac.with(ROW, {label = "lc-12in-checkpoint", ram = 6144, fd = sys_701, w = 512, h = 384,
        boot = {config = "{\"displays\":{\"builtin\":{\"monitor\":\"12in_rgb\"}}}"}}))
    assert(((machine.board.rbv.monp >> 3) & 7) == 2, "lc-12in-checkpoint: MonP does not latch sense 2")
    mac.assert_addr(false)
    mac.check("goldens/lc-12in-701-512x384x1-finder.png")
    mac.report_row("7.0.1", "builtin", "fd-boot 12in-rgb")
    assert(checkpoint.save(F"${vars.WORK_DIR}/suite-lc.gsc"), "lc-12in-checkpoint: save failed")
    machine.boot{model = "lcii", ram = 4096, rom = DATA .. "roms/lcii-35c28f5f.rom"}
    assert(checkpoint.load(F"${vars.WORK_DIR}/suite-lc.gsc"), "lc-12in-checkpoint: load failed")
    machine.scheduler.run(5000000)
    mac.wait_stable(400000000)
    assert(machine.id == "lc" and machine.ram == 6144, "lc-12in-checkpoint: restored machine wrong")
    mac.check("goldens/lc-12in-701-512x384x1-finder.png")
    -- The restored machine still runs 24-bit code through the V8's own map.
    mac.about_box()
    mac.check_about_at("goldens/lc-12in-701-512x384x1-about.png")
    mac.report_perf("suite-lc/lc-12in-checkpoint", machine.scheduler.instr_count)
end)

mac.suite_done()
quit()
