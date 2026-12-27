# Integration test: the display's dirty flags are exact (display.h).
#
# The renderer trusts fb_dirty and compares nothing, so a frame whose pixels
# changed without a flag naming the rows would stay stale on the canvas.
# screen.dirty_audit takes each frame as the renderer does (re-arming the
# memory layer's write watch on the frame's pages) and compares it with the
# frame before: a changed row outside the dirty rows counts in
# screen.dirty_misses.  Each machine boots its ROM with the audit on, until
# its start-up screen has been drawn and redrawn, and must miss nothing.

TEST_NAME := Display dirty flags are exact
TEST_DESC := ROM boots with screen.dirty_audit on: every changed row of every frame is named by the dirty flags

TEST_ROM := roms/plus-v3-4d1f8172.rom
TEST_ARGS := model=plus

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := unit
