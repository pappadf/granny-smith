-- The PRAM a machine is built with, read at instruction 0 (pram.md §4, §8).
-- A real Mac's PRAM has almost always booted before; ours is created with the
-- machine, so the RTC gives it the store such a Mac would have.  The values
-- are each ROM's own, measured: what its _InitUtil writes into invalid XPRAM.

local R = "../../data/roms"

local function assert_token(model, a, b, c, d)
    assert(find{role = 'rtc'}[1].pram.peek(0x0C) == a, F"${model}: XPRAM token byte 0")
    assert(find{role = 'rtc'}[1].pram.peek(0x0D) == b, F"${model}: XPRAM token byte 1")
    assert(find{role = 'rtc'}[1].pram.peek(0x0E) == c, F"${model}: XPRAM token byte 2")
    assert(find{role = 'rtc'}[1].pram.peek(0x0F) == d, F"${model}: XPRAM token byte 3")
end

-- 'NuMc', PRAMInitTbl with default OS Mac and startup device SCSI id 0, the
-- ROM's cold MMFlags, the no-wait bit -- and SysParam valid (its validity
-- byte is physical $10 on the extended RTC), as the ROM's own PRAMInit
-- writes it, with AppleTalk active on the printer port: the configuration's
-- AppleTalk option, seeded at construction.
local function assert_mac_pram(model, rom, mmflags, video81)
    machine.boot{model = model, rom = tostring(R) .. "/" .. tostring(rom)}
    assert(machine.scheduler.instr_count == 0, F"${model}: the machine ran before the read")
    assert_token(model, 0x4E, 0x75, 0x4D, 0x63)
    assert(find{role = 'rtc'}[1].pram.peek(0x77) == 0x01, F"${model}: default OS != Macintosh")
    assert(find{role = 'rtc'}[1].pram.boot_device == 0, F"${model}: startup device != SCSI id 0")
    assert(find{role = 'rtc'}[1].pram.peek(0x81) == video81, F"${model}: default video device byte")
    assert(find{role = 'rtc'}[1].pram.peek(0x8A) == mmflags, F"${model}: MMFlags ${find{role = 'rtc'}[1].pram.peek(0x8A)}, want ${mmflags}")
    assert((find{role = 'rtc'}[1].pram.peek(0x01) & 0x80) ~= 0, F"${model}: Start Manager wait not disabled")
    assert(find{role = 'rtc'}[1].pram.peek(0x10) == 0xA8, F"${model}: SysParam not marked valid")
    assert((find{role = 'rtc'}[1].pram.peek(0x13) & 0x0F) == 1, F"${model}: AppleTalk not active on the printer port")
end

assert_mac_pram("iix", "iix-iicx-se30-97221136.rom", 0x00, 0x00)
assert_mac_pram("iicx", "iix-iicx-se30-97221136.rom", 0x00, 0x00)
assert_mac_pram("se30", "iix-iicx-se30-97221136.rom", 0x00, 0x00)
assert_mac_pram("iifx", "iifx-4147dd77.rom", 0x00, 0x00)
assert_mac_pram("q700", "q700-q900-420dbff3.rom", 0x00, 0x00)
assert_mac_pram("q900", "q700-q900-420dbff3.rom", 0x00, 0x00)
assert_mac_pram("q950", "q950-3dc27823.rom", 0x00, 0x00)
-- The IIci and IIsi ROMs name the built-in video as the default video device.
assert_mac_pram("iici", "iici-368cadfe.rom", 0x00, 0x80)
assert_mac_pram("iisi", "iisi-36b7fb6c.rom", 0x00, 0x80)
-- The AV ROM's cold MMFlags is $05.
assert_mac_pram("q840av", "q840av-q660av-5bf10fd1.rom", 0x05, 0x00)
assert_mac_pram("q660av", "q840av-q660av-5bf10fd1.rom", 0x05, 0x00)
-- PDM: the ROM's $05 plus bit 5, which both 7.5 and 8.1 leave set once
-- booted -- on blank MMFlags 8.1 sets it itself and restarts (the double
-- boot).
assert_mac_pram("pm6100", "pm6100-pm7100-pm8100-9feb69b3.rom", 0x25, 0x00)
assert_mac_pram("pm7100", "pm6100-pm7100-pm8100-9feb69b3.rom", 0x25, 0x00)
assert_mac_pram("pm8100", "pm6100-pm7100-pm8100-9feb69b3.rom", 0x25, 0x00)

