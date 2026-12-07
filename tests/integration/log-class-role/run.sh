#!/usr/bin/env bash
# The class-and-role test: every log gate names classes that exist, with
# their role.
#
# Each model in the catalog is booted briefly (the build is what makes the
# tree) and walk.lua prints its object tree, the process-level objects
# included, with each object's class and role, and the log gates.  check.py
# joins the trees: a gate naming a class no model has, or a role its class
# does not carry, fails.  A class that logs nothing is not caught.
#
# Env supplied by the runner: HEADLESS_BIN, TEST_DATA, TEST_RESULTS_DIR,
# WORK_DIR
set -uo pipefail

mkdir -p "$WORK_DIR" "$TEST_RESULTS_DIR"

# model:rom-under-tests/data/roms[:cards] -- every entry of machine.c's
# builtin_machines[]; a third field boots the model once per card kind of
# that bus in the catalog
MODELS="
plus:plus-v3-4d1f8172.rom
mac128k:mac128k-28ba61ce.rom
mac512k:mac512k-28ba4e50.rom
mac512ke:plus-v3-4d1f8172.rom
se:se-b2e362a8.rom
sefdhd:se-fdhd-b306e171.rom
classic:classic-a49f9914.rom
se30:iix-iicx-se30-97221136.rom
macii:macii-v2-9779d2c4.rom
macii_pmmu:macii-v2-9779d2c4.rom
maciifdhd:iix-iicx-se30-97221136.rom
iix:iix-iicx-se30-97221136.rom
iicx:iix-iicx-se30-97221136.rom
iicx:iix-iicx-se30-97221136.rom:nubus
iifx:iifx-4147dd77.rom
iici:iici-368cadfe.rom
iisi:iisi-36b7fb6c.rom
lc:lc-350eacf0.rom
lcii:lcii-35c28f5f.rom
classicii:classicii-3193670e.rom
colorclassic:colorclassic-ecd99dc0.rom
lciii:lciii-ecbbc41c.rom
lciiip:lciii-ecbbc41c.rom
lc520:lc550-cc2-mactv-ede66cbd.rom
lc550:lc550-cc2-mactv-ede66cbd.rom
colorclassicii:lc550-cc2-mactv-ede66cbd.rom
q700:q700-q900-420dbff3.rom
q900:q700-q900-420dbff3.rom
q950:q950-3dc27823.rom
c610:c610-c650-q610-q650-q800-f1acad13.rom
c650:c610-c650-q610-q650-q800-f1acad13.rom
q610:c610-c650-q610-q650-q800-f1acad13.rom
q650:c610-c650-q610-q650-q800-f1acad13.rom
q800:c610-c650-q610-q650-q800-f1acad13.rom
lc475:lc475-lc575-q605-ff7439ee.rom
lc575:lc475-lc575-q605-ff7439ee.rom
q605:lc475-lc575-q605-ff7439ee.rom
q840av:q840av-q660av-5bf10fd1.rom
q660av:q840av-q660av-5bf10fd1.rom
pm6100:pm6100-pm7100-pm8100-9feb69b3.rom
pm7100:pm6100-pm7100-pm8100-9feb69b3.rom
pm8100:pm6100-pm7100-pm8100-9feb69b3.rom
pm7500:pm7500-pm8500-pm9500-96cd923d.rom
pm8500:pm7500-pm8500-pm9500-96cd923d.rom
pm9500:pm7500-pm8500-pm9500-96cd923d.rom
pm9500:pm7500-pm8500-pm9500-96cd923d.rom:pci
pm7200:pm7500-pm8500-pm9500-96cd923d.rom
pm7300:pm7300-pm7600-pm8600-pm9600-960e4be9-949c2c56d07516b7.rom
pm7600:pm7300-pm7600-pm8600-pm9600-960e4be9-949c2c56d07516b7.rom
pm8600:pm7300-pm7600-pm8600-pm9600-960e4be9-949c2c56d07516b7.rom
pm9600:pm7300-pm7600-pm8600-pm9600-960e4be9-949c2c56d07516b7.rom
wgs9150:wgs9150-80mhz-9c7c98f7-e9220fe5992ffdf2.rom
wgs9150_120:wgs9150-120mhz-9b037f6f-d20052bd25d88bd6.rom
ans500:ans500-ans700-962f6c13.rom
ans700:ans500-ans700-962f6c13.rom
pmg3dt:pmg3dt-pmg3mt-78f57389.rom
pmg3mt:pmg3dt-pmg3mt-78f57389.rom
lisa:lisa2-revh-098917b2.rom
macxl:macxl-3a-094c82f0.rom
"

fail=0
outs=()
# A floppy for the image objects, write-protected, in every model with a
# floppy controller
FLOPPY="$TEST_DATA/systems/System_6_0_8.dsk"

for entry in $MODELS; do
    IFS=: read -r model romfile cards <<<"$entry"
    rom="$TEST_DATA/roms/$romfile"
    out="$WORK_DIR/$model${cards:+-$cards}.txt"
    if [ ! -f "$rom" ]; then
        echo "FAIL: $model: ROM not found: $rom"
        fail=1
        continue
    fi
    args=(--var MODEL="$model" --var ROM="$rom" --var FLOPPY="$FLOPPY")
    [ -n "$cards" ] && args+=(--var CARDS="$cards")
    "$HEADLESS_BIN" rom="$rom" model="$model" script=walk.lua --speed=turbo "${args[@]}" > "$out" 2>&1 || true
    if ! grep -q "^log-class-role: walked" "$out"; then
        echo "FAIL: $model: the walk did not finish; see $out"
        tail -5 "$out"
        fail=1
        continue
    fi
    outs+=("$out")
done

python3 check.py "${outs[@]}" || fail=1
exit $fail
