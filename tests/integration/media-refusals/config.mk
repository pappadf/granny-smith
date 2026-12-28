# Integration test: media a machine cannot use are refused (decisions 8, 9).
#
# A 1.4 MB disk is refused by a Plus's 800K drive with the reason; the
# running machine's ROM cannot be deleted or moved; a hard disk comes out of
# its bay while the machine is being configured, and is refused once the
# machine has run (unmounting the startup disk under the Mac crashes it).

TEST_NAME := Media refusals
TEST_DESC := 1.4 MB disk refused by an 800K drive; the running ROM is not deleted or moved; a hard disk stays in once the machine has run

TEST_ROM := roms/plus-v3-4d1f8172.rom

TEST_SETUP := cp "$(TEST_DATA)/roms/plus-v3-4d1f8172.rom" "$(WORK_DIR)/plus.rom" && cp "$(TEST_DATA)/systems/System_7_0_1.image" "$(WORK_DIR)/fd1440.image" && cp "$(TEST_DATA)/systems/System_6_0_5.dsk" "$(WORK_DIR)/fd800.dsk" && cp "$(TEST_DATA)/systems/system_7_0_1_10mb_bare_plus.img" "$(WORK_DIR)/hd.img"
# The script boots the machine itself, from the work copy of the ROM.
TEST_ARGS := model=plus

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := unit
