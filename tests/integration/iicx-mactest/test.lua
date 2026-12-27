-- Integration test: IIcx MacTest Boot
-- Opens `Options > Test Selections` first, unchecks the two ADB
-- Communication sub-tests (Keyboard + Mouse), confirms the dialog
-- state via screen.match, presses OK, and then runs the full IIcx
-- MacTest floppy-test sequence.  The MacTest IIcx/IIci floppy suite
-- normally asks for the test disk after the floppy phase to run
-- the Keyboard / Mouse / RAM tests; disabling Keyboard + Mouse here
-- leaves only RAM in that phase while keeping the floppy phase
-- itself unaffected — so the per-phase screenshot baselines apply
-- through `floppy-test-success.png`.
--
-- See `tests/integration/iicx-mactest-options/test.lua` for the
-- investigation harness that established the Options-menu and DITL
-- checkbox coordinates used below.

-- Configure JMFB for 13" RGB at 8 bpp.  Equivalent to the explicit
-- video_sense + rtc.pram.poke pair used by iicx-video-modes.
local mac = dofile("../lib/mac.lua")

machine.boot{model = "iicx", ram = 4096, video_mode = "13in_rgb_8bpp", rom = vars.ROM, config = "{\"floppies\":{\"machine.floppy.drive[1]\":\"hd\"}}"}
machine.floppy.drive[0].insert("../../data/apps/MacTest-IIcx-IIci.image", true)

machine.serial.loopback = true
machine.scsi.bus.loopback = true

-- Boot past Happy Mac through splash screens to MacTest main UI.
machine.scheduler.run(200000000)

assert(machine.id == "iicx", "machine.id != iicx")
assert(machine.screen.source.width == 640, "screen.width != 640 (JMFB not seated?)")
assert(machine.screen.source.height == 480, "screen.height != 480")
assert(machine.rtc.pram.peek(0x48) == 0x83, "savedMode != 0x83 (8bpp)")
assert(machine.memory.peek.l(0xf9200208, "physical") == 0x98, "JMFB CLUTPBCR != 0x98 (8bpp)")
assert(machine.memory.peek.l(0xf920000c, "physical") == 0xa0, "JMFB RowWords != 0xa0 (640*8/8/8)")

machine.screen.match("main.png")

-- --- Open Options > Test Selections and uncheck ADB sub-tests --------------
-- Pull-down menu pattern: move + 4M, mousedown + 20M to draw the menu,
-- move to highlight item + 8M, mouseup + 100M to fire the action.  Menu
-- bar x-coords (verified empirically in iicx-mactest-options): Options
-- title sits at x~115.  "Test Selections..." is the first item at y~28.
machine.input.mouse.move(115, 10, "global")
mac.wait_cursor(20)
machine.input.mouse.click(true)
machine.scheduler.run(20000000)

machine.input.mouse.move(115, 28, "global")
machine.scheduler.run(8000000)

machine.input.mouse.click(false)
machine.scheduler.run(100000000)
-- Extra settle so the dialog finishes painting.  Sized for the corrected
-- VBL cadence (scheduler 023b253): at 60 M the first checkbox click was
-- still swallowed.
machine.scheduler.run(160000000)

-- Prime click: the first mouse click after this dialog opens is swallowed
-- under E-clock-synced ADB (the dialog consumes it on focus); a throwaway
-- click on empty dialog area absorbs it so the real checkbox clicks land.
machine.input.mouse.move(400, 90, "global")
mac.wait_cursor(20)
machine.input.mouse.click(true)
machine.input.mouse.click(false)
mac.wait_mouse_taken(100000000)
machine.scheduler.run(10000000)

-- Uncheck "Keyboard" — ADB Communication checkbox column, y=305.
machine.input.mouse.move(130, 305, "global")
mac.wait_cursor(20)
machine.input.mouse.click(true)
machine.input.mouse.click(false)
mac.wait_mouse_taken(100000000)
machine.scheduler.run(10000000)

