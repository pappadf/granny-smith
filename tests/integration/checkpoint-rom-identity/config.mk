# Integration test: a checkpoint carries the ROM the machine ran, not the
# bytes now at the ROM's path.
#
# Today the ROM is re-read from its file when a checkpoint is saved and
# when a quick one is restored, and nothing checks it.  Replace or delete
# the file and a later restore reports success with another ROM or an
# all-zero one; a ROM booted from inside an archive restores as all zeros,
# because the plain fopen cannot open an archive member.

TEST_NAME := A checkpoint keeps the ROM the machine ran
TEST_DESC := Plus: ROM file replaced, deleted, or inside a zip; save, load; machine.rom.id must not change

TEST_ROM := roms/plus-v3-4d1f8172.rom
TEST_ARGS := model=plus

TEST_SETUP := mkdir -p "$(WORK_DIR)/z" && cp "$(TEST_DATA)/roms/plus-v3-4d1f8172.rom" "$(WORK_DIR)/z/plus.rom" && (cd "$(WORK_DIR)/z" && python3 -c "import zipfile; zipfile.ZipFile('roms.zip','w').write('plus.rom')")

# The total description saves ROM bytes from memory.
TEST_EXPECT_FAIL := the ROM is re-read from its file; fixed when a checkpoint carries the machine's description and its ROM bytes from memory

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := unit
