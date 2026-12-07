-- Restore the consolidated checkpoint and report the disk's size as the
-- guest sees it (the wrapper included).
assert(checkpoint.load(F"${vars.TEST_RESULTS_DIR}/state.gs"), "checkpoint restored")
echo(F"SIZE=${machine.scsi.bus.device[0].image.size}")
quit()
