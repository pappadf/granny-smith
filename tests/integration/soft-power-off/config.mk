# Integration test: a guest Shut Down switches a soft-power machine off.
#
# Each row boots a model to the Finder and chooses Special > Shut Down with
# the mouse.  A soft-power machine switches itself off (system_power_off):
# the run ends, machine.powered_off reads true, and machine.restart (the web
# UI's Power on) switches it on again.  Rows: the IIci's RBV and the IIsi's
# Egret switch off; the Plus, with no soft power, stays on.  Milestones (known
# gaps, test.lua): the IIx's VIA2 pin and Cuda on the Q660AV and PM 6100,
# whose System shows its "safe to switch off" box instead.
#
#   make test-soft-power-off
#   make test-soft-power-off TEST_VARS="ROW=iici"   one row only

TEST_NAME := Soft power-off
TEST_DESC := Special > Shut Down switches a soft-power Mac off (IIci RBV, IIsi Egret) and machine.restart switches it on; the Plus stays on with the Shut Down box (DSErrCode 42)

TEST_ROM := roms/plus-v3-4d1f8172.rom
TEST_ARGS := model=plus

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := matrix