-- Uncheck "Mouse" — directly below Keyboard at y=325.
machine.input.mouse.move(130, 325, "global")
mac.wait_cursor(20)
machine.input.mouse.click(true)
machine.input.mouse.click(false)
mac.wait_mouse_taken(100000000)
machine.scheduler.run(10000000)

-- Verify both ADB items are now unchecked.  This baseline was captured
-- by `tests/integration/iicx-mactest-options/test.lua` after the
-- same two clicks at the same coordinates — so a mismatch here means
-- the dialog DITL layout drifted or one of the clicks landed off the
-- checkbox row.
machine.screen.match("test-selections-adb-unchecked.png")

-- Click OK to commit and close the dialog.
--
-- Coordinate provenance: the OK button is DITL item 1 at LOCAL rect
-- (top=293, left=470, bottom=318, right=530).  The dialog's contRgn
-- (handle in WindowRec+118 → region at $000482F0) places the dialog
-- content origin at GLOBAL (top=81, left=47), so the OK hit-rect in
-- global coords is (374, 517, 399, 577).  Clicking at (560, 385)
-- lands inside this rect — ModalDialog returns itemHit=1 and the
-- OK-button handler at $00034C14 commits and closes the dialog
-- normally.
--
-- Earlier iterations of this test used the visual centre of the
-- rendered OK glyph (~542, 372) and the dialog refused to dismiss.
-- Cause: that y-coord is 2 pixels ABOVE the actual button rect.  The
-- click hit DITL item 24 (an enabled "dummy" user-item that sits
-- just above the OK/Cancel row) whose handler intentionally returns
-- 0 → the modal loop re-enters.  Use the rect-derived coords below,
-- not the rendered-glyph centre, when targeting Mac OS dialog
-- buttons in tests.
machine.input.mouse.move(560, 385, "global")
mac.wait_cursor(20)
machine.input.mouse.click(true)
machine.input.mouse.click(false)
mac.wait_mouse_taken(100000000)
machine.scheduler.run(60000000)

-- --- Continue with the normal MacTest flow ---------------------------------
-- Click Start (button center ~(188, 153)) — same coords as iicx-mactest.
machine.input.mouse.move(188, 153, "global")
mac.wait_cursor(20)
machine.input.mouse.click(true)
machine.input.mouse.click(false)
mac.wait_mouse_taken(100000000)
machine.scheduler.run(35000000)

-- VIA -> ASC -> clock/PRAM -> SCSI tests run, then MacTest asks for the
-- first blank 800K diskette (a modal wait, so overshooting is harmless).
mac.run_until_match("insert-800k-internal.png", 140000000, 5000000)
machine.screen.match("insert-800k-internal.png")

files.create(F"${vars.WORK_DIR}/blank800-int.dsk", "floppy", "800K")
machine.floppy.drive[0].insert(F"${vars.WORK_DIR}/blank800-int.dsk")
machine.scheduler.run(10000000)

-- OK on the "insert disk" dialog (~454, 245).
machine.input.mouse.move(454, 245, "global")
mac.wait_cursor(20)
machine.input.mouse.click(true)
machine.input.mouse.click(false)
mac.wait_mouse_taken(100000000)
machine.scheduler.run(35000000)

mac.run_until_match("insert-1.4mb-internal.png", 265000000, 6000000)
machine.screen.match("insert-1.4mb-internal.png")

machine.input.mouse.click(false, "global")
files.create(F"${vars.WORK_DIR}/blankHD-int.dsk", "floppy", "1440K")
-- The first free drive, as machine.floppy.create picked.
if not machine.floppy.drive[0].present then
    machine.floppy.drive[0].insert(F"${vars.WORK_DIR}/blankHD-int.dsk")
else
    machine.floppy.drive[1].insert(F"${vars.WORK_DIR}/blankHD-int.dsk")
