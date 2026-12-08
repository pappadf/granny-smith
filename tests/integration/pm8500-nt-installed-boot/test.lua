-- Cold boot of an installed Windows NT 4.0 for PowerPC on a Power Macintosh
-- 8500 as it shipped: the disk at ID 0 on its internal MESH bus, the
-- display its built-in Control, no cards.  See config.mk for the media.
--
-- The disk is the one pm8500-nt-install leaves behind (text-mode and GUI
-- Setup both complete, computer name PM8500, Administrator with no
-- password), and the boot is the one powermac-nt-hal's README gives: at
-- `0 >`, `load fd:,\bootdisk.of` and `load-base loadsize eval`.  No CD.
--
-- THE RUNGS:
--
--   B1  the 8500's Open Firmware 1.0.5 reaches `0 >` on ttya
--   B3  bootdisk.of starts arcfw, OSLOADER loads the kernel off MESH, and NT
--       runs on the HAL: the ADB driver connects NT's keyboard and mouse
--       classes, pmctrl.sys sets Control's 640x480x8 mode, and the boot
--       volume is D: with the system in D:\WINNT
--   B4  the logon screen ("Press Ctrl + Alt + Delete to log on") on Control
--   B5  Ctrl+Alt+Del on the ADB keyboard brings up the Logon Information
--       dialog; Return with the empty password logs Administrator on, and
--       the desktop comes up with its "Welcome to Windows NT" dialog
--
-- BUDGET.  NT on the 8500 runs at about half the Network Server's emulated
-- speed per host second (pmctrl's shadow copy every 50 ms), so this row is
-- around twenty minutes at --speed=turbo.  Every wait is capped, and fails
-- at a named rung.

local mac = dofile("../lib/mac.lua")
dofile("../lib/ans.lua")
dofile("../lib/nt.lua")

local rom = "../../data/roms/pm7500-pm8500-pm9500-96cd923d.rom"
local nt_disk = "../../data/systems/winnt_4_0_ppc_pm8500_512mb.img"
local nt_floppy = "../../data/systems/ans_nt_boot_floppy_cf3aa44.img"
local row = "pm8500-nt-installed-boot"

local function boot()
    -- B1
    local fw = nt_power_on_pm8500(rom)
    machine.board.pci_bridge[0].gc.scsi[1].bus.attach_hd(nt_disk, 0)
    machine.board.pci_bridge[0].gc.floppy.drive[0].insert(nt_floppy)
    assert(machine.board.pci_bridge[0].gc.scsi[1].bus.device[0].type == "hd", "B1: the installed NT disk is not at ID 0 on MESH")
    assert(machine.board.pci_bridge[0].gc.floppy.drive[0].present, "B1: the boot floppy is not in the drive")
    echo("B1: the 8500's Open Firmware is at its prompt; the disk is on MESH and the floppy in the drive")

    -- B3
    local b = nt_load_eval("bootdisk", ".of", 20000000)
    b = F"${b}${nt_ldr(\"\", \"system path -> 'D:\", 400000000000, \"B3\")}"
    assert(gs.contains(b, "Arcfw 0.1"), "B3: arcfw did not start")
    assert(gs.contains(b, "adbport: keyboard class connected"), "B3: NT's keyboard class never connected to the ADB driver")
    assert(gs.contains(b, "adbport: mouse class connected"), "B3: NT's mouse class never connected to the ADB driver")
    assert(gs.contains(b, "pmctrl: Control 640x480x8"), "B3: the Control miniport did not start")
    assert(gs.contains(b, "Partition2' -> D:"), "B3: NT did not boot from the installed volume")
    echo("B3: the installed NT is running on the HAL off MESH, on Control, booted from D:")

    -- B4
    nt_screen("nt-logon.png", 400000000000)
    echo("B4: the logon screen is up")

    -- B5
    machine.input.keyboard.down(K_CONTROL)
    machine.scheduler.run(3000000)
    machine.input.keyboard.down(K_OPTION)
    machine.scheduler.run(3000000)
    machine.input.keyboard.down(K_FWD_DELETE)
    machine.scheduler.run(3000000)
    machine.input.keyboard.up(K_FWD_DELETE)
    machine.scheduler.run(3000000)
    machine.input.keyboard.up(K_OPTION)
    machine.scheduler.run(3000000)
    machine.input.keyboard.up(K_CONTROL)
    machine.scheduler.run(3000000)
    nt_screen("nt-logon-information.png", 40000000000)
    nt_key(K_RETURN)
    nt_screen("nt-desktop.png", 400000000000)
    echo("B5: Ctrl+Alt+Del from the ADB keyboard; Administrator is logged on to the desktop")
    mac.report_perf(row .. "/desktop", machine.scheduler.instr_count)
    echo(row .. ": an installed Windows NT 4.0 cold-boots on a stock Power Macintosh 8500 through the powermac-nt-hal floppy's bootdisk.of to its logon screen, and Administrator logs on from the ADB keyboard (rung B5)")
end

if mac.have_media(rom) and mac.have_media(nt_disk) and mac.have_media(nt_floppy) then
    boot()
else
    mac.skip_test("pm8500-nt-installed-boot (the installed NT disk or the v1.3 boot floppy is not in tests/data -- run scripts/fetch-test-data.sh)")
end

quit()
