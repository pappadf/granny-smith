# Integration test: one file inside a disk image has one key, whatever the
# spelling of its path.
#
# A floppy image held as a file inside an HFS volume is attached writable
# to fd0.  The VFS must refuse to serve it (EBUSY: the drive's writes are
# not in the file) under every spelling that names it -- the one fd0 used,
# the same path in another case, and a second spelling of the partition --
# because the source key is built from the names the disk itself uses, not
# from what was typed.

TEST_NAME := storage.nested_key
TEST_DESC := A nested image's source key is the same for every spelling of its path

TEST_ROM := roms/plus-v3-4d1f8172.rom

TEST_SETUP := python3 lib/make-hfs-volume.py "$(WORK_DIR)/outer.img" 2048 "inner.img=$(TEST_DATA)/systems/System_6_0_8.dsk"
TEST_ARGS := fd0=$(WORK_DIR)/outer.img/partition1/inner.img

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := unit
