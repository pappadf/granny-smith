#!/bin/bash
# Integration test: Debug tooling — `find` family. Runs the headless
# emulator with test.lua, captures stdout, and greps for expected
# markers. Each `machine.debug.find.<sub>` method returns a typed list of hits
# (src/core/debug/cmd_find.c); the script echoes markers derived from it.

# Note: no `set -e` — the test.lua deliberately exercises error paths
# (bad pattern, bad range, non-hex tokens, out-of-range values), which
# can make the headless exit non-zero. We accept that exit status;
# verification comes from the post-hoc grep assertions below.

# Env supplied by the parent Makefile: HEADLESS_BIN, ROM_PATH, TEST_DATA,
# TEST_TMPDIR, TEST_RESULTS_DIR, WORK_DIR, STORAGE_CACHE

LOG="$TEST_RESULTS_DIR/debug.log"
mkdir -p "$TEST_RESULTS_DIR"

echo "Running headless with test.lua; capturing output to $LOG"
GS_STORAGE_CACHE="$STORAGE_CACHE" $HEADLESS_BIN \
    rom="$ROM_PATH" \
    script=test.lua \
    --speed=turbo \
    >"$LOG" 2>&1 || true

rc=0
expect() {
    local needle="$1"
    local why="$2"
    if ! grep -F -q -- "$needle" "$LOG"; then
        echo "FAIL: expected marker not found: $needle  ($why)"
        rc=1
    fi
}
expect_not() {
    local needle="$1"
    local why="$2"
    if grep -F -q -- "$needle" "$LOG"; then
        echo "FAIL: unexpected marker present: $needle  ($why)"
        rc=1
    fi
}

# Introspection: methods("machine.debug.find") prints a JSON list of the four
# sub-command method names.
expect "ssp-follows-a7-ok" "machine.cpu.ssp reads A7 in supervisor mode"
expect "plus-no-adb-ok" "a Plus has no machine.adb (#415)"
expect "peek-bytes-limit-ok" "peek.bytes reads 64 KB and refuses more"
expect "template-dollar-ok" "a literal $ in a logpoint template"
expect "log-truncate-ok" "log.set truncate=true empties the log file"
expect "str" "methods(\"find\") should list 'str'"
expect "bytes" "methods(\"find\") should list 'bytes'"
expect "word" "methods(\"find\") should list 'word'"
expect "long" "methods(\"find\") should list 'long'"

# Typed find results: the script echoes stable markers derived from
# the returned VK_LIST values ($0040A714 is where "Apple" lives in the
# Plus ROM mirror).
expect 'str-first=0040a714' "machine.debug.find.str first hit should be the known ROM offset"
expect 'word-first=0040a714' "machine.debug.find.word should hit at the 'Apple' offset"
expect 'long-first=0040a714' "machine.debug.find.long should hit at the 'Apple' offset"
expect 'nop-count=' "machine.debug.find.bytes should report its hit count"

# Error paths are exercised in-script with gs.ok(...) asserts; a failed
# assertion aborts the script with a Lua traceback.
expect_not "stack traceback" "all in-script assertions must pass"

# Breakpoint entries (dedupe, meta.indices, enabled, remove by id): the
# section ends with a marker, so an assert that aborts it cannot pass.
expect "bp-contract-ok" "breakpoint entry contract section must run to its end"
expect "irq-entry-probe-ok" "probes on an interrupt handler's first instruction fire on every entry"
expect "pc-past-bp-ok" "setting the PC past a breakpoint must not swallow its next hit (#474)"
expect "step-matches-run-ok" "machine.debug.step N must match machine.scheduler.run N across VBLs"
expect "log-file-probe-done" "the log-file probe must not end the script"
expect "cannot set log file '/nonexistent-gs-dir/cpu.log': No such file or directory" \
    "log.set file= must report fopen's errno"

# Format specs in F"${expr:fmt}".
expect "ab" "format spec :x should produce lowercase hex without prefix"
expect "000000ab" "format spec :08x should zero-pad to width 8"
expect "[      AB]" "format spec :8X should space-pad and uppercase"
expect "171" "format spec :d should print 0xab decimal"
expect "[   42]" "format spec :5d should space-pad"
expect "fmt-marker[000000ab]" "format spec must apply inside string interpolation"

# machine.debug.disasm with an explicit address (two-arg form). The address
# tag printed at the start of each line is the stable marker.
expect '$00400090' "machine.debug.disasm <addr> <count> should disassemble at the given address"

if [ $rc -eq 0 ]; then
    echo "debug tooling integration checks passed"
else
    echo "debug tooling integration checks FAILED; see $LOG"
    tail -80 "$LOG" || true
fi
exit $rc
