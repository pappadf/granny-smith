-- IIcx + 8•24 GC: the picture after a checkpoint load, after Special >
-- Restart, and after a boot that falls back to 1 bpp (see config.mk).
local mac = dofile("../lib/mac.lua")

-- The slot $9 PRAM record: BoardID (2), savedMode, savedSRsrcID, savedRawSRsrcID
local SAVED_MODE, SAVED_RAW_ID = 0x48, 0x4A

local function check_desktop(what, depth, ref)
    local s = machine.screen.source
    assert(s.width == 640 and s.height == 480, F"${what}: raster ${s.width}x${s.height}, want 640x480")
    assert(s.depth == depth, F"${what}: the display scans ${s.depth} bpp, want ${depth}")
    assert(machine.nubus.slot[9].card.gc.state == "gc-on", F"${what}: the accelerator is not on")
    mac.check(ref)
end

-- Boot System 7.1 at the 8 bpp startup mode; `raw_id` replaces the seeded
-- record's savedRawSRsrcID, `substitute` runs the substitute declaration ROM
local function boot(raw_id, substitute)
    machine.boot{model = "iicx", ram = 8192, rom = vars.ROM,
                 slots = "9=824gc,mode=gc_640x480_8bpp" .. (substitute and ",rom=substitute" or "")}
    machine.rtc.time = 3000000000
    machine.scsi.bus.attach_hd(vars.HD, 0)
    if raw_id then machine.rtc.pram.poke(SAVED_RAW_ID, gs.bytes(raw_id, 1)) end
    machine.scheduler.run(280000000)
end

boot()
check_desktop("cold boot", 8, "finder-640x480x8.png")

-- A checkpoint, loaded over another machine: the picture at once, and after
-- the guest has run
local ckpt = F"${vars.WORK_DIR}/gc.checkpoint"
assert(checkpoint.save(ckpt), "checkpoint save")
machine.boot{model = "plus", rom = "../../data/roms/plus-v3-4d1f8172.rom"}
assert(checkpoint.load(ckpt), "checkpoint load")
check_desktop("checkpoint load", 8, "finder-640x480x8.png")
machine.scheduler.run(10000000)
check_desktop("checkpoint load, run on", 8, "finder-640x480x8.png")

-- Special > Restart: the card is reset, and the guest boots at the saved depth
local function restart(ref)
    machine.input.mouse.move(231, 9, "global")
    mac.run_ticks(15)
    machine.input.mouse.click(true)
    mac.run_ticks(30)
    machine.input.mouse.move(231, 124, "global")
    mac.run_ticks(15)
    machine.input.mouse.click(false)
    machine.scheduler.run(20000000)
    assert(machine.nubus.slot[9].card.gc.state == "reset", "Special > Restart did not reset the card")
    assert(machine.rtc.pram.peek(SAVED_MODE) == 0x83, "PrimaryInit threw the saved depth away")
    machine.scheduler.run(280000000)
    check_desktop("Special > Restart", 8, ref)
end
restart("finder-640x480x8.png")

-- A record PrimaryInit does not accept: the guest boots at 1 bpp
boot(0x80)
assert(machine.rtc.pram.peek(SAVED_MODE) == 0x80, "PrimaryInit kept the saved depth")
check_desktop("boot at 1 bpp", 1, "finder-640x480x1.png")

-- The same restart on the substitute ROM, whose driver must not take the tag
-- the GC OS left in the card's DRAM for a running one
boot(nil, true)
restart("finder-sub-640x480x8.png")

echo("PASS: iicx-824gc-restart")
quit()
