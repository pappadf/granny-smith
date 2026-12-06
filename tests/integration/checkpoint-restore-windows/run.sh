#!/bin/bash
# Exact restore inside the storage controllers' windows (see config.mk).
set -e
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
CMP="$HERE/../../../scripts/cmp-checkpoints.py"
R="$TEST_RESULTS_DIR"
rm -rf "$R/work"
mkdir -p "$R/work"
W="$R/work"
ROMS="$TEST_DATA/roms"
cp "$TEST_DATA/systems/system_7_1_20mb_24ac_cd_32bit.img" "$W/q700-hd.img"
cp "$TEST_DATA/Lisa/LisaOfficeSystem-3.1/LOS-3.1-ProFile.image" "$W/lisa-profile.image"

# row rom (the row file boots the machine)
ROWS="
n4-q700-select q700-q900-420dbff3.rom
n6-q700-midread q700-q900-420dbff3.rom
n9-ans500-select ans500-ans700-962f6c13.rom
n13-lisa-midread lisa2-revh-098917b2.rom
"

fails=0
while read -r row rom; do
    [ -n "$row" ] || continue
    [ -z "$ONLY" ] || [ "$ONLY" = "$row" ] || continue
    p="$W/$row"
    rm -f "$p"-*.gs
    (cd "$HERE" && GS_STORAGE_CACHE="$STORAGE_CACHE" timeout 900 "$HEADLESS_BIN" rom="$ROMS/$rom" \
        script="$HERE/window.lua" --speed=turbo --var ROW="$HERE/rows/$row.lua" --var ROM="$ROMS/$rom" \
        --var WORK="$W" --var P="$p-p.gs" --var U="$p-u.gs" --var R="$p-r.gs") > "$p.log" 2>&1 || true
    if ! grep -q ROW-DONE "$p.log" || grep -qi 'assertion .*failed' "$p.log"; then
        echo "ERROR: $row: the run did not complete"
        grep -i 'error\|assert\|window' "$p.log" | head -5
        fails=1
        continue
    fi
    if python3 "$CMP" "$p-u.gs" "$p-r.gs" > "$p.cmp" 2>&1; then
        echo "same    $row ($(grep -o 'window at [0-9]*' "$p.log"))"
    else
        echo "ERROR: $row: the restored run differs from the uninterrupted one"
        sed 's/^/        /' "$p.cmp" | head -12
        fails=1
    fi
    rm -f "$p"-*.gs
done <<< "$ROWS"
exit $fails