-- The Plus ROM's token is 'Bugs', and it keeps no Start Manager table.
machine.boot{model = "plus", rom = F"${R}/plus-v3-4d1f8172.rom"}
assert_token("plus", 0x42, 0x75, 0x67, 0x73)
assert(find{role = 'rtc'}[1].pram.peek(0x77) == 0, "plus: a Start Manager table it does not have")
assert(find{role = 'rtc'}[1].pram.peek(0x8A) == 0, "plus: MMFlags")

-- Open Firmware machines start from zero: their NVRAM wants its partition
-- format first.
machine.boot{model = "pm7500", rom = F"${R}/pm7500-pm8500-pm9500-96cd923d.rom"}
assert(find{role = 'rtc'}[1].pram.peek(0x0C) == 0, "pm7500: an XPRAM token on an Open Firmware machine")

-- The ROM keeps the store: the XPRAM token, the table and the seeded
-- SysParam survive its init.
machine.boot{model = "se30", rom = F"${R}/iix-iicx-se30-97221136.rom"}
machine.scheduler.run(30000000)
assert_token("se30 booted", 0x4E, 0x75, 0x4D, 0x63)
assert(find{role = 'rtc'}[1].pram.boot_device == 0, "se30 booted: the ROM rewrote the startup device")
assert(find{role = 'rtc'}[1].pram.peek(0x10) == 0xA8, "se30 booted: SysParam no longer valid")
assert((find{role = 'rtc'}[1].pram.peek(0x13) & 0x0F) == 1, "se30 booted: the ROM reset AppleTalk")

-- The startup device follows a disk elsewhere, through the core's formula --
-- set as the page does, before the machine runs (a running System has the
-- PRAM write-protected, and the setter honours that like any PRAM write).
assert(find{role = 'rtc'}[1].read_only, "se30 booted: the ROM left the PRAM writable")
machine.boot{model = "se30", rom = F"${R}/iix-iicx-se30-97221136.rom"}
find{role = 'rtc'}[1].pram.boot_device = 5
assert(find{role = 'rtc'}[1].pram.boot_device == 5, "boot_device does not read back")
assert(find{role = 'rtc'}[1].pram.peek(0x7B) == 0xDA, "boot_device: refnum -(33+5) low byte")

-- AppleTalk Inactive is the printer port in use by a serial driver (2).
machine.boot{model = "se30", rom = F"${R}/iix-iicx-se30-97221136.rom", config = "{\"options\":{\"appletalk\":\"inactive\"}}"}
assert((find{role = 'rtc'}[1].pram.peek(0x13) & 0x0F) == 2, "se30: AppleTalk Inactive still seeded active")

-- The addressing option is MMFlags bit 0.  32-bit seeds what a System booted
-- that way leaves ($05), around the family's other bits; 24-bit clears bit 0.
machine.boot{model = "iici", rom = F"${R}/iici-368cadfe.rom", config = "{\"options\":{\"addressing\":\"32\"}}"}
assert(find{role = 'rtc'}[1].pram.peek(0x8A) == 0x05, F"iici: addressing 32 MMFlags ${find{role = 'rtc'}[1].pram.peek(0x8A)}")
machine.boot{model = "se30", rom = F"${R}/iix-iicx-se30-97221136.rom", config = "{\"options\":{\"addressing\":\"32\"}}"}
assert(find{role = 'rtc'}[1].pram.peek(0x8A) == 0x05, F"se30: addressing 32 MMFlags ${find{role = 'rtc'}[1].pram.peek(0x8A)}")
machine.boot{model = "q840av", rom = F"${R}/q840av-q660av-5bf10fd1.rom", config = "{\"options\":{\"addressing\":\"24\"}}"}
assert(find{role = 'rtc'}[1].pram.peek(0x8A) == 0x04, F"q840av: addressing 24 MMFlags ${find{role = 'rtc'}[1].pram.peek(0x8A)}")
-- A family whose ROM runs one mode only has no such option.
assert(gs.try(function() return machine.boot{model = "plus", rom = F"${R}/plus-v3-4d1f8172.rom", config = "{\"options\":{\"addressing\":\"32\"}}"} end, false) ~= true, "plus: took an addressing option")

-- The startup device the configuration names is the record's: a hard disk at
-- ID 4 instead of ID 0, and "no default".
machine.boot{model = "se30", rom = F"${R}/iix-iicx-se30-97221136.rom", config = "{\"storage\":[{\"bay\":\"machine.scsi.bus.device[4]\",\"type\":\"hd\"}]}"}
assert(find{role = 'rtc'}[1].pram.boot_device == 4, "se30: the startup record does not name ID 4")
machine.boot{model = "se30", rom = F"${R}/iix-iicx-se30-97221136.rom", config = "{\"startup\":null}"}
assert(find{role = 'rtc'}[1].pram.boot_device == -1, "se30: startup null still names a device")

echo("pram-construction: all checks passed")
quit()
