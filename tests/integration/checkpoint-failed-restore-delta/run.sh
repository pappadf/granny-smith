#!/bin/bash
# A failed quick restore keeps the running disk (see config.mk).
set -e
R="$TEST_RESULTS_DIR"
cat > "$R/t.lua" << EOS
machine.register("fedcba9876543210", "20261001T000000Z")
local dir = "$R/cp/fedcba9876543210-20261001T000000Z"
machine.scheduler.run(30000000)
machine.floppy.drive[0].insert("$R/a.dsk", true)
assert(checkpoint.snapshot("a"), "snapshot failed")
assert(files.cp(dir .. "/state.checkpoint", "$R/a.checkpoint"))
machine.floppy.drive[0].eject()
-- The guest keeps writing to its hard disk after the snapshot.
machine.scheduler.run(60000000)
machine.scsi.bus.device[0].image.export("$R/before.img")
-- The floppy's base changes (to another disk of another size, so the
-- change shows whatever second the copy lands in), so the restore fails.
assert(files.cp("$R/b.dsk", "$R/a.dsk"))
assert(not gs.truthy(function() return checkpoint.load("$R/a.checkpoint") end), "the load succeeded")
assert(gs.truthy(function() return machine.scsi.bus.device[0].image.export("$R/after.img") end),
       "the running machine's disk can no longer be exported")
assert(files.path_compare("$R/before.img", "$R/after.img"), "the running machine's disk changed")
echo("RESULT ok")
quit()
EOS
GS_STORAGE_CACHE="$STORAGE_CACHE" "$HEADLESS_BIN" rom="$ROM_PATH" model=plus hd="$R/hd.img" \
    script="$R/t.lua" --checkpoint-dir="$R/cp" --speed=turbo 2>&1 | tee "$R/output.log"
grep -q '^RESULT ok' "$R/output.log"
