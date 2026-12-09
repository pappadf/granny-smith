# Integration test: browsing a disk the running machine is using (#465).
#
# A hard disk attached writable keeps the guest's writes in a delta; the
# VFS reads the file's disk through the image's live view (base + delta),
# read-only.  Boots System 6 from the disk, lets the Finder write to it,
# then lists, reads and tries to write inside it.

TEST_NAME := storage.attach-browse
TEST_DESC := A disk the machine has attached is browsed read-only, as the guest wrote it

TEST_ROM := roms/plus-v3-4d1f8172.rom

TEST_SETUP := cp "$(TEST_DATA)/systems/system_6_0_8_20mb_8_24gc.img" "$(WORK_DIR)/hd.img" && cp "$(TEST_DATA)/systems/system_6_0_8_20mb_8_24gc.img" "$(WORK_DIR)/base.img"
TEST_ARGS := hd=$(WORK_DIR)/hd.img

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := unit
