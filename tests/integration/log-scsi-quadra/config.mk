# Integration test: SCSI records on a 53C96 machine.
#
# Boots a Quadra 800 from SCSI with role scsi_controller and scsi_bus at
# level 3 into a JSON-lines file.  check.py then reads it: the bus logs a
# `select` for every selection the 53C96 makes through
# scsi_external_select -- `timeout` for the IDs nobody answers on, as on the
# 5380 path -- every SCSI record is of class scsi_bus, and the controller's
# level-3 records are its op/op_end events, not register-level free text.

TEST_NAME := SCSI log records on a Quadra
TEST_DESC := 53C96 path: bus select timeouts, scsi_bus record class, one controller record per operation at level 3

TEST_ROM := roms/c610-c650-q610-q650-q800-f1acad13.rom

TEST_SETUP := cp "$(TEST_DATA)/systems/system_7_5_0_77mb_mode32_24ac.img" "$(TEST_TMPDIR)/hd.img" && rm -f "$(WORK_DIR)/scsi.jsonl"

TEST_RUNNER := run.sh

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := matrix
