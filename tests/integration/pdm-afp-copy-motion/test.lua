-- pm6100 + Mac OS 8.1: an AFP copy while the mouse moves.
--
--   1. Boot 8.1 from the prepared image to the Finder; dismiss the image's
--      dirty-shutdown notice and the Energy Saver first-boot message (both
--      close on Return, as tnt-voodoo2-glide does).
--   2. Apple menu -> Chooser -> AppleShare (AppleTalk is already active on
--      this image) -> "Shared Folders" -> Guest -> the one volume -> OK ->
--      close the Chooser: "Shared" is mounted.
--   3. Open it and drag payload.image to a free spot on the desktop.
--   4. While the Finder copies: real ADB mouse motion (the default routing
--      mode -- Cuda autopoll packets, the half of the trigger "global"
--      warps do not produce) every 2.5 M instructions, and Ticks must move
--      between rounds.  A 6100 retires ~1 M instructions per tick, so a
--      5 M round that gains fewer than 2 ticks is the Ticks freeze.
--   5. Drag the copy back to the volume, replacing the original, with the
--      same motion.
--
-- Only each copy's completion is asserted, not a golden: the icon layout
-- of the copied file is the Finder's business, and the Extensions window
-- the image leaves open makes the desktop a poor golden.

local mac = dofile("../lib/mac.lua")

local img = F"${vars.WORK_DIR}/macos81.img"
local payload_size = files.path_size(F"${vars.WORK_DIR}/share/payload.image")
if mac.have_media(img) then

machine.boot{model = "pm6100", ram = 24576, rom = vars.ROM}
machine.board.amic.rtc.time = "2026-04-26T21:30:36"
machine.board.amic.scsi[0].bus.attach_hd(img, 0)
machine.board.amic.rtc.pram.boot_device = 0
assert(appletalk.afp.volumes.add("Shared", F"${vars.WORK_DIR}/share").path == F"${vars.WORK_DIR}/share", "share not registered")

-- --- 1. Boot to the Finder ---------------------------------------------------
machine.scheduler.run(3500000000)
assert(machine.debug.mac.globals.read("BootDrive") == 0x8023, "BootDrive not set (driver match / mount failed)")
assert(machine.debug.mac.globals.read("DSErrCode") == 0, "system error during startup")
-- (Fixed budgets, not settle(): the Finder is still starting up behind a
-- desktop that holds still, and the notices come up inside them.)
machine.input.keyboard.press(0x24)
machine.scheduler.run(300000000)
machine.input.keyboard.press(0x24)
machine.scheduler.run(300000000)

-- --- 2. Chooser -> AppleShare -> mount -----------------------------------------
-- Apple menu (press, drag to Chooser, release).
machine.input.mouse.move(50, 50, "global")
machine.scheduler.run(20000000)
machine.input.mouse.move(12, 8, "global")
machine.scheduler.run(20000000)
machine.input.mouse.click(true)
machine.scheduler.run(30000000)
machine.input.mouse.move(73, 140, "global")
machine.scheduler.run(30000000)
machine.input.mouse.click(false)
machine.scheduler.run(150000000)
-- AppleShare: the NBP lookup lists the emulated server.
machine.input.mouse.move(148, 110, "global")
machine.scheduler.run(20000000)
machine.input.mouse.click(true)
machine.input.mouse.click(false)
mac.wait_mouse_taken(100000000)
machine.scheduler.run(200000000)
-- Double-click "Shared Folders" -> the login dialog.
machine.input.mouse.move(380, 112, "global")
machine.scheduler.run(20000000)
machine.input.mouse.click(true)
machine.input.mouse.click(false)
mac.wait_mouse_taken(100000000)
machine.scheduler.run(3000000)
machine.input.mouse.click(true)
machine.input.mouse.click(false)
mac.wait_mouse_taken(100000000)
machine.scheduler.run(150000000)
-- Guest -> OK: FPLogin, and the volume list.
machine.input.mouse.move(454, 306, "global")
machine.scheduler.run(20000000)
machine.input.mouse.click(true)
machine.input.mouse.click(false)
mac.wait_mouse_taken(100000000)
machine.scheduler.run(150000000)
assert(appletalk.afp.sessions.count == 1, "expected exactly one ASP session after the login")
-- The one volume is preselected: OK mounts it.
machine.input.mouse.move(399, 306, "global")
machine.scheduler.run(20000000)
machine.input.mouse.click(true)
machine.input.mouse.click(false)
mac.wait_mouse_taken(100000000)
machine.scheduler.run(150000000)
assert(appletalk.afp.volumes["Shared"].sessions_using == 1, "the mount is not counted on the volume")
-- Close the Chooser.
machine.input.mouse.move(95, 66, "global")
machine.scheduler.run(20000000)
machine.input.mouse.click(true)
machine.input.mouse.click(false)
mac.wait_mouse_taken(100000000)
machine.scheduler.run(100000000)

