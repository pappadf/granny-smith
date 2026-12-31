-- The Macintosh II suite (see config.mk): the Macintosh II with its AMU or
-- an MC68851, and the Macintosh II FDHD.
--
-- Each row: boot, settle at the Finder, match the Finder golden, open the
-- first Apple-menu item, match it (guest-memory figures excluded:
-- mac.check_about_at by screen size), and assert id, ROM id and BoxFlag
-- (mac.about_row).  The screen is the Macintosh II Video Card in slot $9,
-- the model's default card, at its power-on 1 bpp.

local mac = dofile("../lib/mac.lua")

local DATA = "../../data/"
local ssw_608 = DATA .. "systems/SSW-6.08-800K/SSW 6.0.8-800k Disk1of4"
local disk_tools_71 = DATA .. "systems/SSW-7.1-1.4M/Disk Tools.img"
local hd_608 = DATA .. "systems/system_6_0_8_20mb_8_24gc.img"
local hd_71 = DATA .. "systems/system_7_1_20mb_24ac_cd_32bit.img"

local ROMS = {
    v1 = {path = DATA .. "roms/macii-v1-97851db6.rom", id = "97851db6"},
    v2 = {path = DATA .. "roms/macii-v2-9779d2c4.rom", id = "9779d2c4"},
    universal = {path = DATA .. "roms/iix-iicx-se30-97221136.rom", id = "97221136"},
}

-- Every row: 8 MB, the clock pinned, a fixed head start then a stability
-- wait (the settle these rows' perf baselines were taken with), the 640x480
-- 1 bpp screen.
local ROW = {suite = "suite-macii", ram = 8192, rtc = 3000000000, w = 640, h = 480, d = 1,
    card = "mac_ii_video_card", settle = {"stable", head = 250000000, ceiling = 1500000000}}

-- The Macintosh II's box flag ($0CB3): 0, boxMacII, from every ROM.  Read
-- from the bus (mac.boxflag reads through machine.cpu.mmu, which a machine
-- with the AMU, no MMU the CPU sees, does not have).
local function assert_box(label)
    local b = machine.memory.peek.b(0xCB3)
    assert(b == 0, F"${label}: BoxFlag ${b}, want 0")
end

-- Fill in the row's ROM and its board checks.
local function fill(t)
    t = mac.with(ROW, t)
    t.rom, t.rom_id = ROMS[t.rom_rev].path, ROMS[t.rom_rev].id
    local extra = t.check
    t.check = function()
        assert_box(t.label)
        if extra then extra() end
    end
    return t
end

-- One Finder + About row.
--
-- golden-collision-ok: macii-608-fd-finder.png macii-v1-608-fd-finder.png — the same System 6.0.8 desktop off the same 800K disk; rom.id (9779d2c4 vs 97851db6) tells the rows apart
-- golden-collision-ok: macii-608-fd-about.png macii-v1-608-fd-about.png — the same About the Finder box; rom.id (9779d2c4 vs 97851db6) tells the rows apart
-- golden-collision-ok: macii-71-hd-finder.png maciipmmu-71-hd-finder.png — the same System 7.1 desktop off the same SCSI disk; machine.id (macii vs macii_pmmu) tells the rows apart
-- golden-collision-ok: macii-71-hd-about.png maciipmmu-71-hd-about.png — the same About This Macintosh box ("Macintosh II"); machine.id (macii vs macii_pmmu) tells the rows apart
local function row(t)
    t = fill(t)
    mac.row(t.label, function() mac.about_row(t) end)
end

-- ---- Macintosh II -----------------------------------------------------------

row{label = "macii-608-fd", model = "macii", rom_rev = "v2", fd = ssw_608, system = "6.0.8",
    feature = "fd-boot iwm 800k-gcr amu about",
    finder = "goldens/macii-608-fd-finder.png", about = "goldens/macii-608-fd-about.png"}
row{label = "macii-v1-608-fd", model = "macii", rom_rev = "v1", fd = ssw_608, system = "6.0.8",
    feature = "fd-boot iwm 800k-gcr amu v1-rom about",
    finder = "goldens/macii-v1-608-fd-finder.png", about = "goldens/macii-v1-608-fd-about.png"}
row{label = "macii-71-hd", model = "macii", rom_rev = "v2", hd = hd_71, system = "7.1",
    feature = "hd-boot scsi amu about",
    finder = "goldens/macii-71-hd-finder.png", about = "goldens/macii-71-hd-about.png"}

-- The card's generic declaration ROM (the emulator's stand-in, run when
-- Apple's .vrom is not offered, as on a link boot in a fresh browser): the
-- same desktop and About box as on Apple's ROM, from both ROM revisions.
local GENERIC = "{\"cards\":[{\"slot\":\"nubus_9\",\"card\":\"mac_ii_video_card_generic\"}]}"
local function generic_check(label)
    return function()
        assert(machine.nubus.slot[9].card.substitute, F"${label}: the card does not run the generic ROM")
        assert(machine.nubus.slot[9].card.declrom.path == "builtin:mac_ii_video_card",
            F"${label}: the card is not on the generated ROM")
    end
end
row{label = "macii-generic-71-hd", model = "macii", rom_rev = "v2", hd = hd_71, system = "7.1",
    feature = "hd-boot scsi amu generic-vrom about", card = "mac_ii_video_card_generic",
    boot = {config = GENERIC}, check = generic_check("macii-generic-71-hd"),
    finder = "goldens/macii-71-hd-finder.png", about = "goldens/macii-71-hd-about.png"}
row{label = "macii-v1-generic-608-fd", model = "macii", rom_rev = "v1", fd = ssw_608, system = "6.0.8",
    feature = "fd-boot iwm 800k-gcr amu v1-rom generic-vrom about", card = "mac_ii_video_card_generic",
    boot = {config = GENERIC}, check = generic_check("macii-v1-generic-608-fd"),
    -- the System heap holds the generic driver, not Apple's: 1K moves
    -- from the Finder's figure to the System's
    finder = "goldens/macii-v1-608-fd-finder.png", about = "goldens/macii-v1-generic-608-fd-about.png"}

-- The MC68851 in the PMMU socket: the ROM finds it and programs it for the
-- 24-bit map; SwapMMUMode turns it off for 32-bit mode.
row{label = "maciipmmu-71-hd", model = "macii_pmmu", rom_rev = "v2", hd = hd_71, system = "7.1",
    feature = "hd-boot scsi mc68851 about",
    check = function()
        assert(machine.cpu.mmu.tc == 0x80F84500, F"maciipmmu-71-hd: TC ${machine.cpu.mmu.tc:08x}, want the 24-bit map")
    end,
    finder = "goldens/maciipmmu-71-hd-finder.png", about = "goldens/maciipmmu-71-hd-about.png"}

-- ---- Macintosh II FDHD ------------------------------------------------------

row{label = "maciifdhd-71-fd", model = "maciifdhd", rom_rev = "universal", fd = disk_tools_71, system = "7.1",
    feature = "fd-boot swim 1.44m-mfm amu about",
    finder = "goldens/maciifdhd-71-fd-finder.png", about = "goldens/maciifdhd-71-fd-about.png"}
row{label = "maciifdhd-608-hd", model = "maciifdhd", rom_rev = "universal", hd = hd_608, system = "6.0.8",
    feature = "hd-boot scsi amu about",
    finder = "goldens/maciifdhd-608-hd-finder.png", about = "goldens/maciifdhd-608-hd-about.png"}

-- ---- macii-restart, maciipmmu-restart -----------------------------------------
-- Special > Restart: the guest's RESET puts the 24-bit address unit (the AMU,
-- the MC68851) back to 32-bit addresses, where the ROM's memory test expects
-- RAM at $800000 and up.
for _, t in ipairs{{"macii-restart", "macii"}, {"maciipmmu-restart", "macii_pmmu"}} do
    local label, model = t[1], t[2]
    mac.row(label, function()
        mac.boot_finder(fill{label = label, model = model, rom_rev = "v2", hd = hd_71})
        mac.guest_restart(label, 215, 124)
    end)
