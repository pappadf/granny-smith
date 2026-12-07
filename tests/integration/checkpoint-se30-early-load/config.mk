# Integration test: an SE/30 checkpoint saved early in boot loads
#
# A checkpoint saved about 10-12 M instructions into the boot (when VIA1's
# PB6 is high) once crashed the emulator on load: VIA1's restore drove its
# port B into the board, which withdrew the slot-$E vSync request through
# VIA2 before VIA2 existed.  A load now drives nothing; the save points are
# swept across that window to keep it so.

TEST_NAME := SE/30 early-boot checkpoint loads
TEST_DESC := Save and load at 250 K-instruction steps from 10 M to 12.5 M instructions into an SE/30 boot

TEST_ROM := roms/iix-iicx-se30-97221136.rom
TEST_ARGS := model=se30

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := unit
