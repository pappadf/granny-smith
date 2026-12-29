# Integration test: a quick save cut short leaves the save before it whole.
#
# A quick save commits the disks, then publishes state.checkpoint.  A host
# that dies in between leaves the disks one commit ahead of the file: made
# here by putting the older file back.  A new process must resume that file
# with the disk as it was at its moment, run on and save again.

TEST_NAME := A quick save cut short leaves the last one
TEST_DESC := Plus with a writable HD: snapshots A and B, A's state file put back (the crash before B's was published), a new process loads it with A's disk

TEST_ROM := roms/plus-v3-4d1f8172.rom

TEST_RUNNER := run.sh

TEST_SETUP := rm -rf "$(TEST_RESULTS_DIR)/cp" && mkdir -p "$(TEST_RESULTS_DIR)/cp" && cp "$(TEST_DATA)/systems/system_7_0_1_10mb_bare_plus.img" "$(TEST_RESULTS_DIR)/hd.img"

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := unit
