-- Integration test: a disk the running machine has attached is browsed
-- read-only, as the guest has written it (#465).
--
-- The VFS used to refuse every path inside it ("Resource busy"): the guest's
-- writes land in the image's delta, which a mount of the file cannot see.
-- It now mounts the disk's live view (base + delta, image_live_source).
-- base.img is a second copy of the same disk the machine never touches.
-- The runner cd's into tests/integration/; WORK_DIR is absolute.

local mac = dofile("../lib/mac.lua")

local hd = F"${vars.WORK_DIR}/hd.img"
local base = F"${vars.WORK_DIR}/base.img"
local vol = F"${hd}/partition1"

-- Names in a listing, as a set.
local function names(path)
  local set = {}
  for _, e in ipairs(files.list(path)) do set[e.name] = true end
  return set
end

-- Boot System 6 from the disk to the Finder.
machine.rtc.time = "2026-04-26T21:30:36"
machine.scheduler.run(30000000)
mac.wait_stable(200000000)
local image = machine.scsi.bus.device[0].image
local ds_err = machine.debug.mac.globals.read("DSErrCode") -- what the boot left there
assert(image.writable, "the hard disk is not attached writable")

-- Listed, partitions and folders, while the machine runs.
assert(#files.list(hd) > 0, "the attached disk's partitions cannot be listed")
local before = names(vol)
assert(before["System Folder"], "the attached disk's volume cannot be listed")
assert(names(F"${vol}/System Folder")["Finder"], "a folder inside the attached disk cannot be listed")

-- A file reads as it is on the disk, byte for byte.
assert(files.path_compare(F"${vol}/System Folder/System", F"${base}/partition1/System Folder/System") == -1,
  "a file read through the attached disk differs from the disk's file")
files.cat(F"${vol}/System Folder/System") -- an error if it cannot be read

-- The guest makes a folder (open the disk's window, File > New Folder): the
-- listing shows it, though the image file itself has not changed.
local writes = image.writes
mac.double_click(472, 50)
mac.wait_stable(300000000)
machine.input.keyboard.down(0x37)
machine.scheduler.run(2000000)
machine.input.keyboard.press(0x2D)
machine.scheduler.run(2000000)
machine.input.keyboard.up(0x37)
mac.wait_stable(300000000)
assert(image.writes > writes, "the guest wrote nothing to the disk")
assert(not before["Empty Folder"], "the disk had an Empty Folder before the guest made one")
assert(names(vol)["Empty Folder"], "the listing does not show the folder the guest made")
assert(not names(F"${base}/partition1")["Empty Folder"], "the untouched copy shows the guest's folder")

-- A file copies out of it (an I/O job), resource fork and all.
files.cp(F"${vol}/System Folder/Finder", F"${vars.WORK_DIR}/Finder")
assert(files.path_compare(F"${vars.WORK_DIR}/Finder", F"${base}/partition1/System Folder/Finder") == -1,
  "the Finder copied out of the attached disk differs")
assert(files.path_exists(F"${vars.WORK_DIR}/._Finder"), "the Finder copied out without its resource fork")

-- Nothing writes into it: read-only, with that reason.
local function refused(what, fn, want)
  local ok, err = pcall(fn)
  assert(not ok, what .. " was allowed")
  assert(tostring(err):find(want, 1, true), what .. ": " .. tostring(err))
end
-- (Paths are built outside the closures: an F"" template sees its own
-- function's locals, not upvalues.)
local new_dir, into, folder, moved = vol .. "/New", vol .. "/x", vol .. "/Empty Folder", vol .. "/Moved"
refused("mkdir in the attached disk", function() return files.mkdir(new_dir) end, "Read-only file system")
refused("a copy into the attached disk", function() return files.cp(base, into) end, "Read-only file system")
refused("rm in the attached disk", function() return files.rm(folder) end, "Read-only file system")
refused("mv in the attached disk", function() return files.mv(folder, moved) end, "Read-only file system")
assert(names(vol)["Empty Folder"], "the refused rm removed the folder")
-- ...nor over the image file itself (#459: the guest is using it).
refused("a copy over the attached disk", function() return files.cp(base, hd) end, "E_BUSY")

-- The guest goes on using the disk.
mac.double_click(472, 50)
mac.wait_stable(300000000)
assert(machine.debug.mac.globals.read("DSErrCode") == ds_err, "system error after the disk was browsed")
assert(names(vol)["Empty Folder"], "the attached disk cannot be listed after more guest work")

quit()
