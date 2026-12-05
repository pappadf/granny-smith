#!/bin/bash
# Validation-before-destroy test (see config.mk).

set -e

# Set by the parent Makefile: HEADLESS_BIN, TEST_DATA, TEST_TMPDIR,
# STORAGE_CACHE.

ROM="$TEST_DATA/roms/plus-v3-4d1f8172.rom"
LIB="$(dirname "$0")/../lib"

run() {
    GS_STORAGE_CACHE="$STORAGE_CACHE" $HEADLESS_BIN rom="$ROM" model=plus script="$1" --speed=turbo
}

big="$TEST_TMPDIR/ram4.gs" small="$TEST_TMPDIR/ram1.gs"
bad="$TEST_TMPDIR/bad.gs" same="$TEST_TMPDIR/same.gs"

cat > "$TEST_TMPDIR/save.lua" << EOS
machine.boot{model = "plus", rom = "$ROM", ram = 4096}
machine.scheduler.run(500000)
assert(checkpoint.save("$big"), "save (4 MB)")
machine.boot{model = "plus", rom = "$ROM", ram = 1024}
machine.scheduler.run(500000)
assert(checkpoint.save("$small"), "save (1 MB)")
quit()
EOS
run "$TEST_TMPDIR/save.lua" > "$TEST_TMPDIR/save.log" 2>&1

# The 4 MB machine's checkpoint with the 1 MB machine's RAM block, and the
# same file rewritten with its own (the control: the rewrite itself is sound)
python3 "$LIB/transplant-part.py" "$big" "$small" machine.memory "$bad"
python3 "$LIB/transplant-part.py" "$big" "$big" machine.memory "$same"

cat > "$TEST_TMPDIR/load.lua" << EOS
machine.scheduler.run(2000000)
local before = F"pc=\${machine.cpu.pc} cycles=\${machine.scheduler.cycles} label=\${machine.meta.label}"
assert(not gs.truthy(function() return checkpoint.load("$bad") end), "a 1 MB RAM block in a 4 MB machine loaded")
local after = F"pc=\${machine.cpu.pc} cycles=\${machine.scheduler.cycles} label=\${machine.meta.label}"
assert(before == after, "the refused load touched the running machine: " .. before .. " / " .. after)
assert(checkpoint.load("$same"), "the rewritten checkpoint with its own block did not load")
assert(machine.ram == 4096, "the restored machine's RAM")
echo("VALIDATE-BLOCKS-OK")
quit()
EOS
run "$TEST_TMPDIR/load.lua" > "$TEST_TMPDIR/load.log" 2>&1 || true
cat "$TEST_TMPDIR/load.log"
grep -q "the checkpoint's RAM is 1048576 bytes; the machine it describes has 4194304" "$TEST_TMPDIR/load.log" || {
    echo "checkpoint-validate-blocks: FAILED -- the memory class's check did not refuse the block"
    exit 1
}
grep -q "VALIDATE-BLOCKS-OK" "$TEST_TMPDIR/load.log" || {
    echo "checkpoint-validate-blocks: FAILED"
    exit 1
}
echo "checkpoint-validate-blocks: OK"
