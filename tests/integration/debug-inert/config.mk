# Integration test: a debugger instrument does not change what the guest does.
#
# From one checkpoint of a PowerPC machine in mid-boot, the same run with no
# instrument and with each kind of one, armed, whose hits stop nothing: the
# checkpoints after it must hold the same guest state byte for byte
# (scripts/cmp-checkpoints.py, as predecode-diff).  Rows: pdm (PowerPC 601,
# the 7100 ROM) and tnt (PowerPC 604, the 8500 ROM).

TEST_NAME := Debugger instruments leave PowerPC execution unchanged
TEST_DESC := The same run from one checkpoint ends in the same guest state with and without breakpoints, logpoints and watchpoints; the ones that are hit fire on every execution

# The runner boots each machine with its own ROM; this one is the 7100.
TEST_ROM := roms/pm6100-pm7100-pm8100-9feb69b3.rom

TEST_RUNNER := run.sh

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := matrix
