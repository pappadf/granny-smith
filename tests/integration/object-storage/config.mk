# Media: system_6_0_8_20mb_8_24gc.img, not hd1.zip: hd1 is the same System
# 6.0.8 at the same 21,411,840-byte ST225N geometry, and the GC image's
# System Folder is a strict superset (AppleShare included), so every
# geometry/catalog assert holds, with no TEST_SETUP unzip.
# Integration test: storage object class
# Boots Plus with one SCSI HD and one floppy so find role=image has two
# images to walk.

TEST_NAME := Object-model storage class
TEST_DESC := the images in the bays (find role=image) — source / kind / size / writable

TEST_ROM := roms/plus-v3-4d1f8172.rom
TEST_SETUP := cp "$(TEST_DATA)/systems/system_6_0_8_20mb_8_24gc.img" "$(TEST_TMPDIR)/hd.img"
TEST_ARGS := hd=$(TEST_TMPDIR)/hd.img fd0=$(TEST_DATA)/systems/System_6_0_5.dsk

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := unit
