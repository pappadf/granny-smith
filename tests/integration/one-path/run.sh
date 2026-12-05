#!/bin/bash
# Every object has exactly one path (see config.mk).
set -e
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROMS="$TEST_DATA/roms"

MODELS="
plus plus-v3-4d1f8172.rom
se30 iix-iicx-se30-97221136.rom
iici iici-368cadfe.rom
lcii lcii-35c28f5f.rom
iifx iifx-4147dd77.rom
q900 q700-q900-420dbff3.rom
q605 lc475-lc575-q605-ff7439ee.rom
q840av q840av-q660av-5bf10fd1.rom
pm8100 pm6100-pm7100-pm8100-9feb69b3.rom
pm9500 pm7500-pm8500-pm9500-96cd923d.rom
ans500 ans500-ans700-962f6c13.rom
pmg3dt pmg3dt-pmg3mt-78f57389.rom
lisa lisa2-revh-098917b2.rom
"

fails=0
CLASSES="$TEST_RESULTS_DIR/classes.txt"
: > "$CLASSES"
while read -r model rom; do
    [ -n "$model" ] || continue
    out=$(timeout 300 "$HEADLESS_BIN" rom="$ROMS/$rom" model="$model" script="$HERE/walk.lua" 2>&1) || true
    if echo "$out" | grep -q "^one-path-ok"; then
        echo "$out" | grep "^one-path-ok"
        echo "$out" | grep "^CLASS " >> "$CLASSES"
    else
        echo "FAIL $model:"
        echo "$out" | grep -v "^\s*$" | grep -m2 -E "walk.lua|error"
        fails=$((fails + 1))
    fi
done <<< "$MODELS"
# One class name is one class on every model too
clash=$(awk '{ name = $2; sig = $0; sub(/^CLASS [^ ]+ /, "", sig); sub(/ [^ ]+$/, "", sig);
               if (name in seen && seen[name] != sig) print name ": " seen[name] " at " where[name] " vs " sig " at " $NF;
               else if (!(name in seen)) { seen[name] = sig; where[name] = $NF } }' "$CLASSES" | sort -u)
if [ -n "$clash" ]; then
    echo "FAIL: class names with two member sets:"
    echo "$clash"
    fails=$((fails + 1))
fi
[ "$fails" -eq 0 ]
