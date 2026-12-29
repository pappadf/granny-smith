# Integration test: IIcx + Display Card 8•24 GC — the picture survives a
# checkpoint and a restart.
#
# Boots System 7.1 on the GC at 8 bpp, then:
#   * saves a checkpoint, loads it over a machine with no such card, and
#     expects the same picture, geometry included;
#   * chooses Special > Restart: the guest boots at 8 bpp again, which takes a
#     slot PRAM record PrimaryInit accepts a second time;
#   * boots with a record PrimaryInit rejects (savedRawSRsrcID changed): the
#     guest falls back to 1 bpp and programs it through the RAMDAC's PCBR0
#     alone, so the display must follow that register;
#   * restarts on the substitute declaration ROM too.

TEST_NAME := IIcx Display Card 8•24 GC — checkpoint and restart keep the picture
TEST_DESC := 8•24 GC at 8 bpp: a loaded checkpoint, Special > Restart, and a boot that falls back to 1 bpp all show the desktop

TEST_ROM := roms/iix-iicx-se30-97221136.rom
TEST_SETUP := cp "$(TEST_DATA)/systems/system_7_1_20mb_24ac_cd_32bit_gc.img" "$(TEST_TMPDIR)/hd.img"
TEST_ARGS := model=iicx ram=8192 --var HD=$(TEST_TMPDIR)/hd.img

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := matrix
