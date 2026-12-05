# Integration test: a checkpoint carries the ROM the machine ran, not the
# bytes now at the ROM's path.
#
# The ROM used to be re-read from its file when a checkpoint was saved and
# when a quick one was restored, unchecked: a replaced or deleted file
# restored another ROM or an all-zero one, and a ROM booted from inside an
# archive restored as all zeros.  A checkpoint now names the ROM by content
# (size and CRC-64) in its description and carries the bytes from memory.

TEST_NAME := A checkpoint keeps the ROM the machine ran
TEST_DESC := Plus: ROM file replaced, deleted, or inside a zip; save, load; machine.rom.id must not change

TEST_ROM := roms/plus-v3-4d1f8172.rom
TEST_ARGS := model=plus

TEST_SETUP := mkdir -p "$(WORK_DIR)/z" && cp "$(TEST_DATA)/roms/plus-v3-4d1f8172.rom" "$(WORK_DIR)/z/plus.rom" && (cd "$(WORK_DIR)/z" && python3 -c "import zipfile; zipfile.ZipFile('roms.zip','w').write('plus.rom')")

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := unit
