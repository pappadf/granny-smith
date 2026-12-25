-- pm8500-boot-desktop — a whole System 7.6 boot on the Power Macintosh 8500
-- (604, 32 MB, Control video), from power-on to the desktop, and then the
-- desktop itself: the workload of the PCI Power Macs' DR (dynamic
-- recompilation) 68K emulator.  Run by scripts/bench/scenario.py
-- (docs/guide/BENCHMARKS.md, "Scenarios"); not a metric-A/B row.
--
-- The DR emulator translates 68K code into PowerPC code in its translation
-- cache in RAM (0x69019000-0x6903D060) and runs it from there, patching and
-- flushing the cache as it goes: code written while it runs, the hard case
-- for the PowerPC translation tier (docs/internals/core/cpu/ppc/ppc_jit.md,
-- "volatile" pages).  Where the boot spends its time (the PC sampled every
-- 1 M instructions on the native build):
--
--   0 - 0.6 G     ROM start-up, Open Firmware, POST, the disk's driver and
--                 the startup volume's mount
--   0.6 - 1.9 G   System 7.6 starting: much native PowerPC code in RAM,
--                 the DR emulator rising from 1.6 G; the desktop is drawn
--                 by 1.9 G
--   1.9 G on      the desktop with the Energy Saver first-boot message in
--                 front: the PC is in the DR emulator's runtime and cache
--                 more than half the time, and the Process Manager's code
--                 overflows the cache every few seconds of guest time
--
-- The disk is gs-test-data `systems/system_7_6_170mb_24ac.img` (suite-tnt's
-- and pm8500-finder's).
--
--   MODE=boot  attach the disk and save CKPT at power-on
--   MODE=run   load CKPT and run three fixed stretches of scheduler slots
--              (start-up, system, desktop), each printing one @@SCEN line
--              with its host wall time, the guest instructions it retired
--              and, on a build with the translation tier, the instructions
--              that ran translated and the blocks code writes invalidated
--
-- Guards: the startup volume mounted and no system error after the system
-- stretch; at the end the desktop is drawn (the screen's checksum without
-- the menu bar's clock, which ticks with guest time), so a boot that
-- stopped short fails the run rather than timing something else.

-- Run `slots` scheduler slots and report the host time, the guest
-- instructions they took, and the translation tier's share
function scen_phase(name, slots)
    local function tier(f) return gs.try(f, 0) end
    local w0 = machine.scheduler.host_wall_ns
    local i0 = machine.cpu.instr_count
    local j0 = tier(function() return jit.instructions end)
    local v0 = tier(function() return jit.block_invals end)
    machine.scheduler.run(slots)
    local di = machine.cpu.instr_count - i0
    local ns = machine.scheduler.host_wall_ns - w0
    local dj = tier(function() return jit.instructions end) - j0
    local dv = tier(function() return jit.block_invals end) - v0
    echo(F"@@SCEN {\"phase\":\"${name}\",\"ns\":${ns},\"instr\":${di},\"jit_instr\":${dj},\"jit_invals\":${dv}}")
end

if vars.MODE == "boot" then
    -- CPI pinned at 2 (the 8500's default), the value the stretches and
    -- guards were placed with, so a change of the default does not move
    -- them (the checkpoint carries it into MODE=run)
    machine.scheduler.cpi = 2
    machine.board.pci_bridge[0].gc.rtc.time = "2026-04-26T21:30:36"
    machine.board.pci_bridge[0].gc.scsi[1].bus.attach_hd(F"${vars.TEST_DATA}/systems/system_7_6_170mb_24ac.img", 0)
    checkpoint.save(vars.CKPT)
    echo(F"@@SCEN {\"phase\":\"boot\",\"instr\":${machine.cpu.instr_count}}")
else
    checkpoint.load(vars.CKPT)
    -- The configuration under test (scenario.py's driver defines it)
    gs.try(function() return scen_setup() end, nil)
    scen_phase("startup", 600000000)
    scen_phase("system", 1300000000)
    local bootdrive = machine.debug.mac.globals.read("BootDrive")
    assert(bootdrive == 0x8023, F"pm8500-boot-desktop: the startup volume is not mounted (BootDrive ${bootdrive:04x})")
    local dserr = machine.debug.mac.globals.read("DSErrCode")
    assert(dserr == 0, F"pm8500-boot-desktop: system error ${dserr:04x} during startup")
    scen_phase("desktop", 2100000000)
    -- The desktop below the menu bar, and the menu bar left of the clock
    local below = machine.screen.checksum(20, 0, 480, 640)
    local bar = machine.screen.checksum(0, 0, 20, 480)
    echo(F"pm8500-boot-desktop: desktop checksums ${below} ${bar}")
    assert(below == 4094759351 and bar == 638233496, F"pm8500-boot-desktop: the desktop is not drawn (${below} ${bar})")
end
quit()
