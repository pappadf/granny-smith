-- Floppy survives checkpoints (see config.mk).
local tmp = vars.WORK_DIR

local rows = {
  { "pm9500", "pm7500-pm8500-pm9500-96cd923d.rom" },
  { "pmg3dt", "pmg3dt-pmg3mt-78f57389.rom" },
  { "pm7100", "pm6100-pm7100-pm8100-9feb69b3.rom" },
}

for _, r in ipairs(rows) do
  local model, rom = r[1], r[2]
  -- A private copy per model: the disk is writable.
  local disk = tmp .. "/" .. model .. ".dsk"
  assert(files.cp(vars.TEST_DATA .. "/systems/System_7_1_0.dsk", disk))
  machine.boot{model = model, rom = vars.TEST_DATA .. "/roms/" .. rom}
  scheduler.run(2000000)
  machine.floppy.drive[0].insert(disk)
  assert(machine.floppy.drive[0].present, model .. ": the floppy did not insert")

  local a = tmp .. "/" .. model .. "-a.gs"
  assert(checkpoint.save(a), model .. ": first save failed")
  assert(checkpoint.load(a), model .. ": first load failed")
  assert(machine.floppy.drive[0].present, model .. ": the first checkpoint ejected the floppy")

  local b1 = tmp .. "/" .. model .. "-b1.gs"
  local b2 = tmp .. "/" .. model .. "-b2.gs"
  assert(checkpoint.save(b1), model .. ": second save failed")
  assert(checkpoint.save(b2), model .. ": third save failed")
  assert(checkpoint.load(b2), model .. ": a later checkpoint could not be loaded")
  assert(machine.floppy.drive[0].present, model .. ": a later checkpoint ejected the floppy")
  echo(model .. ": floppy kept across checkpoints")
end
quit()
