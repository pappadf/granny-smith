# Integration test: the Quadra 700's built-in (DAFB) video on a monochrome monitor
# (the mechanism of E2-10 and S1018-58).
#
# The ROM's DAFB driver loads its grays into the AC842's blue component only,
# so the 15" Portrait's picture is that component as luminance.  Showing the
# RGB triple drew the Finder at 2 grays in shades of blue.  One boot of
# System 7.5.3 on a Quadra 700 strapped to the Portrait at 2 grays, matched
# against a gray Finder desktop (the menu bar, with its clock and the
# cursor, left out of the compare).

TEST_NAME := Quadra 700 Portrait in grays
TEST_DESC := q700 on the 15" Portrait at 2 grays draws the Finder in grays, not blue

TEST_ROM := roms/q700-q900-420dbff3.rom
TEST_SETUP := cp "$(TEST_DATA)/systems/system_7_5_3_25mb_bare.img" "$(TEST_TMPDIR)/hd.img"
TEST_ARGS := model=q700 config=portrait-2-grays.json hd=$(TEST_TMPDIR)/hd.img

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := matrix
