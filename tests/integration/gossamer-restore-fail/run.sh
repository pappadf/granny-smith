#!/bin/bash
# Gossamer failed-restore test (see config.mk).  Step 1 saves a checkpoint of
# a bare G3; its last part is cut short by a few bytes, so a restore is
# refused.  Step 2 boots Mac OS 9.2.1 with a second disk on ATA, fails that
# restore mid-boot, and must finish the boot on the machine that kept
# running.

set -e

# Set by the parent Makefile: HEADLESS_BIN, ROM_PATH, TEST_TMPDIR, STORAGE_CACHE

CHECKPOINT_FILE="$TEST_TMPDIR/g3.gs"
TRUNCATED_FILE="$TEST_TMPDIR/g3-truncated.gs"

echo "Step 1: save a checkpoint of a bare G3"
cat > "$TEST_TMPDIR/step1.lua" << EOF
machine.scheduler.run(200000000)
assert(checkpoint.save("$CHECKPOINT_FILE"), "step1 checkpoint save failed")
quit()
EOF

GS_STORAGE_CACHE="$STORAGE_CACHE" $HEADLESS_BIN \
    rom="$ROM_PATH" \
    model=pmg3dt ram=65536 \
    script="$TEST_TMPDIR/step1.lua" \
    --speed=turbo

# The part written last is the event queue; its last block now runs past
# the part's end.
cp "$CHECKPOINT_FILE" "$TRUNCATED_FILE"
python3 "$(dirname "$0")/../lib/cut-checkpoint.py" "$TRUNCATED_FILE"

echo ""
echo "Step 2: boot 9.2.1 with an ATA disk, fail the restore, finish the boot"
cat > "$TEST_TMPDIR/step2.lua" << EOF
assert(files.create("$TEST_TMPDIR/ata.img", "hd", "HD500SC"), "create the ATA disk")
machine.board.grackle.heathrow.rtc.time = "2026-10-01T12:00:00"
machine.board.grackle.heathrow.scsi.bus.attach_hd("$TEST_TMPDIR/hd.img", 0)
assert(machine.board.grackle.heathrow.ata.attach_hd("$TEST_TMPDIR/ata.img", 0), "attach the ATA disk")
machine.scheduler.run(2000000000)
assert(not gs.truthy(function() return checkpoint.load("$TRUNCATED_FILE") end), "the truncated checkpoint loaded")
assert(machine.board.grackle.heathrow.ata.channel[0].device[0].type == "hd", "the running machine lost its ATA disk")
assert(gs.try(function() return machine.board.grackle.heathrow.ata.channel[0].device[1].type end, "none") == "none", "the running machine lost its ATA disk")
assert(gs.try(function() return machine.board.grackle.heathrow.ata.channel[1].device[0].type end, "none") == "none", "the running machine lost its ATA disk")
assert(gs.try(function() return machine.board.grackle.heathrow.ata.channel[1].device[1].type end, "none") == "none", "the running machine lost its ATA disk")
local ata_reads = machine.board.grackle.heathrow.ata.channel[0].device[0].image.reads
-- Up to 22 G more, sampled every 250 M: done once the Finder is the current
-- application (CurApName, \$910, reads "Finder") and the ATA disk has been
-- read since the failed restore.
local spent = 0
while spent < 22000000000 and not (gs.try(function() return machine.cpu.mmu.peek(0x910, 4) end, 0) == 0x0646696E and gs.try(function() return machine.cpu.mmu.peek(0x914, 2) end, 0) == 0x6465 and machine.board.grackle.heathrow.ata.channel[0].device[0].image.reads > ata_reads) do
    machine.scheduler.run(250000000)
    spent = spent + 250000000
end
assert(machine.board.grackle.heathrow.ata.channel[0].device[0].image.reads > ata_reads, "the running machine did no ATA I/O after the failed restore")
assert(machine.debug.mac.globals.read("BootDrive") == 0x8023, "BootDrive is not the SCSI volume")
assert(machine.debug.mac.globals.read("DSErrCode") == 0, "a system error during startup")
echo(F"@@PERF {\\"row\\":\\"gossamer-restore-fail/finder\\",\\"instr\\":\${machine.scheduler.instr_count}}")
quit()
EOF

GS_STORAGE_CACHE="$STORAGE_CACHE" $HEADLESS_BIN \
    rom="$ROM_PATH" \
    model=pmg3dt ram=65536 \
    script="$TEST_TMPDIR/step2.lua" \
    --speed=turbo

rm -f "$CHECKPOINT_FILE" "$TRUNCATED_FILE"
echo "Gossamer failed-restore test passed!"
