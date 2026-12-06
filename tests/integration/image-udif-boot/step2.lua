-- image-udif-boot step 2, a fresh process: restore both checkpoints, then
-- boot the exported disk.

local mac = dofile("../lib/mac.lua")

local dmg = F"${vars.WORK_DIR}/hd.dmg"

-- The quick checkpoint references its disk: the drive is served by the UDIF
-- base and its delta again, not by a copy.
machine.register("0123456789abcdef", "20261003T000000Z")
assert(checkpoint.load(), "quick checkpoint load failed")
assert(machine.scsi.bus.device[0].image.source == dmg, "the quick checkpoint did not reopen the UDIF base")
assert(files.path_exists(F"${machine.scsi.bus.device[0].image.delta}.delta"), "the drive is not served through its delta")
assert(files.verify(dmg), "the base changed under the restore")
mac.check(F"${vars.TEST_DIR}/desktop.png")
machine.scheduler.run(20000000)
mac.wait_stable(400000000)
mac.check(F"${vars.TEST_DIR}/desktop.png")

-- The consolidated one embeds its disk, so it restores without the base:
-- with hd.dmg gone, the restore builds a blank disk of the recorded geometry
-- and fills it from the embedded blocks, and writes no file at the base's path.
files.rm(dmg)
assert(not gs.truthy(function() return files.path_exists(dmg) end), "the base is still there")
assert(checkpoint.load(F"${vars.WORK_DIR}/content.checkpoint"), "consolidated checkpoint load failed")
assert(not gs.truthy(function() return files.path_exists(dmg) end), "the restore fabricated a base file")
mac.check(F"${vars.TEST_DIR}/desktop.png")
machine.scheduler.run(20000000)
mac.wait_stable(400000000)
mac.check(F"${vars.TEST_DIR}/desktop.png")

-- The exported .dmg is a disk in its own right: it boots -- and it is the
-- disk as the first boot left it, still marked in use, so System 7.5 says
-- it was not shut down properly (desktop-exported.png).
machine.boot{model = "iici", ram = 8192, rom = vars.ROM}
machine.rtc.time = 3000000000
machine.scsi.bus.attach_hd(F"${vars.WORK_DIR}/exported.dmg", 0)
machine.scheduler.run(60000000)
mac.wait_stable(900000000)
mac.check(F"${vars.TEST_DIR}/desktop-exported.png")
quit()
