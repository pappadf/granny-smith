-- A checkpoint keeps the ROM the machine ran (see config.mk).
local w = vars.WORK_DIR
local roms = vars.TEST_DATA .. "/roms/"
local zipped = w .. "/z/roms.zip/plus.rom"
local failures = {}

-- Boot from `rom`, run, call `meddle`, save with `save`, load; the ROM must
-- still be the one booted.
local function case(name, rom, meddle, save)
  machine.boot{model = "plus", rom = rom}
  machine.scheduler.run(5000000)
  local before = machine.rom.id
  if meddle then meddle() end
  local f = w .. "/" .. name .. ".gs"
  assert(save(f), name .. ": save failed")
  local loaded = gs.truthy(function() return checkpoint.load(f) end)
  local after = gs.truthy(function() return machine.rom.id end) and machine.rom.id or "none"
  echo(F"${name}: before=${before} load=${loaded} after=${after}")
  -- A consolidated checkpoint carries the ROM, so the load must succeed
  if not loaded then
    failures[#failures + 1] = F"${name}: the checkpoint did not load"
  elseif after ~= before then
    failures[#failures + 1] = F"${name}: restored ROM ${after}, booted ${before}"
  end
end

local function own_copy(name)
  local p = w .. "/" .. name .. ".rom"
  assert(files.cp(roms .. "plus-v3-4d1f8172.rom", p))
  return p
end

local replaced = own_copy("replaced")
case("replaced", replaced, function() assert(files.cp(roms .. "plus-v2-4d1eeae1.rom", replaced)) end, checkpoint.save)
local deleted = own_copy("deleted")
case("deleted", deleted, function() files.rm(deleted); assert(not files.path_exists(deleted)) end, checkpoint.save)
case("archive", zipped, nil, checkpoint.save)

assert(#failures == 0, table.concat(failures, "; "))
quit()
