# Integration test: the image VFS and a file the emulator holds writable.
#
# A writable attach puts the guest's writes in a delta a mount of the file
# cannot see, so the VFS mounts the disk's live view instead (base + delta,
# read-only), and a copy over the file is refused (E_BUSY).  The unit suite
# image_vfs covers the mount side against a stubbed query; this covers the
# real one end to end: the attach paths register the image, and the key is
# the path the user named even when the image actually opened is a decoded
# one (the .dmg).  image-attach-browse covers what the guest writes.
#
# The .dmg is built at setup time by image-udif's fixture writer.

TEST_NAME := storage.attach-busy
TEST_DESC := Hard disks and floppies attached writable are browsed read-only, and not written over

TEST_ROM := roms/iix-iicx-se30-97221136.rom

TEST_SETUP := python3 image-udif/make-fixture.py "$(TEST_DATA)/systems/system_6_0_8_20mb_8_24gc.img" "$(WORK_DIR)/fixture.dmg" && cp "$(TEST_DATA)/systems/System_6_0_8.dsk" "$(WORK_DIR)/floppy.dsk" && cp "$(TEST_DATA)/systems/system_6_0_8_20mb_8_24gc.img" "$(WORK_DIR)/hd.img"

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := unit
