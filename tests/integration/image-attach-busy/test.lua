-- Integration test: the image VFS and a file the emulator holds writable.
-- Such a file is browsed read-only through the disk's live view (#465);
-- what writes over it is refused.  The runner cd's into tests/integration/;
-- WORK_DIR is absolute.  Paths used inside closures are built outside them:
-- an F"" template sees its own function's locals, not the script's.

local dmg = F"${vars.WORK_DIR}/fixture.dmg"
local fd = F"${vars.WORK_DIR}/floppy.dsk"
local ro = "../../data/systems/System_6_0_8.dsk"
local raw = F"${vars.WORK_DIR}/hd.img"

-- True when `path` lists with at least one entry.
local function lists(path)
  return gs.truthy(function() return #files.list(path) > 0 end)
end
local dmg_vol, fd_vol, raw_vol = dmg .. "/partition1", fd .. "/partition1", raw .. "/partition1"

-- Readable through the VFS while nothing holds them.
assert(#files.list(F"${dmg}/partition1") > 0, "the .dmg is not readable before attach")
assert(#files.list(F"${fd}/partition1") > 0, "the floppy is not readable before insert")

-- A hard disk attached writable: still listed, now through its live view
-- (the decoded disk, base and delta), and nothing copies over it.  The key
-- is the path the user named, not the decoded disk the SCSI device opened.
machine.scsi.bus.attach_hd(dmg, 2)
assert(lists(dmg_vol), "a writable hard disk cannot be browsed")
assert(not gs.ok(function() return files.cp(fd, dmg) end), "a copy over an attached hard disk was allowed")

-- A floppy inserted writable is browsed the same way (its tags left out).
machine.floppy.drive[0].insert(fd, true)
assert(lists(fd_vol), "a writable floppy cannot be browsed")
assert(not gs.ok(function() return files.cp(ro, fd) end), "a copy over an inserted floppy was allowed")

-- A checkpoint taken with the floppy in, for the restore below.
assert(checkpoint.save(F"${vars.WORK_DIR}/in.checkpoint"), "checkpoint save with the floppy in")

-- Ejected, the floppy's file is released at once: the VFS serves the file
-- again and a file inside it copies out, resource fork and all.  The image
-- used to stay open until the machine went away ("cannot read resource fork
-- ... Resource busy").
machine.floppy.drive[0].eject()
assert(#files.list(F"${fd}/partition1") > 0, "an ejected floppy cannot be browsed")
files.cp(F"${fd}/partition1/System Folder/Finder", F"${vars.WORK_DIR}/Finder")
assert(files.path_exists(F"${vars.WORK_DIR}/._Finder"), "the Finder copied out of the ejected floppy without its resource fork")

-- Deleted and replaced by another file under the same name, it inserts and
-- ejects again like a new disk.
files.rm(fd)
assert(not gs.truthy(function() return files.path_exists(fd) end), "the ejected floppy could not be removed")
files.cp(ro, fd)
machine.floppy.drive[0].insert(fd, true)
assert(lists(fd_vol), "the re-inserted floppy cannot be browsed")
machine.floppy.drive[0].eject()
assert(#files.list(F"${fd}/partition1") > 0, "the floppy ejected a second time cannot be browsed")

-- A checkpoint taken while the disk was in restores after the eject, disk and
-- all; one taken after it restores with the drive empty.
assert(checkpoint.save(F"${vars.WORK_DIR}/out.checkpoint"), "checkpoint save with the drive empty")
assert(checkpoint.load(F"${vars.WORK_DIR}/in.checkpoint"), "the checkpoint taken with the floppy in does not restore")
assert(machine.floppy.drive[0].present, "the restored machine lost its floppy")
assert(machine.floppy.drive[0].image.source == fd, "the restored drive holds another disk")
assert(checkpoint.load(F"${vars.WORK_DIR}/out.checkpoint"), "the checkpoint taken with the drive empty does not restore")
assert(not machine.floppy.drive[0].present, "the drive ejected before the save holds a disk after the restore")
machine.floppy.drive[0].insert(fd, true)

-- Attached before the VFS ever mounted it: the first mount is the live one.
machine.scsi.bus.attach_hd(raw, 4)
assert(lists(raw_vol), "a disk attached before its first mount cannot be browsed")
assert(not gs.ok(function() return files.cp(ro, raw) end), "a copy over a disk attached before its first mount was allowed")

-- machine.restart tears nothing down, so the disk never stops being held.
machine.restart()
assert(lists(dmg_vol), "a .dmg cannot be browsed after machine.restart")
assert(not gs.ok(function() return files.cp(fd, dmg) end), "a copy over the .dmg was allowed after machine.restart")

-- A read-only (write-protected) insert leaves nothing the VFS cannot see:
-- still served.
machine.floppy.drive[1].insert(ro, false)
assert(#files.list(F"${ro}/partition1") > 0, "a read-only floppy cannot be browsed")

quit()
