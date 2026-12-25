#!/usr/bin/env bash
# Runs test.lua, then checks that `ll` (files.list: a list of maps with the
# same keys) printed a table -- a header of the keys and one row per entry --
# rather than `[<map:5>, ...]`.
set -euo pipefail
mkdir -p "$WORK_DIR"
out="$WORK_DIR/out.log"
# shellcheck disable=SC2086
"$HEADLESS_BIN" rom="$ROM_PATH" script=test.lua --speed=turbo $TEST_VAR_ARGS > "$out" 2>&1 || {
    cat "$out"
    exit 1
}
cat "$out"
grep -q '^shell-command-words-ok$' "$out" || exit 1
list="$WORK_DIR/list.txt"
awk '$0 == "=== LIST" {on = 1; next} $0 == "=== END" {on = 0} on' "$out" > "$list"
if ! grep -Eq '^name +kind +size +rsrc_size +mtime +expandable$' "$list" || ! grep -Eq '^a\.txt +file +409600 ' "$list" ||
    grep -q '<map:' "$list"; then
    echo "FAIL: files.list did not print as a table:"
    cat "$list"
    exit 1
fi
