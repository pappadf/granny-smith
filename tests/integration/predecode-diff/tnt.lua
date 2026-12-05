-- Power Macintosh 7500 ROM boot (PowerPC 601): Open Firmware, POST and the
-- 68K emulator's start-up, three checkpoints, no media.
predecode.enabled = $PD
predecode.elide = $ELIDE
-- The translation tier (run.sh's jit config); eager, so it translates
-- from the first entries on (and, in the jit-inline config, with blocks that
-- run through unconditional branches)
jit.inline = $INLINE
jit.enabled = $JIT
jit.threshold = 1
jit.cooldown = 16
jit.budget = 100
machine.boot{model = "pm7500", ram = 32768, rom = vars.ROM}
machine.board.pci_bridge[0].gc.rtc.time = "2026-04-26T21:30:36"
machine.scheduler.run(20000000)
echo(F"cp1 instr=${machine.scheduler.instr_count} pc=${machine.cpu.pc:08x} msr=${machine.cpu.msr:08x}")
assert(checkpoint.save(F"${vars.OUT}-1.gs"), "save 1 failed")
machine.scheduler.run(80000000)
echo(F"cp2 instr=${machine.scheduler.instr_count} pc=${machine.cpu.pc:08x} msr=${machine.cpu.msr:08x}")
assert(checkpoint.save(F"${vars.OUT}-2.gs"), "save 2 failed")
machine.scheduler.run(200000000)
echo(F"cp3 instr=${machine.scheduler.instr_count} pc=${machine.cpu.pc:08x} msr=${machine.cpu.msr:08x}")
assert(checkpoint.save(F"${vars.OUT}-3.gs"), "save 3 failed")
echo(F"stats jit_compiles=${jit.compiles} jit_calls=${jit.calls} jit_deopts=${jit.deopts} blocks=${predecode.blocks} allocs=${predecode.allocs} decodes=${predecode.decodes} inval=${predecode.invalidations} demotions=${predecode.demotions} suppressed=${predecode.suppressed_writes} generic=${predecode.generic_steps}")
quit()
