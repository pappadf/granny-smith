-- IIcx + Display Card 8•24 GC — System 6.0.8 "Marathon" image, 8 bpp.
--
-- The video_mode seed writes the slot PRAM so the GC decl-ROM driver boots the
-- screen at 640×480 8 bpp; the machine boots System 6.0.8 from the marathon HD
-- image to a Finder desktop with the "Marathon ƒ" folder window open, then
-- double-clicks Marathon v1.2 and runs it to its main menu, opens PREFERENCES,
-- sets the Graphics options (High Resolution / 100% / 256 colors / Normal),
-- accepts with OK, and starts a new game — through the "Arrival" cut scene into
-- live gameplay.  Every scene is pixel-exact against its reference.
--
-- (256 colors is Marathon 1.2's supported depth at 640×480.  Selecting
-- "Thousands" instead drives the 8•24 GC into its double-wide 16-bpp mode, which
-- Marathon — spec'd only for 8-bit 640×480 — mishandles into a heap-corruption
-- bomb; that is faithful hardware behaviour, and is deliberately NOT exercised
-- here.)

-- Pin the RTC so the boot is deterministic run-to-run.
local mac = dofile("../lib/mac.lua")


machine.boot{model = "iicx", ram = 8192, video_card = "824gc", video_mode = "gc_640x480_8bpp", rom = vars.ROM}
machine.rtc.time = 3000000000

machine.scsi.bus.attach_hd("../../data/apps/marathon_8_24gc.img", 0)
machine.scheduler.run(200000000)

-- The card that booted into the IIcx video slot ($9) is the 8•24 GC at
-- 640×480 8 bpp.
assert(machine.nubus.slot[9].card.name == "Macintosh Display Card 8•24 GC", "slot $9 card != 8•24 GC")
assert(machine.screen.source.width == 640, "screen width != 640")
assert(machine.screen.source.height == 480, "screen height != 480")
assert(machine.nubus.slot[9].card.framebuffer.depth == 8, "framebuffer not 8 bpp")

-- The 8-bpp Finder desktop with the Marathon folder window — pixel-exact.
mac.check("finder-marathon-8bpp-640x480.png")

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

-- Run to the main menu.  TIMING IS A WINDOW, not just a minimum: the menu is
-- fully drawn by +75M instructions after the double-click, and Marathon starts
-- its self-running demo (fade to in-game "Arrival" gameplay) between +100M and
-- +125M — so match at +85M, mid-window.  If this run budget is ever changed,
-- it must stay inside [75M, 100M].
machine.scheduler.run(85000000)

-- The Marathon main menu (Begin New Game / network / film panels, © 1994
-- Bungie footer) — pixel-exact.
mac.check("marathon-menu-8bpp-640x480.png")

-- --- Open PREFERENCES (left panel, bottom) -----------------------------------
-- Opening the dialog also stops the idle countdown to the self-running demo,
-- so timing is no longer a window from here on.
machine.input.mouse.move(170, 291, "global")
mac.wait_cursor(20)
machine.input.mouse.click(true)
machine.input.mouse.click(false)
mac.wait_mouse_taken(100000000)
machine.scheduler.run(20000000)
-- The Preferences dialog as it opens: Detail "Low Resolution", Window Size
-- "100%", Number of Colors "256", Brightness "Dark" — pixel-exact.
mac.check("marathon-prefs-8bpp-640x480.png")

-- --- Background Music ON (checkbox, left of "Background Music") ---------------
machine.input.mouse.move(95, 313, "global")
mac.wait_cursor(20)
machine.input.mouse.click(true)
machine.input.mouse.click(false)
mac.wait_mouse_taken(100000000)
machine.scheduler.run(5000000)

