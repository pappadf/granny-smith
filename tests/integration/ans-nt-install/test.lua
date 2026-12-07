-- Installing Windows NT 4.0 for PowerPC on an Apple Network Server 500.
--
-- Apple never shipped NT for this machine and Microsoft never shipped a HAL
-- for it; powermac-nt-hal (github.com/pappadf/powermac-nt-hal) is that HAL,
-- and its boot floppy carries everything NT needs that the CD lacks: the
-- HAL itself as HALSHINR.DLL, an ADB keyboard/mouse driver that also serves
-- the floppy to Setup from RAM, that project's own ARC firmware (arcfw, in
-- place of Microsoft's veneer since 5 November 2026; nothing of Microsoft's
-- is on the floppy), and two Open Firmware scripts.
-- This row installs NT the way that project's wiki tells a person to, and
-- nothing else: two commands typed at `0 >`, and every Setup screen
-- answered with a key.  The firmware stays in its factory big-endian mode
-- and nothing is stored in NVRAM: the floppy's first stage switches the 604
-- and the bridges to little-endian itself, until the next reset.
--
--   load fd:,\boot.of      arcfw off the floppy, SETUPLDR off the CD
--   load fd:,\bootdisk.of  after text-mode Setup restarts: NT off the disk
--
-- (each followed by `load-base loadsize eval`).
--
-- WHAT IT EXERCISES IN THE EMULATOR.  More of the Network Server than any
-- other row: the 604 switched to little-endian at run time and Bandit's
-- byte-lane reversal set by a client, not the ROM (NT runs little-endian
-- from the ARC firmware onward), both 53C825A SCRIPTS
-- engines under a driver that is not Apple's, SWIM3 reads from Open
-- Firmware, Cuda's ADB auto-poll feeding NT's own keyboard stack, Cuda's
-- RESET SYSTEM (NT's restart), and the 54M30 in VGA text mode, in linear
-- 8-bit mode and through its BitBLT engine, which draws every pixel of
-- GUI Setup's wizard.
--
-- THE RUNGS, in order; each is asserted, and the row names the one it
-- failed at:
--
--   N1  the 2.26NT firmware reaches `0 >` on ttya
--   N2  the firmware is big-endian and little-endian? is false, as shipped
--   N3  boot.of loads arcfw, reads the OEM disk into RAM, SETUPLDR runs
--   N4  Setup offers "Apple Network Server 500/700" off the floppy
--   N5  the ADB driver and the 54M30 display are taken from the floppy
--   N6  NT's kernel starts under the HAL and text-mode Setup's Welcome shows
--   N7  licence, hardware list, partition, \WINNT, and the file copy
--   N8  "This portion of Setup has completed successfully"; NT restarts
--       the machine through Cuda and the firmware comes back
--   N9  bootdisk.of starts the installed NT and GUI Setup's wizard is drawn
--   N10 the wizard, up to the Registration page
--   N11 (with a Product ID) the rest of the wizard, and "Windows NT 4.00 has
--       been installed successfully"
--   N12 (with a Product ID) NT's restart, bootdisk.of again, and the logon
--       screen of the installed system
--
-- MEDIA.  From the test data (gs-test-data):
--
--   roms/ans500-ans700-2.26nt-962f6c13-50348b3d0126096b.rom
--                                  the Network Server's Windows NT
--                                  Open Firmware 2.26NT
--   systems/ans_nt_boot_floppy_9b7f7b7.img
--                                  `make floppy` in powermac-nt-hal: its own
--                                  ARC firmware, HAL and ADB driver, nothing
--                                  of Microsoft's, and no NVRAM setting (the
--                                  13 November 2026 build: the firmware
--                                  stays big-endian, the floppy's stage0
--                                  switches the machine itself)
--
-- and, not redistributable, from $GS_EXTRA_MEDIA_DIR/windows-nt-ppc-ans/
-- (the runner hands it to the script as vars.EXTRA_MEDIA):
--
--   nt4-ppc.iso                    Windows NT 4.0 Workstation for PowerPC,
--                                  OEM 000-48303, MD5 ab37556d72818ed0...
--   nt-disk-blank.img              `make disk` in powermac-nt-hal: 512 MB,
--                                  an ARC system partition and a FAT volume
--   product-id.txt                 optional: the CD's Product ID, as printed
--                                  on its Certificate of Authenticity
--
-- The row SKIPS where any of the first four is absent.
--
-- The disk image is attached, not copied: the guest's writes land in the
-- row's private delta under WORK_DIR, and the image on disk stays blank.
--
-- PACING.  SETUPLDR draws through the ARC firmware onto ttya, so its screens are
-- waited for by their text.  From the kernel on Setup draws only on the
-- 54M30, so every key waits for the golden of the screen it answers
-- (REGEN=1 captures them, settling on the visible region and tolerating a
-- blinking caret).  Nothing is timed by guesswork, and a wrong screen fails
-- the row with a diff instead of typing into it.
--
-- TIME.  Deterministic, and about ten minutes at --speed=turbo on one core
-- of a 2026 container, the whole install included: most of it the
-- firmware reading the floppy a block at a time, NT's two file copies, and
-- GUI Setup's configuration pass.  The ceilings below are generous on
-- purpose; a stall still fails at a named rung rather than hanging.

