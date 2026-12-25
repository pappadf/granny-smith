# Integration test: a CD image attached as a hard disk (decision 30).
#
# A Mac CD image is an HFS volume behind a partition map whose Driver
# Descriptor Map counts in 2048-byte blocks: the drivers it names are for a
# CD-ROM drive, and a 512-byte hard disk's ROM found garbage where they are
# (a sad Mac).  Attached as a hard disk it gets the bare-volume wrapper (a
# partition map and the GSDisk driver in front of its HFS partition), and the
# IIci boots from it to the disc's own Finder.
#
# MEDIA: tests/data/apps/mactest_pro_68k_feb_1996.iso (gs-test-data, .7z).

TEST_NAME := IIci CD image as a hard disk
TEST_DESC := The MacTest Pro (68k) CD image, attached as the IIci's SCSI hard disk, is wrapped with the GSDisk driver and boots to its Finder

TEST_ROM := roms/iici-368cadfe.rom

TEST_SETUP := cp "$(TEST_DATA)/apps/mactest_pro_68k_feb_1996.iso" "$(WORK_DIR)/mactest.img"
TEST_ARGS := model=iici ram=8192 hd=$(WORK_DIR)/mactest.img

TEST_TIMEOUT := 600

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := extended
