# Integration test: the beige G3's built-in Rage Pro reads its beam from its
# own VBL, as the PCI slot cards do.

TEST_NAME := G3 Rage Pro beam
TEST_DESC := The on-board Rage Pro's VBL latch and its current line agree: the line reads the start of the blank at each VBL

TEST_ROM := roms/pmg3dt-pmg3mt-78f57389.rom

TEST_ARGS := model=pmg3dt ram=65536

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := matrix
