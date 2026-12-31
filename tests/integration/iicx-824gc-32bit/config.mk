# Integration test: IIcx + Display Card 8•24 GC with 32-bit addressing
#
# The accelerator reads fonts, regions and pixel images from the host by the
# pointers the guest hands it.  With 32-bit addressing these are full
# addresses: the ROM's fonts lie at $408xxxxx, the rest above 16 MB here.
# Boots System 7.1 with 32 MB at 8 and at 1 bpp and opens the disk's window:
# menu titles, icons, names and scroll bars are all the card's drawing.

TEST_NAME := IIcx Display Card 8•24 GC — 32-bit addressing
TEST_DESC := 8•24 GC with 32-bit addressing and 32 MB: the accelerator draws text and icons at 8 and 1 bpp

TEST_ROM := roms/iix-iicx-se30-97221136.rom
TEST_SETUP := cp "$(TEST_DATA)/systems/system_7_1_20mb_24ac_cd_32bit_gc.img" "$(TEST_TMPDIR)/hd.img"
TEST_ARGS := model=iicx ram=8192 --var HD=$(TEST_TMPDIR)/hd.img

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := matrix
