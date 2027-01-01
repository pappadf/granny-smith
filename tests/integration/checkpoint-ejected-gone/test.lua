-- An ejected floppy, and its file deleted, renamed or replaced (see config.mk).
local mac = dofile("../lib/mac.lua")

local dir = vars.WORK_DIR
local fd, fd2 = dir .. "/fd.image", dir .. "/renamed.image"
local drive = function() return machine.floppy.drive[0] end

machine.register("0123456789abcdef", "20261001T000000Z")
machine.boot{model = "iici", ram = 8192, rom = vars.ROM}
assert(machine.scsi.bus.attach_hd(dir .. "/hd.img", 0) ~= false, "the hard disk did not attach")
mac.wait_desktop(1500000000)

-- Mount the floppy at `path` and eject it in the Finder (Cmd-E), which
-- writes it; `count` disks are listed then.
local function eject(path, count)
    mac.wait_stable(600000000)
    machine.input.keyboard.down("Command")
    machine.scheduler.run(5000000)
    machine.input.keyboard.press("e")
    machine.scheduler.run(5000000)
    machine.input.keyboard.up("Command")
    mac.wait_until(function() return not drive().present end, 10000000, 600000000,
        "the Finder never ejected " .. path)
    assert(#machine.ejected == count, F"${#machine.ejected} ejected disks listed, want ${count}")
    assert(machine.ejected[count].source == path, "the ejected disk is not listed as " .. path)
end
-- The disk in the drive holds what the file `want` does
local n = 0
local function holds(want)
    n = n + 1
    local out = dir .. "/out" .. n .. ".img"
    drive().image.export(out)
    return files.path_compare(out, want) == -1
end

-- a1, written by the guest: `written` is the disk as it was ejected
local written = dir .. "/written.img"
files.mv(dir .. "/a1.image", fd)
assert(drive().insert(fd), "the floppy did not insert")
eject(fd, 1)
assert(machine.export_ejected(fd, written), "export_ejected failed")
assert(files.path_compare(written, fd) ~= -1, "the guest wrote nothing to the floppy")

-- Deleted: every save and load works and the disk is still there
files.rm(fd)
local path = dir .. "/gone.gs"
assert(checkpoint.snapshot("gone"), "deleted: the quick save failed")
assert(checkpoint.load(), "deleted: the quick load failed")
assert(checkpoint.save(path), "deleted: the save failed")
assert(checkpoint.load(path), "deleted: the load failed")
assert(#machine.ejected == 1, "deleted: the disk is no longer listed")
assert(machine.export_ejected(fd, dir .. "/gone.img"), "deleted: export_ejected failed")
assert(files.path_compare(dir .. "/gone.img", written) == -1, "deleted: the exported disk is another")
echo("deleted: saved, restored and exported")

-- Another disk under its name opens as it is; the first stays listed
files.mv(dir .. "/b.image", fd)
assert(drive().insert(fd), "replaced: the floppy did not insert")
assert(holds(fd), "replaced: the new disk is mixed with the old one")
assert(#machine.ejected == 1, "replaced: the old disk is no longer listed")
drive().eject()
assert(#machine.ejected == 1, "replaced: an unwritten disk was listed")
assert(checkpoint.snapshot("replaced"), "replaced: the quick save failed")
echo("replaced: the new disk as it is, the old one kept")

-- The same file again, renamed since: it continues where it was ejected
files.rm(fd)
files.mv(dir .. "/a2.image", fd)
files.mv(fd, fd2)
assert(machine.ejected[1].source == fd2, "renamed: the disk did not follow its file")
assert(checkpoint.snapshot("renamed"), "renamed: the quick save failed")
assert(checkpoint.load(), "renamed: the quick load failed")
assert(drive().insert(fd2), "renamed: the floppy did not insert")
assert(#machine.ejected == 0, "renamed: the reinserted disk is still listed")
assert(holds(written), "renamed: the guest's writes are gone")
eject(fd2, 1)
assert(checkpoint.snapshot("again"), "renamed: the save after a second eject failed")
echo("renamed: the guest's writes kept")
quit()
