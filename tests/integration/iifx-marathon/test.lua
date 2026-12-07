-- IIfx + Display Card 8•24 GC — System 6.0.8 "Marathon" image, 8 bpp.
--
-- The IIfx twin of tests/integration/iicx-marathon: same HD image, same
-- 8•24 GC card and video_mode PRAM seed, same Marathon v1.2 flow — boot to
-- the Finder desktop, double-click Marathon, run to the main menu, set the
-- Graphics preferences (High Resolution / 100% / 256 colors / Normal),
-- accept with OK, and Begin New Game through the "Arrival" cut scene into
-- live gameplay.  Every scene is pixel-exact against its reference.
--
-- Two IIfx-specific notes:
--  - Mac OS boots from the SCSI HD via the ordinary scripted machine.boot
--    dance (the older claim that the IIfx cannot disk-boot from script is
--    obsolete; the SCSI fixes from the A/UX work carry Mac OS too).
--  - The IIfx clock (40 MHz vs the IIcx's 16 MHz) executes ~2.5x the
--    instructions per real-time second, so every wait that tracks the
--    guest's real-time behaviour (menu ready, demo countdown, cut-scene
--    hand-off) is ~2.5x the IIcx budget.  The menu is ready by +160M after
--    the double-click and the self-running demo starts no earlier than
--    +260M — click at +180M, inside the window.

-- Pin the RTC so the boot is deterministic run-to-run.

local mac = dofile("../lib/mac.lua")

machine.boot{model = "iifx", ram = 16384, video_card = "824gc", video_mode = "gc_640x480_8bpp", rom = vars.ROM}
machine.rtc.time = 3000000000

machine.scsi.bus.attach_hd("../../data/apps/marathon_8_24gc.img", 0)
machine.scheduler.run(200000000)

-- The card that booted into slot $9 is the 8•24 GC at 640x480 8 bpp.
assert(machine.id == "iifx", "machine.id != iifx")
assert(machine.nubus.slot[9].card.name == "Macintosh Display Card 8•24 GC", "slot $9 card != 8•24 GC")
assert(machine.screen.source.width == 640, "screen width != 640")
assert(machine.screen.source.height == 480, "screen height != 480")
assert(machine.nubus.slot[9].card.framebuffer.depth == 8, "framebuffer not 8 bpp")

-- The 8-bpp Finder desktop with the Marathon folder window — pixel-exact.
machine.screen.match("finder-marathon-8bpp-640x480.png")

-- --- Launch Marathon by double-clicking its icon in the folder window --------
machine.input.mouse.move(237, 157, "global")
mac.wait_cursor(20)
machine.input.mouse.click(true)
machine.input.mouse.click(false)
mac.wait_mouse_taken(100000000)
machine.scheduler.run(1000000)
machine.input.mouse.click(true)
machine.input.mouse.click(false)
mac.wait_mouse_taken(100000000)

-- Run to the main menu (window [160M, 260M] — see header).
mac.run_until_match("marathon-menu-8bpp-640x480.png", 180000000, 5000000)
machine.screen.match("marathon-menu-8bpp-640x480.png")

-- --- Open PREFERENCES (left panel, bottom) -----------------------------------
-- Opening the dialog also stops the idle countdown to the self-running demo.
machine.input.mouse.move(170, 291, "global")
mac.wait_cursor(20)
machine.input.mouse.click(true)
machine.input.mouse.click(false)
mac.wait_mouse_taken(100000000)
mac.run_until_match("marathon-prefs-8bpp-640x480.png", 20000000, 5000000)
machine.screen.match("marathon-prefs-8bpp-640x480.png")

-- --- Set the Graphics popups (same coordinates as the IIcx test) -------------
-- Detail: Low Resolution -> High Resolution
machine.input.mouse.move(278, 132, "global")
mac.wait_cursor(20)
machine.input.mouse.click(true)
machine.scheduler.run(5000000)
machine.input.mouse.move(270, 116, "global")
machine.scheduler.run(3000000)
machine.input.mouse.click(false)
machine.scheduler.run(5000000)
-- Number of Colors: keep 256
machine.input.mouse.move(261, 179, "global")
mac.wait_cursor(20)
machine.input.mouse.click(true)
machine.scheduler.run(5000000)
machine.input.mouse.move(257, 179, "global")
machine.scheduler.run(3000000)
machine.input.mouse.click(false)
machine.scheduler.run(5000000)
-- Brightness: Dark -> Normal
machine.input.mouse.move(268, 202, "global")
mac.wait_cursor(20)
machine.input.mouse.click(true)
machine.scheduler.run(5000000)
machine.input.mouse.move(247, 217, "global")
machine.scheduler.run(3000000)
machine.input.mouse.click(false)
machine.scheduler.run(5000000)
-- Window Size: re-affirm 100%
machine.input.mouse.move(263, 155, "global")
mac.wait_cursor(20)
machine.input.mouse.click(true)
machine.scheduler.run(5000000)
machine.input.mouse.move(240, 155, "global")
machine.scheduler.run(3000000)
machine.input.mouse.click(false)
machine.scheduler.run(5000000)
machine.screen.match("marathon-prefs-set-8bpp-640x480.png")

-- --- OK: accept the dialog and return to the main menu -----------------------
machine.input.mouse.move(533, 410, "global")
mac.wait_cursor(20)
machine.input.mouse.click(true)
machine.input.mouse.click(false)
mac.wait_mouse_taken(100000000)
machine.scheduler.run(20000000)
assert(machine.nubus.slot[9].card.framebuffer.depth == 8, "depth changed away from 8 bpp at 256 colors")
machine.screen.match("marathon-menu-after-prefs-8bpp-640x480.png")

-- --- BEGIN NEW GAME ----------------------------------------------------------
machine.input.mouse.move(315, 161, "global")
mac.wait_cursor(20)
machine.input.mouse.click(true)
machine.input.mouse.click(false)
mac.wait_mouse_taken(100000000)

-- +125M (~12.5 s at 40 MHz): the "Arrival" cut scene — pixel-exact.
mac.run_until_match("marathon-arrival-8bpp-640x480.png", 125000000, 5000000)
machine.screen.match("marathon-arrival-8bpp-640x480.png")

-- +125M more (~25 s after the click): live gameplay with the full HUD.
mac.run_until_match("marathon-game-8bpp-640x480.png", 125000000, 5000000)
machine.screen.match("marathon-game-8bpp-640x480.png")

quit()
