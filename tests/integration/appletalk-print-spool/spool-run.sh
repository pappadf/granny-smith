#!/bin/bash
# The runner of the appletalk-print-spool* rows: their test.lua (a print
# with a pcapng capture of the network), then check.py on the capture and
# the captured PostScript.  A row's run.sh calls it with its name and the
# headless startup arguments; the script and its results go where the
# runner says.
#
# Env supplied by the runner: HEADLESS_BIN, ROM_PATH, TEST_DATA, TEST_TMPDIR,
# TEST_RESULTS_DIR, WORK_DIR, STORAGE_CACHE (TEST_SETUP has run)

row=$1
shift
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
LOG="$TEST_RESULTS_DIR/run.log"
mkdir -p "$TEST_RESULTS_DIR"
rm -rf "$WORK_DIR/print" "$WORK_DIR/atalk.pcapng"
mkdir -p "$WORK_DIR/print"

GS_STORAGE_CACHE="$STORAGE_CACHE" $HEADLESS_BIN \
    rom="$ROM_PATH" \
    "$@" \
    script=test.lua \
    --print-dir="$WORK_DIR/print" \
    --var WORK_DIR="$WORK_DIR" \
    --var ROM="$ROM_PATH" \
    --speed=turbo \
    >"$LOG" 2>&1
status=$?
# A PLATEN=1 binary: the runner reads the @@SKIP record from output.log.
if grep -q "^@@SKIP" "$LOG"; then
    grep "^@@SKIP" "$LOG" >"$TEST_RESULTS_DIR/output.log"
    exit 0
fi
grep "^printer:" "$LOG"
if [ $status -ne 0 ] || ! grep -q "^$row: done" "$LOG"; then
    echo "FAIL: the script did not finish (exit $status); see $LOG"
    tail -20 "$LOG"
    exit 1
fi
python3 -B "$here/check.py" "$WORK_DIR/atalk.pcapng" "$WORK_DIR/print" "$TEST_RESULTS_DIR/pap.txt"
