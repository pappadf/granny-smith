# Integration test: a quick restore that fails leaves the running machine's
# disk untouched.
#
# Today a quick restore reopens the very delta the running machine holds,
# and the open alone truncates its uncommitted slots; the rollback then
# commits.  All of it happens during the build, before the restore knows
# whether it will succeed.  A restore that then fails late (here: the
# floppy's base was replaced since the snapshot) has discarded the running
# machine's hard-disk writes since its last snapshot, and the disk can no
# longer be exported.

TEST_NAME := A failed quick restore keeps the running disk
TEST_DESC := Plus with a writable HD: snapshot, run, replace the floppy base, a quick restore fails; the HD exports as before

TEST_ROM := roms/plus-v3-4d1f8172.rom

TEST_RUNNER := run.sh

TEST_SETUP := rm -rf "$(TEST_RESULTS_DIR)/cp" && mkdir -p "$(TEST_RESULTS_DIR)/cp" && cp "$(TEST_DATA)/systems/system_7_0_1_10mb_bare_plus.img" "$(TEST_RESULTS_DIR)/hd.img" && cp "$(TEST_DATA)/systems/System_6_0_8.dsk" "$(TEST_RESULTS_DIR)/a.dsk" && cp "$(TEST_DATA)/systems/System_7_1_0.dsk" "$(TEST_RESULTS_DIR)/b.dsk"

# Validation probes every resource before the running machine is touched.
TEST_EXPECT_FAIL := a restore opens the running machine's deltas while it builds; fixed when a restore validates first, then destroys and builds

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := unit
