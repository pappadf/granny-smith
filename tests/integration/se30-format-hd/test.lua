-- Integration test: SE/30 Format Blank HD
-- Creates a blank 80 MB SCSI HD via hd create, attaches it,
-- boots System 7.0.1 from floppy, opens Apple HD SC Setup,
-- and verifies the drive is recognized.
--
-- Timing notes (from working e2e mouseDoubleClick):
--   - e2e uses 100ms hold + 100ms gap = ~1.6M cycles each at 16MHz
--   - 5M cycles between set-mouse --global and first click for VBL propagation
--   - Double-click: down 1.6M up 1.6M down 1.6M up — total ~300ms

-- Create a blank 80 MB hard disk image (exact HD80SC size, zero-filled)
local mac = dofile("../lib/mac.lua")

files.create(F"${vars.WORK_DIR}/blank80.img", "hd", "HD20SC")

-- Attach the blank image at SCSI ID 0
machine.scsi.bus.attach_hd(F"${vars.WORK_DIR}/blank80.img", 0)

-- Boot to Finder desktop (SE/30 with 8 MB RAM)
machine.scheduler.run(80000000)

machine.screen.match("desktop.png")

-- Double click the "Disk Tools" icon to open the floppy
machine.input.mouse.move(480, 55, "global")
mac.wait_cursor(20)
machine.input.mouse.click(true)
machine.input.mouse.click(false)
mac.wait_mouse_taken(100000000)
machine.scheduler.run(1000000)
machine.input.mouse.click(true)
machine.input.mouse.click(false)
mac.wait_mouse_taken(100000000)

-- Run a bit so that the floppy has time to open
machine.scheduler.run(50000000)

machine.screen.match("floppy.png")

-- Double-click Apple HD SC Setup icon in the Disk Tools window
machine.input.mouse.move(167, 83, "global")
mac.wait_cursor(20)
machine.input.mouse.click(true)
machine.input.mouse.click(false)
mac.wait_mouse_taken(100000000)
machine.scheduler.run(1000000)
machine.input.mouse.click(true)
machine.input.mouse.click(false)
mac.wait_mouse_taken(100000000)

-- Run a bit so that the Apple HD SC Setup app opens
machine.scheduler.run(50000000)

-- Verify Apple HD SC Setup recognizes the blank drive
machine.screen.match("ready.png")

-- Click "Initialize"
machine.input.mouse.move(167, 115, "global")
mac.wait_cursor(20)
machine.input.mouse.click(true)
machine.input.mouse.click(false)
mac.wait_mouse_taken(100000000)
machine.scheduler.run(5000000)

machine.input.mouse.move(360, 190, "global")
mac.wait_cursor(20)
machine.input.mouse.click(true)
machine.input.mouse.click(false)
mac.wait_mouse_taken(100000000)

machine.scheduler.run(500000000)

-- Click ok re. name
machine.input.mouse.move(200, 180, "global")
mac.wait_cursor(20)
machine.input.mouse.click(true)
machine.input.mouse.click(false)
mac.wait_mouse_taken(100000000)
machine.scheduler.run(50000000)

-- quit app
machine.input.mouse.move(167, 230, "global")
mac.wait_cursor(20)
machine.input.mouse.click(true)
machine.input.mouse.click(false)
mac.wait_mouse_taken(100000000)
machine.scheduler.run(5000000)

-- Shutdown computer
machine.input.mouse.move(250, 10, "global")
mac.wait_cursor(20)
machine.input.mouse.click(true)
machine.scheduler.run(1000000)
machine.input.mouse.move(250, 140, "global")
machine.scheduler.run(5000000)
machine.input.mouse.click(false)
machine.scheduler.run(50000000)

machine.screen.match("shutdown.png")

-- Export the formatted HD (base + delta) to a flat file, keyed on the device
-- that owns the image rather than a filename.
machine.scsi.bus.device[0].image.export(F"${vars.WORK_DIR}/downloaded.img")

quit()

