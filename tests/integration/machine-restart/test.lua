-- machine.restart — power-cycle the running machine.
--
-- The contract under test:
--   * restart (level 3) tears nothing down: the media, the PRAM and the RTC are
--     the same devices before and after, and the guest cold-boots to the
--     Finder again off the same disk;
--   * a checkpoint restore brings the saved machine back with its medium, and
--     the restored machine's controllers answer at once.

machine.boot{model = "iicx", ram = 8192, video_card = "824gc", rom = vars.ROM}
machine.rtc.time = 3000000000
machine.scsi.bus.attach_hd("../../data/systems/system_6_0_8_20mb_8_24gc.img", 0)

-- First boot to the Finder: the guest mounts the volume and writes to it
-- (boot-time volume metadata lands in the delta).
machine.scheduler.run(200000000)
assert(machine.debug.mac.globals.read("BootDrive") ~= 0, "first boot: nothing booted")
assert(machine.debug.mac.globals.read("SysMap") ~= 0, "first boot: no System file opened")

-- A floppy in the first drive must survive the power cycle too.  Inserted
-- after the boot so the ROM's boot scan never touches it.
assert(files.create(F"${vars.WORK_DIR}/scratch.fd", "floppy", "800K"), "blank floppy created")
machine.floppy.drive[0].insert(F"${vars.WORK_DIR}/scratch.fd", true)
assert(machine.floppy.drive[0].present, "floppy inserted")

-- Capture the identity of everything that must survive.
local hd_stem0 = machine.scsi.bus.device[0].image.delta
local hd_file0 = machine.scsi.bus.device[0].image.source
local fd_file0 = machine.floppy.drive[0].image.source

-- --- Power-cycle (level 3): nothing is torn down. ---------------------------
-- PRAM is the same chip, so a byte the guest wrote is still there; the RTC is
-- the same counter, so it carries on from where it was rather than restarting
-- at the wall clock; RAM is cold.  The probe address is above the ROM overlay,
-- which maps the ROM over low memory until the ROM drops it.
local pram0 = machine.rtc.pram.peek(0x10)
local rtc0 = machine.rtc.time
machine.memory.poke.b(0x500000, 0xA5)
machine.restart()
assert(machine.scsi.bus.device[0].image.delta == hd_stem0, "restart: HD is the same open instance")
assert(machine.floppy.drive[0].image.source == fd_file0, "restart: floppy still inserted")
assert(machine.rtc.pram.peek(0x10) == pram0, "restart: PRAM survives a power cycle")
assert(machine.rtc.time >= rtc0, "restart: the clock keeps ticking (no reseed)")
assert(machine.rtc.time < rtc0 + 5, "restart: the clock keeps ticking (no reseed)")
assert(machine.memory.peek.b(0x500000) == 0, "restart: RAM is cold")
machine.floppy.drive[0].image.eject()
machine.scheduler.run(200000000)
assert(machine.debug.mac.globals.read("BootDrive") ~= 0, "post-restart boot: nothing booted")
assert(machine.debug.mac.globals.read("SysMap") ~= 0, "post-restart boot: no System file opened")
machine.floppy.drive[0].insert(F"${vars.WORK_DIR}/scratch.fd", true)
assert(machine.floppy.drive[0].present, "floppy re-inserted")

-- --- Checkpoint interaction: checkpoint.load brings the saved machine back,
-- media included.
assert(checkpoint.save(F"${vars.WORK_DIR}/restart.checkpoint"), "checkpoint save")
machine.boot{model = "iicx", rom = vars.ROM}
assert(not gs.ok(function() return machine.scsi.bus.device[0].type end), "fresh boot must start with empty drives")
assert(checkpoint.load(F"${vars.WORK_DIR}/restart.checkpoint"), "checkpoint load")
-- The live controller answers directly after the load -- no restart in
-- between.  (checkpoint.load builds the new machine before it destroys the
-- old one; the old controller's teardown once re-attached a pre-machine
-- stand-in then, shadowing machine.scsi until the next boot.)
assert(machine.scsi.bus.device[0].present, "after restore: HD attached")
assert(machine.scsi.bus.device[0].image.source == hd_file0, "after restore: same medium")
assert(gs.ok(function() return machine.scsi.bus.loopback end), "after restore: live controller surface")
assert(#catalog.hd_models > 0, "after restore: the hard disk models")
assert(files.create(F"${vars.WORK_DIR}/after-load.img", "hd", "5M"), "create a second disk")
local bay = machine.attach_media("scsi", 1, "hd", F"${vars.WORK_DIR}/after-load.img")
assert(machine.scsi.bus.device[bay.id].present, "after restore: attach_media reaches the live controller")
assert(machine.nubus.slot[9].card.name == "Macintosh Display Card 8•24 GC", "after restore: the saved card")

quit()
