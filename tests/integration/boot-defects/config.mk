# Integration test configuration: damaged images that hold a system
#
# Each row boots, to the Finder, an image that is damaged in one of the ways
# downloaded images are: boot blocks without their signature or all zero, no
# System Folder named, no driver, no Driver Descriptor Map, no partition map,
# no volume header, raw CD sectors, half of the file.  The repairs are the recovery layer's
# (src/core/vfs/image_recover.c) and the volume wrapper's
# (src/core/storage/image_wrap.c, with the GSDisk driver, whose CD-ROM
# variant boots the discs).
#
# MEDIA: none new.  scripts/hfs-boot-defect.py derives every image at setup
# from a disk or disc other suites boot.  Rows skip cleanly when it is absent.
# See docs/internals/core/vfs/image_recover.md.

TEST_NAME := Damaged images that hold a system
TEST_DESC := Boot images with missing boot blocks, driver, partition map, volume header or System Folder setting, as hard disk, CD-ROM and floppy, on 68K and PowerPC machines

TEST_ROM := roms/iici-368cadfe.rom

# The script boots each machine itself (several models and ROMs).
TEST_ARGS := model=iici ram=8192

TEST_SETUP := bash boot-defects/setup.sh "$(TEST_DATA)" "$(WORK_DIR)"

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := matrix
