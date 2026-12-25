-- Integration test: Apple Lisa 2 — full LOS 3.1 INSTALL onto the ProFile hard disk.
--
-- Boots the Lisa 2 (rev-H ROM) from the LOS 3.1 install floppy with a blank ProFile
-- attached, then warps+clicks through the WHOLE Office System install and verifies
-- it completes onto the ProFile:
--   Install -> "use parallel disk?" (ProFile DETECTED) -> OK -> Continue (erase/init)
--   -> Don't Share -> copy diskettes 2,3,4,5 -> reinsert diskette 1 (boot_remount
--   writes the boot tracks) -> back at the menu, now with the ProFile as the startup
--   disk.
--
-- Every floppy swap is gated by a pixel-exact screen.match of the "insert Office
-- System N" prompt BEFORE the disk is inserted, so the test fails loudly if the
-- installer is on the wrong screen (rather than blindly feeding the next diskette).
--
-- Exercises the full host->OS path AND the three fixes that make the install run:
--   (a) VIA2 decoded over $D800-$D9FF so the OS ProFile driver's PROF_INIT reaches
--       the hardware (the ProFile is detected, not "no usable disks");
--   (b) the FDC disk-in event uses the upper-drive $C05F bits (DISKIN2|summary=$90)
--       so the OS detects each inserted diskette (else Mount returns 614 and the
--       installer silently re-prompts);
--   (c) faithful disk reinsert: the boot diskette retains its overmount_stamp across
--       the eject+reinsert so boot_remount accepts it and finishes the install.
--
-- Run budgets are tuned to each phase's measured (deterministic) settle point plus a
-- small margin: the "insert disk N" prompt stabilises within ~5-15M instructions of
-- the preceding Continue click (the install copies only a handful of files per disk),
-- so the per-disk copy windows are 15-25M, not the worst-case guesses.  Diskette
-- paths are relative to this test directory.

local mac = dofile("../lib/mac.lua")

machine.disk.insert()
machine.scheduler.run(50000000)

assert(machine.id == "lisa", "machine.id != lisa")
assert(machine.rom.id == "3f7b", "rom.id != 3f7b (rev-H)")
assert(machine.disk.present == true, "ProFile should be attached")

-- (0) The install floppy's own first screen. Folded in from lisa-los-boot,
-- which existed only to boot this same media and match this same screen —
-- the install flow passes through the same screens, so the menu golden
-- becomes a checkpoint inside the flow rather than a 80 M-cycle boot of its
-- own. The geometry asserts came with it.
assert(machine.screen.source.width == 720, "screen.width != 720")
assert(machine.screen.source.height == 364, "screen.height != 364")
mac.check("boot-menu.png")

-- (1) Install.
machine.input.mouse.move(648, 211, "global")
machine.scheduler.run(3000000)
machine.input.mouse.click(true)
machine.scheduler.run(600000)
machine.input.mouse.click(false)
machine.scheduler.run(14000000)
-- (2) ProFile detected -> "use the disk attached to the parallel connector?"
-- This is also the screen lisa-los-install existed to reach: same media,
-- same click on Install, same dialog. Folded in here.
mac.check("expected.png")

-- (3) OK (use this disk).
machine.input.mouse.move(607, 120, "global")
machine.scheduler.run(3000000)
machine.input.mouse.click(true)
machine.scheduler.run(600000)
machine.input.mouse.click(false)
machine.scheduler.run(16000000)

-- (4) Continue (erase / initialise the blank ProFile).
machine.input.mouse.move(611, 172, "global")
machine.scheduler.run(3000000)
machine.input.mouse.click(true)
machine.scheduler.run(600000)
machine.input.mouse.click(false)
machine.scheduler.run(30000000)

-- (5) Don't Share (whole disk to the Lisa Office System).
machine.input.mouse.move(603, 70, "global")
machine.scheduler.run(3000000)
machine.input.mouse.click(true)
machine.scheduler.run(600000)
machine.input.mouse.click(false)
machine.scheduler.run(40000000)
-- (6) Installer initialised the ProFile and asks for Office System 2.
mac.check("expected_insert2.png")

-- --- copy Office System 2 -> "insert Office System 3" ---
machine.floppy.drive[0].insert("../../data/Lisa/LisaOfficeSystem-3.1/LOS-3.1-2.image")
machine.scheduler.run(4000000)
machine.input.mouse.move(604, 118, "global")
machine.scheduler.run(3000000)
machine.input.mouse.click(true)
machine.scheduler.run(600000)
machine.input.mouse.click(false)
machine.scheduler.run(15000000)
mac.check("expected_insert3.png")

-- --- copy Office System 3 -> "insert Office System 4" ---
machine.floppy.drive[0].insert("../../data/Lisa/LisaOfficeSystem-3.1/LOS-3.1-3.image")
machine.scheduler.run(4000000)
machine.input.mouse.move(604, 118, "global")
machine.scheduler.run(3000000)
machine.input.mouse.click(true)
machine.scheduler.run(600000)
machine.input.mouse.click(false)
machine.scheduler.run(15000000)
mac.check("expected_insert4.png")

