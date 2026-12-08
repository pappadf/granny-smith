-- Installing Windows NT 4.0 for PowerPC on a Power Macintosh 8500 as it
-- shipped: the disk and the CD-ROM on its internal MESH bus, the display
-- its built-in Control, no PCI cards.
--
-- Microsoft never shipped NT for a Power Macintosh.  powermac-nt-hal
-- (github.com/pappadf/powermac-nt-hal) v1.3 carries everything NT needs
-- that its CD lacks for this machine: the HAL, an ADB keyboard/mouse driver
-- that also serves the floppy to Setup from RAM, a SCSI miniport for MESH
-- (mesh.sys), a video miniport for Control (pmctrl.sys), its own ARC
-- firmware and the Open Firmware scripts.  The procedure is the one that
-- project's README gives for a stock 7500/8500, and nothing else: two
-- commands typed at `0 >`, and every Setup screen answered with a key.
--
--   load fd:,\boot.of      arcfw off the floppy, SETUPLDR off the CD
--   load fd:,\bootdisk.of  after text-mode Setup restarts: NT off the disk
--
-- (each followed by `load-base loadsize eval`).  The scripts try a Network
-- Server's controllers and a Symbios card in A1/B1/C1 first, and then the
-- internal bus, /bandit/gc/mesh.
--
-- WHAT IT EXERCISES IN THE EMULATOR, beyond ans-nt-install: the 604 and
-- Bandit switched to little-endian on a Power Macintosh; MESH under a
-- driver that is not Apple's (one MESH sequence per SCSI phase, DBDMA
-- channel 10, Grand Central interrupt 13); Control under NT, which draws
-- into a RAM shadow that pmctrl.sys copies into VRAM (Chaos does not
-- reverse byte lanes); and Cuda's RESET SYSTEM on this board.
--
-- THE RUNGS, in order; each is asserted, and the row names the one it
-- failed at:
--
--   N1  the 8500's Open Firmware 1.0.5 reaches `0 >` on ttya
--   N3  boot.of loads arcfw, reads the OEM disk into RAM, SETUPLDR runs off
--       the CD at ID 3 on MESH
--   N4  Setup offers "Apple Network Server 500/700" off the floppy (the one
--       computer type; the HAL tells the machines apart)
--   N5  the ADB driver and the MESH driver (two trips through S), and the
--       floppy's "built-in video (Control)" display
--   N6  NT's kernel starts under the HAL and text-mode Setup's Welcome shows
--       on Control
--   N7  licence, hardware list, the disk "at Id 0 on bus 0 on mesh", D:,
--       FAT, \WINNT, and the file copy
--   N8  "This portion of Setup has completed successfully"; NT restarts the
--       machine through Cuda and the firmware comes back
--   N9  bootdisk.of starts the installed NT and GUI Setup's wizard is drawn
--   N10 the wizard, up to the Registration page
--   N11 (with a Product ID) the rest of the wizard -- the display detected
--       as "pmctrl compatible display adapter" -- and "Windows NT 4.00 has
--       been installed successfully"
--   N12 (with a Product ID) NT's restart, bootdisk.of again, and the logon
--       screen of the installed system
--
-- MEDIA.  From the test data (gs-test-data):
--
--   roms/pm7500-pm8500-pm9500-96cd923d.rom
--   systems/ans_nt_boot_floppy_cf3aa44.img
--                                  powermac-nt-hal v1.3 (commit cf3aa44):
--                                  its release floppy, nothing of
--                                  Microsoft's on it
--
-- and, not redistributable, from $GS_EXTRA_MEDIA_DIR/windows-nt-ppc-ans/
-- (vars.EXTRA_MEDIA), shared with ans-nt-install:
--
--   nt4-ppc.iso                    Windows NT 4.0 Workstation for PowerPC
--                                  (volume NTWKS40A; recorded with an image
--                                  of MD5 f1b4752edb09fbc0552d13f0e66b5549)
--   nt-disk-blank.img              `make disk` in powermac-nt-hal: 512 MB,
--                                  an ARC system partition and a FAT volume
--   product-id.txt                 optional: the CD's Product ID
--
-- The row SKIPS where any of the first three is absent.  The disk image is
-- attached, not copied: the guest's writes land in the row's private delta,
-- and NT_EXPORT=<path> keeps the installed disk (the one
-- pm8500-nt-installed-boot boots).
--
-- PACING.  SETUPLDR draws through the ARC firmware onto ttya, so its
-- screens are waited for by their text; from the kernel on NT draws only on
-- Control, so every key waits for the golden of the screen it answers.
--
-- TIME.  Deterministic.  NT on the 8500 runs at about half the Network
-- Server's emulated speed per host second (the Control shadow copy every
-- 50 ms), so the whole row is roughly an hour at --speed=turbo.

local mac = dofile("../lib/mac.lua")
dofile("../lib/ans.lua")
dofile("../lib/nt.lua")

