# Integration test: an SE/30 checkpoint saved early in boot loads
#.
#
# VIA1's restore re-drives its port B into the board's callback, which
# withdraws the slot-$E vSync request by driving VIA2 -- not yet built at
# that point of the restore.  A checkpoint saved about 10-12 M instructions
# into the boot (when PB6 is high) crashed the emulator on load.  The save
# points are swept across that window.

TEST_NAME := SE/30 early-boot checkpoint loads
TEST_DESC := Save and load at 250 K-instruction steps from 10 M to 12.5 M instructions into an SE/30 boot

TEST_ROM := roms/iix-iicx-se30-97221136.rom
TEST_ARGS := model=se30

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := unit
