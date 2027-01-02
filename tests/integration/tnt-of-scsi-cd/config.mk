# Integration test: the Power Macintosh 8500's Open Firmware opens a CD-ROM on
# the 53C94 bus and a hard disk on the MESH bus.
#
# An operating system that starts from Open Firmware (Rhapsody, after the
# first stage of its installer) needs the firmware's own 53c94 package to
# read the disc.  It resets the chip and selects with no NOP between, which
# no Mac OS driver does, so no Mac OS boot covers it.  Its mesh package starts
# a data transfer only from a bus phase that still reads COMMAND 0.3 ms after
# the last command byte, and first meets the disk's UNIT ATTENTION, whose
# REQUEST SENSE data it has to fetch.
#
# MEDIA: tests/data/apps/mactest_pro_ppc_dec_1998.iso and
# tests/data/systems/system_7_6_170mb_24ac.img (gs-test-data).

TEST_NAME := PM 8500 Open Firmware opens a CD and a disk
TEST_DESC := At the 8500's Open Firmware prompt, open-dev succeeds for the CD-ROM at ID 3 on the 53C94 and the disk at ID 0 on the MESH, whole and by partition

TEST_ROM := roms/pm7500-pm8500-pm9500-96cd923d.rom

TEST_ARGS := model=pm8500 ram=32768

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := matrix
