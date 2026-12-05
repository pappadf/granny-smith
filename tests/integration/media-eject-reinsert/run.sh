#!/bin/bash
# An ejected writable disk keeps its writes (see config.mk).
set -e
R="$TEST_RESULTS_DIR"
rm -rf "$R/work"
mkdir -p "$R/work"
W="$R/work"
BASE="$TEST_DATA/systems/system_7_1_20mb_24ac_cd_32bit.img"
fails=0

run() {
    local script=$1
    shift
    GS_STORAGE_CACHE="$STORAGE_CACHE" timeout 600 "$HEADLESS_BIN" rom="$ROM_PATH" model=iici "$@" \
        script="$script" --checkpoint-dir="$W/cp" --speed=turbo
}

# The part every variant shares: boot from the disk, check the guest wrote
# to it, export it, eject it.
prologue() {
    cat << EOS
machine.register("0123456789abcdef", "20261001T000000Z")
machine.scheduler.run(200000000)
local d = machine.scsi.bus.device[0]
assert(d.image.writes > 0, "the guest wrote nothing to its disk")
d.image.export("$W/\$V-e1.img")
assert(files.path_compare("$W/\$V-e1.img", "$BASE") ~= -1, "the export equals the base")
d.eject()
machine.scheduler.run(1000000)
local ej = machine.ejected
assert(#ej == 1 and ej[1].kind == "hd", "the ejected disk is not listed")
assert(machine.export_ejected(ej[1].source, "$W/\$V-x.img"), "export_ejected failed")
assert(files.path_compare("$W/\$V-e1.img", "$W/\$V-x.img") == -1, "the ejected disk's export differs")
EOS
}
epilogue() {
    cat << EOS
assert(machine.scsi.bus.device[0].insert("$W/\$V.img"), "the insert failed")
assert(#machine.ejected == 0, "the reinsertion left its entry listed")
machine.scsi.bus.device[0].image.export("$W/\$V-e2.img")
local diff = files.path_compare("$W/\$V-e1.img", "$W/\$V-e2.img")
echo("RESULT \$V " .. (diff == -1 and "kept" or "lost"))
quit()
EOS
}

variant() {
    local v=$1
    cp "$BASE" "$W/$v.img"
    case "$v" in
    plain)
        { prologue; epilogue; } | sed "s/\\\$V/$v/g" > "$W/$v.lua"
        run "$W/$v.lua" hd="$W/$v.img" ;;
    quick)
        { prologue
          echo 'assert(checkpoint.snapshot("q"), "snapshot failed")'
          echo 'assert(checkpoint.load(), "quick load failed")'
          epilogue; } | sed "s/\\\$V/$v/g" > "$W/$v.lua"
        run "$W/$v.lua" hd="$W/$v.img" ;;
    consolidated)
        { prologue
          echo "assert(checkpoint.save(\"$W/$v.gs\"), \"save failed\")"
          echo 'quit()'; } | sed "s/\\\$V/$v/g" > "$W/$v-1.lua"
        run "$W/$v-1.lua" hd="$W/$v.img"
        { echo "assert(checkpoint.load(\"$W/$v.gs\"), \"consolidated load failed\")"
          epilogue; } | sed "s/\\\$V/$v/g" > "$W/$v-2.lua"
        run "$W/$v-2.lua" ;;
    esac
}

for v in plain quick consolidated; do
    variant "$v" > "$W/$v.log" 2>&1 || true
    cat "$W/$v.log"
    grep -q "^RESULT $v kept" "$W/$v.log" || { echo "ERROR: $v: the reinserted disk lost the guest's writes"; fails=1; }
done
exit $fails
