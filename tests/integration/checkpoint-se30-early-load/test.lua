-- SE/30 early-boot checkpoint loads (see config.mk).
local f = vars.WORK_DIR .. "/se30.gs"
scheduler.run(10000000)
local loads = 0
while scheduler.instr_count < 12500000 do
  scheduler.run(250000)
  assert(checkpoint.save(f), "save failed")
  local at = scheduler.instr_count
  assert(checkpoint.load(f), F"load of the checkpoint saved at ${at} failed")
  assert(scheduler.instr_count == at, "the load did not restore the instruction count")
  loads = loads + 1
end
echo(F"${loads} early-boot checkpoints loaded")
quit()
