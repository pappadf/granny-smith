#!/usr/bin/env bash
# Enforce the core layering rule: no file under src/core/ may #include
# a machine *implementation* header (anything under src/machines/).  The one
# legal machine header for core is core/machine_profile.h, which lives in core
# — so it never appears in the src/machines/ header set this check builds.
set -euo pipefail

ROOT=$(cd "$(dirname "$0")/../../.." && pwd)
fail=0

# Every header basename that lives under src/machines/ is off-limits to core.
while IFS= read -r hdr; do
    base=$(basename "$hdr")
    # Find core files that #include this machine header by basename.
    hits=$(grep -rln "#include \"$base\"" "$ROOT/src/core/" 2>/dev/null || true)
    if [ -n "$hits" ]; then
        echo "LAYERING VIOLATION: src/core/ includes machine header '$base':"
        echo "$hits" | sed "s|$ROOT/||;s/^/    /"
        fail=1
    fi
done < <(find "$ROOT/src/machines" -name '*.h')

if [ "$fail" -ne 0 ]; then
    echo "core-layering: FAILED — core must include only core/machine_profile.h"
    exit 1
fi
echo "core-layering: OK — src/core/ includes no machine-implementation headers"

# The directory edges inside src/core: each must be in allowed-edges.txt, so a
# new dependency between two areas (memory -> peripherals, object -> cpu, ...)
# is a deliberate edit of that list (scripts/check-layering.py).
python3 "$ROOT/scripts/check-layering.py" || exit 1

# Core may open a path it was handed, but must never FABRICATE one.  Two
# greps keep the boundary honest:
#   1. no environment path literal ("/opfs/…", "tests/data…") in the vROM
#      loader areas of src/core and src/machines — the platform enumerates
#      and offers files; core only content-matches among the offers.  (The
#      "/opfs/" *persistence* heuristics in src/core/storage et al. are a
#      separate is-this-path-durable concern, out of scope here.)
#   2. no catalog-name→path joining anywhere in src/ — vrom_catalog_name was
#      removed with the search; a reappearance means the name column leaked
#      back into core.
hits=$(grep -rnE '"(/opfs/|tests/data)' \
    "$ROOT/src/core/peripherals/nubus" "$ROOT/src/core/memory" "$ROOT/src/machines" 2>/dev/null || true)
if [ -n "$hits" ]; then
    echo "PATH-FABRICATION VIOLATION: environment path literal in a ROM/vROM loader area:"
    echo "$hits" | sed "s|$ROOT/||;s/^/    /"
    fail=1
fi
hits=$(grep -rn 'vrom_catalog_name' "$ROOT/src" 2>/dev/null || true)
if [ -n "$hits" ]; then
    echo "PATH-FABRICATION VIOLATION: vrom_catalog_name (catalog filename column) is back in src/:"
    echo "$hits" | sed "s|$ROOT/||;s/^/    /"
    fail=1
fi
if [ "$fail" -ne 0 ]; then
    echo "core-layering: FAILED — core must not fabricate ROM/vROM paths"
    exit 1
fi
echo "core-layering: OK — no path fabrication in the ROM/vROM loader areas"

# A class_desc_t is file-local unless another file uses it.
#
# 87 of 127 were non-static, and only 7 had a consumer outside their own file.
# The other 80 exported a global symbol for nothing -- and, worse, there was no
# way to tell from a declaration whether a class was part of another file's
# contract.  Five of them were declared `extern` in their own headers while
# nothing imported them, claiming a contract that did not exist.
#
# via_port_a_class and via_port_b_class are the live hazard this prevents:
# both were non-static and both named "via_port", a link-time collision
# waiting for either to move.
#
# The allow-list is the set with a real cross-file consumer.  Adding to it is
# a deliberate act; growing it by accident is what this check stops.
#
# The build engine (machine_build.h) adds a kind of consumer: a family's
# children() names the class of each object it emits, so a device's class is
# imported by every family that builds one (adb_transceiver_class through
# via_class below), and a dry run (machine_describe) names the nodes a
# construct or the machine makes itself (host_input_class, scsi_device_class).
# The CPU binds its children's classes, which live with their state: the
# FPU's (fpu.c) and the MMUs' (pmmu030_class, pmmu851_class in mmu.c,
# mmu040_class in mmu040.c), named by cpu.c.
ALLOWED_EXTERNAL_CLASSES="
adb_transceiver_class
atalk_link_class
av_civic_class
av_dsp_class
av_new_age_class
av_psc_class
av_videoin_class
cuda_object_class
dafb_node_class
dbdma_class
display_fb_class
egret_object_class
find_class
fpu_class
gos_ata_class
gos_bmac_class
gos_grackle_class
gos_heathrow_class
host_input_class
i2c_bus_class
image_class
iop_scc_class
iop_swim_class
iosb_class
irq_router_class
iw_printer_class
keyboard_object_class
lisa_mmu_class
mace_class
macio_fdc_class
memory_class
mesh_class
mmu040_class
mouse_object_class
ncr53c96_class
nubus_class
nvram8k_class
oss_class
pdm_amic_class
pdm_bart_class
pdm_hmc_class
pdm_swim3_class
pdm_video_class
pmmu030_class
pmmu851_class
ppc_fpu_class
ppc_mmu_class
rbv_class
rtc_class
scc_class
scheduler_class
scsi_bus_class
scsi_class
scsi_device_class
shell_alias_class
shell_class
shell_command_class
sonic_node_class
tnt_fdc_class
tnt_gbus_class
tnt_gc_class
tnt_hammerhead_class
tnt_lcd_class
tnt_platinum_class
via_class
yancc_class
"

