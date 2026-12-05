# Integration test: a restore checks every block the machine it describes
# builds before it touches the running machine.
#
# The build engine's dry run (machine_describe) lists every object a
# description builds; a load refuses a checkpoint that lacks the block of one
# of them, or holds one its class cannot read (object_life_t.check) -- here, a
# Plus's RAM block taken from a checkpoint of a Plus with a quarter of the
# RAM.  The file is well-formed throughout, so only the class's check can
# tell.  The running machine must be untouched, and the same file with its
# own block put back must load.

TEST_NAME := A restore checks each block against the machine it builds
TEST_DESC := checkpoint.load refuses a block that does not fit its object (validation before destroy)

TEST_ROM := roms/plus-v3-4d1f8172.rom

TEST_RUNNER := run.sh

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := unit
