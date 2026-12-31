-- A disk image inside an archive is offered (expandable) whether the member
-- is stored or compressed.  A listing reads a stored member's head and tail
-- (true or false at once); a compressed member it leaves unknown (nil), as
-- only a decode can tell, and files.expandable decides it when the user
-- opens the entry -- decoding a member of up to 64 MB to find out.  So a
-- 300-member archive lists without inflating every member.

-- The one entry's expandable flag, named `name`, in the listing of `dir`:
-- "true", "false", "unknown" (nil), or "missing" (no such entry).
local function expandable(dir, name)
    local flag = "missing"
    for _, e in ipairs(files.list(dir)) do
        if e.name == name then
            flag = e.expandable == nil and "unknown" or tostring(e.expandable)
        end
    end
    return flag
end

local w = vars.WORK_DIR
assert(expandable(F"${w}/stored.zip", "System.dsk") == "true", "a stored zip member is not offered")
assert(expandable(F"${w}/deflated.zip", "System.dsk") == "unknown", "a deflated zip member was decoded for a listing")
assert(files.expandable(F"${w}/deflated.zip/System.dsk") == true, "a deflated zip member is not offered when opened")
assert(#files.list(F"${w}/deflated.zip/System.dsk/partition1/System Folder") > 0, "the deflated member's HFS volume")
-- The verdict is kept: the next listing answers from it without a decode.
assert(expandable(F"${w}/deflated.zip", "System.dsk") == "true", "the probed member's verdict was not kept")
-- BinHex around StuffIt around the disk: the BinHex layer is peeled, the
-- StuffIt archive listed, and its compressed member probed when opened.
assert(expandable(F"${w}/mactest.sit.hqx", "MacTest Disk.image") == "unknown", "a .sit.hqx member was decoded for a listing")
assert(files.expandable(F"${w}/mactest.sit.hqx/MacTest Disk.image") == true, "a disk in a .sit.hqx is not offered")
assert(#files.list(F"${w}/mactest.sit.hqx/MacTest Disk.image/partition1") > 0, "the .sit.hqx disk's volume")
-- Over the cap the member is not decoded even when opened, though it is a
-- disk and lists when asked.
assert(expandable(F"${w}/big.zip", "Big.dsk") == "unknown", "a 65 MB compressed member was probed")
assert(files.expandable(F"${w}/big.zip/Big.dsk") == false, "a 65 MB compressed member was decoded to probe it")
assert(#files.list(F"${w}/big.zip/Big.dsk/partition1") > 0, "the large member does not list when asked")

-- A file nothing here opens says what it is: a cut-off zip or .dmg, an
-- archive format with no reader.
for name, what in pairs{["cut.zip"] = "damaged zip", ["cut.dmg"] = "damaged disk image", ["Disk.7z"] = "7%-Zip"} do
    local id = files.identify(F"${w}/${name}")
    assert(not id.opens and id.archive == "", F"${name} opens")
    assert(id.refusal:find(what), F"${name} is refused as '${id.refusal}'")
end
echo("archive-expand-compressed-ok")
quit()
