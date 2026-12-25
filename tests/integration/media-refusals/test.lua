-- Media a machine cannot use are refused, with the reason (see config.mk).

machine.boot{model = "plus", rom = F"${vars.WORK_DIR}/plus.rom"}
local fd = machine.floppy.drive[0]

-- An 800K drive reads 400K and 800K disks: a 1.4 MB one is refused.
assert(fd.insert(F"${vars.WORK_DIR}/fd1440.image") == false, "the 800K drive took a 1.4 MB disk")
assert(not fd.present, "a refused disk is in the drive")
assert(fd.insert(F"${vars.WORK_DIR}/fd800.dsk"), "the 800K drive refused an 800K disk")
fd.eject()

-- The running machine's ROM stays where it is, by file and by folder.
local function refused(fn) return gs.try(fn, "refused") == "refused" end
assert(refused(function() return files.rm(F"${vars.WORK_DIR}/plus.rom") end), "files.rm removed the running ROM")
assert(refused(function() return files.rm(vars.WORK_DIR) end), "files.rm removed the running ROM's folder")
assert(refused(function() return files.mv(F"${vars.WORK_DIR}/plus.rom", F"${vars.WORK_DIR}/x.rom") end),
       "files.mv moved the running ROM")
assert(files.path_exists(F"${vars.WORK_DIR}/plus.rom"), "the running ROM is gone")

-- A hard disk comes out of a machine that has not run (being configured)...
local bay = machine.attach_hd(F"${vars.WORK_DIR}/hd.img", 0)
assert(bay, "attach_hd")
assert(machine.scsi.bus.device[0].eject(), "a machine that has not run refused the eject")
assert(machine.attach_hd(F"${vars.WORK_DIR}/hd.img", 0), "attach_hd again")
-- ...and stays in once it has: the Mac may have it mounted.
machine.scheduler.run(1000000)
local ok, err = pcall(function() return machine.scsi.bus.device[0].eject() end)
assert(not ok and tostring(err):find("shut the machine down first"), F"a running machine's hard disk came out: ${err}")
assert(machine.scsi.bus.device[0].present, "the hard disk is gone")

-- After a shut down, the ROM is a file like any other.
machine.shutdown()
local gone, why = pcall(function() return files.rm(F"${vars.WORK_DIR}/plus.rom") end)
assert(gone and not files.path_exists(F"${vars.WORK_DIR}/plus.rom"), F"files.rm refused the ROM of no machine: ${why}")

echo("media-refusals-ok")
quit()
