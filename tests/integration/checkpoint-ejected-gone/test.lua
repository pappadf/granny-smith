-- Saves and loads after an ejected floppy's file is gone (see config.mk).
local mac = dofile("../lib/mac.lua")

local dir = vars.WORK_DIR
local fd = dir .. "/fd.image"

machine.register("0123456789abcdef", "20261001T000000Z")
machine.boot{model = "iici", ram = 8192, rom = vars.ROM}
assert(machine.scsi.bus.attach_hd(dir .. "/hd.img", 0) ~= false, "the hard disk did not attach")
mac.wait_desktop(1500000000)

-- Insert a fresh copy of the floppy, let it mount, eject it in the Finder
-- (Cmd-E): mounting and ejecting it wrote to it, so it is listed.
local function insert_and_eject(what)
    files.cp(dir .. "/disk.image", fd)
    local drive = machine.floppy.drive[0]
    assert(drive.insert(fd), what .. ": the floppy did not insert")
    mac.wait_stable(600000000)
    assert(drive.image.writes > 0, what .. ": the guest wrote nothing to the floppy")
    machine.input.keyboard.down("Command")
    machine.scheduler.run(5000000)
    machine.input.keyboard.press("e")
    machine.scheduler.run(5000000)
    machine.input.keyboard.up("Command")
    mac.wait_until(function() return not drive.present end, 10000000, 600000000,
        what .. ": the Finder never ejected the floppy")
    assert(#machine.ejected == 1, what .. ": the ejected floppy is not listed")
end

-- With its file there the disk stays listed through a save and a load
insert_and_eject("present")
assert(checkpoint.snapshot("present"), "quick save with the file there failed")
assert(checkpoint.load(), "quick load with the file there failed")
assert(#machine.ejected == 1, "a load with the file there dropped the ejected floppy")

-- Deleted after the save: that save still loads, without the disk
files.rm(fd)
assert(checkpoint.load(), "a quick checkpoint listing a deleted floppy did not load")
assert(#machine.ejected == 0, "the load kept a floppy whose file is gone")

-- Deleted, or another file in its place, before the save
local function gone(what, kind, take_away)
    what = what .. ", " .. kind
    insert_and_eject(what)
    take_away()
    local path = dir .. "/gone.gs"
    if kind == "quick" then
        assert(checkpoint.snapshot("gone"), what .. ": the save failed")
    else
        assert(checkpoint.save(path), what .. ": the save failed")
    end
    assert(#machine.ejected == 0, what .. ": the save kept a floppy whose file is gone")
    if kind == "quick" then
        assert(checkpoint.load(), what .. ": the load failed")
    else
        assert(checkpoint.load(path), what .. ": the load failed")
    end
    assert(not machine.floppy.drive[0].present, what .. ": the load put the floppy back")
    machine.scheduler.run(20000000)
    if files.path_exists(fd) then files.rm(fd) end
end
local function delete() files.rm(fd) end
local function replace()
    files.rm(fd)
    files.cp(dir .. "/other.dsk", fd)
end
for _, kind in ipairs{"quick", "consolidated"} do
    gone("deleted", kind, delete)
    gone("replaced", kind, replace)
end

echo("ejected floppies whose files are gone: saved and restored")
quit()
