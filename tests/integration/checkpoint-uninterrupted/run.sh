#!/bin/bash
# Restored machines run on as never saved (see config.mk).
set -e
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
CMP="$HERE/../../../scripts/cmp-checkpoints.py"
EXPECTED="$HERE/expected-differences"
R="$TEST_RESULTS_DIR"
rm -rf "$R/work"
mkdir -p "$R/work"
W="$R/work"
ROMS="$TEST_DATA/roms"
M=5000000

# One model per family: model rom
MODELS="
plus plus-v3-4d1f8172.rom
se30 iix-iicx-se30-97221136.rom
iici iici-368cadfe.rom
lcii lcii-35c28f5f.rom
iifx iifx-4147dd77.rom
q700 q700-q900-420dbff3.rom
q605 lc475-lc575-q605-ff7439ee.rom
q840av q840av-q660av-5bf10fd1.rom
pm7100 pm6100-pm7100-pm8100-9feb69b3.rom
pm7500 pm7500-pm8500-pm9500-96cd923d.rom
pmg3dt pmg3dt-pmg3mt-78f57389.rom
lisa lisa2-revh-098917b2.rom
"

run() {
    # $1 model  $2 rom  $3 script
    GS_STORAGE_CACHE="$STORAGE_CACHE" timeout 900 "$HEADLESS_BIN" rom="$ROMS/$2" model="$1" \
        script="$3" --speed=turbo
}

fails=0
seen=""
while read -r model rom; do
    [ -n "$model" ] || continue
    for n in 5000000 40000000; do
        p="$W/$model-$n"
        cat > "$p-u.lua" << EOS
for _, r in ipairs(find{role = "rtc"}) do r.time = 0x80000000 end
machine.scheduler.run($n)
assert(checkpoint.save("$p-u1.gs"))
machine.scheduler.run($M)
assert(checkpoint.save("$p-u2.gs"))
quit()
EOS
        cat > "$p-r.lua" << EOS
for _, r in ipairs(find{role = "rtc"}) do r.time = 0x80000000 end
machine.scheduler.run($n)
assert(checkpoint.save("$p-r1.gs"))
assert(checkpoint.load("$p-r1.gs"))
machine.scheduler.run($M)
assert(checkpoint.save("$p-r2.gs"))
assert(checkpoint.load("$p-r2.gs"))
assert(checkpoint.save("$p-r3.gs"))
assert(checkpoint.load("$p-r3.gs"))
assert(checkpoint.save("$p-r4.gs"))
quit()
EOS
        run "$model" "$rom" "$p-u.lua" > "$p-u.log" 2>&1 || true
        run "$model" "$rom" "$p-r.lua" > "$p-r.log" 2>&1 || true
        if [ ! -f "$p-u2.gs" ] || [ ! -f "$p-r4.gs" ]; then
            echo "ERROR: $model N=$n: a run did not complete"
            tail -n 5 "$p-u.log" "$p-r.log"
            fails=1
            continue
        fi
        # The round trip: restore, save, restore, save gives identical files.
        rt_listed=no
        grep -qx "roundtrip $model $n" "$EXPECTED" && rt_listed=yes
        if python3 "$CMP" "$p-r3.gs" "$p-r4.gs" > "$p-rt.cmp" 2>&1; then
            if [ $rt_listed = yes ]; then
                echo "ERROR: $model N=$n: the round trip is stable now: delete 'roundtrip $model $n' from expected-differences"
                fails=1
            fi
        else
            echo "unstable round trip $model N=$n (listed: $rt_listed)"
            sed 's/^/        /' "$p-rt.cmp" | head -6
            if [ $rt_listed = no ]; then
                echo "ERROR: $model N=$n: the round trip is not stable"
                fails=1
            fi
        fi
        # The comparison with the uninterrupted run.
        listed=no
        grep -qx "$model $n" "$EXPECTED" && listed=yes
        if python3 "$CMP" "$p-u2.gs" "$p-r2.gs" > "$p.cmp" 2>&1; then
            echo "same    $model N=$n"
            if [ $listed = yes ]; then
                echo "ERROR: $model N=$n no longer differs: delete its line from expected-differences"
                fails=1
            fi
        else
            echo "differs $model N=$n (listed: $listed)"
            sed 's/^/        /' "$p.cmp" | head -12
            if [ $listed = no ]; then
                echo "ERROR: $model N=$n: the restored run differs from the uninterrupted one"
                fails=1
            fi
        fi
        rm -f "$p"-*.gs
    done
done <<< "$MODELS"
exit $fails
