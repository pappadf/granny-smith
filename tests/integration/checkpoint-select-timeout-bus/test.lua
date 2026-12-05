-- A restored select time-out stays on its bus (see config.mk).
local f = vars.WORK_DIR .. "/q900.gs"

-- The sources of the pending select_timeout events.
local function timeouts()
  local out = {}
  for _, e in ipairs(machine.scheduler.events) do
    if e.event == "select_timeout" then out[#out + 1] = e.source end
  end
  return out
end

-- Probe in slices until a selection time-out is pending (the ROM scans
-- both buses at boot).
local found = {}
for _ = 1, 4000 do
  machine.scheduler.run(50000)
  found = timeouts()
  if #found > 0 then break end
end
assert(#found > 0, "no select_timeout event became pending")
echo(F"pending at ${machine.scheduler.instr_count}: ${table.concat(found, ', ')}")

-- Each source must be the path of a SCSI bus that resolves.
local function check(sources, when)
  for _, s in ipairs(sources) do
    local chunk = load("return " .. s)
    local ok = chunk and gs.truthy(function() return chunk() end)
    assert(ok, F"${when}: the select_timeout source '${s}' does not name an object")
  end
end
check(found, "before the save")
assert(checkpoint.save(f), "save failed")
assert(checkpoint.load(f), "load failed")
local after = timeouts()
assert(table.concat(after, ",") == table.concat(found, ","), "the restored time-outs differ: " .. table.concat(after, ","))
check(after, "after the load")
quit()
