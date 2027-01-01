# Integration test: an ejected floppy's file is the user's again.
#
# A floppy the guest wrote to is listed by machine.ejected once ejected,
# whole in its delta, so nothing that happens to its file costs the machine a
# save, a restore or the writes: deleted, it is still saved, restored and
# exported, and continues when its file is back; renamed, it follows its
# file; and another disk put under its name, which has the same source key
# (path, size and time), opens as it is.

TEST_NAME := An ejected floppy and its file
TEST_DESC := IIci + System 6.0.8: eject a written 1.4 MB floppy, then delete, rename or replace its file; saves, loads, exports and inserts all keep the disks apart

TEST_ROM := roms/iici-368cadfe.rom

# Private copies: the hard disk is written, the floppies' files are moved and
# removed.  a*.image are one disk and b.image another (its last sector
# differs), all raw and of one size and time.
TEST_SETUP := rm -rf "$(WORK_DIR)/cp" "$(WORK_DIR)"/*.im* && mkdir -p "$(WORK_DIR)/cp" && cp "$(TEST_DATA)/systems/system_6_0_8_20mb_8_24gc.img" "$(WORK_DIR)/hd.img" && tail -c 1474560 "$(TEST_DATA)/systems/System_7_0_1.image" > "$(WORK_DIR)/a1.image" && cp "$(WORK_DIR)/a1.image" "$(WORK_DIR)/a2.image" && cp "$(WORK_DIR)/a1.image" "$(WORK_DIR)/b.image" && printf different | dd of="$(WORK_DIR)/b.image" bs=512 seek=2879 conv=notrunc status=none && touch -d "2001-02-03 04:05:06" "$(WORK_DIR)"/a1.image "$(WORK_DIR)"/a2.image "$(WORK_DIR)"/b.image

TEST_ARGS := --checkpoint-dir="$(WORK_DIR)/cp"

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := matrix
