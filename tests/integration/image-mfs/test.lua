-- A System 2.0.1 floppy: MFS, one flat directory of nine files.
local d = "../../data/systems/System_2_0_1.dsk"
assert(files.identify(d).opens, "the MFS floppy is recognised as a disk")
assert(files.identify(d).floppy == "gcr400", "it is a 400K floppy")
assert(files.identify(d).boot_blocks, "a System floppy has boot blocks")
assert(files.create(F"${vars.WORK_DIR}/blank.img", "floppy", "400K"), "make a blank floppy")
assert(not files.identify(F"${vars.WORK_DIR}/blank.img").boot_blocks, "a blank floppy has none")
local names = ""
for _, e in ipairs(files.list(F"${d}/partition1")) do
    names = F"${names}|${e.name}"
end
assert(names == "|Desktop|Clipboard File|Imagewriter|System|SysVersion|Finder|Fonts|Disk Copy|Font Mover", F"the directory, in order (got ${names})")

-- Dates: each entry's modification date as the directory stores it (Mac
-- seconds since 1904, as Unix seconds); a stored date before 1970 -- this
-- disk's Clipboard File carries 1904-01-25 -- is unknown (0), not wrapped.
-- (MacTest Disk's 2038-01-05 is the date that disk stores.)
local mtime = {}
for _, e in ipairs(files.list(F"${d}/partition1")) do
    mtime[e.name] = e.mtime
end
assert(mtime["System"] == 843782281, F"System's date (got ${mtime['System']})")
assert(mtime["Finder"] == 452333266, F"Finder's date (got ${mtime['Finder']})")
assert(mtime["Clipboard File"] == 0, F"a date before 1970 is unknown (got ${mtime['Clipboard File']})")

-- Both forks, at the sizes the directory records.
local sys = F"${d}/partition1/System"
assert(files.path_size(sys) == 5120, "System data fork")
assert(files.path_size(F"${sys}/rsrc/_raw") == 44560, "System resource fork")
assert(files.path_size(F"${d}/partition1/Finder/rsrc/_raw") == 46080, "Finder resource fork")
assert(files.path_size(F"${d}/partition1/system") == 5120, "names are matched without case")

-- Copying the volume out keeps each resource fork in an AppleDouble sidecar.
assert(files.cp(F"${d}/partition1", F"${vars.WORK_DIR}/out", true), "copy the volume out")
assert(files.path_size(F"${vars.WORK_DIR}/out/System") == 5120, "System copied")
assert(files.path_size(F"${vars.WORK_DIR}/out/._System") > 44560, "System's sidecar holds its resource fork")
assert(files.path_size(F"${vars.WORK_DIR}/out/._Finder") > 46080, "Finder's sidecar holds its resource fork")

quit()