-- --- 3. Open the volume, drag the payload to the desktop ---------------------
machine.input.mouse.move(591, 112, "global")
machine.scheduler.run(20000000)
machine.input.mouse.click(true)
machine.input.mouse.click(false)
mac.wait_mouse_taken(100000000)
machine.scheduler.run(3000000)
machine.input.mouse.click(true)
machine.input.mouse.click(false)
mac.wait_mouse_taken(100000000)
machine.scheduler.run(150000000)
assert(appletalk.afp.volumes["Shared"].cnid_count == 2, "the payload was not listed")
local bytes0 = appletalk.afp.stats.bytes_read
-- The Finder centres the icon over its name: payload.image's sits at
-- (47,88) in the new window (a longer name moves it right).
machine.input.mouse.move(47, 88, "global")
machine.scheduler.run(20000000)
machine.input.mouse.click(true)
machine.scheduler.run(5000000)
machine.input.mouse.move(120, 150, "global")
machine.scheduler.run(5000000)
machine.input.mouse.move(150, 250, "global")
machine.scheduler.run(5000000)
machine.input.mouse.move(120, 340, "global")
machine.scheduler.run(5000000)
machine.input.mouse.move(100, 380, "global")
machine.scheduler.run(5000000)
machine.input.mouse.click(false)
machine.scheduler.run(5000000)

-- --- 4. The copy, under real ADB mouse motion --------------------------------
-- Until every byte has been moved (`done` counts them), then 20 rounds more;
-- Ticks must gain at least 2 per 5 M-instruction round throughout.
local function under_motion(what, done)
    local round, tail = 0, 0
    while tail < 20 do
        assert(round < 400, F"the ${what} did not complete within 400 motion rounds (${done()} of ${payload_size} bytes)")
        local tb = machine.debug.mac.globals.read("Ticks")
        machine.input.mouse.move(330, 360)
        machine.scheduler.run(2500000)
        machine.input.mouse.move(360, 380)
        machine.scheduler.run(2500000)
        local ta = machine.debug.mac.globals.read("Ticks")
        assert(ta >= tb + 2, F"Ticks stalled at round ${round} of the ${what} (${tb:x} -> ${ta:x}) with ${done()} of ${payload_size} bytes moved")
        if done() >= payload_size then tail = tail + 1 end
        round = round + 1
    end
    echo(F"pdm-afp-copy-motion: ${what}, ${done()} bytes in ${round} motion rounds")
    assert(appletalk.afp.stats.open_forks == 0, "the copy left a fork open")
    assert(machine.debug.mac.globals.read("DSErrCode") == 0, "system error during the copy")
end
under_motion("copy from the share", function() return appletalk.afp.stats.bytes_read - bytes0 end)

-- --- 5. The other way: the copy goes back to the share -----------------------
-- Drag it from the desktop into the open Shared window and replace the
-- original.  The driver masks VIA1 for the wire time of every frame it
-- sends, so the mouse's packets wait for the host again and again.
machine.scheduler.run(100000000)
local wrote0 = appletalk.afp.stats.bytes_written
machine.input.mouse.move(588, 172, "global")
machine.scheduler.run(20000000)
machine.input.mouse.click(true)
machine.scheduler.run(5000000)
machine.input.mouse.move(450, 190, "global")
machine.scheduler.run(5000000)
machine.input.mouse.move(300, 200, "global")
machine.scheduler.run(5000000)
machine.input.mouse.move(250, 190, "global")
machine.scheduler.run(20000000)
machine.input.mouse.click(false)
machine.scheduler.run(150000000)
machine.input.keyboard.press(0x24)
machine.scheduler.run(5000000)
under_motion("copy to the share", function() return appletalk.afp.stats.bytes_written - wrote0 end)
mac.report_row("8.1", "ariel", "afp-copy adb-motion")
mac.report_perf("pdm-afp-copy-motion/copy", machine.scheduler.instr_count)

else
    echo("skip: pdm-afp-copy-motion/copy (tests/data/apps/quake_8_1_voodoo2.img not fetched -- gs-test-data extended media)")
end
quit()
