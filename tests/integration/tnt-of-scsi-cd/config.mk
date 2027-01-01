# Integration test: the Power Macintosh 8500's Open Firmware opens a CD-ROM on
# the 53C94 bus.
#
# An operating system that starts from Open Firmware (Rhapsody, after the
# first stage of its installer) needs the firmware's own 53c94 package to
# read the disc.  It resets the chip and selects with no NOP between, which
# no Mac OS driver does, so no Mac OS boot covers it.
#
# MEDIA: tests/data/apps/mactest_pro_ppc_dec_1998.iso (gs-test-data).

TEST_NAME := PM 8500 Open Firmware opens a CD
TEST_DESC := At the 8500's Open Firmware prompt, open-dev succeeds for the CD-ROM at ID 3 on the 53C94 and for its first partition

TEST_ROM := roms/pm7500-pm8500-pm9500-96cd923d.rom

TEST_ARGS := model=pm8500 ram=32768

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := matrix
