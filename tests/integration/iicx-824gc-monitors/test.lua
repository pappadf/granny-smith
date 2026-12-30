-- Integration test: the 8•24 GC on every monitor it drives.  See config.mk.
--
-- Each cell boots the given monitor and boot mode on the genuine declaration
-- ROM and on the substitute one, and checks the raster scanned, the spID
-- PrimaryInit kept in slot PRAM, the depths that sResource declares with their
-- row bytes, the screen's GDevice, and the Finder's picture.
local mac = dofile("../lib/mac.lua")

-- Slot $9's PRAM record: savedMode, savedSRsrcID, savedRawSRsrcID
local SAVED_MODE, SAVED_ID, SAVED_RAW_ID = 0x48, 0x49, 0x4A

-- The declaration ROM through slot space, by distance from its last byte + 1:
-- the genuine chip is on byte lane 0, the substitute on all four.
local function rom_long(from_end)
    local step = machine.nubus.slot[9].card.substitute and 1 or 4
    local v = 0
    for i = 0, 3 do v = v << 8 | machine.memory.peek.b(0xFA000000 - (from_end - i) * step, "physical") end
    return v
end
-- The target of the list entry at `at` (a signed 24-bit offset from it)
local function target(at)
    local off = rom_long(at) & 0xFFFFFF
    return at - (off >= 0x800000 and off - 0x1000000 or off)
end
-- Entry `id` of the list at `at`, or nil
local function entry(at, id)
    while rom_long(at) >> 24 ~= 0xFF do
        if rom_long(at) >> 24 == id then return at end
        at = at - 4
    end
