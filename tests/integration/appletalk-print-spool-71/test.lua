-- The spool-only LaserWriter (a PLATEN=0 build) finishes a print.
--
-- System 7.1 on a IIcx, LaserWriter 7.1.2: the Chooser + Finder "Print
-- Window..." flow of appletalk-print-71, against a binary
-- without the interpreter.  The printer answers the driver's queries itself
-- (laserwriter_job.c, the spool-only printer) and keeps each job's PostScript
-- as a capture.  A pcapng capture of the whole flow goes to WORK_DIR, and
-- ../appletalk-print-spool/check.py rebuilds the PAP conversation from it
-- (see config.mk).

local mac = dofile("../lib/mac.lua")

machine.boot{model = "iicx", ram = 8192, video_card = "display_card_24ac", video_mode = "rgb_640x480_8bpp", rom = vars.ROM}
machine.scsi.bus.attach_hd("../../data/systems/system_7_1_20mb_24ac_cd_32bit_gc.img", 0)
machine.rtc.time = "2026-04-26T21:30:36"
machine.scheduler.run(400000000)

appletalk.printer.enabled = true
machine.scheduler.run(20000000)

if appletalk.printer.interpreter == true then
    mac.skip_test("appletalk-print-spool-71: the binary has the interpreter (PLATEN=1); this row is for spool-only builds")
    quit()
end

assert(appletalk.printer.status == "status: idle", "printer is not idle before printing")
assert(appletalk.printer.capture == true, "a spool-only printer does not capture by default")
appletalk.capture(F"${vars.WORK_DIR}/atalk.pcapng")
assert(appletalk.capturing, "the capture did not start")

-- --- Chooser: pick the LaserWriter ------------------------------------------
-- Apple menu -> Chooser
machine.input.mouse.move(22, 9, "global")
mac.wait_cursor(20)
machine.input.mouse.click(true)
machine.scheduler.run(6000000)
machine.input.mouse.move(60, 114, "global")
machine.scheduler.run(6000000)
machine.input.mouse.click(false)
machine.scheduler.run(150000000)

-- The LaserWriter driver icon in the left-hand list
machine.input.mouse.move(242, 168, "global")
mac.wait_cursor(20)
machine.input.mouse.click(true)
machine.input.mouse.click(false)
mac.wait_mouse_taken(100000000)
machine.scheduler.run(120000000)

-- The printer itself in the right-hand list
machine.input.mouse.move(390, 113, "global")
mac.wait_cursor(20)
machine.input.mouse.click(true)
machine.input.mouse.click(false)
mac.wait_mouse_taken(100000000)
machine.scheduler.run(60000000)

-- Close the Chooser; System 7 then advises "choose Page Setup…" — OK it.
machine.input.mouse.move(105, 68, "global")
mac.wait_cursor(20)
machine.input.mouse.click(true)
machine.input.mouse.click(false)
mac.wait_mouse_taken(100000000)
machine.scheduler.run(60000000)
machine.input.mouse.move(437, 262, "global")
mac.wait_cursor(20)
machine.input.mouse.click(true)
machine.input.mouse.click(false)
mac.wait_mouse_taken(100000000)
machine.scheduler.run(80000000)

-- --- Open the volume window and print it ------------------------------------
-- Double-click the "Macintosh HD" icon
machine.input.mouse.move(597, 60, "global")
mac.wait_cursor(20)
machine.input.mouse.click(true)
machine.input.mouse.click(false)
mac.wait_mouse_taken(100000000)
machine.scheduler.run(100000)
machine.input.mouse.click(true)
machine.input.mouse.click(false)
mac.wait_mouse_taken(100000000)
machine.scheduler.run(120000000)

-- File -> Print Window…
machine.input.mouse.move(50, 9, "global")
mac.wait_cursor(20)
machine.input.mouse.click(true)
machine.scheduler.run(8000000)
machine.input.mouse.move(90, 267, "global")
machine.scheduler.run(6000000)
machine.input.mouse.click(false)
machine.scheduler.run(150000000)

-- The Print button of the LaserWriter 7.1.2 dialog
machine.input.mouse.move(515, 44, "global")
mac.wait_cursor(20)
machine.input.mouse.click(true)
machine.input.mouse.click(false)
mac.wait_mouse_taken(100000000)

-- Let the job stream, run and finish: the driver splits it into query jobs
-- and the document, and background printing hands it to PrintMonitor.
machine.scheduler.run(300000000)
machine.scheduler.run(300000000)
machine.scheduler.run(200000000)

appletalk.capture()
local st = appletalk.printer.stats
echo(F"printer: status='${appletalk.printer.status}' jobs=${st.jobs} aborts=${st.aborts} bytes=${st.bytes} captures=${st.captures} last_capture=${st.last_capture} documents=${appletalk.printer.documents} pages=${appletalk.printer.last_pages} outcome='${appletalk.printer.last_outcome}'")

-- The print finished: every job ran to its end and was captured, one of
-- them is the document, and the printer is idle.  The driver sends 4 jobs:
-- the PatchPrep query (with its
-- placeholder EOF), the PatchPrep upload, the font list query (with its
-- placeholder EOF) and the document.
assert(appletalk.printer.status == "status: idle", "the printer is not idle after the job")
assert(st.aborts == 0, "a job was cut off")
assert(st.jobs == 4, "the driver did not send its 4 jobs to the end")
assert(st.captures == st.jobs, "a finished job was not captured")
assert(appletalk.printer.documents == 1, "the print is not one document")
assert(appletalk.printer.last_pages == 1, "the document is not one page")
assert(appletalk.printer.last_outcome == "ok", "the last job did not finish")
echo("appletalk-print-spool-71: done")
quit()
