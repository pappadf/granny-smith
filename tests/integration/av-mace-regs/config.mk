# Integration test: the AV MACE register file follows the Am79C940 map.
#
# The Quadra 840AV's MACE (the shared core in src/core/peripherals/mace.c,
# as the TNT's) numbers its registers by docs/reference/hardware/mace.md
# §2.1: a driver reading the chip ID at registers 16/17
# ($50F1C100/$50F1C110) gets CHIPID, and BIUCC/FIFOCC/PLSCC sit where the
# data sheet puts them.

TEST_NAME := AV MACE register map
TEST_DESC := q840av MACE CHIPID at registers 16/17, MPC (24) reads zero, BIUCC/FIFOCC/PLSCC at 11/12/14 (FIFOCC's update bits self-clear)

TEST_ROM := roms/q840av-q660av-5bf10fd1.rom
TEST_ARGS := model=q840av ram=16384

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := unit
