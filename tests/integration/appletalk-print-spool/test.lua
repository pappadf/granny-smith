-- The spool-only LaserWriter (a PLATEN=0 build) finishes a print.
--
-- System 6.0.8 on a Plus, LaserWriter 7.0: the Chooser + Finder "Print
-- Directory..." flow of appletalk-print, against a binary
-- without the interpreter.  The printer answers the driver's queries itself
-- (laserwriter_job.c, the spool-only printer) and keeps each job's PostScript
-- as a capture.  A pcapng capture of the whole flow goes to WORK_DIR, and
-- ../appletalk-print-spool/check.py rebuilds the PAP conversation from it
-- (see config.mk).

local mac = dofile("../lib/mac.lua")

machine.rtc.time = "2026-04-26T21:30:36"
machine.scheduler.run(30000000)
appletalk.printer.enabled = true

if appletalk.printer.interpreter == true then
    mac.skip_test("appletalk-print-spool: the binary has the interpreter (PLATEN=1); this row is for spool-only builds")
    quit()
end

assert(appletalk.printer.status == "status: idle", "printer is not idle before printing")
assert(appletalk.printer.capture == true, "a spool-only printer does not capture by default")
appletalk.capture(F"${vars.WORK_DIR}/atalk.pcapng")
assert(appletalk.capturing, "the capture did not start")

-- Apple menu -> Chooser
machine.input.mouse.move(25, 10)
machine.scheduler.run(2000000)
machine.input.mouse.click(true)
machine.scheduler.run(4000000)
machine.input.mouse.move(25, 123)
machine.scheduler.run(4000000)
machine.input.mouse.click(false)
machine.scheduler.run(60000000)

-- Click the LaserWriter icon in the device list
machine.input.mouse.move(165, 135)
machine.scheduler.run(2000000)
machine.input.mouse.click(true)
machine.input.mouse.click(false)
mac.wait_mouse_taken(100000000)
machine.scheduler.run(20000000)

-- "LaserWriter requires AppleTalk" -> OK
machine.input.mouse.move(187, 206)
machine.scheduler.run(2000000)
machine.input.mouse.click(true)
machine.input.mouse.click(false)
mac.wait_mouse_taken(100000000)
machine.scheduler.run(60000000)

-- Select the printer in the right-hand list
machine.input.mouse.move(300, 88)
machine.scheduler.run(2000000)
machine.input.mouse.click(true)
machine.input.mouse.click(false)
mac.wait_mouse_taken(100000000)
machine.scheduler.run(20000000)

-- Close the Chooser
machine.input.mouse.move(72, 47)
machine.scheduler.run(2000000)
machine.input.mouse.click(true)
machine.input.mouse.click(false)
mac.wait_mouse_taken(100000000)
machine.scheduler.run(40000000)

-- Double-click the Macintosh HD icon to open its window
machine.input.mouse.move(470, 52)
machine.scheduler.run(2000000)
machine.input.mouse.click(true)
machine.input.mouse.click(false)
mac.wait_mouse_taken(100000000)
machine.scheduler.run(80000)
machine.input.mouse.click(true)
machine.input.mouse.click(false)
mac.wait_mouse_taken(100000000)
machine.scheduler.run(40000000)

-- File -> Print Directory...
machine.input.mouse.move(53, 10)
machine.scheduler.run(2000000)
machine.input.mouse.click(true)
machine.scheduler.run(4000000)
machine.input.mouse.move(100, 203)
machine.scheduler.run(4000000)
machine.input.mouse.click(false)
machine.scheduler.run(60000000)

-- Print button
machine.input.mouse.move(452, 45)
machine.scheduler.run(2000000)
machine.input.mouse.click(true)
machine.input.mouse.click(false)
mac.wait_mouse_taken(100000000)

-- Let the job stream, run, and finish; the driver splits it into query jobs
-- (PatchPrep, font list) and the document.
machine.scheduler.run(100000000)
machine.scheduler.run(200000000)
machine.scheduler.run(300000000)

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
echo("appletalk-print-spool: done")
quit()
