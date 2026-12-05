-- Plus + MusicWorks 0.42 — boot the MFS floppy to the Finder, open
-- Samples/"Brandenburg #3" in MusicWorks, click PLAY, and golden-match a
-- window of the four-voice PWM music (see config.mk).
--
-- Double-clicks are two press/release pairs 200K instructions apart (~0.3 s
-- guest time, inside the default double-click interval). All coordinates are
-- Plus-screen absolute (512x342).
--
-- Regenerate the goldens by replacing the screen.match lines with
-- machine.screen.save and the sound stop/match pair with
--   machine.board.sound.capture.stop music.wav
-- then audition the WAV once before committing it.

-- Pin the RTC so the run is deterministic run-to-run. (The harness booted the
-- machine already — no machine.boot here, so the pin sticks.)
machine.rtc.time = 3000000000

-- Boot the 400K MFS floppy to the Finder desktop.
machine.scheduler.run(72000000)
machine.screen.match("finder.png")

-- Open "MusicWorks Disk" (icon at top right).
machine.input.mouse.move(465, 45)
machine.scheduler.run(2300000)
machine.input.mouse.click(true)
machine.scheduler.run(200000)
machine.input.mouse.click(false)
machine.scheduler.run(200000)
machine.input.mouse.click(true)
machine.scheduler.run(200000)
machine.input.mouse.click(false)
machine.scheduler.run(18000000)

-- Open the "Samples" folder inside the disk window.
machine.input.mouse.move(228, 90)
machine.scheduler.run(2300000)
machine.input.mouse.click(true)
machine.scheduler.run(200000)
machine.input.mouse.click(false)
machine.scheduler.run(200000)
machine.input.mouse.click(true)
machine.scheduler.run(200000)
machine.input.mouse.click(false)
machine.scheduler.run(18000000)
machine.screen.match("samples.png")

-- Open "Brandenburg #3" (first icon in the Samples window) — launches
-- MusicWorks from the same floppy and loads the document.
machine.input.mouse.move(103, 210)
machine.scheduler.run(2300000)
machine.input.mouse.click(true)
machine.scheduler.run(200000)
machine.input.mouse.click(false)
machine.scheduler.run(200000)
machine.input.mouse.click(true)
machine.scheduler.run(200000)
machine.input.mouse.click(false)
machine.scheduler.run(72000000)
machine.screen.match("musicworks-loaded.png")

-- Click PLAY. MusicWorks first spends ~4.5 s initializing its PWM buffers
-- (constant full-scale DC — silent through the AC-coupled speaker); the run
-- below skips past that so the golden is the music itself.
machine.input.mouse.move(310, 33)
machine.scheduler.run(2300000)
machine.input.mouse.click(true)
machine.scheduler.run(300000)
machine.input.mouse.click(false)
machine.scheduler.run(3500000)

-- Capture ~7.7 s of the music and compare sample-exactly.
machine.board.sound.capture.start()
machine.scheduler.run(5900000)
machine.board.sound.capture.stop()

assert(machine.board.sound.capture.frames == 167674, "unexpected capture length")
machine.board.sound.match("music.wav")

quit()
