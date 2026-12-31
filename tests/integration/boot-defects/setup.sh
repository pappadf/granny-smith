#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Copyright (c) pappadf
#
# Derive the damaged images of this test: setup.sh <tests/data> <work dir>.
# An image whose source is absent is not made; its row skips.
set -euo pipefail
data=$1 work=$2
tool="$(dirname "$0")/../../../scripts/hfs-boot-defect.py"

# derive <source under tests/data> <output> <option...>
derive() {
    local src="$data/$1" out="$work/$2"
    shift 2
    [ -f "$src" ] || return 0
    python3 "$tool" "$@" "$src" "$out"
}

sys71=systems/system_7_1_20mb_24ac_cd_32bit.img
for d in boot unbless ddm driver map mdb half; do
    derive "$sys71" "$d.img" --damage "$d"
done
derive "$sys71" raw-boot.bin --damage raw,boot,unbless
derive systems/System_6_0_5.dsk floppy.dsk --damage boot,unbless
# The layout of a Toast-rebuilt Mac OS CD in circulation: no driver, the
# volume at block 38, the boot blocks' signature gone.
derive apps/mactest_pro_68k_feb_1996.iso mactest-68k.toast --layout toast --damage lk
derive apps/mactest_pro_ppc_dec_1998.iso mactest-ppc.toast --layout toast --damage lk
# A second copy, to compare the first with once it has been booted.
[ ! -f "$work/map.img" ] || cp "$work/map.img" "$work/map.orig"