-- --- Set the Graphics popups -------------------------------------------------
-- Popup menus: press-and-hold on the control (the menu opens with the checked
-- item under the cursor), glide to the item, release.  Item coordinates were
-- read off open-menu screenshots and are only valid in THIS order (a popup
-- positions itself by the currently-checked item).
-- Detail: Low Resolution -> High Resolution
machine.input.mouse.move(278, 132, "global")
mac.wait_cursor(20)
machine.input.mouse.click(true)
machine.scheduler.run(5000000)
machine.input.mouse.move(270, 116, "global")
machine.scheduler.run(3000000)
machine.input.mouse.click(false)
machine.scheduler.run(5000000)
-- Number of Colors: keep 256 (the checked item is already under the cursor when
-- the popup opens; releasing on it exercises the popup without changing depth).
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
-- Window Size: re-affirm 100% (already the value; exercises the popup)
machine.input.mouse.move(263, 155, "global")
mac.wait_cursor(20)
machine.input.mouse.click(true)
machine.scheduler.run(5000000)
machine.input.mouse.move(240, 155, "global")
machine.scheduler.run(3000000)
machine.input.mouse.click(false)
machine.scheduler.run(5000000)
-- All set: High Resolution / 100% / 256 colors / Normal — pixel-exact.

-- All settings applied: High Resolution / 100% / 256 colors / Normal, and
-- Background Music now ON. Folded in from iicx-marathon, which was deleted
-- as fully subsumed by this test — this was its one assertion that
-- had no counterpart here, so it moves rather than disappearing. The
-- golden differs from iicx-marathon's by the Background Music checkbox.
mac.check("marathon-prefs-set-8bpp-640x480.png")

-- --- OK: accept the dialog and return to the main menu -----------------------
machine.input.mouse.move(533, 410, "global")
mac.wait_cursor(20)
machine.input.mouse.click(true)
machine.input.mouse.click(false)
mac.wait_mouse_taken(100000000)
machine.scheduler.run(20000000)
-- At 256 colors the mode does not change (stays 8 bpp) and no error is raised;
-- we are back at the main menu.
assert(machine.nubus.slot[9].card.framebuffer.depth == 8, "depth changed away from 8 bpp at 256 colors")
assert(machine.memory.peek.w(0xaf0) ~= 0x19, "unexpected out-of-memory bomb at 256 colors")
mac.check("marathon-menu-after-prefs-8bpp-640x480.png")

-- --- BEGIN NEW GAME ----------------------------------------------------------
-- The top button of the centre panel.  Starts the "Arrival" intro cut scene,
-- which then hands off to live gameplay.
machine.input.mouse.move(315, 161, "global")
mac.wait_cursor(20)
machine.input.mouse.click(true)
machine.input.mouse.click(false)
mac.wait_mouse_taken(100000000)

-- +50M: Arrival cut scene.  (The test image's boot blocks set a 1 MB system
-- heap — bbSysHeapSize at HFS-partition offset $86 — so QuickTime's software
-- synth can load its instruments; with the stock 128 KB floor the instrument
-- fetch fails with a swallowed memFullErr and the song is silent.  See
-- the Marathon music investigation notes for the full root cause.)
mac.run_until_match("marathon-arrival-8bpp-640x480.png", 50000000, 5000000)
mac.check("marathon-arrival-8bpp-640x480.png")

-- --- The level song starts during the cut-scene -> gameplay hand-off ----------
-- Music begins ~+110M after the Begin click; capture +50M..+140M.  We send no
-- input, so any ASC signal here is the background music, not effects.
machine.sound.capture.start()
machine.scheduler.run(90000000)
machine.sound.capture.stop()
-- The ASC's chip registers moved to machine.sound.asc when the five sound
-- engines were put behind one machine.sound contract: mode and the FIFO
-- counters are ASC internals, not something a Plus or an AWACS machine has.
assert(machine.sound.asc.mode == 1, "ASC not in FIFO mode during hand-off")
assert(machine.sound.capture.peak > 4000, "no in-game background music (capture.peak at silence floor)")

-- --- Gameplay: instrument loading pushes the HUD to ~+215M after Begin --------
-- The world view has a blinking light with an ~8M-instruction period (about
-- 4M matching / 4M not); +176.5M total lands mid-window on the reference frame
-- (matching +175M..+179M, measured 2026-10 once an aborted ADB register Talk
-- stopped making the mouse answer the next poll -- that extra report put the
-- window ~2.5M later; the frame itself is unchanged).
mac.run_until_match("marathon-game-8bpp-640x480.png", 86500000, 5000000)
mac.check("marathon-game-8bpp-640x480.png")

quit()
