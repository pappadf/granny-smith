#!/bin/bash
# Integration test: SCSI records on a Quadra 800.  Runs test.lua (a boot
# from SCSI with the SCSI classes logging to a JSON-lines file), then
# check.py judges the file.

# Env supplied by the runner: HEADLESS_BIN, ROM_PATH, TEST_DATA, TEST_TMPDIR,
# TEST_RESULTS_DIR, WORK_DIR (TEST_SETUP has run)

LOG="$TEST_RESULTS_DIR/run.log"
mkdir -p "$TEST_RESULTS_DIR"

$HEADLESS_BIN \
    rom="$ROM_PATH" \
    model=q800 ram=16384 \
    hd="$TEST_TMPDIR/hd.img" \
    script=test.lua \
    --var WORK_DIR="$WORK_DIR" \
    --speed=turbo \
    >"$LOG" 2>&1
status=$?
if [ $status -ne 0 ] || ! grep -q "log-scsi-quadra: done" "$LOG"; then
    echo "FAIL: the script did not finish (exit $status); see $LOG"
    tail -20 "$LOG"
    exit 1
fi
python3 check.py "$WORK_DIR/scsi.jsonl"
