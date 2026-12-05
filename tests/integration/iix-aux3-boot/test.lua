-- IIx A/UX 3.0.1 HD Boot.
--
-- Boots the IIx from a pre-installed A/UX 3.0.1 HD image, logs in as root,
-- opens a CommandShell, and runs `ls` — verifying the full boot-to-shell path.

-- Pin the wall clock so screenshot comparisons are reproducible. The seed
-- is inherited from this row's SE/30 origin, where it used to panic with
-- "Sorry, a system error occurred." before the slot-deassert fix (commit
-- db03c13); it is kept so the two hosts stay comparable.
local mac = dofile("../lib/mac.lua")

machine.rtc.time = "2026-04-26T21:30:36"

-- The Universal ROM's boot-drive-discovery wait needs no bypass: the
-- machine's PRAM already disables it (it used to take a KeyMap poke here).
machine.scheduler.run(42000000)

-- Boot to the A/UX login window (~692M instructions).  A/UX is interrupt-
-- driven: the kernel sleeps for each disk read and is woken by the SCSI DRQ
-- "data ready" interrupt, which the NCR 5380 model raises autonomously from
-- the scheduler (scsi.c scsi_drq_service) so a STOP-halted kernel resumes.
-- Run in chunks so the per-frame VBL heartbeat is injected across the boot.
--
-- The first chunk is budget-pinned against an A/UX-internal race in the
-- CommandShell launch: at some boot phases the DA installs its menus but
-- defers its window until the next keyboard event reaches its pty.  The
-- boot-chime producer (the ASC now really renders the chime,
-- adding sample-rate scheduler events during the mode-2 window) shifted the
-- phase into the slow arm; 248M re-pinned it to the fast arm with every
-- golden unchanged.  If a future timing change trips shell.png again, nudge
-- this chunk ±a few M instructions — or, if the interaction still completes,
-- regenerate the goldens (see below).
machine.scheduler.run(248000000)
machine.scheduler.run(200000000)
machine.scheduler.run(200000000)

-- enter user "root"
machine.input.keyboard.press(0x0F)
machine.input.keyboard.press(0x1F)
machine.input.keyboard.press(0x1F)
machine.input.keyboard.press(0x11)
machine.input.keyboard.press("return")

-- enter empty password
machine.input.keyboard.press("return")

-- 110M, not 100M: since the VIA stopped completing ADB shift-outs on its own
-- timer (issue #122 — the transceiver clocks them, as on the hardware), the
-- login's ADB traffic takes its real time and the Finder is still showing
-- the watch cursor at 100M.  shell.png's clock moved 21:33:47 -> 21:33:49
-- for the same reason; the listing is unchanged.
machine.scheduler.run(110000000)

mac.check("desktop.png")

-- open the Apple menu and select the CommandShell desk accessory
machine.input.mouse.move(20, 10, "aux")
machine.scheduler.run(15000000)
machine.input.mouse.click(true)
machine.scheduler.run(15000000)
machine.input.mouse.move(20, 110, "aux")
machine.scheduler.run(15000000)
machine.input.mouse.click(false)
machine.scheduler.run(20000000)

-- The command shell should now be open.  Goldens regenerated 2026-07-17: the
-- fractional-CPI scheduler change fixed a frame-budget wrap on STOP'd-CPU
-- tails (the old code could silently run a "frame" on to the next stop event
-- with no VBL injection), which shifted the VBL cadence around A/UX idle.
-- Under the fixed cadence the CommandShell interaction now completes inside
-- the budgets: shell.png shows the opened window with the login banner
-- (previously it pinned the Apple menu still open, window deferred), and
-- ls.png shows the executed listing.
mac.check("shell.png")

-- enter command "ls"
machine.input.keyboard.press(0x25)
machine.input.keyboard.press(0x01)
machine.input.keyboard.press("return")

machine.scheduler.run(20000000)

-- The shell should have run `ls` and printed a directory listing
mac.check("ls.png")

mac.report_row("A/UX 3.0.1", "jmfb", "hd-boot login shell")
quit()