fail=0
while IFS= read -r line; do
    [ -z "$line" ] && continue
    name=$(echo "$line" | sed 's/.*class_desc_t \([a-z_0-9]*\) = {.*/\1/')
    # A here-string, not `echo | grep -q`: under pipefail, grep -q exiting at
    # the first match can SIGPIPE the echo and fail the whole test.
    if ! grep -qx "$name" <<<"$ALLOWED_EXTERNAL_CLASSES"; then
        echo "NON-STATIC CLASS: $line"
        echo "    '$name' has no cross-file consumer; make it 'static const'."
        fail=1
    fi
done < <(grep -rn 'class_desc_t [a-z_0-9]* = {' "$ROOT/src" --include=*.c | grep -v 'static const' | sed "s|$ROOT/||")

# ...and the converse: an allow-listed class must actually BE external, or the
# list is stale.
for name in $ALLOWED_EXTERNAL_CLASSES; do
    if ! grep -rq "^const class_desc_t $name = {" "$ROOT/src" --include=*.c; then
        echo "STALE ALLOW-LIST ENTRY: '$name' is no longer a non-static class_desc_t"
        fail=1
    fi
done

if [ "$fail" -ne 0 ]; then
    echo "core-layering: FAILED — class_desc_t visibility"
    exit 1
fi
echo "core-layering: OK — every non-static class_desc_t has a cross-file consumer"

# No family knowledge in generic code.  The machine-independent machine code
# (machine.c, machine_config.c, machine_slots.c) includes no family header --
# a header under a family directory, src/machines/<family>/ -- and neither it
# nor src/core/ names a model by its id: what a machine has is its profile's
# to say.  The allow-list is the formal identification table, which maps ROM
# checksums to the models they boot (rom_table.c), and the ROM-kind token
# "lisa" (rom.c's rom_kind_name), which is a ROM family, not a model.
fail=0
GENERIC="$ROOT/src/machines/machine.c $ROOT/src/machines/machine_config.c $ROOT/src/machines/machine_slots.c"
while IFS= read -r hdr; do
    base=$(basename "$hdr")
    for f in $GENERIC; do
        if grep -q "#include \"$base\"" "$f"; then
            echo "FAMILY HEADER IN GENERIC CODE: ${f#$ROOT/} includes '$base'"
            fail=1
        fi
    done
done < <(find "$ROOT/src/machines" -mindepth 2 -name '*.h')
# Every model id, read from machine-profile-schema's golden: every model must
# already add its line there, so this list cannot go stale by hand.
MODELS=$(cut -f1 "$ROOT/tests/integration/machine-profile-schema/schema.expected" | sort -u | paste -sd'|')
# Cross-check: every model the tree knows must be in that list, or the check goes blind.
for p in "$ROOT"/src/machines/*/*.c; do
    id=$(grep -oE '^    \.id = "[a-z0-9]+",' "$p" | head -1 | sed 's/.*"\(.*\)".*/\1/' || true)
    [ -z "$id" ] && continue
    grep -q '^const hw_profile_t' "$p" || continue
    if ! grep -qE "^($MODELS)\$" <<<"$id"; then
        echo "MODEL LIST STALE: '$id' (${p#$ROOT/}) is not in core-layering's model list"
        fail=1
    fi
done
hits=$(grep -rnE "\"($MODELS)\"" "$ROOT/src/core" $GENERIC \
    | grep -v "^$ROOT/src/core/memory/rom_table.c:" \
    | grep -vE "^$ROOT/src/core/memory/rom.c:[0-9]+:\s*return \"lisa\";" \
    | grep -vE "//.*\"($MODELS)\"" || true)
if [ -n "$hits" ]; then
    echo "MODEL ID IN GENERIC CODE:"
    echo "$hits" | sed "s|$ROOT/||;s/^/    /"
    fail=1
fi
if [ "$fail" -ne 0 ]; then
    echo "core-layering: FAILED — family knowledge in generic code"
    exit 1
fi
echo "core-layering: OK — no family header or model id in generic code"
