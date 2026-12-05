-- Print from the Lisa Office System on Serial A: first into a host file
-- (machine.serial.a.output), then to the virtual ImageWriter.  See config.mk.
-- Screen coordinates are the Office System's 720x364 desktop; mouse.move
-- "global" steers the OS cursor there through the COPS warp
-- (docs/machines/lisa/cops.md).

-- Click at (x, y): place the cursor, press, release.
local function lclick(x, y)
    machine.input.mouse.move(x, y, "global")
    machine.scheduler.run(3000000)
    machine.input.mouse.click(true)
    machine.scheduler.run(800000)
    machine.input.mouse.click(false)
    machine.scheduler.run(800000)
end

-- Pull down the menu at title x `mx` and release on the item at (ix, iy).
local function menu_pick(mx, ix, iy)
    machine.input.mouse.move(mx, 8, "global")
    machine.scheduler.run(3000000)
    machine.input.mouse.click(true)
    machine.scheduler.run(3000000)
    machine.input.mouse.move(ix, iy, "global")
    machine.scheduler.run(3000000)
    machine.input.mouse.click(false)
end

machine.disk.insert(F"${vars.WORK_DIR}/profile.image")
assert(machine.disk.present == true, "ProFile should be attached")
assert(machine.disk.pram_init(2, false), "pram_init failed")

-- The first sink: a host file on the end of Serial A, a ready device on the
-- cable.  The printer starts unplugged.
assert(machine.printer.connection == "none", "the printer starts unplugged")
assert(machine.serial.a.device == nil, "Serial A has a device before one is plugged in")
local out = F"${vars.TEST_RESULTS_DIR}/serial-a.bin"
assert(machine.serial.a.output == nil, "Serial A has an output before one is set")
machine.serial.a.output = out
assert(machine.serial.a.output == out, "Serial A's output did not take")

-- Boot to the Office System desktop
machine.scheduler.run(112000000)

-- Disk icon -> File/Print "Open"
lclick(657, 340)
machine.scheduler.run(5000000)
menu_pick(100, 140, 83)
machine.scheduler.run(60000000)

-- Calculator -> File/Print "Open"
lclick(309, 62)
machine.scheduler.run(5000000)
menu_pick(100, 140, 83)
machine.scheduler.run(80000000)

-- Customize -> "Show Tape", then select the tape by dragging across it
menu_pick(310, 318, 83)
machine.scheduler.run(30000000)
machine.input.mouse.move(198, 44, "global")
machine.scheduler.run(3000000)
machine.input.mouse.click(true)
machine.scheduler.run(1000000)
machine.input.mouse.move(340, 60, "global")
machine.scheduler.run(4000000)
machine.input.mouse.click(false)
machine.scheduler.run(5000000)

-- File/Print -> "Print Current Tape Selection"
menu_pick(100, 170, 113)

-- --- Serial A into the file ----------------------------------------------
-- The driver streams the page at once; give it time to finish and settle
machine.scheduler.run(100000000)

local size = files.path_size(out)
echo(F"serial A: ${size} bytes in serial-a.bin, capture pending ${machine.serial.a.sent_pending}")
assert(size > 3000, "the file is too short to be a printed page")
assert(size == machine.serial.a.sent_pending, "the file and the channel's capture disagree")
-- The Office System driver resets the printer (CAN), selects its setup
-- (ESC E ...) and sends the page as bit-image bands (ESC F position,
-- ESC g graphics); the capture holds the same bytes as the file
local sent = machine.serial.a.sent()
assert(gs.contains(sent, '\\x18\\x18\\x18\\x18'), "no CAN reset from the driver")
assert(gs.contains(sent, '\\x1BE'), "no ESC E setup")
assert(gs.contains(sent, '\\x1BF'), "no ESC F head positioning")
assert(gs.contains(sent, '\\x1Bg'), "no ESC g graphics")

-- Detach the output: nothing on the cable now.  (No print is tried here:
-- the driver's "difficulty printing" state with nothing on the cable keeps
-- the next print from going out, and the deselected printer below covers a
-- print that cannot go out.)
machine.serial.a.output = nil
assert(machine.serial.a.output == nil, "Serial A's output did not close")

-- --- The ImageWriter II ----------------------------------------------------
machine.printer.connection = "serial-a"
assert(machine.serial.a.device == "imagewriter2", "the printer is not on Serial A")
assert(machine.printer.status == "status: idle", "the printer is not idle")
-- Keep each job's raw input beside its PDF
machine.printer.capture = true

-- The same print again; the job ends once the line has been quiet for the
-- idle timeout
menu_pick(100, 170, 113)
machine.scheduler.run(100000000)
echo(F"imagewriter: ${machine.printer.bytes} bytes, jobs ${machine.printer.jobs}, last ${machine.printer.last_job_pages} page(s), ${machine.printer.last_outcome}, pdf crc ${machine.printer.last_pdf_crc}")
assert(machine.printer.bytes > 3000, "too few bytes reached the printer")
assert(machine.printer.jobs == 1, "the print did not become one job")
assert(machine.printer.last_job_pages == 1, "the Calculator tape is one page")
assert(machine.printer.last_outcome == "ok", "the job did not finish cleanly")
-- The golden: the PDF is deterministic (graphics only, so fonts do not touch it)
assert(machine.printer.last_pdf_crc == 0xe5ef64ac, "the PDF differs from the golden")
assert(machine.printer.busy == false, "the job did not end on idle")
assert(machine.printer.status == "status: idle", "the printer is not idle after the job")
assert(files.path_size(F"${vars.TEST_RESULTS_DIR}/imagewriter2-00001-Print.pdf") == machine.printer.last_pdf_bytes, "the PDF is not in the print directory")
assert(files.path_size(F"${vars.TEST_RESULTS_DIR}/imagewriter2-00001.iw") > 3000, "the capture is not in the print directory")

-- Deselect the printer: DTR drops, and the same print cannot go out
machine.printer.selected = false
menu_pick(100, 170, 113)
machine.scheduler.run(100000000)
assert(machine.printer.jobs == 1, "a deselected printer printed")
assert(files.path_size(out) == size, "the closed file grew")

-- The machine is still alive after printing
assert(machine.cpu.sr < 0x2700, "the CPU is stuck with interrupts masked")

echo("PASS: lisa-imagewriter")
quit()
