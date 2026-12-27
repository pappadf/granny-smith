-- The spool-only LaserWriter (a PLATEN=0 build) finishes a print.
--
-- System 7.5 on a IIci, LaserWriter 8.1.1: the Chooser + Finder "Print
-- Window..." flow of appletalk-print-lw8, against a binary
-- without the interpreter.  The printer answers the driver's queries itself
-- (laserwriter_job.c, the spool-only printer) and keeps each job's PostScript
-- as a capture.  A pcapng capture of the whole flow goes to WORK_DIR, and
-- ../appletalk-print-spool/check.py rebuilds the PAP conversation from it
-- (see config.mk).

local mac = dofile("../lib/mac.lua")

machine.boot{model = "iici", ram = 16384, video_card = "builtin_rbv_video", rom = vars.ROM}
machine.scsi.bus.attach_hd("../../data/systems/system_7_5_0_77mb_mode32_24ac.img", 0)
machine.rtc.time = "2026-09-30T00:00:00"
machine.scheduler.run(400000000)

appletalk.printer.enabled = true
machine.scheduler.run(20000000)

if appletalk.printer.interpreter == true then
    mac.skip_test("appletalk-print-spool-lw8: the binary has the interpreter (PLATEN=1); this row is for spool-only builds")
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
machine.input.mouse.move(70, 114, "global")
machine.scheduler.run(4000000)
machine.input.mouse.click(false)
machine.scheduler.run(60000000)

-- The LaserWriter 8 driver icon in the left-hand list
machine.input.mouse.move(245, 220, "global")
mac.wait_cursor(20)
machine.input.mouse.click(true)
machine.input.mouse.click(false)
mac.wait_mouse_taken(100000000)
machine.scheduler.run(80000000)

-- The printer itself in the right-hand list
machine.input.mouse.move(420, 111, "global")
mac.wait_cursor(20)
machine.input.mouse.click(true)
machine.input.mouse.click(false)
mac.wait_mouse_taken(100000000)
machine.scheduler.run(150000000)

-- Close the Chooser; System 7 then advises "choose Page Setup..." -- OK it.
machine.input.mouse.move(101, 67, "global")
mac.wait_cursor(20)
machine.input.mouse.click(true)
machine.input.mouse.click(false)
mac.wait_mouse_taken(100000000)
machine.scheduler.run(40000000)
machine.input.mouse.move(437, 261, "global")
mac.wait_cursor(20)
machine.input.mouse.click(true)
machine.input.mouse.click(false)
mac.wait_mouse_taken(100000000)
machine.scheduler.run(60000000)

-- --- Open the volume window and print it ------------------------------------
-- Double-click the "Macintosh HD" icon
machine.input.mouse.move(600, 52, "global")
mac.wait_cursor(20)
machine.input.mouse.click(true)
machine.input.mouse.click(false)
mac.wait_mouse_taken(100000000)
machine.scheduler.run(300000)
machine.input.mouse.click(true)
machine.input.mouse.click(false)
mac.wait_mouse_taken(100000000)
machine.scheduler.run(80000000)

-- File -> Print Window...
machine.input.mouse.move(52, 9, "global")
mac.wait_cursor(20)
machine.input.mouse.click(true)
machine.scheduler.run(6000000)
machine.input.mouse.move(95, 268, "global")
machine.scheduler.run(3000000)
machine.input.mouse.click(false)
machine.scheduler.run(120000000)

-- The Print button of the LaserWriter 8.1.1 dialog
machine.input.mouse.move(520, 45, "global")
mac.wait_cursor(20)
machine.input.mouse.click(true)
machine.input.mouse.click(false)
mac.wait_mouse_taken(100000000)
local c0 = machine.scheduler.cycles
local hz = machine.scheduler.frequency

-- Run until the document is in, for at most 90 s of guest time, so a stall
-- reports its counters rather than hanging.
while appletalk.printer.documents == 0 and (machine.scheduler.cycles - c0) < 90 * hz do
    machine.scheduler.run(2000000)
end
-- Let the connection close and the printer go idle.
machine.scheduler.run(30000000)

appletalk.capture()
local st = appletalk.printer.stats
echo(F"printer: status='${appletalk.printer.status}' jobs=${st.jobs} aborts=${st.aborts} bytes=${st.bytes} captures=${st.captures} last_capture=${st.last_capture} documents=${appletalk.printer.documents} pages=${appletalk.printer.last_pages} outcome='${appletalk.printer.last_outcome}'")

-- The print finished: every job ran to its end and was captured, one of
-- them is the document, and the printer is idle.  The driver sends 2 jobs:
-- its opening queries (told it
-- talks to a spooler, it ends that job) and the document.
assert(appletalk.printer.status == "status: idle", "the printer is not idle after the job")
assert(st.aborts == 0, "a job was cut off")
assert(st.jobs == 2, "the driver did not send its 2 jobs to the end")
assert(st.captures == st.jobs, "a finished job was not captured")
assert(appletalk.printer.documents == 1, "the print is not one document")
assert(appletalk.printer.last_pages == 1, "the document is not one page")
assert(appletalk.printer.last_outcome == "ok", "the last job did not finish")
echo("appletalk-print-spool-lw8: done")
quit()
