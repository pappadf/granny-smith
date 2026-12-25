-- Integration test: a nested image's key does not depend on its spelling
-- (see config.mk).

local outer = F"${vars.WORK_DIR}/outer.img"

-- The attached floppy, by the spelling fd0 used and the same path in another
-- case.  Both resolve to the one source key, the attached image's, so both
-- are served through its live view (base + the drive's writes), never the
-- image file underneath: the same listing, and the same mount -- the second
-- spelling adds none.  A spelling with its own key would mount the file a
-- second time.
local function listing(path)
  local t = {}
  for _, e in ipairs(files.list(path)) do
    t[#t + 1] = F"${e.name}:${e.kind}:${e.size}:${e.rsrc_size}:${e.mtime}"
  end
  table.sort(t)
  return table.concat(t, "|")
end
local mounts = files.mounts.count
local first = listing(outer .. "/partition1/inner.img/partition1")
assert(first ~= "", "the attached floppy's volume lists nothing")
assert(files.mounts.count == mounts + 1, "the attached floppy was not mounted once")
local live
for i = 0, files.mounts.count - 1 do
  if files.mounts[i].path == outer .. "/partition1/inner.img" then live = files.mounts[i] end
end
assert(live and not live.busy and not live.stale, "the attached floppy is not served through a live mount")
assert(listing(outer .. "/PARTITION1/INNER.IMG/partition1") == first, "another case lists differently")
assert(files.mounts.count == mounts + 1, "another case mounted the floppy a second time")

-- "partition01" is no spelling of partition1 (partition names are the disk's,
-- with no leading zero), so it names nothing, and reads nothing stale.
assert(not gs.truthy(function() return files.list(outer .. "/partition01/inner.img/partition1") end),
  "partition01 is served")
assert(files.mounts.count == mounts + 1, "partition01 mounted something")

-- The outer volume lists under either case, and holds the one file.
assert(#files.list(outer .. "/partition1") == 1, "the outer volume holds inner.img")
assert(#files.list(outer .. "/PARTITION1") == 1, "the partition name is matched without regard to case")

-- cd takes a bare image path as ls does: into the image (its partitions)
files.cd(outer)
assert(files.pwd():sub(-10) == "/outer.img", F"cd into the image: ${files.pwd()}")
files.cd("/")

quit()
