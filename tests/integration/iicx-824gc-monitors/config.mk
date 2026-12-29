# Integration test: every monitor the 8•24 GC drives, on its genuine ROM and
# on the substitute one.
#
# The card's PrimaryInit reads the monitor-sense lines (and for code 7 the
# extended code) and boots the configuration that monitor selects, each with
# its own frame-buffer offset and row bytes in the accelerator's DRAM.  The
# card answers the sense lines from the monitor on its connector, and the
# model scans the configuration's frame buffer: one cold boot of System
# 7.0.1 per monitor and ROM, to the Finder, matched against a reference.
# Then a different monitor at the next boot (the slot PRAM record is the old
# one's), a system without 32-bit QuickDraw (the 24-bit sResource family), and
# the IIci, whose ROM starts in the depths the IIcx's cannot.

TEST_NAME := IIcx 8•24 GC — every monitor configuration
TEST_DESC := 13", 12", 15" Portrait, 16", 21" RGB, 21" two-page and the NTSC and PAL encoders on the GC's genuine and substitute ROMs: sense, geometry, depths, the Finder, and a monitor change between boots

TEST_ROM := roms/iix-iicx-se30-97221136.rom
TEST_ARGS := model=iicx ram=8192

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := matrix
