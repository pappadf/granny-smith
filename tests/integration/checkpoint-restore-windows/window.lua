-- One row (see config.mk): find the window, save P there, run M and save U;
-- load P, run M and save R.  vars: ROW (the row file), P, U, R.
local row = dofile(vars.ROW)
row.setup()
for _, r in ipairs(find{role = "rtc"}) do r.time = 0x80000000 end
if row.start then machine.scheduler.run(row.start) end
local hit = false
for _ = 1, row.tries do
    machine.scheduler.run(row.slice)
    if row.pending() then
        hit = true
        break
    end
end
assert(hit, "the window was never found")
echo(F"window at ${machine.scheduler.instr_count}")
assert(checkpoint.save(vars.P), "save P")
machine.scheduler.run(row.after)
assert(checkpoint.save(vars.U), "save U")
assert(checkpoint.load(vars.P), "load P")
assert(row.pending(), "the loaded machine is not in the window")
machine.scheduler.run(row.after)
assert(checkpoint.save(vars.R), "save R")
echo("ROW-DONE")
quit()
