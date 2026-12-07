-- The floppy is attached but nothing has read it yet.
local fd = machine.floppy.drive[0]
assert(fd.image.kind == "floppy", "fd0 is the System 6.0.8 disk")
assert(fd.image.encoding == "raw", "fd0 carries no wrapper layer")
assert(fd.image.reads == 0, "no I/O before the machine runs")
assert(fd.image.writes == 0)

-- The Plus boots from the floppy: its reads are counted.
machine.scheduler.run(30000000)
assert(fd.image.reads > 0, "the boot read the floppy")

-- Ejected, the image is closed at once: it leaves its bay, so its counters
-- no longer feed the light.
echo(F"${fd.eject()}")
assert(gs.try(function() return fd.image.reads end, "gone") == "gone", "an ejected disk is still in its bay")
assert(#find{role = "image"} == 0, "the machine holds no image")
machine.scheduler.run(5000000)

quit()
