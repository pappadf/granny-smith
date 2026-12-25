# Integration test: a machine with more RAM than CHECKPOINT_LARGE_RAM_BYTES
# (128 MB) checkpoints both ways (E7-09).
#
# A quick checkpoint used to be built whole in one memory buffer before it
# was written, so a 768 MB G3 needed a second, contiguous, ~860 MB
# allocation, which the browser's 2 GB heap often could not give: no
# autosave, and Create Checkpoint (a quick save first) failed.  A large
# machine's quick checkpoint now streams to its file.  Here a G3 at 768 MB
# takes a quick checkpoint (checkpoint.snapshot) and a consolidated one
# (checkpoint.save), and each restores the memory as it was, a word near
# the top of RAM included.

TEST_NAME := Checkpoints of a 768 MB machine
TEST_DESC := G3 at 768 MB: quick (streamed) and consolidated checkpoints save and restore its memory

TEST_ROM := roms/pmg3dt-pmg3mt-78f57389.rom
TEST_ARGS := model=pmg3dt ram=786432 --checkpoint-dir=$(WORK_DIR)/cp
TEST_SETUP := rm -rf "$(WORK_DIR)/cp" "$(WORK_DIR)/saved.gsc" && mkdir -p "$(WORK_DIR)/cp"

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
# Matrix: each checkpoint of a 768 MB machine is a file of about 800 MB.
TEST_TIER := matrix
