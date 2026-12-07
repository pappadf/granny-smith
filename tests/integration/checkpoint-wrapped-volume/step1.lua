-- Attach a bare HFS volume as the hard disk (it is wrapped), let the machine
-- run, and save a consolidated checkpoint.
machine.scsi.bus.attach_hd(F"${vars.TEST_RESULTS_DIR}/vol.dsk", 0)
assert(machine.scsi.bus.device[0].image.encoding == "raw")
machine.scheduler.run(1000000)
echo(F"SIZE=${machine.scsi.bus.device[0].image.size}")
assert(checkpoint.save(F"${vars.TEST_RESULTS_DIR}/state.gs"), "consolidated checkpoint saved")
quit()
