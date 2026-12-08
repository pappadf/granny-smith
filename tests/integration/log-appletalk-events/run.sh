#!/bin/bash
# Integration test: AppleTalk structured-log events.  Runs test.lua (the
# AppleShare mount with appletalk logging into a JSON-lines file and a
# pcapng capture), then check.py judges both.

# Env supplied by the runner: HEADLESS_BIN, ROM_PATH, TEST_DATA, TEST_TMPDIR,
# TEST_RESULTS_DIR, WORK_DIR, STORAGE_CACHE (TEST_SETUP has run)

LOG="$TEST_RESULTS_DIR/run.log"
mkdir -p "$TEST_RESULTS_DIR"

GS_STORAGE_CACHE="$STORAGE_CACHE" $HEADLESS_BIN \
    rom="$ROM_PATH" \
    config=appletalk-inactive.json \
    hd="$TEST_TMPDIR/hd.img" \
    script=test.lua \
    --var WORK_DIR="$WORK_DIR" \
    --speed=turbo \
    >"$LOG" 2>&1
status=$?
if [ $status -ne 0 ] || ! grep -q "log-appletalk-events: done" "$LOG"; then
    echo "FAIL: the script did not finish (exit $status); see $LOG"
    tail -20 "$LOG"
    exit 1
fi
python3 check.py "$WORK_DIR/atalk.jsonl" "$WORK_DIR/atalk.pcapng"