local rom = "../../data/roms/pm7500-pm8500-pm9500-96cd923d.rom"
local nt_floppy = "../../data/systems/ans_nt_boot_floppy_cf3aa44.img"
local nt_root = F"${vars.EXTRA_MEDIA}/windows-nt-ppc-ans"
local nt_cd = F"${nt_root}/nt4-ppc.iso"
local nt_disk = F"${nt_root}/nt-disk-blank.img"
local nt_export = (vars.NT_EXPORT or "")

dofile(vars.WORK_DIR .. "/nt-pid.lua")

local function mesh() return machine.board.pci_bridge[0].gc.scsi[1].bus end

local function nt_install()
    -- N1
    local fw = nt_power_on_pm8500(rom)
    echo("N1: the 8500's Open Firmware 1.0.5 is at its prompt on ttya")

    -- The media where the README puts them on a stock 8500.
    mesh().attach_hd(nt_disk, 0)
    mesh().attach_cdrom(nt_cd, 3)
    machine.board.pci_bridge[0].gc.floppy.drive[0].insert(nt_floppy)
    assert(mesh().device[0].type == "hd", "the install disk is not at ID 0 on MESH")
    assert(mesh().device[3].type == "cd", "the NT CD is not at ID 3 on MESH")
    assert(machine.board.pci_bridge[0].gc.floppy.drive[0].present, "the boot floppy is not in the drive")

    -- N3
    local go = nt_load_eval("boot", ".of", 20000000)
    local ldr = F"${go}${nt_ldr(\"\", \"computer type\", 80000000000, \"N3\")}"
    assert(gs.contains(ldr, "B40 blocks of the OEM disk are in RAM"), "N3: the OEM disk was not read into RAM")
    assert(gs.contains(ldr, "Arcfw 0.1"), "N3: arcfw did not start")
    assert(gs.contains(ldr, "SETUPLDR"), "N3: arcfw did not boot SETUPLDR off the CD")
    echo("N3: arcfw, OEM disk and SETUPLDR (off the CD on MESH) up; Setup asks for the computer type")

    -- N4
    local s = nt_ldr("\r", "Manufacturer-supplied hardware support disk", 4000000000, "N4")
    s = nt_ldr("\r", "Apple Network Server 500/700", 8000000000, "N4")
    s = nt_ldr("\r", "S=Specify Additional Device", 30000000000, "N4")
    echo("N4: the computer type is Apple Network Server 500/700, off the floppy")

    -- N5 -- S, Other, the support disk, the ADB driver (highlighted first);
    -- then S again for the second entry, the MESH driver.  Then the display:
    -- Other (where the menu opens), the support disk, its one entry.
    s = nt_ldr("S", "Select the SCSI Adapter", 4000000000, "N5")
    s = nt_ldr("\r", "Manufacturer-supplied hardware support disk", 4000000000, "N5")
    s = nt_ldr("\r", "internal SCSI (MESH)", 8000000000, "N5")
    s = nt_ldr("\r", "Setup will load support for the following mass storage", 8000000000, "N5")
    s = nt_ldr("S", "Select the SCSI Adapter", 4000000000, "N5")
    s = nt_ldr("\r", "Manufacturer-supplied hardware support disk", 4000000000, "N5")
    s = nt_ldr("\r", "internal SCSI (MESH)", 8000000000, "N5")
    s = nt_ldr("\x9bB", "(MESH) (powermac-nt-hal)", 2000000000, "N5")
    s = nt_ldr("\r", "Setup will load support for the following mass storage", 8000000000, "N5")
    assert(gs.contains(s, "internal SCSI (MESH)"), "N5: the MESH driver is not in the list")
    s = nt_ldr("\r", "type of video adapter", 30000000000, "N5")
    s = nt_ldr("\r", "Manufacturer-supplied hardware support disk", 4000000000, "N5")
    s = nt_ldr("\r", "built-in video (Control)", 8000000000, "N5")
    echo("N5: ADB driver and MESH driver off the floppy; the floppy's Control display driver")

    -- N6
    s = nt_ldr("\r", "adbport: keyboard class connected", 80000000000, "N6")
    nt_screen("nt-01-welcome.png", 60000000000)
    echo("N6: NT's kernel is up on the HAL and text-mode Setup shows its Welcome on Control")

    -- N7
    nt_key(K_RETURN)
    nt_screen("nt-02-mass-storage.png", 20000000000)
    nt_key(K_RETURN)
    nt_screen("nt-03-licence.png", 20000000000)
    nt_keys(K_PGDN, 18)
    nt_screen("nt-04-licence-end.png", 10000000000)
    nt_key(K_F8)
    -- Computer: Apple Network Server 500/700; Display: built-in video (Control).
    nt_screen("nt-05-hardware.png", 20000000000)
    nt_key(K_RETURN)
    -- "512 MB Disk 0 at Id 0 on bus 0 on mesh": C: the ARC system partition, D: the volume.
    nt_screen("nt-06-partitions.png", 40000000000)
    nt_keys(K_DOWN, 2)
    nt_screen("nt-07-partition-d.png", 10000000000)
    nt_key(K_RETURN)
    nt_screen("nt-08-file-system.png", 20000000000)
    nt_key(K_RETURN)
    nt_screen("nt-09-directory.png", 20000000000)
    nt_key(K_RETURN)
    nt_screen("nt-10-examine.png", 40000000000)
    nt_key(K_ESCAPE)
    echo("N7: licence, hardware, D: on MESH, FAT and \\WINNT accepted; copying")

    -- N8
    nt_screen("nt-11-text-mode-complete.png", 600000000000)
    local junk = machine.board.pci_bridge[0].gc.serial.a.sent()
    nt_key(K_RETURN)
    local rst = nt_prompt(60000000000)
    assert(gs.contains(rst, "HalReturnToFirmware"), "N8: NT did not restart through the HAL")
    assert(nt_pm8500_banner(rst), "N8: the firmware did not come back after NT's restart")
    echo("N8: text-mode Setup completed; NT restarted the 8500 through Cuda")

    -- N9
    local gui = nt_load_eval("bootdisk", ".of", 20000000)
    gui = F"${gui}${nt_ldr(\"\", \"system path -> 'D:\", 400000000000, \"N9\")}"
    assert(gs.contains(gui, "Partition2' -> D:"), "N9: NT did not boot from the installed volume")
    assert(gs.contains(gui, "pmctrl: Control 640x480x8"), "N9: the Control miniport did not start")
    nt_screen("nt-12-gui-welcome.png", 400000000000)
    echo("N9: the installed NT boots from the disk and GUI Setup's wizard is drawn on Control")

    -- N10
    nt_key(K_RETURN)
    nt_screen("nt-13-setup-options.png", 40000000000)
    nt_key(K_RETURN)
    nt_screen("nt-14-name.png", 40000000000)
    nt_key("0x05")
    nt_key("0x01")
    nt_key(K_RETURN)
    nt_screen("nt-15-registration.png", 40000000000)
    echo("N10: GUI Setup's wizard driven to the Registration page")
    if nt_have_pid == 0 then
        echo("N10: no product-id.txt, so the row stops at Registration")
        return 0
    end

    -- N11 -- computer name PM8500; no Emergency Repair Disk; not on a network.
    nt_type_pid()
    nt_key(K_RETURN)
    nt_screen("nt-16-computer-name.png", 40000000000)
    nt_key("0x23")
    nt_key("0x2E")
    nt_key("0x1C")
    nt_key("0x17")
    nt_key("0x1D")
    nt_key("0x1D")
    nt_key(K_RETURN)
    nt_screen("nt-17-administrator.png", 40000000000)
    nt_key(K_RETURN)
    nt_screen("nt-18-repair-disk.png", 40000000000)
    nt_key(K_DOWN)
    machine.scheduler.run(100000000)
    nt_key(K_RETURN)
    nt_screen("nt-19-components.png", 40000000000)
    nt_key(K_RETURN)
    nt_screen("nt-20-networking.png", 40000000000)
    nt_key(K_RETURN)
    nt_screen("nt-21-participate.png", 60000000000)
    nt_key(K_UP)
    machine.scheduler.run(100000000)
    nt_key(K_RETURN)
    nt_screen("nt-22-finish.png", 60000000000)
    nt_key(K_RETURN)
    nt_screen("nt-23-date-time.png", 200000000000)
    nt_key(K_RETURN)
    -- "The system found the following video adapter: pmctrl compatible display adapter".
    nt_screen("nt-24-detected-display.png", 200000000000)
    nt_key(K_RETURN)
    nt_screen("nt-25-display.png", 40000000000)
    nt_key(K_RETURN)
    nt_screen("nt-26-installed.png", 800000000000)
    echo("N11: Windows NT 4.00 has been installed successfully")

    -- N12
    junk = machine.board.pci_bridge[0].gc.serial.a.sent()
    nt_key(K_RETURN)
    rst = nt_prompt(200000000000)
    assert(gs.contains(rst, "HalReturnToFirmware"), "N12: NT did not restart through the HAL")
    local final = nt_load_eval("bootdisk", ".of", 20000000)
    final = F"${final}${nt_ldr(\"\", \"system path -> 'D:\", 400000000000, \"N12\")}"
    nt_screen("nt-27-logon.png", 400000000000)
    echo("N12: the installed Windows NT boots to its logon screen")

    if nt_export ~= "" then
        mesh().device[0].image.export(nt_export)
        echo("the installed disk is at " .. tostring(nt_export))
    end
    return 1
end

if mac.have_media(rom) and mac.have_media(nt_cd) and mac.have_media(nt_floppy) and mac.have_media(nt_disk) then
    local done = nt_install()
    if done == 1 then
        echo("pm8500-nt-install: Windows NT 4.0 installed on a stock Power Macintosh 8500 from the powermac-nt-hal floppy and booted to its logon screen (rung N12)")
    else
        echo("pm8500-nt-install: text-mode Setup complete and GUI Setup at Registration (rung N10; add product-id.txt for the rest)")
    end
else
    mac.skip_test("pm8500-nt-install (the boot floppy, or the NT 4.0 PowerPC CD / blank disk under GS_EXTRA_MEDIA_DIR/windows-nt-ppc-ans is not present -- see this row's header)")
end

quit()
