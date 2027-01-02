# Integration test configuration: gs.aevt, the library scripts use.
#
# Where aevt-finder and aevt-stress work the Apple event transport with
# hand-written events, this one drives the guest the way a user's script does
# and asserts on what the Finder answers and does: properties read and
# written, objects by name and number, applications launched and quit, errors,
# more events than a connection can hold at once, Restart and Shut Down.
#
# The image has program linking switched on, as aevt-stress's.

TEST_NAME := Apple events — gs.aevt
TEST_DESC := Boot System 7.5 with program linking on and drive the Finder through gs.aevt: read and change properties, launch and quit applications, every kind of error, 300 events in one session, Restart and Shut Down.

TEST_ROM := roms/iici-368cadfe.rom

TEST_SETUP := cp "$(TEST_DATA)/systems/system_7_5_0_77mb_mode32_24ac_linked.img" "$(TEST_TMPDIR)/hd.img"

TEST_ARGS := model=iici ram=8192 hd=$(TEST_TMPDIR)/hd.img

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := extended
