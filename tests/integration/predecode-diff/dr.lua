-- Power Macintosh 8500 (PowerPC 604) booting System 7.6 from disk: the DR
-- (dynamic recompilation) 68K emulator, which writes PowerPC code into its
-- translation cache, patches it and rewrites data words next to it while
-- it runs.  Two checkpoints after the emulator has taken over the boot
-- (from about 1.6 G scheduler slots).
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
machine.boot{model = "pm8500", ram = 32768, rom = vars.ROM}
machine.board.pci_bridge[0].gc.rtc.time = "2026-04-26T21:30:36"
machine.board.pci_bridge[0].gc.scsi[1].bus.attach_hd(vars.HD, 0)
machine.scheduler.run(1700000000)
echo(F"cp1 instr=${machine.scheduler.instr_count} pc=${machine.cpu.pc:08x} msr=${machine.cpu.msr:08x}")
assert(checkpoint.save(F"${vars.OUT}-1.gs"), "save 1 failed")
machine.scheduler.run(400000000)
echo(F"cp2 instr=${machine.scheduler.instr_count} pc=${machine.cpu.pc:08x} msr=${machine.cpu.msr:08x}")
assert(checkpoint.save(F"${vars.OUT}-2.gs"), "save 2 failed")
echo(F"stats jit_compiles=${jit.compiles} jit_calls=${jit.calls} jit_deopts=${jit.deopts} jit_invals=${jit.block_invals} blocks=${predecode.blocks} allocs=${predecode.allocs} decodes=${predecode.decodes} inval=${predecode.invalidations} demotions=${predecode.demotions} suppressed=${predecode.suppressed_writes} generic=${predecode.generic_steps}")
quit()
