# Integration test: machine.debug.step(n) runs exactly n instructions.
#
# On the 6100 at 8x one cycle holds eight instructions, so a step cannot end
# on a cycle; on the SE/30 the ROM's VIA accesses stall for several slots,
# which take time but are not instructions.

TEST_NAME := Debugger steps an exact instruction count
TEST_DESC := machine.debug.step(n) advances instr_count by n at every speed, on a PowerPC and across a 68K machine's I/O stalls

TEST_ROM := roms/iix-iicx-se30-97221136.rom

TEST_ARGS := model=se30

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := unit
