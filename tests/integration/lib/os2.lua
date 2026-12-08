local mac = dofile("mac.lua") -- NOTE: no direct mac.lua include (this file is included by another); the library runs once per chunk
-- tests/integration/lib/os2.lua — shared helpers for the OS/2 Warp (PowerPC
-- Edition) rows on a stock Power Macintosh 8500 (pm8500-os2-install,
-- pm8500-os2-installed-boot).
--
-- Pull in after mac.lua, ans.lua and nt.lua (nt_load_eval types the two
-- Open Firmware lines, nt_prompt waits for `0 >`):
--
--     local mac = dofile("../lib/mac.lua")
--     dofile("../lib/ans.lua")
--     dofile("../lib/nt.lua")
--     dofile("../lib/os2.lua")
--
-- OS/2 on this machine comes from powermac-os2
-- (github.com/pappadf/powermac-os2): `make ISO=<IBM's CD>` patches IBM's CD
-- and builds a boot floppy.  At `0 >` a person types
--
--     load fd:,\os2boot.of
--     load-base loadsize eval
--
-- and the floppy's stage0, an ordinary big-endian Open Firmware client,
-- switches the 604 and Bandit to little-endian itself (nothing is stored in
-- NVRAM), then its shim drives MESH and the on-board Control and hands over
-- to IBM's Microkernel bootloader.
--
-- MEDIA.  From the test data (gs-test-data):
--
--   roms/pm7500-pm8500-pm9500-96cd923d.rom
--   systems/os2_ppc_boot_floppy_8e5739e.img
--                       build/os2shim.img of powermac-os2 commit 8e5739e:
--                       stage0, the shim and os2boot.of, nothing of IBM's
--   systems/os2_warp_ppc_pm8500_1gb.img
--                       (installed-boot) the disk pm8500-os2-install leaves
--                       behind, never booted: make test-pm8500-os2-install
--                       TEST_VARS="OS2_EXPORT=<path>"
--
-- and, for the install only, from $GS_EXTRA_MEDIA_DIR/os2-ppc-pm8500/:
--
--   os2-ppc-mac.iso     build/os2-ppc-mac.iso from `make ISO=<IBM's CD>`
--                       in powermac-os2 (IBM's CD, patched)

OS2_ROM = "../../data/roms/pm7500-pm8500-pm9500-96cd923d.rom"
OS2_FLOPPY = "../../data/systems/os2_ppc_boot_floppy_8e5739e.img"
OS2_DISK = "../../data/systems/os2_warp_ppc_pm8500_1gb.img"

function os2_media(name)
    return vars.EXTRA_MEDIA .. "/os2-ppc-pm8500/" .. name
end

-- A stock 8500 with 64 MB and its Open Firmware console on ttya.  The disk
-- bay is MESH ID 0 (the internal bus, gc.scsi[1]); `cd_bay` is where the CD
-- drive sits: MESH ID 3 for the install (the 53C94, where Apple put the
-- drive, has no OS/2 driver), the factory 53C94 ID 3 for an installed boot.
-- Leaves the machine at `0 >` and returns what the firmware printed.
function os2_power_on(cd_bay)
    machine.boot{model = "pm8500", rom = OS2_ROM, config = F"{\"model\":\"pm8500\",\"options\":{\"memory\":\"65536\"},\"storage\":[{\"bay\":\"machine.board.pci_bridge[0].gc.scsi[1].bus.device[0]\",\"type\":\"hd\"},{\"bay\":\"${cd_bay}\",\"type\":\"cd\"}],\"nvram\":{\"auto-boot?\":\"false\",\"input-device\":\"ttya\",\"output-device\":\"ttya\"}}"}
    local fw = mac.run_until_sent("a", "0 > ", 250000, 8000000000)
    assert(gs.contains(fw, "0 > "), F"the 8500's Open Firmware never reached its prompt on ttya: ${fw}")
    -- A fixed clock, as the NT rows have: the RTC is seeded from the host,
    -- and OS/2 stamps every file it writes (the install, the first boot's
    -- registry and desktop) with it.  The gs-test-data disk was installed
    -- with this clock.
    machine.board.pci_bridge[0].gc.rtc.time = "2026-09-28T09:00:00"
    return fw
end

-- Everything OS/2 has printed on ttya since the last call, with a running
-- count of General Protection Faults (the kernel reports each one there).
OS2_LOG = ""
OS2_GPF = 0
function os2_drain()
    local s = machine.board.pci_bridge[0].gc.serial.a.sent()
    local _, n = string.gsub(s, "General Protection Fault", "")
    OS2_GPF = OS2_GPF + n
    OS2_LOG = OS2_LOG .. s
    return s
end

-- os2boot.of off the floppy: returns what it printed in `run` instructions.
function os2_boot_floppy(run)
    local out = nt_load_eval("os2boot", ".of", run)
    OS2_LOG = OS2_LOG .. out
    return out
end

-- Run until the screen is `golden`, in 1 G quanta, up to `ceiling`,
-- draining ttya on the way.
--
-- REGEN mode cannot wait for the screen to hold still, as nt_screen does:
-- OS/2's logo and the installer's copy screens hold still for longer than
-- any settle window between pictures that are not the one wanted.  So it
-- runs `regen_at` instructions first -- past the point a measured run
-- showed the screen there -- then waits for 5 G of stillness and captures.
function os2_screen(golden, ceiling, regen_at)
    local q = 1000000000
    local spent = 0
    if mac.REGEN_MODE == "1" then
        while spent < regen_at do
            machine.scheduler.run(q)
            spent = spent + q
            os2_drain()
        end
        local seen = machine.screen.checksum()
        local still = 0
        while still < 5 do
            assert(spent < ceiling, F"os2_screen(REGEN): ${golden}: the screen never settled")
            machine.scheduler.run(q)
            spent = spent + q
            os2_drain()
            local now = machine.screen.checksum()
            if now == seen then still = still + 1 else seen = now; still = 0 end
        end
        machine.screen.save(golden)
        return spent
    end
    while spent < ceiling do
        machine.scheduler.run(q)
        spent = spent + q
        os2_drain()
        if machine.screen.matches(golden) then return spent end
    end
    machine.screen.match(golden)
    error(F"${golden}: not reached in ${ceiling} instructions; ttya said: ${OS2_LOG}")
end

-- One key on the ADB keyboard.  OS/2's ADB driver takes keyboard.press
-- (both transitions in one auto-poll) as one keystroke.
function os2_key(name)
    machine.input.keyboard.press(name)
    machine.scheduler.run(100000000)
end
