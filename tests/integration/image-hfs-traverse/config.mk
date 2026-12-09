# Integration test: image HFS traversal + auto-mount + EBUSY + EROFS
# Exercises the image VFS: implicit descent into an HFS disk image,
# recursive cp out of the image, and the hd-attach conflict rule.

TEST_NAME := Image HFS traverse
TEST_DESC := Traverse a System 6 HFS floppy via VFS descent; verify cp, EROFS, an attached disk browsed read-only

TEST_ROM := roms/iix-iicx-se30-97221136.rom

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := unit
