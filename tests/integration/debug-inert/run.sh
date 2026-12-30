#!/bin/bash
# Debugger instruments against none (see config.mk): test.lua makes the
# checkpoints, scripts/cmp-checkpoints.py compares each with the run that had
# no instrument.
#
# Environment from the runner: HEADLESS_BIN, TEST_DATA, TEST_RESULTS_DIR,
# STORAGE_CACHE, TEST_VAR_ARGS.  ROW=<name> restricts to one row.

set -u

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
CMP="$SCRIPT_DIR/../../../scripts/cmp-checkpoints.py"
cd "$TEST_RESULTS_DIR"

fail=0

# row <name> <model> <ram> <rom> <instructions before the checkpoint> <instructions of each run> [disk]
row() {
    local name="$1" model="$2" ram="$3" rom="$4" before="$5" run="$6" disk="${7:-}" kind
    if [ -n "${ROW:-}" ] && [ "$ROW" != "$name" ]; then
        echo "skip: $name (ROW=$ROW)"
        return
    fi
    echo "=== $name"
    rm -f "$name"-*.gs
    # shellcheck disable=SC2086 — TEST_VAR_ARGS is intentionally word-split
    GS_STORAGE_CACHE="$STORAGE_CACHE/$name" "$HEADLESS_BIN" \
        rom="$rom" script="$SCRIPT_DIR/test.lua" \
        --var ROM="$rom" --var MODEL="$model" --var RAM="$ram" --var BEFORE="$before" --var RUN="$run" --var DISK="$disk" --var RAM_LOGPOINT="${RAM_LOGPOINT:-yes}" \
        --var OUT="$TEST_RESULTS_DIR/$name" $TEST_VAR_ARGS --speed=turbo > "$name.log" 2>&1 \
        || { echo "  $name: run failed (see $name.log)"; tail -5 "$name.log"; fail=1; return; }
    grep "^trial" "$name.log" | sed "s/^/  /"
    for kind in $(sed -n 's/^kinds //p' "$name.log"); do
        if python3 "$CMP" "$name-none.gs" "$name-$kind.gs" > "$name-$kind-cmp.log" 2>&1; then
            echo "  $name: none vs $kind: identical guest state"
        else
            echo "  $name: none vs $kind: DIFFERS"
            cat "$name-$kind-cmp.log"
            fail=1
        fi
    done
    # The comparison must have had something to compare
    [ -f "$name-none.gs" ] || { echo "  $name: no checkpoints"; fail=1; }
    rm -f "$name"-*.gs
}

# At 250 million instructions both run the 68K emulator starting the system,
# with interrupts on.
row pdm pm7100 24576 "$TEST_DATA/roms/pm6100-pm7100-pm8100-9feb69b3.rom" 250000000 10000000
row tnt pm8500 32768 "$TEST_DATA/roms/pm7500-pm8500-pm9500-96cd923d.rom" 250000000 10000000
# The 68K cores: three in their ROMs' boots with the VIA interrupting, and one
# in the A/UX kernel's start-up with the PMMU translating.
row plus plus 2048 "$TEST_DATA/roms/plus-v3-4d1f8172.rom" 150000000 2000000
row lc lc 4096 "$TEST_DATA/roms/lc-350eacf0.rom" 150000000 2000000
# RAM_LOGPOINT=no: a logpoint on every access to the RAM is not inert on these
# two.  That is the memory logpoints' slow path, not a probe.
RAM_LOGPOINT=no row aux iici 16384 "$TEST_DATA/roms/iici-368cadfe.rom" 235000000 2000000 \
    "$TEST_DATA/aux/aux_3.0.1/hd160-with-aux-301.img"
RAM_LOGPOINT=no row q840av q840av 16384 "$TEST_DATA/roms/q840av-q660av-5bf10fd1.rom" 150000000 2000000

if [ "$fail" -ne 0 ]; then
    echo "debugger instruments: FAILED"
    exit 1
fi
echo "debugger instruments: the guest runs the same with every one"
