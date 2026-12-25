# Integration test: a saved state opened where its ROM is not stored resumes
# after a reload (E4-12).
#
# A consolidated checkpoint (Save State, Create Checkpoint) carries the main
# ROM and every card ROM, so it opens in a browser that holds none of them.
# The quick checkpoint (the autosave) made after it named the ROM by the path
# the saved machine was booted from -- a path in the other browser -- because
# that path "persists", so a reload's Resume found no ROM.  A quick save now
# carries the ROM unless the path really holds those bytes.

TEST_NAME := A saved state resumes without its ROM file
TEST_DESC := Plus: Save State, ROM file deleted, load it, quick checkpoint, load that: the ROM comes from the checkpoints

TEST_ROM := roms/plus-v3-4d1f8172.rom

TEST_SETUP := mkdir -p "$(WORK_DIR)/cp" "$(WORK_DIR)/rom" && cp "$(TEST_DATA)/roms/plus-v3-4d1f8172.rom" "$(WORK_DIR)/rom/4d1f8172"
TEST_ARGS := --checkpoint-dir=$(WORK_DIR)/cp

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := unit