end
-- Move the cursor away then back to the OK button: it was parked on OK by
-- the previous step's click, so a same-spot move emits no ADB motion and
-- the click has no fresh position event to bind to under E-clock-synced
-- ADB. A real move makes the OK-click register.
machine.input.mouse.move(200, 150, "global")
mac.wait_cursor(20)
machine.input.mouse.move(454, 245, "global")
mac.wait_cursor(20)
machine.input.mouse.click(true)
machine.input.mouse.click(false)
mac.wait_mouse_taken(100000000)

machine.scheduler.run(35000000)
machine.scheduler.run(265000000)
-- Second OK-click for the 1.44 MB INTERNAL disk.  Under the unified frame-VBL
-- cadence the HD disk's read/verify keeps MacTest out of its modal click-poll
-- longer than the 800K case, so the first OK-click (above) lands during the
-- read window and is dropped; a follow-up click after the window registers and
-- starts the test.  (800K steps fit the poll window and need only one click.)
machine.input.mouse.move(454, 245, "global")
mac.wait_cursor(20)
machine.input.mouse.click(true)
machine.input.mouse.click(false)
mac.wait_mouse_taken(100000000)
machine.scheduler.run(35000000)
mac.run_until_match("insert-800k-external.png", 140000000, 5000000)
machine.screen.match("insert-800k-external.png")

