-- LaserWriter print over AppleTalk with the platen interpreter.
--
-- Boot System 6.0.8 on a Plus, enable the emulated LaserWriter, and drive the
-- Chooser + Finder "Print Directory..." exactly as the gs-test-data capture was
-- produced (tmp/lab/step6.lua).  The bridge feeds each PAP data payload to a
-- platen job, answers the driver's PostScript queries from the job's own
-- output, and hands the finished PDF to the platform (--print-dir).  Assertions
-- read the object model, not pixels.
--
-- Skipped on a PLATEN=0 build (appletalk.printer.interpreter false): the bridge
-- is not compiled in, so there is nothing to exercise.

local mac = dofile("../lib/mac.lua")

machine.rtc.time = "2026-04-26T21:30:36"
machine.scheduler.run(30000000)
appletalk.printer.enabled = true

if appletalk.printer.interpreter == false then
    echo("SKIP: this headless binary has no PostScript interpreter (build with PLATEN=1)")
    quit()
end

assert(appletalk.printer.status == "status: idle", "printer is not idle before printing")
assert(appletalk.printer.documents == 0, "a document exists before any print")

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

-- File -> Print Directory..., then the Print button
local function press_print()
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
end

press_print()

-- Let the job stream, run, and finish; the driver splits it into query jobs
-- (PatchPrep, font list) and the document.  Poll until a document lands.
machine.scheduler.run(100000000)
machine.scheduler.run(200000000)
machine.scheduler.run(300000000)

echo(F"printer: documents=${appletalk.printer.documents} pages=${appletalk.printer.last_pages} outcome='${appletalk.printer.last_outcome}' status='${appletalk.printer.status}'")

-- The document printed: one page, clean outcome, and the printer is idle again.
assert(appletalk.printer.documents >= 1, "no document was produced")
assert(appletalk.printer.last_pages == 1, "the printed document is not one page")
assert(appletalk.printer.last_outcome == "ok", "the job did not finish cleanly")
assert(appletalk.printer.status == "status: idle", "the printer is not idle after the job")
-- And the counters saw it: every job ran to its end, none was cut off, and
-- the driver's PostScript arrived (appletalk.printer.stats).
assert(appletalk.printer.stats.jobs >= 1, "the finished job was not counted")
assert(appletalk.printer.stats.aborts == 0, "a job was counted as cut off")
assert(appletalk.printer.stats.bytes > 1000, "the job's PostScript was not counted")

-- A checkpoint saved in the middle of a job.  The printer is not in it, so
-- after the load nothing reads the rest of the job; the printer closes the
-- connection, and the Finder says that the directory could not be printed.
-- Return dismisses that, and the next print goes through -- which it cannot
-- while the driver still waits on the old connection.
local before = appletalk.printer.stats.bytes
press_print()
for _ = 1, 4000 do
    if appletalk.printer.stats.bytes > before then break end
    machine.scheduler.run(20000)
end
assert(appletalk.printer.stats.bytes > before, "the second job did not start")
assert(appletalk.printer.status ~= "status: idle", "the second job is over before the checkpoint")
local documents = appletalk.printer.documents
checkpoint.save(F"${vars.WORK_DIR}/printing.checkpoint")
checkpoint.load(F"${vars.WORK_DIR}/printing.checkpoint")
machine.scheduler.run(300000000)
assert(appletalk.printer.documents == documents, "the interrupted job printed")
machine.input.keyboard.press("return")
machine.scheduler.run(60000000)
press_print()
machine.scheduler.run(600000000)
assert(appletalk.printer.documents == documents + 1, "no print after a load in the middle of a job")

echo("done")
quit()
