-- The host's setting, read and written with no regard to the machine.
pacing.mode = "accelerated"
pacing.speed = 2.0
assert(pacing.mode == "accelerated", "pacing takes a mode")
assert(pacing.speed == 2.0, "pacing takes a pinned speed")
assert(machine.scheduler.mode == "accelerated", "the running machine runs under it at once")

-- A machine booted afterwards runs under it from its first frame.
assert(machine.boot{model = "plus", rom = vars.ROM}, "boot")
assert(machine.scheduler.mode == "accelerated", "a booted machine runs under the host's pacing")
assert(machine.scheduler.speed == 2.0, "and at its pinned speed")

-- A checkpoint carries no pacing: a restore runs as the host says now.
machine.scheduler.run(200000)
assert(checkpoint.save(F"${vars.WORK_DIR}/pacing.checkpoint"), "save")
pacing.mode = "turbo"
assert(checkpoint.load(F"${vars.WORK_DIR}/pacing.checkpoint"), "load")
assert(machine.scheduler.mode == "turbo", "a restored machine runs under the host's pacing, not the saved one")

-- machine.scheduler.mode is the same setting, reached through the machine.
machine.scheduler.mode = "paced"
assert(pacing.mode == "paced", "machine.scheduler.mode writes the host's pacing")
pacing.speed = 0
assert(pacing.speed == 0, "0 is auto")
assert(gs.try(function() return shell.eval("pacing.mode = \"max\"") end, "rejected") == "rejected", "pacing.mode is a strict enum")
assert(gs.try(function() return shell.eval("pacing.speed = 9") end, "rejected") == "rejected", "pacing.speed is bounded")
echo("pacing-host ok")
quit()