end
-- The modes sResource `spid` declares, as "bpp:rowBytes" words
local function declared(spid)
    local rsrc = target(assert(entry(target(20), spid), F"no sResource $${spid:02X}"))
    local out = {}
    for id = 0x80, 0x87 do
        local mode = entry(rsrc, id)
        if mode then
            local vp = target(entry(target(mode), 1)) - 4 -- mVidParams, past its size word
            out[#out + 1] = (rom_long(vp - 32) >> 16) .. ":" .. (rom_long(vp - 4) >> 16) -- vpPixelSize, vpRowBytes
        end
    end
    return table.concat(out, " ")
end

-- The main screen's device: its driver's mode, base address and bounds
local function gdevice()
    local p = machine.memory.peek
    local gd = p.l(p.l(0x8A4) & 0xFFFFFF) & 0xFFFFFF -- MainDevice
    local pm = p.l(p.l(gd + 22) & 0xFFFFFF) & 0xFFFFFF -- gdPMap
    return {mode = p.l(gd + 42), base = p.l(pm), height = p.w(pm + 10), width = p.w(pm + 12), depth = p.w(pm + 32)}
end

local function boot(rom, slot)
    machine.boot{model = "iicx", ram = 8192, slots = "9=824gc," .. slot .. (rom == "substitute" and ",rom=substitute" or ""),
                 rom = vars.ROM}
    machine.floppy.drive[0].insert("../../data/systems/System_7_0_1.image")
    assert(machine.nubus.slot[9].card.substitute == (rom == "substitute"), "the slot does not run the " .. rom .. " ROM")
end

local function check(what, w, h, depth, spid, modes)
    local s, g = machine.screen.source, gdevice()
    local saved = machine.rtc.pram.peek(SAVED_ID)
    assert(s.width == w and s.height == h and s.depth == depth, F"${what}: raster ${s.width}x${s.height}x${s.depth}, want ${w}x${h}x${depth}")
    assert(saved == spid, F"${what}: PrimaryInit chose $${saved:02X}, want $${spid:02X}")
    assert(g.width == w and g.height == h and g.depth == depth, F"${what}: the screen is ${g.width}x${g.height}x${g.depth}")
    -- SecondaryInit moved the screen to super-slot space
    local base = (spid & 3) == 0 and 0x9C011400 or 0x9C010000
    assert(g.base == base, F"${what}: the frame buffer is at $${g.base:08X}, want $${base:08X}")
    local got = declared(saved)
    assert(got == modes, F"${what}: sResource $${saved:02X} declares ${got}, want ${modes}")
end

-- One monitor on both ROMs.  `same`: the two show the same picture; where the
-- genuine ROM corrects for the monitor (a gamma table the substitute has none
-- of), the substitute has its own reference.
local function cell(name, mode, w, h, depth, spid, modes, same)
    for _, rom in ipairs{"genuine", "substitute"} do
        boot(rom, "mode=" .. mode .. "_" .. depth .. "bpp")
        local suffix = (rom == "substitute" and not same) and "-sub" or ""
        local ref = F"gc-${name}-${w}x${h}x${depth}${suffix}.png"
        mac.reach(ref, 300000000, 600000000, 10000000)
        check(F"${mode} (${rom})", w, h, depth, spid, modes)
        mac.check(ref)
        mac.report_row("7.0.1", "824gc", F"fd-boot ${mode}_${depth}bpp ${rom}")
    end
end

cell("13in-rgb", "gc_13in_rgb", 640, 480, 8, 0xA6, "1:128 2:256 4:320 8:640 16:1280 32:2560", true)
cell("12in-rgb", "gc_12in_rgb", 512, 384, 8, 0xA2, "1:64 2:128 4:256 8:512 16:1024 32:2048")
cell("15in-bw", "gc_15in_bw", 640, 870, 8, 0xA1, "1:128 2:256 4:512 8:1024")
cell("16in-rgb", "gc_832x624", 832, 624, 8, 0xA5, "1:128 2:256 4:512 8:1024 16:1664")
cell("21in-rgb", "gc_21in_rgb", 1152, 870, 4, 0xA7, "1:256 2:512 4:576 8:1152")
cell("21in-mono", "gc_21in_mono", 1152, 870, 1, 0xA3, "1:256 2:512 4:576 8:1152", true)
cell("ntsc", "gc_ntsc", 512, 384, 8, 0xA4, "1:1024 2:1024 4:1024 8:1024 16:1280 32:2560")
cell("ntsc-full", "gc_ntsc_full", 640, 480, 8, 0xAC, "1:1024 2:1024 4:1024 8:1024 16:1280 32:2560")
cell("pal", "gc_640x480", 640, 480, 8, 0xA0, "1:1024 2:1024 4:1024 8:1024 16:2560 32:2560")
cell("pal-full", "gc_pal_full", 768, 576, 8, 0xA8, "1:1024 2:1024 4:1024 8:1024 16:2560")

-- --- another monitor at the next boot ---------------------------------------
--
-- The machine keeps the 13" RGB's record at 8 bpp and comes up with another
-- monitor on the card: PrimaryInit must take the new monitor's configuration
-- and the 1 bpp a fresh record has, and leave the record right for the boot
-- after that.
for _, rom in ipairs{"genuine", "substitute"} do
    boot(rom, "mode=gc_13in_rgb_8bpp")
    machine.scheduler.run(100000000)
    check(F"13in before the swap (${rom})", 640, 480, 8, 0xA6, "1:128 2:256 4:320 8:640 16:1280 32:2560")
    local record = ""
    for i = 0x46, 0x4D do record = record .. string.char(machine.rtc.pram.peek(i)) end
    -- The mode names the 16" as the monitor plugged in; the record is the 13"'s
    boot(rom, "mode=gc_832x624_1bpp")
    machine.rtc.pram.poke(0x46, gs.bytes(record))
    assert(machine.rtc.pram.peek(SAVED_ID) == 0xA6 and machine.rtc.pram.peek(SAVED_MODE) == 0x83, "the 13\"'s record is not in place")
    machine.scheduler.run(100000000)
    check(F"16in after the swap (${rom})", 832, 624, 1, 0xA5, "1:128 2:256 4:512 8:1024 16:1664")
    assert(machine.rtc.pram.peek(SAVED_MODE) == 0x80, F"${rom}: the 13\"'s depth survived the swap")
    -- (the genuine ROM leaves the 24-bit sister's id there, $B5)
    assert(machine.rtc.pram.peek(SAVED_RAW_ID) & 0xEF == 0xA5, F"${rom}: savedRawSRsrcID still names the 13\"")
    -- and an encoder's full-frame record is not carried to the other encoder
    boot(rom, "mode=gc_640x480_1bpp")
    machine.rtc.pram.poke(SAVED_MODE, gs.bytes("\x83\xAC\xAC"))
    machine.scheduler.run(100000000)
    check(F"PAL after NTSC (${rom})", 640, 480, 1, 0xA0, "1:1024 2:1024 4:1024 8:1024 16:2560 32:2560")
end

-- --- a system without 32-bit QuickDraw --------------------------------------
--
-- SecondaryInit leaves the 24-bit sResource family in place, whose frame
-- buffer is in standard slot space: the same DRAM, so the screen shows.
for _, rom in ipairs{"genuine", "substitute"} do
    machine.boot{model = "iicx", ram = 8192, slots = "9=824gc,mode=gc_13in_rgb_1bpp" .. (rom == "substitute" and ",rom=substitute" or ""),
                 rom = vars.ROM}
    machine.floppy.drive[0].insert("../../data/systems/System_6_0_5.dsk")
    mac.reach("gc-605-640x480x1.png", 150000000, 300000000, 10000000)
    local g = gdevice()
    assert(g.base == 0xF9910000, F"6.0.5 (${rom}): the frame buffer is at $${g.base:08X}")
    mac.check("gc-605-640x480x1.png")
    mac.report_row("6.0.5", "824gc", F"fd-boot gc_13in_rgb_1bpp ${rom}")
end

-- --- the depths only a 32-bit QuickDraw ROM starts in ------------------------
--
-- The IIci's ROM boots the 32-bit family, so a saved record's direct depth, or
-- a 21" monitor's 8 bpp, is a startup depth there.
for _, c in ipairs{{"21in_rgb", "1152x870", 0xA7, 0x83, 8, true}, {"13in_rgb", "640x480", 0xA6, 0x85, 32}, {"16in_rgb", "832x624", 0xA5, 0x84, 16},
                   {"pal", "768x576", 0xA8, 0x84, 16}} do
    local monitor, size, spid, mode, depth, corrected = table.unpack(c)
    for _, rom in ipairs{"genuine", "substitute"} do
        local card = rom == "substitute" and "824gc_generic" or "824gc"
        local config = F"{\"cards\":[{\"slot\":\"nubus_c\",\"card\":\"${card}\"}],\"displays\":{\"builtin\":{\"monitor\":\"none\"},\"nubus_c\":{\"monitor\":\"${monitor}\",\"mode\":\"${size}x4\"}}}"
        machine.boot{model = "iici", ram = 8192, rom = "../../data/roms/iici-368cadfe.rom", config = config}
        machine.floppy.drive[0].insert("../../data/systems/System_7_0_1.image")
        machine.rtc.pram.poke(0x46 + 3 * 8, gs.bytes(string.char(0, 0x2C, mode, spid, spid, 0, 0, 0)))
        local suffix = corrected and rom == "substitute" and "-sub" or ""
        local ref = F"gc-iici-${monitor}-${size}x${depth}${suffix}.png"
        mac.reach(ref, 300000000, 600000000, 10000000)
        local s = machine.screen.source
        assert(F"${s.width}x${s.height}" == size and s.depth == depth, F"IIci ${monitor} (${rom}): raster ${s.width}x${s.height}x${s.depth}")
        local g = gdevice()
        assert(g.mode == mode, F"IIci ${monitor} (${rom}): the screen's mode is $${g.mode:02X}")
        mac.check(ref)
        mac.report_row("7.0.1", "824gc", F"fd-boot iici ${monitor} ${size}x${depth} ${rom}")
    end
end

quit()
