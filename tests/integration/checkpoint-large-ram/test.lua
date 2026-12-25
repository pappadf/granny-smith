-- A 768 MB machine's checkpoints (see config.mk).
local w = vars.WORK_DIR
local top = 0x2FFFFF00 -- a word near the top of 768 MB of RAM

assert(machine.ram_kb == 786432, "the machine has 768 MB")
machine.scheduler.run(20000000)

-- Quick: streamed to state.checkpoint, nothing left beside it
machine.memory.poke.l(top, 0x51C0FFEE)
assert(checkpoint.snapshot("large"), "quick checkpoint of a 768 MB machine")
assert(files.path_size(w .. "/cp/state.checkpoint") > 768 * 1024 * 1024, "the quick checkpoint holds the RAM")
assert(not files.path_exists(w .. "/cp/state.checkpoint.tmp"), "no partial file left")
machine.memory.poke.l(top, 0)
assert(checkpoint.load(), "restore the quick checkpoint")
assert(machine.ram_kb == 786432, "restored at 768 MB")
assert(machine.memory.peek.l(top) == 0x51C0FFEE, "the quick checkpoint restored the top of RAM")
machine.scheduler.run(2000000)

-- Consolidated: the same
machine.memory.poke.l(top, 0x0BADCAFE)
assert(checkpoint.save(w .. "/saved.gsc"), "consolidated checkpoint of a 768 MB machine")
machine.memory.poke.l(top, 0)
assert(checkpoint.load(w .. "/saved.gsc"), "restore the consolidated checkpoint")
assert(machine.memory.peek.l(top) == 0x0BADCAFE, "the consolidated checkpoint restored the top of RAM")
machine.scheduler.run(2000000)

-- The files are large: leave none behind
files.rm(w .. "/saved.gsc")
checkpoint.clear()
echo("checkpoint-large-ram ok")
quit()
