-- SCSI records on a 53C96 machine (check.py judges the file).
local file = F"${vars.WORK_DIR}/scsi.jsonl"
log.set{class = "scsi_bus", level = 3, stdout = false, file = file, format = "jsonl"}
log.set{role = "scsi_controller", level = 3, stdout = false, file = file, format = "jsonl"}
machine.scheduler.run(800000000)
log.set{class = "scsi_bus", file = "off"}
log.set{role = "scsi_controller", file = "off"}
print("log-scsi-quadra: done")
quit()
