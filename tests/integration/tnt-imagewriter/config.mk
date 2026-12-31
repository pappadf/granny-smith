# Integration test: a Power Macintosh 7500 prints to the ImageWriter II
#
# pm7500 + Mac OS 8.1 prints the disk's window on the modem port: the serial
# driver runs the ESCC through its two DBDMA channels, and retires a receive
# command with no bytes only on the final status a stopped channel writes.
#
# MEDIA-GATED: skips cleanly without apps/quake_8_1.img (gs-test-data
# extended media).

TEST_NAME := Power Macintosh 7500 prints to the ImageWriter II
TEST_DESC := pm7500 + Mac OS 8.1: Chooser > ImageWriter on the modem port, Print Window; one page arrives and Ticks keep moving

TEST_ROM := roms/pm7500-pm8500-pm9500-96cd923d.rom

# A private copy of the system (the guest writes to it)
TEST_SETUP := test ! -f "$(TEST_DATA)/apps/quake_8_1.img" || cp "$(TEST_DATA)/apps/quake_8_1.img" "$(WORK_DIR)/macos81.img"

TEST_ARGS := model=pm7500 ram=32768

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := extended
