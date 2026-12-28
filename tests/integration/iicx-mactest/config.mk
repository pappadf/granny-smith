# ON THE IIcx, not the IIci (the media is "MacTest-IIcx-IIci"): on the
# emulated IIci, MacTest fails immediately after Start with "SUSPECTED
# PROBLEM: Logic board", a real defect, tracked by suite-iici's
# iici-mactest-diag milestone row. The IIcx runs the full flow, so the
# coverage lives here.
#
# Integration test configuration: IIcx MacTest Boot
# Opens Options > Test Selections first, unchecks the ADB Communication
# (Keyboard + Mouse) sub-tests so they don't gate the floppy phase on
# emulated keyboard/mouse hardware we don't fully simulate, then runs
# the full IIcx MacTest floppy suite.  Also covers the Options-dialog
# interaction recorded in tests/integration/iicx-mactest-options.

TEST_NAME := IIcx MacTest Boot
TEST_DESC := Disables ADB Communication tests via Options > Test Selections, then runs the IIcx MacTest floppy suite

# Universal ROM shared by SE/30, IIcx, IIx (checksum 0x97221136)
TEST_ROM := roms/iix-iicx-se30-97221136.rom

# MacTest IIcx/IIci floppy disk image.
# Pin RAM at 4 MB to match the SE/30 baseline so MacTest's RAM-test reports
# don't drift across screenshots if the IIcx profile RAM default changes.
TEST_ARGS := model=iicx ram=4096 fd0=$(TEST_DATA)/apps/MacTest-IIcx-IIci.image

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := extended
