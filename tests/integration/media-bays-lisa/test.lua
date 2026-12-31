assert(machine.disk.present, "hd= attached the ProFile")
local images = find{role = "image"}
assert(#images == 1, "the ProFile's image is the machine's, like every drive's")
assert(tostring(images[1]) == "machine.disk.image" and images[1].kind == "profile", "and is a ProFile")
assert(gs.try(function() return machine.attach_cdrom(F"${vars.WORK_DIR}/pro.img") end, "none") == "none", "no CD bay on a Lisa")
local bays = find{role = "disk"}
assert(#bays == 1 and tostring(bays[1]) == "machine.disk", "the ProFile is the Lisa's one disk bay")
assert(machine.disk.type == "hd" and machine.disk.unit == 0, "a hard disk's bay, unit 0")
assert(machine.disk.position == "ProFile port \u{b7} External", F"the bay's position: ${machine.disk.position}")
machine.disk.eject()
assert(not machine.disk.present, "the bay's eject took the ProFile out")
assert(gs.try(function() return machine.disk.image.source end, "gone") == "gone", "no image in the empty ProFile")
local b = machine.attach_hd(F"${vars.WORK_DIR}/pro.img")
assert(tostring(b) == "machine.disk", F"attach_hd on a Lisa uses the ProFile: ${b}")
assert(machine.disk.present, "and it is attached")
assert(machine.disk.image.source == F"${vars.WORK_DIR}/pro.img", "and the image in it")
assert(machine.disk.image.export_name == "pro.img", "a ProFile exports as its raw blocks")

-- An eject hands the image back: it is closed and leaves its bay.  The
-- diskette's does the same (the Lisa FDC does not keep it open for a
-- reinsert); one the guest wrote to is listed as ejected and continues its
-- writes when the same file goes in again.
local n = #find{role = "image"}
machine.floppy.drive[0].insert(F"${vars.TEST_DATA}/systems/System_2_0_1.dsk")
assert(#find{role = "image"} == n + 1, "the diskette is in its bay")
assert(machine.floppy.drive[0].image.writable, "inserted writable by default")
assert(machine.floppy.drive[0].type == "floppy" and machine.floppy.drive[0].unit == 0, "the drive is a floppy bay")
machine.floppy.drive[0].eject()
assert(#find{role = "image"} == n, "the ejected diskette is closed")
local m = #find{role = "image"}
machine.disk.eject()
assert(#find{role = "image"} == m - 1, "the ejected ProFile's image is still open")

-- A blank ProFile is checkpointed and restored like any disk, though it has
-- no file name to save.
machine.disk.insert()
assert(machine.disk.present, "a blank ProFile")
assert(checkpoint.save(F"${vars.WORK_DIR}/blank.checkpoint"), "checkpoint save")
assert(checkpoint.load(F"${vars.WORK_DIR}/blank.checkpoint"), "checkpoint load")
assert(machine.disk.present, "the blank ProFile survived the restore")
assert(machine.disk.image.kind == "profile", "as a ProFile")

-- The ProFile's image is the one image node every drive has, and its export
-- (once machine.disk.save) is that node's: the consolidated 532-byte blocks.
assert(machine.disk.image.kind == "profile", "machine.disk.image is not the ProFile's")
assert(machine.disk.image.tag_bytes == 20, "a ProFile carries 20 tag bytes beside each sector")
assert(machine.disk.image.sectors == 9728, "the blank ProFile is not the 5 MB one")
assert(machine.disk.image.source == "", "a blank ProFile has no source")
assert(machine.disk.image.export(F"${vars.WORK_DIR}/saved-profile.image"), "hd.image.export")
assert(files.path_size(F"${vars.WORK_DIR}/saved-profile.image") == 9728 * 532, "the export is not 9728 532-byte blocks")
machine.disk.eject()
assert(not machine.disk.present, "the bay's eject took the ProFile out")
assert(gs.try(function() return machine.disk.image.kind end, "gone") == "gone", "an empty ProFile has an image node")

-- The diskette's node likewise, present only while a disk is clamped.
machine.floppy.drive[0].insert(F"${vars.TEST_DATA}/systems/System_2_0_1.dsk")
assert(machine.floppy.drive[0].image.kind == "floppy", "drive[0].image is not a floppy")
assert(machine.floppy.drive[0].image.tag_bytes == 12, "a Lisa diskette carries 12 tag bytes beside each sector")
machine.floppy.drive[0].eject()
assert(not machine.floppy.drive[0].present, "the drive's eject left the diskette in")
assert(gs.try(function() return machine.floppy.drive[0].image.kind end, "gone") == "gone", "an empty drive has an image node")

-- A Lisa has no SCSI.  After a Mac with a controller was booted and replaced,
-- machine.scsi must not answer from that Mac's controller: a Lisa has no
-- machine.scsi at all (no pre-machine stand-in either).
machine.boot{model = "plus", rom = "../../data/roms/plus-v3-4d1f8172.rom"}
assert(gs.try(function() return machine.scsi.bus.loopback end, "none") ~= "none", "the Plus has a live controller")
machine.boot{model = "lisa", rom = vars.ROM}
assert(gs.try(function() return machine.scsi.bus.loopback end, "none") == "none", "a Lisa has no SCSI controller to answer")
assert(gs.try(function() return machine.scsi.bus.device[0].type end, "none") == "none", "nor SCSI devices")
assert(gs.try(function() return machine.scsi end, "none") == "none", "a Lisa has no machine.scsi")
assert(#catalog.hd_models > 0, "the hard disk models answer from the catalog")
echo("media-bays-lisa-ok")
quit()
