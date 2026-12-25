-- A saved state opened without its ROM file resumes (see config.mk).
local w = vars.WORK_DIR
local rom = w .. "/rom/4d1f8172"
local saved = w .. "/saved-state.bin"

-- "Another browser": boot from the stored ROM, run, Save State.
machine.boot{model = "plus", rom = rom}
machine.scheduler.run(5000000)
local id = machine.rom.id
assert(checkpoint.save(saved), "Save State")

-- "This browser" holds no ROM and runs no machine: open the saved state.
-- (The running machine's ROM file cannot be removed, decision 8: the
-- machine goes first, as it is not in that other browser.)
assert(machine.shutdown(), "machine.shutdown")
files.rm(rom)
assert(not files.path_exists(rom), "the ROM file is gone")
assert(checkpoint.load(saved), "the saved state opens from the ROM it carries")
assert(machine.rom.id == id, "the restored ROM")
machine.scheduler.run(2000000)

-- The autosave made after it, then the reload's Resume.
assert(checkpoint.snapshot("after-open"), "the autosave")
local auto = w .. "/cp/state.checkpoint"
local carried = files.path_size(auto)
assert(checkpoint.load(), "Resume: the autosave carries the ROM its path does not hold")
assert(machine.rom.id == id, "the resumed ROM")
machine.scheduler.run(2000000)

-- The page stores the ROM the opened file carried (rom.save): at its path
-- again, the autosave names it instead of carrying it, and still resumes.
assert(machine.rom.save(rom), "rom.save")
assert(machine.rom.identify(rom).id == id, "rom.save wrote the running ROM")
assert(checkpoint.snapshot("rom-back"), "the autosave with the ROM stored")
local named = files.path_size(auto)
echo(F"autosave ${carried} bytes carrying the ROM, ${named} naming it")
assert(carried - named >= 131072, "the autosave names a stored ROM rather than carrying it")
assert(checkpoint.load(), "Resume with the ROM stored")
assert(machine.rom.id == id, "the resumed ROM, stored")

echo("checkpoint-portable-rom ok")
quit()
