-- Cold boot of an installed OS/2 Warp (PowerPC Edition) on a Power
-- Macintosh 8500 as it shipped: the disk at MESH ID 0, the factory CD drive
-- (empty) on the 53C94, OS/2's screen the on-board Control.
--
-- The disk is the one pm8500-os2-install leaves behind, never booted: this
-- is OS/2's first boot after the install, which also runs its one-time
-- setup (the registry created, the Workplace Shell's objects made).  Until
-- December 2026 that first boot of a fresh install ended in about twenty
-- General Protection Faults; the row holds the fix.
--
-- The boot is the one powermac-os2's README gives a person: at `0 >`,
--
--   load fd:,\os2boot.of
--   load-base loadsize eval
--
-- with nothing in NVRAM.  The shim looks for a PReP boot partition on the
-- hard disks before the CDs, finds the installed disk, and its own loader
-- starts OS/2 without a prompt.
--
-- THE RUNGS:
--
--   B1  the 8500's Open Firmware reaches `0 >` on ttya
--   B2  os2boot.of: the shim finds MESH, boots the disk at ID 0, sets up
--       Control and enters IBM's Microkernel bootloader
--   B3  the desktop, with the "Introducing OS/2" tutorial open on it
--   B4  no General Protection Fault on ttya, through 20 G instructions
--       more of the running system
--
-- MEDIA.  From the test data: the 8500's ROM.  Not redistributable, from
-- $GS_EXTRA_MEDIA_DIR/os2-ppc-pm8500/: os2shim.img (powermac-os2's boot
-- floppy) and os2-installed.img (`make test-pm8500-os2-install
-- TEST_VARS="OS2_EXPORT=<path>"` makes it).  The row SKIPS without them.
-- The disk is attached, not copied: OS/2's writes land in the row's
-- private delta under WORK_DIR, and the image on disk stays as installed.

local mac = dofile("../lib/mac.lua")
dofile("../lib/ans.lua")
dofile("../lib/nt.lua")
dofile("../lib/os2.lua")

local os2_floppy = os2_media("os2shim.img")
local os2_disk = os2_media("os2-installed.img")

local function os2_installed_boot()
    -- B1
    os2_power_on("machine.board.pci_bridge[0].gc.scsi[0].bus.device[3]")
    local gc = machine.board.pci_bridge[0].gc
    gc.scsi[1].bus.attach_hd(os2_disk, 0)
    gc.floppy.drive[0].insert(os2_floppy)
    assert(gc.scsi[1].bus.device[0].type == "hd", "the installed disk is not at MESH ID 0")
    assert(gc.floppy.drive[0].present, "the boot floppy is not in the drive")
    echo("B1: the 8500's Open Firmware is at its prompt on ttya")

    -- B2
    local shim = os2_boot_floppy(1500000000)
    assert(gs.contains(shim, "os2shim: SCSI: the internal bus (MESH)"), F"B2: the shim did not find MESH: ${shim}")
    assert(gs.contains(shim, "os2shim: booting SCSI ID 0"), F"B2: the shim did not boot the disk at ID 0: ${shim}")
    assert(gs.contains(shim, "os2shim: display: the on-board Control"), F"B2: the shim did not set up Control: ${shim}")
    assert(gs.contains(shim, "entering the IBM Microkernel Bootloader"), F"B2: the shim never entered IBM's bootloader: ${shim}")
    echo("B2: os2boot.of booted the installed disk on MESH")

    -- B3
    os2_screen("os2-desktop.png", 80000000000, 15000000000)
    echo("B3: the desktop is up, with Introducing OS/2")

    -- B4
    local k = 0
    while k < 20 do
        machine.scheduler.run(1000000000)
        os2_drain()
        k = k + 1
    end
    assert(OS2_GPF == 0, F"B4: ${OS2_GPF} General Protection Fault(s): ${OS2_LOG}")
    echo("B4: no General Protection Fault")
    mac.report_perf("pm8500-os2-installed-boot/desktop", machine.scheduler.instr_count)
end

if mac.have_media(OS2_ROM) and mac.have_media(os2_floppy) and mac.have_media(os2_disk) then
    os2_installed_boot()
    echo("pm8500-os2-installed-boot: an installed OS/2 Warp (PowerPC Edition) cold-boots on a stock 8500 to its desktop (rung B4)")
else
    mac.skip_test("pm8500-os2-installed-boot (the powermac-os2 boot floppy or the installed OS/2 disk is not under GS_EXTRA_MEDIA_DIR/os2-ppc-pm8500 -- see lib/os2.lua)")
end

quit()
