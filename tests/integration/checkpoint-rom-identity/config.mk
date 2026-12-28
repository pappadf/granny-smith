# Integration test: a checkpoint carries the ROM the machine ran, not the
# bytes now at the ROM's path.
#
# A checkpoint names the ROM by content (size and CRC-64) in its description
# and carries the bytes from memory, rather than re-reading the ROM's file: a
# replaced or deleted file would restore another ROM or an all-zero one, and
# a ROM booted from inside an archive would restore as all zeros.

TEST_NAME := A checkpoint keeps the ROM the machine ran
TEST_DESC := Plus: ROM file replaced, deleted, or inside a zip; save, load; machine.rom.id must not change

TEST_ROM := roms/plus-v3-4d1f8172.rom
TEST_ARGS := model=plus

TEST_SETUP := mkdir -p "$(WORK_DIR)/z" && cp "$(TEST_DATA)/roms/plus-v3-4d1f8172.rom" "$(WORK_DIR)/z/plus.rom" && (cd "$(WORK_DIR)/z" && python3 -c "import zipfile; zipfile.ZipFile('roms.zip','w').write('plus.rom')")

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := unit
