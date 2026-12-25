-- Integration test: a nested image's key does not depend on its spelling
-- (see config.mk).

local outer = F"${vars.WORK_DIR}/outer.img"

-- The attached floppy, three ways: none may be served from the image file
-- underneath the drive's writes.
for _, p in ipairs({"partition1/inner.img/partition1", "PARTITION1/INNER.IMG/partition1",
                    "partition01/inner.img/partition1"}) do
    assert(not gs.truthy(function() return files.list(outer .. "/" .. p) end), F"served while attached writable: ${p}")
end

-- The outer volume lists under either case, and holds the one file.
assert(#files.list(outer .. "/partition1") == 1, "the outer volume holds inner.img")
assert(#files.list(outer .. "/PARTITION1") == 1, "the partition name is matched without regard to case")

-- cd takes a bare image path as ls does: into the image (its partitions)
files.cd(outer)
assert(files.pwd():sub(-10) == "/outer.img", F"cd into the image: ${files.pwd()}")
files.cd("/")

quit()
