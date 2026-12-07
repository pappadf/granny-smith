-- A checkpoint keeps the machine's description (see config.mk).
local w = vars.WORK_DIR
local roms = vars.TEST_DATA .. "/roms/"
local failures = {}

-- (a) The drive count: a IIci booted with its default configuration has one
-- floppy drive.
machine.boot{model = "iici", rom = roms .. "iici-368cadfe.rom", config = "{}"}
machine.scheduler.run(40000000)
local before = machine.floppy.drive.count
assert(checkpoint.save(w .. "/iici.gs"), "iici: save failed")
assert(checkpoint.load(w .. "/iici.gs"), "iici: load failed")
local after = machine.floppy.drive.count
echo(F"iici: drives ${before} -> ${after}")
if after ~= before then failures[#failures + 1] = F"iici: ${before} floppy drive(s) restored as ${after}" end

-- (b) The built-in monitor sense: a pm7200 saved before its ROM reads the
-- sense lines must come up with the same screen as one never saved.
local function pm7200(save_load)
  machine.boot{model = "pm7200", rom = roms .. "pm7500-pm8500-pm9500-96cd923d.rom", ram = 16384}
  machine.scheduler.run(1000)
  if save_load then
    assert(checkpoint.save(w .. "/pm7200.gs"), "pm7200: save failed")
    assert(checkpoint.load(w .. "/pm7200.gs"), "pm7200: load failed")
  end
  machine.scheduler.run(600000000)
  return F"${machine.screen.source.width}x${machine.screen.source.height} checksum ${machine.screen.checksum()}"
end
local control = pm7200(false)
local restored = pm7200(true)
echo(F"pm7200: control ${control}, restored ${restored}")
if restored ~= control then failures[#failures + 1] = F"pm7200: screen ${restored} after the restore, ${control} without" end

assert(#failures == 0, table.concat(failures, "; "))
quit()