-- --- copy Office System 4 -> "insert Office System 5" ---
machine.floppy.drive[0].insert("../../data/Lisa/LisaOfficeSystem-3.1/LOS-3.1-4.image")
machine.scheduler.run(4000000)
machine.input.mouse.move(604, 118, "global")
machine.scheduler.run(3000000)
machine.input.mouse.click(true)
machine.scheduler.run(600000)
machine.input.mouse.click(false)
mac.run_until_match("expected_insert5.png", 25000000, 5000000)
mac.check("expected_insert5.png")

-- --- copy Office System 5 -> "reinsert Office System 1" ---
machine.floppy.drive[0].insert("../../data/Lisa/LisaOfficeSystem-3.1/LOS-3.1-5.image")
machine.scheduler.run(4000000)
machine.input.mouse.move(604, 118, "global")
machine.scheduler.run(3000000)
machine.input.mouse.click(true)
machine.scheduler.run(600000)
machine.input.mouse.click(false)
machine.scheduler.run(15000000)
mac.check("expected_reinsert1.png")

-- --- reinsert Office System 1 -> boot_remount writes the boot tracks, finishing ---
machine.floppy.drive[0].insert("../../data/Lisa/LisaOfficeSystem-3.1/LOS-3.1-1.image")
machine.scheduler.run(4000000)
machine.input.mouse.move(604, 118, "global")
machine.scheduler.run(3000000)
machine.input.mouse.click(true)
machine.scheduler.run(600000)
machine.input.mouse.click(false)
machine.scheduler.run(20000000)
-- Install complete: back at the Install/Repair menu with the ProFile as the startup
-- disk ("the disk attached to the parallel connector").
mac.check("expected_installed.png")

-- === Reboot off the installed ProFile and cleanly power off ==================
-- The install ran from the floppy, so the running OS's boot volume is the floppy,
-- not the ProFile — pressing power-off here would be a no-op (the floppy-booted
-- installer ignores the COPS $FB switch).  To leave the ProFile cleanly unmounted
-- we must run the OS FROM it: eject the boot floppy and power-cycle with
-- machine.restart — the just-installed ProFile (delta and all) stays attached,
-- since a power cycle tears nothing down, no save-and-reattach choreography —
-- then seed the
-- parameter memory so the ROM auto-boots the ProFile with no floppy — exactly
-- suite-lisa's lisa-los31-profile row.
--
-- BootVol=2, a valid checksum, and the installer's device table -- i.e. what
-- LOS itself would have left in PRAM had it shut down cleanly.  That third
-- argument is load-bearing HERE and nowhere else: this volume has been
-- installed onto but has not yet been cleanly powered off (that happens at the
-- end of this very row), so its on-disk MDDF snapshot is not usable and the
-- rebuild-from-disk path has nothing to restore.  Booting with only a
-- fresh-battery PRAM stops at error 10738 -- ProFile not found.
--
-- suite-lisa's lisa-los31-profile row is the other case and takes the other
-- posture: its volume WAS cleanly shut down, so pram_init(2, false) is right
-- there and the OS rebuilds from the snapshot.
machine.floppy.drive[0].eject()
machine.restart()
assert(machine.disk.pram_init(2, true, true), "pram_init failed")

-- Boot to the clean Office System desktop (menu bar + Preferences / Wastebasket /
-- Clipboard / Disk icons).  This used to arrive at a "clock not set" note that the
-- row dismissed by warping onto OK and clicking; the COPS clock powers up at
-- 1 January 1984 now and the note does not appear.
mac.run_until_match("expected_desktop.png", 112000000, 5000000)
mac.check("expected_desktop.png")

-- Press the soft power-off switch.  LOS catches the COPS $FB, runs its orderly
-- FS_Shutdown (boot volume MDDF mountinfo := unmounted), and the screen blanks as
-- the machine powers off.  After this the saved image cold-boots clean (no
-- "startup disk was in use" scavenge).
machine.cops.power.off()
mac.run_until_match("expected_poweroff.png", 40000000, 5000000)
mac.check("expected_poweroff.png")
-- Switched off as every soft-power machine is (system_power_off): the web
-- UI's status bar says "Powered off" and its Run button is Power on
assert(machine.powered_off, "after the Office System's power-off: machine.powered_off is false")
assert(machine.cops.power.state == "off", "the COPS's supply is not off")

-- Save the cleanly-unmounted, self-contained single-file image (flat 532-byte
-- blocks) as the bootable LOS-on-HD artifact (suite-lisa's lisa-los31-profile row consumes it).
assert(machine.disk.image.export(F"${vars.WORK_DIR}/lisa-los-installed.image"), "profile.save failed")
quit()
