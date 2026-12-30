#!/bin/bash
# A quick save cut short leaves the save before it whole (see config.mk).
set -e
R="$TEST_RESULTS_DIR"
DIR="$R/cp/fedcba9876543210-20261001T000000Z"
rm -f "$R"/*.checkpoint "$R"/a.img "$R"/b.img "$R"/again*.img
run() {
    GS_STORAGE_CACHE="$STORAGE_CACHE" "$HEADLESS_BIN" "$@" --checkpoint-dir="$R/cp" --speed=turbo 2>&1 | tee "$R/$log"
}
cat > "$R/save.lua" << EOS
machine.register("fedcba9876543210", "20261001T000000Z")
local disk = machine.scsi.bus.device[0].image
machine.scheduler.run(30000000)
assert(checkpoint.snapshot("a"), "snapshot a failed")
disk.export("$R/a.img")
assert(files.cp("$DIR/state.checkpoint", "$R/a.checkpoint"))
local writes = disk.writes
machine.scheduler.run(60000000)
assert(disk.writes > writes, "the guest wrote nothing to its disk between the snapshots")
assert(checkpoint.snapshot("b"), "snapshot b failed")
disk.export("$R/b.img")
echo("RESULT save ok")
quit()
EOS
log=save.log
run rom="$ROM_PATH" model=plus hd="$R/hd.img" script="$R/save.lua"
grep -q '^RESULT save ok' "$R/save.log"
if cmp -s "$R/a.img" "$R/b.img"; then
    echo "ERROR: the two saves' disks are the same: nothing is tested"
    exit 1
fi

# The crash: B's commit is on the disk, B's file never replaced A's
cp "$R/a.checkpoint" "$DIR/state.checkpoint"
cat > "$R/resume.lua" << EOS
machine.register("fedcba9876543210", "20261001T000000Z")
assert(checkpoint.probe(), "no checkpoint to resume")
assert(checkpoint.load(), "the last published save does not load")
machine.scsi.bus.device[0].image.export("$R/again.img")
machine.scheduler.run(60000000)
assert(checkpoint.snapshot("c"), "the resumed machine cannot be saved")
machine.scsi.bus.device[0].image.export("$R/again2.img")
assert(checkpoint.load(), "its save does not load")
machine.scsi.bus.device[0].image.export("$R/again3.img")
echo("RESULT resume ok")
quit()
EOS
log=resume.log
run rom="$ROM_PATH" model=plus script="$R/resume.lua"
grep -q '^RESULT resume ok' "$R/resume.log"
cmp "$R/a.img" "$R/again.img" || { echo "ERROR: the disk is not as the save left it"; exit 1; }
cmp "$R/again2.img" "$R/again3.img" || { echo "ERROR: the next save's disk is not as it left it"; exit 1; }
