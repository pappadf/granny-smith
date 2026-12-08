#!/bin/bash
# Integration test: record classes and logpoints.  Runs test.lua (a Plus
# booting from SCSI with scsi_bus and the logpoints logging to JSON-lines
# files), then check.py judges the files.

# Env supplied by the runner: HEADLESS_BIN, ROM_PATH, TEST_DATA, TEST_TMPDIR,
# TEST_RESULTS_DIR, WORK_DIR (TEST_SETUP has run)

LOG="$TEST_RESULTS_DIR/run.log"
mkdir -p "$TEST_RESULTS_DIR"

$HEADLESS_BIN \
    rom="$ROM_PATH" \
    hd="$TEST_TMPDIR/hd.img" \
    script=test.lua \
    --var WORK_DIR="$WORK_DIR" \
    --speed=turbo \
    >"$LOG" 2>&1
status=$?
if [ $status -ne 0 ] || ! grep -q "log-records: done" "$LOG"; then
    echo "FAIL: the script did not finish (exit $status); see $LOG"
    tail -20 "$LOG"
    exit 1
fi
python3 check.py "$WORK_DIR/scsi.jsonl" "$WORK_DIR/lp.jsonl" "$WORK_DIR/input.jsonl" "$WORK_DIR/cpu.jsonl"
