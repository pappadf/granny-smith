-- Installing OS/2 Warp (PowerPC Edition) on a Power Macintosh 8500 as it
-- shipped: no cards, the disk and the CD on the internal SCSI bus (MESH),
-- OS/2's screen the on-board video (Control).
--
-- IBM shipped OS/2 for PowerPC only for its own PReP machines.  powermac-os2
-- (github.com/pappadf/powermac-os2) patches IBM's CD and supplies a boot
-- floppy whose shim stands in for the PReP firmware.  This row installs it
-- the way that project's README tells a person to: two lines typed at
-- `0 >`, then Enter three times on the ADB keyboard.  The firmware stays in
-- its factory big-endian mode and nothing is stored in NVRAM: the floppy
-- switches the 604 and Bandit to little-endian itself, until the next reset.
--
-- WHAT IT EXERCISES IN THE EMULATOR.  The 604 switched to little-endian at
-- run time by a client; MESH and its DBDMA channel under two drivers that
-- are not Apple's (the shim's polled one, then OS/2's own, interrupt-driven,
-- for every file of the install); Control through Chaos, which does not
-- swap byte lanes, at 640x480x8 with the pixel clock set over Cuda's I2C;
-- and Cuda's ADB auto-poll feeding OS/2's keyboard driver.
--
-- THE RUNGS, in order; each is asserted, and the row names the one it
-- failed at:
--
--   O1  the 8500's Open Firmware reaches `0 >` on ttya
--   O2  os2boot.of: the shim finds MESH, boots the CD at ID 3, sets up
--       Control and enters IBM's Microkernel bootloader
--   O3  the installer's Welcome screen, on Control
--   O4  Enter: Installation Method (Easy Installation selected)
--   O5  Enter: the Summary screen (a 340 MB system partition and a data
--       partition on the blank 1 GB disk)
--   O6  Enter: the partitions are formatted, the system is copied, and
--       "Installation Complete, remove the CD-ROM and restart the PowerPC."
--   O7  no General Protection Fault on ttya at any point
--
-- MEDIA.  From the test data: the 8500's ROM.  Not redistributable (IBM's
-- code), from $GS_EXTRA_MEDIA_DIR/os2-ppc-pm8500/ (lib/os2.lua lists them):
-- os2-ppc-mac.iso and os2shim.img, both from one `make ISO=...` in
-- powermac-os2.  The row SKIPS where either is absent.  The blank 1 GB disk
-- is made by TEST_SETUP in WORK_DIR.
--
-- OS2_EXPORT=<path> (TEST_VARS) keeps the installed disk, which is what
-- pm8500-os2-installed-boot boots.
--
-- TIME.  Deterministic; about 45 G instructions, most of them the copy.

local mac = dofile("../lib/mac.lua")
dofile("../lib/ans.lua")
dofile("../lib/nt.lua")
dofile("../lib/os2.lua")

local os2_cd = os2_media("os2-ppc-mac.iso")
local os2_floppy = os2_media("os2shim.img")
local os2_disk = F"${vars.WORK_DIR}/os2-hd.img"
local os2_export = (vars.OS2_EXPORT or "")

local function os2_install()
    -- O1
    os2_power_on("machine.board.pci_bridge[0].gc.scsi[1].bus.device[3]")
    local gc = machine.board.pci_bridge[0].gc
    gc.scsi[1].bus.attach_hd(os2_disk, 0)
    gc.scsi[1].bus.attach_cdrom(os2_cd, 3)
    gc.floppy.drive[0].insert(os2_floppy)
    assert(gc.scsi[1].bus.device[0].type == "hd", "the blank disk is not at MESH ID 0")
    assert(gc.scsi[1].bus.device[3].type == "cd", "the OS/2 CD is not at MESH ID 3")
    assert(gc.floppy.drive[0].present, "the boot floppy is not in the drive")
    echo("O1: the 8500's Open Firmware is at its prompt on ttya")

    -- O2
    local shim = os2_boot_floppy(1500000000)
    assert(gs.contains(shim, "os2shim: SCSI: the internal bus (MESH)"), F"O2: the shim did not find MESH: ${shim}")
    assert(gs.contains(shim, "os2shim: booting SCSI ID 3"), F"O2: the shim did not boot the CD at ID 3: ${shim}")
    assert(gs.contains(shim, "os2shim: display: the on-board Control"), F"O2: the shim did not set up Control: ${shim}")
    assert(gs.contains(shim, "entering the IBM Microkernel Bootloader"), F"O2: the shim never entered IBM's bootloader: ${shim}")
    echo("O2: os2boot.of switched to little-endian and entered IBM's bootloader off the CD on MESH")

    -- O3
    os2_screen("os2-01-welcome.png", 40000000000, 10000000000)
    echo("O3: the installer's Welcome screen is up on Control")

    -- O4, O5
    os2_key("Return")
    os2_screen("os2-02-method.png", 10000000000, 1000000000)
    echo("O4: Installation Method, Easy Installation selected")
    os2_key("Return")
    os2_screen("os2-03-summary.png", 10000000000, 1000000000)
    echo("O5: the Summary screen proposes a system and a data partition")

    -- O6
    os2_key("Return")
    os2_screen("os2-04-complete.png", 200000000000, 45000000000)
    echo("O6: Installation Complete")

    -- O7
    assert(OS2_GPF == 0, F"O7: ${OS2_GPF} General Protection Fault(s) during the install: ${OS2_LOG}")
    echo("O7: no General Protection Fault")

    if os2_export ~= "" then
        gc.scsi[1].bus.device[0].image.export(os2_export)
        echo("the installed disk is at " .. tostring(os2_export))
    end
end

if mac.have_media(OS2_ROM) and mac.have_media(os2_cd) and mac.have_media(os2_floppy) then
    os2_install()
    echo("pm8500-os2-install: OS/2 Warp (PowerPC Edition) installed on a stock 8500 over MESH, on Control (rung O7)")
else
    mac.skip_test("pm8500-os2-install (the patched OS/2 CD or the powermac-os2 boot floppy is not under GS_EXTRA_MEDIA_DIR/os2-ppc-pm8500 -- see lib/os2.lua)")
end

quit()
