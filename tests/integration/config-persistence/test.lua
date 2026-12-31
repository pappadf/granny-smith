-- Configuration seeding and persistence (see config.mk).

local mac = dofile("../lib/mac.lua")

-- The machine the document built: cards, storage.
local function assert_built(when)
    assert(machine.board.nubus_bridge.slot[12].card.id == "mdc_8_24", F"${when}: slot C's card")
    assert(machine.board.nubus_bridge.slot[13].card.id == "display_card_24ac", F"${when}: slot D's card")
    local bays = mac.storage_bays()
    assert(#bays == 3, F"${when}: ${#bays} storage bays")
    assert(gs.contains(machine.scsi[1].bus.device[5].position, "External SCSI"), F"${when}: the external disk")
end

-- The three records as the guest left them: AppleTalk active on the printer
-- port, the startup disk at ID 1, the built-in video at 4 bpp.
local function assert_guest_records(when)
    assert((machine.rtc.pram.peek(0x13) & 0x0F) == 1, F"${when}: the guest's AppleTalk choice was lost")
    assert(machine.rtc.pram.boot_device == 1, F"${when}: the guest's startup disk was lost")
    assert(machine.rtc.pram.peek(0x48) == 0x82, F"${when}: the guest's video mode was lost")
end

machine.boot{model = "q900", rom = vars.ROM, config = "{\"options\":{\"appletalk\":\"inactive\"},\"cards\":[{\"slot\":\"nubus_c\",\"card\":\"mdc_8_24\"},{\"slot\":\"nubus_d\",\"card\":\"display_card_24ac\"}],\"displays\":{\"builtin\":{\"monitor\":\"13in_rgb\",\"mode\":\"640x480x8\"}},\"storage\":[{\"bay\":\"machine.scsi[0].bus.device[2]\",\"type\":\"hd\"},{\"bay\":\"machine.scsi[0].bus.device[3]\",\"type\":\"cd\"},{\"bay\":\"machine.scsi[1].bus.device[5]\",\"type\":\"hd\"}],\"startup\":{\"bay\":\"machine.scsi[0].bus.device[2]\"}}"}

-- --- Seeded at construction. ---------------------------------------------------
assert(machine.scheduler.instr_count == 0, "the machine ran before the read")
-- Inactive is port B in use by a serial driver (2), as the Chooser writes it.
assert((machine.rtc.pram.peek(0x13) & 0x0F) == 2, "AppleTalk not seeded inactive")
assert(machine.rtc.pram.boot_device == 2, "startup disk not seeded at ID 2")
assert(machine.rtc.pram.peek(0x47) == 0x2B, "built-in video's record: BoardID")
assert(machine.rtc.pram.peek(0x48) == 0x83, "built-in video's record: 8 bpp")
assert_built("built")

-- --- The guest changes them (as the Chooser, Startup Disk and Monitors do). ----
-- SysParam's port configuration (logical byte 3): port B's use AppleTalk (1)
-- rather than a serial driver (2).
assert(machine.rtc.pram.peek(0x13) == 0x02, F"the seeded port configuration ${machine.rtc.pram.peek(0x13):02x}")
machine.rtc.pram.poke(0x13, gs.bytes(0x01, 1))
machine.rtc.pram.boot_device = 1
machine.rtc.pram.poke(0x48, gs.bytes(0x82, 1))
machine.scheduler.run(60000000)
assert_guest_records("running")

-- --- Reset, power cycle, checkpoint: nothing seeds again. ----------------------
machine.reset()
machine.scheduler.run(60000000)
assert_guest_records("after machine.reset")
assert_built("after machine.reset")

machine.restart()
machine.scheduler.run(60000000)
assert_guest_records("after machine.restart")
assert_built("after machine.restart")

assert(checkpoint.save(F"${vars.WORK_DIR}/persist.checkpoint"), "checkpoint save")
machine.boot{model = "q900", rom = vars.ROM}
assert(machine.rtc.pram.boot_device == 0, "the default machine's startup disk")
assert(checkpoint.load(F"${vars.WORK_DIR}/persist.checkpoint"), "checkpoint load")
assert_guest_records("after a checkpoint round trip")
assert_built("after a checkpoint round trip")
machine.scheduler.run(60000000)
assert_guest_records("running the restored machine")
quit()
