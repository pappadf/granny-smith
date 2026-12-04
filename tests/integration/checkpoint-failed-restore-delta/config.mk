# Integration test: a quick restore that fails leaves the running machine's
# disk untouched.
#
# A quick restore used to reopen the very delta the running machine held
# while it built the new machine, and the open alone truncated its
# uncommitted slots; the rollback then committed.  A restore that then failed
# late (here: the floppy's base was replaced since the snapshot) had
# discarded the running machine's hard-disk writes since its last snapshot,
# and the disk could no longer be exported.  A restore now probes every image
# read-only before it touches the running machine.

TEST_NAME := A failed quick restore keeps the running disk
TEST_DESC := Plus with a writable HD: snapshot, run, replace the floppy base, a quick restore fails; the HD exports as before

TEST_ROM := roms/plus-v3-4d1f8172.rom

TEST_RUNNER := run.sh

TEST_SETUP := rm -rf "$(TEST_RESULTS_DIR)/cp" "$(TEST_RESULTS_DIR)/before.img" "$(TEST_RESULTS_DIR)/after.img" && mkdir -p "$(TEST_RESULTS_DIR)/cp" && cp "$(TEST_DATA)/systems/system_7_0_1_10mb_bare_plus.img" "$(TEST_RESULTS_DIR)/hd.img" && cp "$(TEST_DATA)/systems/System_6_0_8.dsk" "$(TEST_RESULTS_DIR)/a.dsk" && cp "$(TEST_DATA)/systems/System_7_1_0.dsk" "$(TEST_RESULTS_DIR)/b.dsk"


# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := unit
