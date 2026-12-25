-- A checkpoint saved after a floppy write restores (see config.mk).
local mac = dofile("../lib/mac.lua")

local dir = vars.WORK_DIR
machine.boot{model = "iici", ram = 8192, rom = vars.ROM}
assert(machine.scsi.bus.attach_hd(dir .. "/hd.img", 0) ~= false, "the hard disk did not attach")
mac.wait_desktop(1500000000)

-- The floppy mounts ("Disk Tools"); a checkpoint of it unwritten loads
machine.floppy.drive[0].insert(dir .. "/fd.image")
assert(machine.floppy.drive[0].present, "the floppy did not insert")
mac.wait_stable(600000000)
assert(checkpoint.save(dir .. "/inserted.gs"), "save with the floppy in failed")
assert(checkpoint.load(dir .. "/inserted.gs"), "load with the floppy in failed")

-- File > Eject (Cmd-E) on the selected disk: the Finder flushes the volume
-- (a write to track 0) and ejects it
machine.input.keyboard.down("Command")
machine.scheduler.run(5000000)
machine.input.keyboard.press("e")
machine.scheduler.run(5000000)
machine.input.keyboard.up("Command")
mac.wait_until(function() return not machine.floppy.drive[0].present end, 10000000, 600000000,
  "the Finder never ejected the floppy")

assert(checkpoint.save(dir .. "/written.gs"), "save after the floppy write failed")
assert(checkpoint.load(dir .. "/written.gs"), "a checkpoint saved after a floppy write did not load")
assert(not machine.floppy.drive[0].present, "the restore put the ejected floppy back")
-- and the restored machine runs on
machine.scheduler.run(50000000)
echo("checkpoint after a floppy write: saved and restored")
quit()
