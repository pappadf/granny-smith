# Integration test: machine.debug.step(n) runs exactly n instructions.
#
# Checked against the program counter on known code, not only instr_count,
# which is what the scheduler itself counts.  On the 6100 at 8x one cycle holds
# eight instructions, a run folds branches into no slot, and the ROM's timing
# loop loads through wait states that take the load's own slot; on the SE/30
# the ROM's VIA accesses stall for several slots.

TEST_NAME := Debugger steps an exact instruction count
TEST_DESC := machine.debug.step(n) moves the PC and instr_count by n instructions at every speed, across I/O stalls, folded branches and faults

TEST_ROM := roms/iix-iicx-se30-97221136.rom

TEST_ARGS := model=se30

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := unit
