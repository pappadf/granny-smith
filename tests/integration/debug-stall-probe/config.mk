# Integration test: a breakpoint condition and a PC logpoint run once per
# execution of their instruction, however long the access before it stalls.
#
# A 68K machine runs one-slot sprints under the debugger, and a stall longer
# than a sprint, on any machine, is owed to the sprints after it, which run no
# instruction and so must not probe the instruction at the PC again (its
# condition would run, and its PC logpoints fire, once more per stall slot).
# The SE/30 ROM's VIA accesses (E-clock synchronized) stall for several slots
# from its first instructions; the PDM ROM's bus-ratio measurement loop pays a
# wait-state penalty on every load.

TEST_NAME := Debugger probes once per instruction across I/O stalls
TEST_DESC := Breakpoint conditions and PC logpoints run once per execution after an access that stalls for several slots (68K VIA, PowerPC wait states)

TEST_ROM := roms/iix-iicx-se30-97221136.rom

TEST_ARGS := model=se30

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := unit
