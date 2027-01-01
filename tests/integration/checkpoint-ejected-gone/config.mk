# Integration test: an ejected floppy whose file is gone costs the machine
# neither its saves nor its Resume.
#
# A floppy the guest wrote to is listed by machine.ejected with its delta
# once ejected, and its file is then the user's to delete, rename or
# replace.  A save (quick and consolidated) drops a disk whose file is no
# longer the one it was ejected from and succeeds; a quick checkpoint that
# lists one, saved while the file was still there, loads without it.  A
# disk whose file is still there stays listed.

TEST_NAME := Checkpoints after an ejected floppy's file is gone
TEST_DESC := IIci + System 6.0.8: mount and eject a 1.4 MB floppy, then delete or replace its file; quick and consolidated saves and loads succeed

TEST_ROM := roms/iici-368cadfe.rom

# Private copies: both disks are written, and the floppy's file is removed
TEST_SETUP := rm -rf "$(WORK_DIR)/cp" && mkdir -p "$(WORK_DIR)/cp" && cp "$(TEST_DATA)/systems/system_6_0_8_20mb_8_24gc.img" "$(WORK_DIR)/hd.img" && cp "$(TEST_DATA)/systems/System_7_0_1.image" "$(WORK_DIR)/disk.image" && cp "$(TEST_DATA)/systems/System_2_0_1.dsk" "$(WORK_DIR)/other.dsk"

TEST_ARGS := --checkpoint-dir="$(WORK_DIR)/cp"

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := matrix