local mac = dofile("../lib/mac.lua")
dofile("../lib/ans.lua")
dofile("../lib/nt.lua")

local nt_rom = "../../data/roms/ans500-ans700-2.26nt-962f6c13-50348b3d0126096b.rom"
local nt_floppy = "../../data/systems/ans_nt_boot_floppy_9b7f7b7.img"
local nt_root = F"${vars.EXTRA_MEDIA}/windows-nt-ppc-ans"
local nt_cd = F"${nt_root}/nt4-ppc.iso"
local nt_disk = F"${nt_root}/nt-disk-blank.img"
local nt_export = (vars.NT_EXPORT or "")

-- --- The installation ---------------------------------------------------------

-- nt_have_pid and nt_type_pid(), generated from product-id.txt by nt-pid.sh.
dofile(vars.WORK_DIR .. "/nt-pid.lua")

local function nt_install()
    -- N1 — a virgin machine on the 2.26NT ROM, 64 MB, console on ttya.
    local fw = nt_power_on(nt_rom)

    -- The media where the scripts expect them: the CD at id 0 on the first
    -- fast/wide controller (boot.of's /bandit/53c825@11/sd@0,0), the disk at
    -- id 0 on the second (bootdisk.of's /bandit/53c825@12/sd@0,0), the
    -- floppy write-locked in the internal drive.
    machine.board.pci_bridge[0].scsi[0].bus.attach_cdrom(nt_cd, 0)
    machine.board.pci_bridge[0].scsi[1].bus.attach_hd(nt_disk, 0)
    machine.board.pci_bridge[0].gc.floppy.drive[0].insert(nt_floppy)
    assert(machine.board.pci_bridge[0].scsi[0].bus.device[0].type == "cd", "the NT CD is not at id 0 on the first controller")
    assert(machine.board.pci_bridge[0].scsi[1].bus.device[0].type == "hd", "the install disk is not at id 0 on the second controller")
    assert(machine.board.pci_bridge[0].gc.floppy.drive[0].present, "the boot floppy is not in the drive")

    -- N2 — the firmware as the factory left it: nothing to configure.
    nt_factory_endian()

    -- N3 — boot.of: powermac-nt-hal's ARC firmware (arcfw) off the floppy by
    -- read-blocks, all 2880 blocks of the floppy into RAM behind it (NT has
    -- no SWIM3 driver, so the OEM files reach Setup from there), the ARC
    -- environment on /options, /chosen bootpath at the CD, go.  arcfw loads
    -- SETUPLDR off the CD itself (an ISO 9660 walk of the raw device).
    local go = nt_load_eval("boot", ".of", 20000000)
    local ldr = F"${go}${nt_ldr(\"\", \"computer type\", 60000000000, \"N3\")}"
    assert(gs.contains(ldr, "B40 blocks of the OEM disk are in RAM"), "N3: the OEM disk was not read into RAM")
    assert(gs.contains(ldr, "Arcfw 0.1"), "N3: arcfw did not start")
    assert(gs.contains(ldr, "SETUPLDR"), "N3: arcfw did not boot SETUPLDR off the CD")
    echo("N3: arcfw, OEM disk and SETUPLDR up; Setup asks for the computer type")

    -- N4 — "Other" (where the menu opens), the support disk, and the one
    -- computer type on it.
    local s = nt_ldr("\r", "Manufacturer-supplied hardware support disk", 2000000000, "N4")
    s = nt_ldr("\r", "Apple Network Server 500/700", 4000000000, "N4")
    s = nt_ldr("\r", "S=Specify Additional Device", 20000000000, "N4")
    echo("N4: the computer type is Apple Network Server 500/700, off the floppy")

    -- N5 — the ADB driver, offered under [SCSI] because that is the only OEM
    -- class SETUPLDR loads arbitrary drivers for.  Without it NT has no
    -- keyboard ("Setup did not find a keyboard", several screens on).  Then
    -- the display: the CD's own Cirrus entry, two above the highlighted
    -- "Other" (the floppy carries no display driver since the HAL translates
    -- the legacy VGA window).  An arrow key on an ARC console is the single
    -- CSI byte 0x9B and the letter -- NT's loaders do not take ESC [ A -- and
    -- the highlighted row is confirmed by the cursor position SETUPLDR draws
    -- it at (row 12 is the Cirrus entry, 13 FirePower, 14 Other).
    s = nt_ldr("S", "Select the SCSI Adapter", 2000000000, "N5")
    s = nt_ldr("\r", "Manufacturer-supplied hardware support disk", 2000000000, "N5")
    s = nt_ldr("\r", "and the OEM disk (powermac-nt-hal)", 4000000000, "N5")
    s = nt_ldr("\r", "Setup will load support for the following mass storage", 8000000000, "N5")
    assert(gs.contains(s, "Symbios Logic C810"), "N5: the 53C825A's driver is not in the list")
    s = nt_ldr("\r", "type of video adapter", 20000000000, "N5")
    s = nt_ldr("\x9bA", "13;12H", 2000000000, "N5")
    s = nt_ldr("\x9bA", "12;12H", 2000000000, "N5")
    assert(gs.contains(s, "Motorola Power Stack (cirrus 54xx)"), "N5: the CD's Cirrus entry is not where it was")
    echo("N5: ADB keyboard/mouse/OEM-disk driver off the floppy; the CD's own Cirrus display driver")

    -- N6 — the kernel, under our HAL: the ADB driver connects NT's keyboard
    -- class, drive letters are assigned, and Setup's Welcome is on screen.
    s = nt_ldr("\r", "adbport: keyboard class connected", 60000000000, "N6")
    nt_screen("nt-01-welcome.png", 40000000000)
    echo("N6: NT's kernel is up on the HAL and text-mode Setup shows its Welcome")

    -- N7 — every key from here is on the ADB keyboard.
    nt_key(K_RETURN)
    nt_screen("nt-02-mass-storage.png", 20000000000)
    nt_key(K_RETURN)
    nt_screen("nt-03-licence.png", 20000000000)
    nt_keys(K_PGDN, 18)
    nt_screen("nt-04-licence-end.png", 10000000000)
    nt_key(K_F8)
    -- Computer: Apple Network Server 500/700, Display: Motorola Power Stack (cirrus 54xx).
    nt_screen("nt-05-hardware.png", 20000000000)
    nt_key(K_RETURN)
    -- C: the 32 MB ARC system partition, D: the 478 MB volume.
    nt_screen("nt-06-partitions.png", 40000000000)
    nt_keys(K_DOWN, 2)
    nt_screen("nt-07-partition-d.png", 10000000000)
    nt_key(K_RETURN)
    -- "Leave the current file system intact": FAT, which the firmware reads.
    nt_screen("nt-08-file-system.png", 20000000000)
    nt_key(K_RETURN)
    nt_screen("nt-09-directory.png", 20000000000)
    nt_key(K_RETURN)
    nt_screen("nt-10-examine.png", 40000000000)
    nt_key(K_ESCAPE)
    echo("N7: licence, hardware, D:, FAT and \\WINNT accepted; copying")

    -- N8 — the copy, including the OEM files off the RAM floppy, and the end.
    nt_screen("nt-11-text-mode-complete.png", 400000000000)
    local junk = machine.board.pci_bridge[0].gc.serial.a.sent()
    nt_key(K_RETURN)
    local rst = nt_prompt(60000000000)
    assert(gs.contains(rst, "HalReturnToFirmware"), "N8: NT did not restart through the HAL")
    assert(nt_firmware_banner(rst), "N8: the firmware did not come back after NT's restart")
    echo("N8: text-mode Setup completed; NT restarted the machine through Cuda")

    -- N9 — the installed system: bootdisk.of (arcfw again, the ARC
    -- environment on /options, /chosen bootpath at the disk).
    local gui = nt_load_eval("bootdisk", ".of", 20000000)
    gui = F"${gui}${nt_ldr(\"\", \"system path -> 'D:\", 400000000000, \"N9\")}"
    assert(gs.contains(gui, "Partition2' -> D:"), "N9: NT did not boot from the installed volume")
    nt_screen("nt-12-gui-welcome.png", 400000000000)
    echo("N9: the installed NT boots from the disk and GUI Setup's wizard is drawn")

    -- N10 — the wizard.  Name "gs"; typed only where an edit control has
    -- focus, since a bare letter elsewhere is a dialog accelerator.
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

    -- N11 — the Product ID, then the pages that Return alone cannot take:
    -- the Emergency Repair Disk defaults to "Yes" (there is no floppy NT can
    -- write), and the network page to "participate", whose adapter search
    -- finds nothing and leaves Next disabled.
    nt_type_pid()
    nt_key(K_RETURN)
    nt_screen("nt-16-computer-name.png", 40000000000)
    nt_key("0x00")
    nt_key("0x2D")
    nt_key("0x01")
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
    nt_screen("nt-21-participate.png", 40000000000)
    nt_key(K_UP)
    machine.scheduler.run(100000000)
    nt_key(K_RETURN)
    nt_screen("nt-22-finish.png", 40000000000)
    nt_key(K_RETURN)
    nt_screen("nt-23-date-time.png", 200000000000)
    nt_key(K_RETURN)
    -- "The system found the following video adapter: cirrus compatible
    -- display adapter", 256 colours at 640x480.
    nt_screen("nt-24-detected-display.png", 200000000000)
    nt_key(K_RETURN)
    nt_screen("nt-25-display.png", 40000000000)
    nt_key(K_RETURN)
    nt_screen("nt-26-installed.png", 800000000000)
    echo("N11: Windows NT 4.00 has been installed successfully")

    -- N12 — NT's restart, and the finished system from cold.
    junk = machine.board.pci_bridge[0].gc.serial.a.sent()
    nt_key(K_RETURN)
    rst = nt_prompt(200000000000)
    assert(gs.contains(rst, "HalReturnToFirmware"), "N12: NT did not restart through the HAL")
    local final = nt_load_eval("bootdisk", ".of", 20000000)
    final = F"${final}${nt_ldr(\"\", \"system path -> 'D:\", 400000000000, \"N12\")}"
    nt_screen("nt-27-logon.png", 400000000000)
    echo("N12: the installed Windows NT boots to its logon screen")

    -- NT_EXPORT=<path> keeps the installed disk: base image plus this row's
    -- delta, flattened to a new file (export refuses to overwrite one).
    if nt_export ~= "" then
        machine.board.pci_bridge[0].scsi[1].bus.device[0].image.export(nt_export)
        echo("the installed disk is at " .. tostring(nt_export))
    end
    return 1
end

if mac.have_media(nt_rom) and mac.have_media(nt_cd) and mac.have_media(nt_floppy) and mac.have_media(nt_disk) then
    local done = nt_install()
    if done == 1 then
        echo("ans-nt-install: Windows NT 4.0 installed from the powermac-nt-hal floppy and booted to its logon screen (rung N12)")
    else
        echo("ans-nt-install: text-mode Setup complete and GUI Setup at Registration (rung N10; add product-id.txt for the rest)")
    end
else
    mac.skip_test("ans-nt-install (the 2.26NT ROM, the boot floppy, or the NT 4.0 PowerPC CD / blank disk under GS_EXTRA_MEDIA_DIR is not present -- see this row's header)")
end

quit()
