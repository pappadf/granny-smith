-- M8 (slice 2) integration: the `files` object class and the images in the
-- machine's bays.
-- Plus boots with one SCSI HD (hd1.img) and one floppy (System 6.0.8).
-- find role=image gives exactly the media in the bays, in tree order.

machine.scheduler.run(50000)

-- Tree shape.
local _ = files
assert(gs.try(function() return files.images end, "gone") == "gone", "files.images is gone")
local images = find{role = "image"}
assert(#images == 2, F"${#images} images in the bays")

-- The floppy drive comes first in the tree (machine.floppy before
-- machine.scsi), then the HD attached at boot.  Pin the catalog-driven
-- attrs so a regression in attribute mapping fails fast. raw_size is the
-- hd1.img file size (HD20SC catalog).
assert(tostring(images[1]) == "machine.floppy.drive[0].image", F"first image ${images[1]}")
assert(images[1].kind == "floppy")
local _ = images[1].source
local hd = machine.scsi.bus.device[0].image
assert(tostring(images[2]) == "machine.scsi.bus.device[0].image", F"second image ${images[2]}")
assert(hd.kind == "hd")
assert(hd.writable == true)
assert(hd.size == 21411840)
local _ = hd.source

-- files.import — copy a small file to a chosen destination.  The
-- destination is required: the core does not choose where media lives.
echo(F"${files.import(\"../../data/roms/plus-v3-4d1f8172.rom\", \"/tmp/imported_rom.bin\")}")
assert(files.path_exists("/tmp/imported_rom.bin"), "files.import did not copy")
assert(not gs.truthy(function() return files.import("../../data/roms/plus-v3-4d1f8172.rom", "") end), "files.import without a destination must fail")

-- A move and a removal run as I/O jobs, as a copy does; the methods that
-- cost a file but answer here and now are marked as taking long too.
for _, n in ipairs({"cp", "mv", "rm", "identify", "path_compare", "find_media", "partmap"}) do
    assert(files.meta.method_info(n).io == true, F"files.${n} is marked io")
end
files.cp("/tmp/imported_rom.bin", "/tmp/moved_rom.bin")
files.mv("/tmp/moved_rom.bin", "/tmp/moved_rom2.bin")
assert(files.path_exists("/tmp/moved_rom2.bin") and not files.path_exists("/tmp/moved_rom.bin"), "files.mv moved the file")
files.rm("/tmp/moved_rom2.bin")
assert(not files.path_exists("/tmp/moved_rom2.bin"), "files.rm removed the file")

quit()
