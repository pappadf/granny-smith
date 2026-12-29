#!/bin/bash
# A checkpoint's media are their parameters (see config.mk).
set -e
R="$TEST_RESULTS_DIR"
W="$R/work"
rm -rf "$W"
mkdir -p "$W/keep"
cp "$TEST_DATA/systems/system_7_0_1_10mb_bare_plus.img" "$W/hd.img"
# 4 MB of incompressible bytes: what the checkpoint carries of it shows in
# its size whatever the compression
head -c 4194304 /dev/urandom > "$W/cd.iso"
cp "$W/cd.iso" "$W/keep/cd.iso"
DIR="$W/cp/0123456789abcdef-20261001T000000Z"
fails=0

run() {
    GS_STORAGE_CACHE="$STORAGE_CACHE" timeout 600 "$HEADLESS_BIN" "$@" --checkpoint-dir="$W/cp" --speed=turbo
}
size() { stat -c %s "$1"; }

# stale: a Plus booting from its disk keeps writing to it; B and C commit
# writes made after A.  (Until C, A's commit is kept: were B's file lost in a
# crash, A would still be the machine's checkpoint.)
cp "$W/hd.img" "$W/hd-plus.img"
cat > "$W/stale.lua" << EOS
machine.register("0123456789abcdef", "20261001T000000Z")
local d = machine.scsi.bus.device[0]
-- Save under a name once the guest has written to its disk again
local writes = d.image.writes
local function save(name)
    for _ = 1, 100 do
        if d.image.writes > writes then break end
        machine.scheduler.run(1000000)
    end
    assert(d.image.writes > writes, "the guest wrote nothing to its disk before snapshot " .. name)
    writes = d.image.writes
    assert(checkpoint.snapshot(name), "snapshot failed: " .. name)
    assert(files.cp("$DIR/state.checkpoint", "$W/" .. name .. ".checkpoint"))
end
save("a")
save("b")
save("c")
assert(not gs.truthy(function() return checkpoint.load("$W/a.checkpoint") end), "the stale checkpoint loaded")
assert(checkpoint.load("$W/c.checkpoint"), "the current checkpoint did not load")
echo("RESULT stale ok")
quit()
EOS
run rom="$TEST_DATA/roms/plus-v3-4d1f8172.rom" model=plus hd="$W/hd-plus.img" script="$W/stale.lua" \
    > "$W/stale.log" 2>&1 || true
cat "$W/stale.log"
grep -q "^RESULT stale ok" "$W/stale.log" || { echo "ERROR: stale: a quick checkpoint the disk has moved past was not refused"; fails=1; }
rm -rf "$W/cp"

cat > "$W/one.lua" << EOS
machine.register("0123456789abcdef", "20261001T000000Z")
local d = machine.scsi.bus.device[0]
machine.scheduler.run(60000000)
-- read-only: saved at one instant with no CD, one bay and two bays
assert(checkpoint.save("$W/c0.gs"), "save c0")
assert(checkpoint.snapshot("q0"), "snapshot q0 failed")
assert(files.cp("$DIR/state.checkpoint", "$W/q0.checkpoint"))
assert(machine.scsi.bus.attach_cdrom("$W/cd.iso", 3), "attach the CD at 3")
assert(checkpoint.save("$W/c1.gs"), "save c1")
assert(machine.scsi.bus.attach_cdrom("$W/cd.iso", 4), "attach the CD at 4")
assert(checkpoint.save("$W/c2.gs"), "save c2")
assert(checkpoint.snapshot("q2"), "snapshot q2 failed")
assert(files.cp("$DIR/state.checkpoint", "$W/q2.checkpoint"))
d.image.export("$W/keep/hd.img")
echo("RESULT one ok")
quit()
EOS
run rom="$ROM_PATH" model=se30 hd="$W/hd.img" script="$W/one.lua" > "$W/one.log" 2>&1 || true
cat "$W/one.log"
grep -q "^RESULT one ok" "$W/one.log" || { echo "ERROR: the first run did not complete"; exit 1; }

c0=$(size "$W/c0.gs"); c1=$(size "$W/c1.gs"); c2=$(size "$W/c2.gs")
q0=$(size "$W/q0.checkpoint"); q2=$(size "$W/q2.checkpoint")
echo "consolidated: no CD $c0, one bay $c1, two bays $c2; quick: no CD $q0, two bays $q2"
# The CD once: one bay adds its 4 MB, the second bay nothing like it
if [ $((c1 - c0)) -lt 4000000 ] || [ $((c2 - c1)) -gt 262144 ]; then
    echo "ERROR: read-only: the CD is not carried exactly once by a consolidated checkpoint"
    fails=1
fi
# A quick checkpoint carries no storage of a read-only disk
if [ $((q2 - q0)) -gt 262144 ]; then
    echo "ERROR: read-only: a quick checkpoint carries the CD"
    fails=1
fi

# geometry: every base file gone, then the consolidated restore
rm -f "$W/hd.img" "$W/cd.iso"
cat > "$W/two.lua" << EOS
machine.register("0123456789abcdef", "20261001T000000Z")
assert(checkpoint.load("$W/c2.gs"), "the consolidated load failed")
machine.scsi.bus.device[0].image.export("$W/hd-2.img")
machine.scsi.bus.device[3].image.export("$W/cd-3.iso")
machine.scsi.bus.device[4].image.export("$W/cd-4.iso")
assert(files.path_compare("$W/keep/hd.img", "$W/hd-2.img") == -1, "the hard disk came back different")
assert(files.path_compare("$W/keep/cd.iso", "$W/cd-3.iso") == -1, "the CD at 3 came back different")
assert(files.path_compare("$W/keep/cd.iso", "$W/cd-4.iso") == -1, "the CD at 4 came back different")
machine.scheduler.run(60000000)
-- the rebuilt disks through a quick checkpoint
assert(checkpoint.snapshot("r"), "snapshot r failed")
machine.scsi.bus.device[0].image.export("$W/hd-3.img")
machine.scheduler.run(30000000)
assert(checkpoint.load(), "the quick load of the rebuilt disks failed")
machine.scsi.bus.device[0].image.export("$W/hd-4.img")
assert(files.path_compare("$W/hd-3.img", "$W/hd-4.img") == -1, "the quick round trip changed the disk")
echo("RESULT geometry ok")
quit()
EOS
run rom="$ROM_PATH" model=se30 script="$W/two.lua" > "$W/two.log" 2>&1 || true
cat "$W/two.log"
grep -q "^RESULT geometry ok" "$W/two.log" || { echo "ERROR: geometry: the consolidated restore without its base files failed"; fails=1; }
exit $fails
