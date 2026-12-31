# Integration test: IIcx + Display Card 24AC at Thousands and Millions, on
# Apple's ROM and on the substitute.
#
# The cdev's expanded-pattern fills write CONTROL $01/$03/$07 (the pattern
# row's length in longs minus one) and select a row of 8, 16 or 32 bytes (8
# pixels at 8, 16, 32 bpp).  The engine model knew only the 8-byte row and
# CONTROL $01: at 16 and 32 bpp the row selects were refused and the fills
# ran as block copies from a stale source, so the desktop came out white
# with dashes.  Boots System 7.1 at 256 colours, picks Millions and then
# Thousands in Monitors, and matches each screen (the desktop pattern, the
# windows' text) against a golden; the menu bar and the depth list, where
# the cursor rests, are left out.  Then Special > Restart, after which
# the desktop has to come back at Thousands: the IIcx's ROM, which has no
# 32-bit QuickDraw, starts the card at 1 bpp on its 24-bit sResource, and the
# card's SecondaryInit puts the 32-bit one, with the direct depths, in its place.

TEST_NAME := IIcx Display Card 24AC — Thousands and Millions
TEST_DESC := Monitors: Millions then Thousands on the 24AC (both ROMs), each screen pixel-exact, and a restart at Thousands

TEST_ROM := roms/iix-iicx-se30-97221136.rom
TEST_SETUP := tee "$(TEST_TMPDIR)/real.img" < "$(TEST_DATA)/systems/system_7_1_20mb_24ac_cd_32bit_gc.img" > "$(TEST_TMPDIR)/substitute.img"
TEST_ARGS := model=iicx ram=8192 --var HD_DIR=$(TEST_TMPDIR)

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := matrix
