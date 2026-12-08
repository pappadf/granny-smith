# Integration test: what a record says about itself.
#
# Boots a Plus from its SCSI disk with scsi_bus at level 3 into a JSON-lines
# file, and adds logpoints (one from the terminal with a {k="v"} fields map)
# without raising the logpoint class.  check.py then reads the files: SCSI
# select/cmd/done/data records are of class scsi_bus (the class log.set
# takes), not the scsi_device bay they are emitted on; the ROM's scan of
# the empty IDs logs select timeouts; each done's byte counts match its data
# records; the logpoints recorded with their fields filled in at the hit (a
# template that does not compile is refused at add, one failing at run time
# reads as "error: ..."); and host input records name the click's position,
# the move's target and delta, and the key.  Then the configuration: an
# indexed path (a SCSI bay, a logpoint entry) filters and sets, a log.set
# that fails changes nothing, log.events lists the PowerPC's shared events
# under each class, and the 68000's exception records carry a name and no
# fault fields.

TEST_NAME := Log record class and logpoints
TEST_DESC := SCSI records are scsi_bus's in JSONL, select timeouts, done byte counts, logpoints record by default, fields={...} from the terminal, broken templates refused, host input records

TEST_ROM := roms/plus-v3-4d1f8172.rom

TEST_SETUP := cp "$(TEST_DATA)/systems/system_6_0_8_20mb_8_24gc.img" "$(TEST_TMPDIR)/hd.img" && rm -f "$(WORK_DIR)/scsi.jsonl" "$(WORK_DIR)/lp.jsonl" "$(WORK_DIR)/input.jsonl" "$(WORK_DIR)/cpu.jsonl"

TEST_RUNNER := run.sh

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := unit