end

-- ---- macii-checkpoint -------------------------------------------------------
-- The AMU's mode is not saved: a restore re-derives it from VIA2's restored
-- PB3.  Boot to the 6.0.8 Finder (24-bit mode), save, boot a DIFFERENT
-- machine, load, and require the restored Macintosh II to be the saved one
-- down to the pixel, and still running.
mac.row("macii-checkpoint", function()
    mac.boot_finder(fill{label = "macii-checkpoint", model = "macii", rom_rev = "v2", fd = ssw_608})
    assert(machine.debug.mac.globals.read("MMU32Bit") == 0, "macii-checkpoint: not in 24-bit mode")
    mac.check("goldens/macii-608-fd-finder.png")
    assert(checkpoint.save(F"${vars.WORK_DIR}/suite-macii.gsc"), "macii-checkpoint: save failed")
    machine.boot{model = "iix", ram = 8192, rom = ROMS.universal.path}
    assert(checkpoint.load(F"${vars.WORK_DIR}/suite-macii.gsc"), "macii-checkpoint: load failed")
    assert(machine.id == "macii" and machine.ram == 8192, "macii-checkpoint: restored machine wrong")
    machine.scheduler.run(5000000)
    mac.check("goldens/macii-608-fd-finder.png")
    mac.about_box()
    mac.check_about_at("goldens/macii-608-fd-about.png")
    mac.report_perf("suite-macii/macii-checkpoint", machine.scheduler.instr_count)
end)

mac.suite_done()
quit()
