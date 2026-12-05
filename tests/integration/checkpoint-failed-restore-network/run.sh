#!/bin/bash
# A failed restore keeps the AppleTalk ImageWriter published (see config.mk).
set -e
ROM="$TEST_DATA/roms/plus-v3-4d1f8172.rom"
run() { GS_STORAGE_CACHE="$STORAGE_CACHE" "$HEADLESS_BIN" rom="$ROM" model=plus script="$1" --speed=turbo; }

cat > "$TEST_TMPDIR/save.lua" << EOS
machine.scheduler.run(3000000)
assert(checkpoint.save("$TEST_TMPDIR/a.gs"), "save failed")
quit()
EOS
run "$TEST_TMPDIR/save.lua" > "$TEST_TMPDIR/save.log" 2>&1
cp "$TEST_TMPDIR/a.gs" "$TEST_TMPDIR/cut.gs"
python3 "$(dirname "$0")/../lib/cut-checkpoint.py" "$TEST_TMPDIR/cut.gs"

cat > "$TEST_TMPDIR/load.lua" << EOS
machine.scheduler.run(3000000)
assert(appletalk.nbp["Virtual ImageWriter"].type == "ImageWriter", "not published before the load")
assert(not gs.truthy(function() return checkpoint.load("$TEST_TMPDIR/cut.gs") end), "the cut checkpoint loaded")
assert(gs.truthy(function() return appletalk.nbp["Virtual ImageWriter"].type == "ImageWriter" end),
       "a failed restore withdrew the running machine's AppleTalk ImageWriter")
echo("RESULT ok")
quit()
EOS
run "$TEST_TMPDIR/load.lua" 2>&1 | tee "$TEST_RESULTS_DIR/output.log"
grep -q '^RESULT ok' "$TEST_RESULTS_DIR/output.log"
