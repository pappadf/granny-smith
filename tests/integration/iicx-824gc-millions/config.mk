# Integration test: IIcx + Display Card 8•24 GC — the card's drawing equals
# QuickDraw's at Millions, Thousands and 256 colours.
#
# System 6.0.8 with 32-Bit QuickDraw and the 8•24 GC software.  Each depth is
# booted twice: once with the card drawing, once with gc.force_decline, where
# every call goes back to QuickDraw in the Macintosh.  The same steps must give
# the same picture, to the pixel, so there are no goldens.  The scenes cover:
#   * one-bit sources (srcOr / srcCopy icons in the Control Panel's list, the
#     Trash) -- black draws and white does not, though black is 0 at 16 and 32;
#   * the desktop pattern after a window that shifted patAlign;
#   * lines, whose last point is drawn (the Monitors panel's colour ramp);
#   * the pointer's save area, 16 longs a row at 32 bpp, restored before a
#     draw under the pointer (the clicked depth, the double-clicked Trash).

TEST_NAME := IIcx Display Card 8•24 GC — card drawing equals QuickDraw's at 32, 16 and 8 bpp
TEST_DESC := System 6.0.8, Monitors to Millions/Thousands/256: Control Panel and Finder pictures identical with the card drawing and with every call declined

TEST_ROM := roms/iix-iicx-se30-97221136.rom
TEST_SETUP := cp "$(TEST_DATA)/systems/system_6_0_8_20mb_8_24gc.img" "$(TEST_TMPDIR)/hd.img"
TEST_ARGS := model=iicx ram=8192 --var HD=$(TEST_TMPDIR)/hd.img

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := matrix
