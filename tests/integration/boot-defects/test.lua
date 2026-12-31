-- Damaged images that hold a system, booted to the Finder (see config.mk).
--
-- Rows:
--   hd-*, cd-*     one image per defect, as the IIci's hard disk and in its
--                  CD-ROM drive (one repair serves both, but the driver and
--                  the block size differ)
--   q840av-toast   the layout of a Toast-rebuilt Mac OS CD in circulation, in
--                  the Quadra 840AV's CD-ROM drive
--   pm6100-toast   the same layout in a Power Macintosh's (PDM) ...
--   pm7500-toast   ... and another's (TNT)
--   plus-floppy    an 800K floppy in a Plus
--   checkpoint     a machine running off a repaired disc restores
--   sound          a sound image is served byte for byte, and nothing is said

local mac = dofile("../lib/mac.lua")

local SYS71 = "../../data/systems/system_7_1_20mb_24ac_cd_32bit.img"
local ROMS = {
    iici = "iici-368cadfe.rom",
    plus = "plus-v3-4d1f8172.rom",
    q840av = "q840av-q660av-5bf10fd1.rom",
    pm6100 = "pm6100-pm7100-pm8100-9feb69b3.rom",
    pm7500 = "pm7500-pm8500-pm9500-96cd923d.rom",
}

local function work(name) return vars.WORK_DIR .. "/" .. name end

local function boot(model, ram)
    machine.boot{model = model, ram = ram, rom = vars.TEST_DATA .. "/roms/" .. ROMS[model]}
    find{role = "rtc"}[1].time = "2026-04-26T21:30:00" -- a fixed clock
end

-- The bus the model's CD-ROM drive is on.
local function cd_bus()
    if machine.id == "pm6100" then return machine.board.amic.scsi[0].bus end
    if machine.id == "pm7500" then return machine.board.pci_bridge[0].gc.scsi[0].bus end
    return machine.scsi.bus
end

-- The Finder runs: a System file is open and has an application zone of its own.
local function finder_up()
    local g = machine.debug.mac.globals
    return g.read("SysMap") > 1 and g.read("ApplZone") ~= g.read("SysZone")
end

-- Run until the Finder is up; the disk it came from says what was repaired.
local function assert_starts(label, image, limit, word)
    mac.wait_until(finder_up, 100000000, limit, F"${label}: the Finder")
    if word then assert(gs.contains(image.notice, word), F"${label}: the notice does not say '${word}': ${image.notice}") end
end

-- Each defect, and what its notice must say (nothing named: only that a driver is supplied).
local DEFECTS = {
    {"boot.img", "the copy in its System file"},
    {"unbless.img", "which folder is its System Folder"},
    {"ddm.img"},
    {"driver.img"},
    {"map.img", "partition map or header is missing"},
    {"mdb.img", "spare copy"},
    {"half.img"}, -- only free space is gone: nothing is said
    {"raw-boot.bin", "the copy in its System file"},
}

local function defect_row(kind, file, word)
    local label = kind .. "-" .. file:match("^[^.]+")
    mac.media_row(label, function()
        boot("iici", 8192)
        local id = kind == "cd" and 3 or 0
        if kind == "cd" then
            assert(machine.scsi.bus.attach_cdrom(work(file), id))
        else
            assert(machine.scsi.bus.attach_hd(work(file), id))
        end
        local image = machine.scsi.bus.device[id].image
        assert_starts(label, image, 2000000000, word)
        local driver = kind == "cd" and "no CD-ROM driver" or "no driver"
        local supplied = kind == "cd" or file == "ddm.img" or file == "driver.img"
        assert(gs.contains(image.notice, driver) == supplied, F"${label}: ${image.notice}")
    end, work(file))
end
for _, d in ipairs(DEFECTS) do defect_row("hd", d[1], d[2]) end
for _, d in ipairs(DEFECTS) do defect_row("cd", d[1], d[2]) end

local function toast_row(model, ram, file, limit, golden)
    mac.media_row(F"${model}-toast", function()
        boot(model, ram)
        assert(cd_bus().attach_cdrom(work(file), 3))
        find{role = "rtc"}[1].pram.boot_device = 3
        assert_starts(F"${model}-toast", cd_bus().device[3].image, limit, "startup signature")
        if golden then mac.wait_match(golden, 4000000000, 250000000) end
    end, work(file))
end
-- The disc's own window open, and the disc on the desktop once.
toast_row("q840av", 16384, "mactest-68k.toast", 4000000000, "goldens/q840av-toast.png")
toast_row("pm6100", 24576, "mactest-ppc.toast", 6000000000)
toast_row("pm7500", 32768, "mactest-ppc.toast", 6000000000)

mac.media_row("plus-floppy", function()
    boot("plus", 4096)
    assert(machine.floppy.drive[0].insert(work("floppy.dsk")))
    assert_starts("plus-floppy", machine.floppy.drive[0].image, 2000000000, "which folder is its System Folder")
end, work("floppy.dsk"))

-- The repairs are not in the file, so the restore makes them again; the
-- file itself is as it was.
mac.media_row("checkpoint", function()
    boot("iici", 8192)
    assert(machine.scsi.bus.attach_cdrom(work("map.img"), 3))
    assert_starts("checkpoint", machine.scsi.bus.device[3].image, 2000000000)
    local size = machine.scsi.bus.device[3].image.size
    assert(checkpoint.save(work("defects.checkpoint")))
    assert(checkpoint.load(work("defects.checkpoint")))
    assert(machine.scsi.bus.device[3].image.size == size, "checkpoint: the restored disc is another size")
    machine.scheduler.run(500000000)
    assert(finder_up(), "checkpoint: the Finder is gone")
    assert(machine.debug.mac.globals.read("DSErrCode") == 0, "checkpoint: a system error")
    assert(files.path_compare(work("map.img"), work("map.orig")) == -1, "checkpoint: the image file was changed")
end, work("map.img"))

mac.media_row("sound", function()
    boot("iici", 8192)
    assert(machine.scsi.bus.attach_hd(SYS71, 0))
    local image = machine.scsi.bus.device[0].image
    assert(image.notice == "", F"sound: ${image.notice}")
    assert(image.encoding == "raw", F"sound: ${image.encoding}")
    assert(image.size == files.path_size(SYS71), "sound: another size")
    assert(files.identify(SYS71).notice == "", "sound: files.identify says something")
    assert(image.export(work("sound.img")), "sound: export failed")
    assert(files.path_compare(work("sound.img"), SYS71) == -1, "sound: not the file's bytes")
end, SYS71)

mac.suite_done()
quit()
