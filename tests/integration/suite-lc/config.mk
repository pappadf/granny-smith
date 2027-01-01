# Integration suite: Macintosh LC
#
# One run; rows re-instantiate via machine.boot.  The LC is the V8 board of
# suite-v8's LC II with a 68020 and no PMMU: the V8 decodes the 24-bit map
# itself (RvDataB bit 3), which every row below exercises.  Each boot row
# settles at the Finder, opens the first Apple-menu item and asserts the
# machine id, the ROM id and the ROM's box flag ($0CB3):
#
#   lc-608-fd       System 6.0.8 floppy (the 800K SSW startup disk), 4 MB,
#                   About the Finder
#   lc-71-hd        System 7.1 HD, 10 MB in 24-bit mode ("Macintosh LC";
#                   the 24-bit map leaves the RAM above 8 MB unused)
#   lc-753-hd-addr32  System 7.5.3 HD, 10 MB in 32-bit mode
#   lc-753-hd-beep  System 7.5.3 HD in 24-bit mode: audible alerts, then a
#                   restart without a shutdown, back to the Finder
#   lc-12in-checkpoint  System 7.0.1 floppy on the 12" RGB (512x384) at
#                   6 MB, then a checkpoint round-trip through an LC II boot
#
#   make integration-test-suite-lc
#   make integration-test-suite-lc TEST_VARS="ROW=lc-71-hd"   one row only
#   make integration-test-suite-lc TEST_VARS="REGEN=1"        recapture goldens

TEST_NAME := Macintosh LC suite
TEST_DESC := LC (68020, V8): 6.0.8 / 7.0.1 floppy and 7.1 / 7.5.3 HD boots to the Finder and the About box

TEST_ROM := roms/lc-350eacf0.rom
TEST_ARGS := model=lc ram=10240

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := matrix
