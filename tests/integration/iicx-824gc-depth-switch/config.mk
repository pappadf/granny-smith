# Integration test: IIcx + Display Card 8•24 GC — colour-depth changes in
# Monitors keep the slot VBL running (E5-07).
#
# The driver sends the card's Am29000 12-bit commands bit by bit to
# $s4C00000 and strobes $s440003C after each; cardSync's delayTouch also
# writes $s4C00000 back, ten times a poll.  The model used to take a command
# every 12th write, so those extra writes moved the frame boundary and a
# misframed heartbeat read as command 3 (stop): the slot VBL went off for
# good and the pointer froze, usually at the second depth change.  It now
# takes the command at the strobe.
#
# Boots System 7.1 on the GC at 8 bpp, opens Monitors and picks seven depths
# in a row (1, 2, 4, 8, Thousands, 1, 2); after each the screen is at that
# depth and a mouse move is taken by the cursor VBL task (CrsrNew clears).

TEST_NAME := IIcx Display Card 8•24 GC — depth changes keep the pointer alive
TEST_DESC := Monitors: seven depth changes on the 8•24 GC, each followed by a live cursor (slot VBL still running)

TEST_ROM := roms/iix-iicx-se30-97221136.rom
TEST_SETUP := cp "$(TEST_DATA)/systems/system_7_1_20mb_24ac_cd_32bit_gc.img" "$(TEST_TMPDIR)/hd.img"
TEST_ARGS := model=iicx ram=8192 --var HD=$(TEST_TMPDIR)/hd.img

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := matrix
