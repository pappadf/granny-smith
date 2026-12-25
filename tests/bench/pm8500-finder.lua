-- pm8500-finder — the 604 core: a Power Macintosh 8500 (120 MHz 604, Control
-- video) at the System 7.6 desktop, the suite-tnt image, 4 G instructions
-- after power-on (suite-tnt's budget for the same boot).  The desktop's
-- idle loop is mostly 68K code under the DR (dynamic recompilation) 68K
-- emulator -- PowerPC code it generates into RAM -- with native Toolbox and
-- driver code between.  The image's first-boot dialog (Energy
-- Saver) is in front, so the guard checks the emulator, not the Finder.

function bench_boot()
    machine.boot{model = "pm8500", ram = 32768, rom = F"${vars.TEST_DATA}/roms/pm7500-pm8500-pm9500-96cd923d.rom"}
    machine.board.pci_bridge[0].gc.rtc.time = 3000000000
    machine.board.pci_bridge[0].gc.scsi[1].bus.attach_hd(F"${vars.TEST_DATA}/systems/system_7_6_170mb_24ac.img", 0)
    machine.scheduler.run(4000000000)
    assert(machine.debug.mac.globals.read("DSErrCode") == 0, "pm8500-finder: system error during startup")
    bench_guard()
end

function bench_guard()
    bench_assert_68k_emulator("pm8500-finder")
end
