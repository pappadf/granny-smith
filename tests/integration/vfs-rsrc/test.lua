-- Integration test: synthetic resource-fork VFS tree.
-- Runner cd's into this directory; paths are relative.

-- Mount the System 6 floppy explicitly so the rest of the script uses a
-- stable image-VFS path.
assert(files.identify("../../data/systems/System_6_0_5.dsk").opens, "the floppy opens as a disk image")

-- /rsrc on a file with a non-empty resource fork must surface as a directory.
files.path_exists("../../data/systems/System_6_0_5.dsk/partition1/System Folder/Finder/rsrc")

-- Resource types enumerate.  The classic Finder uses CODE / MENU / STR# /
-- vers / DLOG / ICN# / ... — we don't assert exact ordering here, just
-- expect the listing to come back non-empty.
files.ls("../../data/systems/System_6_0_5.dsk/partition1/System Folder/Finder/rsrc/")

-- CODE IDs enumerate; .info sidecars appear immediately after their bin.
files.ls("../../data/systems/System_6_0_5.dsk/partition1/System Folder/Finder/rsrc/CODE/")

-- vers/1 exists as bytes and as a .info sidecar.
files.path_exists("../../data/systems/System_6_0_5.dsk/partition1/System Folder/Finder/rsrc/vers/1")
files.path_exists("../../data/systems/System_6_0_5.dsk/partition1/System Folder/Finder/rsrc/vers/1.info")

-- .info sidecar JSON is small + well-formed.
files.cat("../../data/systems/System_6_0_5.dsk/partition1/System Folder/Finder/rsrc/vers/1.info")

-- _raw escape hatch exposes the full fork bytes.
files.path_exists("../../data/systems/System_6_0_5.dsk/partition1/System Folder/Finder/rsrc/_raw")

-- The listing gives the raw fork's size: the file's rsrc_size.
do
    local dir = "../../data/systems/System_6_0_5.dsk/partition1/System Folder"
    local fork, raw
    for _, e in ipairs(files.list(dir)) do
        if e.name == "Finder" then fork = e.rsrc_size end
    end
    for _, e in ipairs(files.list(dir .. "/Finder/rsrc")) do
        if e.name == "_raw" then raw = e.size end
    end
    assert(fork and fork > 0, "the Finder has a resource fork")
    assert(raw == fork, F"_raw is listed at ${raw} bytes, the fork is ${fork}")
end

-- Bogus type 4-CC cleanly returns ENOENT (no hang / crash).
files.path_exists("../../data/systems/System_6_0_5.dsk/partition1/System Folder/Finder/rsrc/BADX")
files.path_exists("../../data/systems/System_6_0_5.dsk/partition1/System Folder/Finder/rsrc/CODE/9999")

-- Folders never gain a synthetic /rsrc/... subtree.
files.path_exists("../../data/systems/System_6_0_5.dsk/partition1/System Folder/rsrc")

-- Recursive copy of the synthetic tree out to the host.  Reads every leaf;
-- any path-resolution bug would surface as a failed cp.
files.cp("../../data/systems/System_6_0_5.dsk/partition1/System Folder/Finder/rsrc/", F"${vars.WORK_DIR}/rsrc-dump/", {recursive = true})
files.ls(F"${vars.WORK_DIR}/rsrc-dump")

-- A host file with a resource fork (its "._" companion, which the copy
-- writes) lists the fork's size and serves the same tree.
do
    local out = F"${vars.WORK_DIR}/copied"
    files.mkdir(out)
    files.cp("../../data/systems/System_6_0_5.dsk/partition1/System Folder/Finder", out .. "/Finder")
    local fork, raw
    for _, e in ipairs(files.list(out)) do
        if e.name == "Finder" then fork = e.rsrc_size end
    end
    for _, e in ipairs(files.list(out .. "/Finder/rsrc")) do
        if e.name == "_raw" then raw = e.size end
    end
    assert(fork and fork > 0, "the copied Finder lists no resource fork")
    assert(raw == fork, F"the copy's _raw is ${raw} bytes, its fork ${fork}")
    assert(#files.list(out .. "/Finder/rsrc/vers") > 0, "the copy's vers resources are not listed")
    assert(not pcall(files.list, out .. "/Finder/nothing"), "a file was listed as a directory")
end

-- Drop the mount on the way out so the next test starts from a clean slate.
local n = files.mounts.find("../../data/systems/System_6_0_5.dsk")
files.mounts[n].unmount()

quit()
