# Integration test: a disk image inside an archive is expandable (the
# Filesystem tree and the archive upload route on that flag): a stored zip
# member at once in files.list; a deflated zip member and a disk in a
# StuffIt archive inside BinHex unknown in the listing (no decode) and true
# from files.expandable, which decodes them.  A compressed member over the
# 64 MB a probe decodes is not probed.
#
# The zips are built at setup time (make_fixtures.py); the .sit.hqx is the
# MacTest disk from the test data.

TEST_NAME := storage.archive-expand-compressed
TEST_DESC := a disk inside an archive member is expandable: a stored one in files.list, a compressed one (up to 64 MB) from files.expandable

TEST_ROM := roms/plus-v3-4d1f8172.rom

TEST_SETUP := python3 archive-expand-compressed/make_fixtures.py "$(TEST_DATA)/systems/System_6_0_5.dsk" "$(WORK_DIR)" && cp "$(TEST_DATA)/apps/MacTest_Disk.image_.sit_.hqx" "$(WORK_DIR)/mactest.sit.hqx"

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := unit
