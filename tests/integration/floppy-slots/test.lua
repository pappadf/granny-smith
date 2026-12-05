-- The q700 started with fd=a fd=b: a in drive 0, b nowhere.

-- Floppy drive n (0 is the first), wherever the model puts its controller.
local function drive(n) return find{role = "floppy_drive"}[n + 1] end

assert(drive(0).present, "fd= filled drive 0")
assert(drive(0).image.source == F"${vars.WORK_DIR}/a.dsk", "drive 0 holds the first fd=")
assert(drive(1) == nil, "no drive 1 on a Quadra 700")

-- The same on the PDM and TNT boards, whose drive 1 was a phantom "occupied".
local function one_drive(model, rom, ram_kb)
    machine.boot{model = model, ram = ram_kb, rom = F"${vars.TEST_DATA}/roms/${rom}"}
    assert(drive(1) == nil, F"${model}: no drive 1")
    drive(0).insert(F"${vars.WORK_DIR}/b.dsk")
    assert(drive(0).present, F"${model}: drive 0 takes a disk")
    assert(drive(0).insert(F"${vars.WORK_DIR}/a.dsk") == false, F"${model}: an occupied drive 0 refuses")
end
one_drive("pm6100", "pm6100-pm7100-pm8100-9feb69b3.rom", 16384)
one_drive("ans500", "ans500-ans700-962f6c13.rom", 32768)

-- A two-drive machine keeps its second drive.
machine.boot{model = "se30", rom = F"${vars.TEST_DATA}/roms/iix-iicx-se30-97221136.rom"}
assert(drive(1).present == false, "SE/30 drive 1 exists and is empty")
drive(1).insert(F"${vars.WORK_DIR}/b.dsk")
assert(drive(1).present, "SE/30 drive 1 takes a disk")

echo("floppy-slots-ok")
quit()