machine.input.mouse.click(false, "global")
files.create(F"${vars.WORK_DIR}/blank800-ext.dsk", "floppy", "800K")
machine.floppy.drive[1].insert(F"${vars.WORK_DIR}/blank800-ext.dsk")
-- Settle wait BEFORE clicking OK.  On real hardware a user inserts the external
-- blank in response to this prompt and the OS detects it (drive light / diskEvt)
-- — completing the .Sony disk-in-place debounce — well before clicking OK.  The
-- debounce primes VIA1 Timer-2 for ~20 ms; if it fires while MacTest's external
-- seek-settle poll owns T2 (which polls the same one-shot at IPL 0), it steals
-- the flag permanently and the settle poll hangs.  Under E-clock-synced VIA
-- timing the seek phase is longer, so without this pause the debounce lands
-- inside the seek loop.  Letting it complete here (as a real user's pause would)
-- keeps it clear of the seek.  See
-- the IIcx MacTest external-floppy / VIA E-clock investigation notes
machine.scheduler.run(400000000)
-- Move away then back so the OK-click emits fresh ADB motion (the settle wait
-- above shifts the click phase, and a same-spot click can otherwise land in a
-- read window with its mouse-up dropped — leaving the next dialog's OK button
-- stuck hilited).  Same move-away-then-back pattern as the internal 1.4 MB step.
machine.input.mouse.move(200, 150, "global")
mac.wait_cursor(20)
machine.input.mouse.move(454, 245, "global")
mac.wait_cursor(20)
machine.input.mouse.click(true)
machine.input.mouse.click(false)
mac.wait_mouse_taken(100000000)

machine.scheduler.run(35000000)
machine.scheduler.run(265000000)
-- Redundant mouse-up: guarantees the button is released before the match even
-- if the click-false above landed in a read window and was dropped.
machine.input.mouse.click(false, "global")
-- The external 800K test needs ~1.1 G instructions under the honest VBL
-- cadence (it is paced by the .Sony driver's VBL polling); the next prompt
-- is a modal wait, so a generous budget is harmless.
mac.run_until_match("insert-1.4mb-external.png", 1200000000, 30000000)
machine.screen.match("insert-1.4mb-external.png")

machine.input.mouse.click(false, "global")
files.create(F"${vars.WORK_DIR}/blankHD-ext.dsk", "floppy", "1440K")
-- The first free drive, as machine.floppy.create picked.
if not machine.floppy.drive[0].present then
    machine.floppy.drive[0].insert(F"${vars.WORK_DIR}/blankHD-ext.dsk")
else
    machine.floppy.drive[1].insert(F"${vars.WORK_DIR}/blankHD-ext.dsk")
end
machine.floppy.drive[0].eject()
machine.floppy.drive[1].insert(F"${vars.WORK_DIR}/blankHD-ext.dsk", true)

machine.input.mouse.move(454, 245, "global")
mac.wait_cursor(20)
machine.input.mouse.click(true)
machine.input.mouse.click(false)
mac.wait_mouse_taken(100000000)

machine.scheduler.run(35000000)
machine.scheduler.run(265000000)
-- Second OK-click for the 1.44 MB EXTERNAL disk — same HD read-window timing as
-- the internal 1.44 MB step above; the first click lands too early under the
-- frame-VBL cadence, the follow-up click registers.
machine.input.mouse.move(454, 245, "global")
mac.wait_cursor(20)
machine.input.mouse.click(true)
machine.input.mouse.click(false)
mac.wait_mouse_taken(100000000)
machine.scheduler.run(35000000)
mac.run_until_match("floppy-test-success.png", 115000000, 5000000)
machine.screen.match("floppy-test-success.png")




-- --- Re-insert the MacTest disk to continue with remaining tests ----------
-- At this point MacTest has finished the floppy phase and is asking for
-- the original "MacTest IIcx/IIci" floppy to run the remaining tests.
-- In iicx-mactest the dialog continues into Keyboard + Mouse + RAM; we
-- disabled Keyboard and Mouse in the Options dialog earlier, so RAM is
-- all that's left.  fd0 was ejected during the External-HD swap so
-- inserting back there matches what a real user would do.
machine.input.mouse.click(false, "global")
machine.floppy.drive[0].insert("../../data/apps/MacTest-IIcx-IIci.image", true)

-- Click OK on the "Please insert the disk" dialog (same OK button
-- position as the earlier insert-disk dialogs at this dialog kind).
machine.input.mouse.move(454, 245, "global")
mac.wait_cursor(20)
machine.input.mouse.click(true)
machine.input.mouse.click(false)
mac.wait_mouse_taken(100000000)

-- Run for a while to let MacTest read the app disk, skip the
-- disabled Keyboard/Mouse phases, and reach the RAM-test "Testing
-- RAM1..." status display.
machine.scheduler.run(600000000)
machine.screen.save(F"${vars.WORK_DIR}/post-floppy-state.png")

-- Let the RAM test run.  On real IIcx hardware MacTest's RAM test
-- fills + verifies all 4 MB with several patterns (~4 min @ 16 MHz),
-- returns through the destroyed stack → bus error chain → double bus
-- error → CPU halt → GLU resets the machine → MacTest re-boots from
-- fd0 and shows a "Tests passed" success screen (reading the PRAM
-- flag it set before the destructive phase).  The sibling
-- `tests/integration/se30-mactest` test successfully drives the
-- SE/30 version of this floppy through the full sequence with
-- machine.scheduler.run 7B.
--
-- IIcx note (resolved 2026-05-14): an earlier session believed the
-- auto-reboot path "did not fire on IIcx" — the CPU sat in the ROM's
-- SCC error-dispatch loop at $40802EC0-$40803304, never updating
-- past "Testing RAM1...".  That was never a reset-path problem; it
-- was the emulator re-pinning MTemp/RawMouse/Mouse every millisecond
-- after a "global" move (a mechanism since removed), whose writes
-- overwrote the RAM-test verify patterns and tripped ROM POST's
-- pattern-mismatch error path.  A second, independent bug
-- had the ASC IRQ line wired to VIA2 CB1 without initialising CB1's
-- stored level, so its zero-init LOW meant the first ASC assertion
-- (active-low) produced no edge and MacTest reported a logic-board
-- failure; asc.c now drives CB1 to its idle HIGH in asc_set_via.
-- With both fixes the destructive phase completes, GLU resets the
-- machine, and MacTest re-boots to the "All selected tests have
-- passed" success screen.
machine.scheduler.run(4000000000)
machine.screen.save(F"${vars.WORK_DIR}/ram-running.png")

quit()
