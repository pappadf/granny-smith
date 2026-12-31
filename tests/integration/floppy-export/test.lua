-- Integration test: machine.floppy.drive[N].image.export on a Plus.
-- fd0 holds a raw 800K System 6.0.5 disk.  A raw export reproduces it; a
-- DiskCopy 4.2 export adds the header and one 12-byte tag per sector:
-- 84 + 1600 x 512 + 1600 x 12 = 838484 bytes; a MOOF export reads back to
-- the same sectors.  The runner cd's into this
-- directory, so WORK_DIR is absolute.

machine.scheduler.run(50000)
assert(machine.floppy.drive[0].present, "disk not inserted")

assert(machine.floppy.drive[0].image.export(F"${vars.WORK_DIR}/disk.img"), "raw export returned false")
assert(files.path_compare("../../data/systems/System_6_0_5.dsk", F"${vars.WORK_DIR}/disk.img") == -1, "raw export differs from the source")

assert(machine.floppy.drive[0].image.export(F"${vars.WORK_DIR}/disk.dc42"), "DiskCopy export returned false")
assert(files.path_size(F"${vars.WORK_DIR}/disk.dc42") == 838484, "DiskCopy export has the wrong size")

-- .image is the classic Mac name for a DiskCopy file.
assert(machine.floppy.drive[0].image.export(F"${vars.WORK_DIR}/disk.image"), "DiskCopy (.image) export returned false")
assert(files.path_compare(F"${vars.WORK_DIR}/disk.dc42", F"${vars.WORK_DIR}/disk.image") == -1, ".image and .dc42 exports differ")

-- Never overwrites.
assert(gs.try(function() return machine.floppy.drive[0].image.export(F"${vars.WORK_DIR}/disk.dc42") end, false) == false, "export overwrote an existing file")

-- .moof is an Applesauce MOOF: the sectors laid down as GCR bitstreams.
assert(machine.floppy.drive[0].image.export(F"${vars.WORK_DIR}/disk.moof"), "MOOF export returned false")

-- The DiskCopy export mounts back as the same 800K disk.
machine.floppy.drive[0].eject()
machine.floppy.drive[0].insert(F"${vars.WORK_DIR}/disk.dc42")
assert(machine.floppy.drive[0].format == "gcr800", "DiskCopy export did not mount as 800K")

-- So does the MOOF, decoding to the very sectors it was written from.
machine.floppy.drive[0].eject()
machine.floppy.drive[0].insert(F"${vars.WORK_DIR}/disk.moof")
assert(machine.floppy.drive[0].format == "gcr800", "MOOF export did not mount as 800K")
assert(machine.floppy.drive[0].image.export(F"${vars.WORK_DIR}/disk-from-moof.img"), "raw export of the MOOF returned false")
assert(files.path_compare("../../data/systems/System_6_0_5.dsk", F"${vars.WORK_DIR}/disk-from-moof.img") == -1, "MOOF round trip differs from the source")

-- export_name says what an export writes: the source's name where that does,
-- a DiskCopy name for a disk with tags, never a wrapper's ending.
machine.floppy.drive[0].eject()
files.mkdir(F"${vars.WORK_DIR}/names")
for _, c in ipairs{
    {"disk.moof", "disk.moof", "disk.moof"},
    {"disk.dc42", "disk.image", "disk.image"},
    {"disk.dc42", "Tagged.dsk", "Tagged.dc42"},
    {"disk.img", "Plain.dsk", "Plain.dsk"},
    {"disk.img", "Plain", "Plain.img"},
    {"disk.img", "Plain.img.bin", "Plain.img"},
} do
    local from, name, want = c[1], c[2], c[3]
    local path = F"${vars.WORK_DIR}/names/${name}"
    files.cp(F"${vars.WORK_DIR}/${from}", path)
    machine.floppy.drive[0].insert(path)
    local got = machine.floppy.drive[0].image.export_name
    machine.floppy.drive[0].eject()
    assert(got == want, F"${name} would be exported as ${got}, not ${want}")
end
quit()
