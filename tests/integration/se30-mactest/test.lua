-- Integration test: SE/30 MacTest Boot
-- Boots SE/30 from MacTest SE/30 floppy disk (800K DiskCopy),
-- IMPORTANT: DON'T ADD LONGPOINTS TOO EARLY IN THE SCRIPT
-- AS THEY HAVE A SIGNIFICANT PERFORMANCE IMPACT

-- Enable external loopback cable emulation between SCC ports
machine.serial.loopback = true

-- Enable SCSI loopback test card before boot.
-- MacTest detects the card during startup and skips the SCSI warning dialog.
machine.scsi.bus.loopback = true

-- Boot past Happy Mac through splash screens
machine.scheduler.run(200000000)

-- Match the MacTest main screen
machine.screen.match("main.png")

-- Start the test
machine.input.mouse.move(100, 121, "global")
machine.scheduler.run(5000000)
machine.input.mouse.click(true)
machine.scheduler.run(5000000)
machine.input.mouse.click(false)
machine.scheduler.run(20000000)

-- We should be running the VIA tests now
machine.screen.match("via.png")

machine.scheduler.run(150000000)

-- The test now asks us to insert a 800K floppy
machine.screen.match("insert-800k-floppy.png")

-- Insert 800K floppy
files.create(F"${vars.WORK_DIR}/blank800.dsk", "floppy", "800K")
machine.floppy.drive[0].insert(F"${vars.WORK_DIR}/blank800.dsk")

-- Let it run a short bit - detect the floppy
machine.scheduler.run(10000000)

-- Click the OK button on the "insert floppy" dialog
machine.input.mouse.move(370, 185, "global")
machine.scheduler.run(5000000)
machine.input.mouse.click(true)
machine.scheduler.run(5000000)
machine.input.mouse.click(false)

-- The 800K test runs to about 280 M since the drive reports /READY only with a
-- disk in place and its motor up to speed (the Sony drive model shared by
-- every controller); it ran to about 250 M before.
machine.scheduler.run(300000000)

-- The test now asks us to insert a 1.4MB floppy
machine.screen.match("insert-1.4mb-floppy.png")

-- Insert 1.4MB HD floppy and click immediately (before .Sony VBL auto-mounts)
files.create(F"${vars.WORK_DIR}/blankHD.dsk", "floppy", "1440K")
-- The first free drive, as machine.floppy.create picked.
if not machine.floppy.drive[0].present then
    machine.floppy.drive[0].insert(F"${vars.WORK_DIR}/blankHD.dsk")
else
    machine.floppy.drive[1].insert(F"${vars.WORK_DIR}/blankHD.dsk")
end
machine.input.mouse.move(370, 185, "global")
machine.scheduler.run(5000000)
machine.input.mouse.click(true)
machine.scheduler.run(5000000)
machine.input.mouse.click(false)

machine.scheduler.run(100000000)

-- Screen should now say that floppy tests succeeded and prompt us to re-insert app disk
machine.screen.match("floppy-test-success.png")

-- Insert the original application disk
machine.floppy.drive[0].insert("../../data/apps/MacTest-SE30.image", true)

-- The destructive RAM test fills + verifies all 4 MB with multiple patterns
-- (~4 min at 16 MHz). After all passes, the test code returns through the
-- destroyed stack, triggers a double bus error, and the GLU resets the
-- machine automatically.
-- Budget: ~5B for the test + ~1B for the reboot + ~200M for MacTest reload.
machine.scheduler.run(7000000000)

-- After the reboot, MacTest should have reloaded from the floppy and reached
-- its main screen.  It reads the PRAM flag set before the test and knows the
-- memory test passed.
machine.screen.match("main-after-reboot.png")

quit()
