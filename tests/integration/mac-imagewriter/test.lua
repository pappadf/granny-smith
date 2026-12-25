-- A Mac Plus prints the Finder's Print Directory to the virtual ImageWriter
-- on the printer port.  See config.mk.  Screen coordinates are the Plus's
-- 512x342 desktop.

-- Click at (x, y)
local mac = dofile("../lib/mac.lua")

local function click(x, y)
    machine.input.mouse.move(x, y)
    machine.scheduler.run(2000000)
    machine.input.mouse.click(true)
    machine.input.mouse.click(false)
    mac.wait_mouse_taken(100000000)
end

-- File -> Print Directory..., then the quality radio button at x `q` and OK
local function print_directory(q)
    machine.input.mouse.move(53, 10)
    machine.scheduler.run(2000000)
    machine.input.mouse.click(true)
    machine.scheduler.run(4000000)
    machine.input.mouse.move(100, 203)
    machine.scheduler.run(4000000)
    machine.input.mouse.click(false)
    machine.scheduler.run(60000000)
    click(q, 81)
    machine.scheduler.run(4000000)
    click(448, 62)
end

machine.printer.connection = "serial-b"
assert(machine.serial.b.device == "imagewriter2", "the printer is not on the printer port")

machine.rtc.time = "2026-04-26T21:30:36"
machine.scheduler.run(30000000)

-- Apple menu -> Chooser
machine.input.mouse.move(25, 10)
machine.scheduler.run(2000000)
machine.input.mouse.click(true)
machine.scheduler.run(4000000)
machine.input.mouse.move(25, 123)
machine.scheduler.run(4000000)
machine.input.mouse.click(false)
machine.scheduler.run(60000000)

-- The ImageWriter driver; the printer port is selected by default
click(101, 145)
machine.scheduler.run(30000000)

-- Close the Chooser, open the disk's window
click(72, 47)
machine.scheduler.run(40000000)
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

-- Faster.  The status, polled through the job, goes from idle to printing
-- once and back to idle once (E5-03: the driver's status query used to read
-- as a job printing, then idle, then the real job printing again).
print_directory(227)
local states, last = {}, nil
for _ = 1, 200 do
    machine.scheduler.run(1000000)
    local st = machine.printer.status:match("^status: (%a+)")
    if st ~= last then
        states[#states + 1] = st
        last = st
    end
end
echo("faster: status " .. table.concat(states, " -> "))
local flips = 0
for i = 2, #states do
    if states[i] ~= states[i - 1] then
        flips = flips + 1
    end
end
assert(flips <= 2, "the status left printing and came back during one job: " .. table.concat(states, " -> "))
echo(F"faster: ${machine.printer.bytes} bytes, jobs ${machine.printer.jobs}, ${machine.printer.last_job_pages} page(s), ${machine.printer.last_outcome}, crc ${machine.printer.last_pdf_crc}")
assert(machine.printer.jobs == 1, "the Faster print did not become one document")
assert(machine.printer.last_job_pages == 1, "the directory listing is one page")
assert(machine.printer.last_outcome == "ok", "the Faster job did not finish cleanly")
assert(machine.printer.last_pdf_crc == 0x0f4f3a4e, "the Faster PDF differs from the golden")
assert(machine.printer.status == "status: idle", "the printer is not idle")

-- Best, deselected at the front panel once the job is under way
print_directory(127)
local n = 0
while machine.printer.busy == false and n < 400 do
    machine.scheduler.run(100000)
    n = n + 1
end
assert(machine.printer.busy, "the Best job did not start")
machine.printer.selected = false
machine.scheduler.run(100000000)
assert(machine.printer.busy, "a deselected printer finished its job")
assert(machine.printer.status == "status: deselected", "the printer does not say it is deselected")
assert(machine.printer.jobs == 1, "a deselected printer produced a document")
machine.printer.selected = true
machine.scheduler.run(200000000)
echo(F"best: ${machine.printer.bytes} bytes, jobs ${machine.printer.jobs}, ${machine.printer.last_job_pages} page(s), ${machine.printer.last_outcome}, crc ${machine.printer.last_pdf_crc}")
assert(machine.printer.jobs == 2, "the Best print did not become a document")
assert(machine.printer.last_job_pages == 1, "the Best listing is one page")
assert(machine.printer.last_pdf_crc == 0x8e785088, "the Best PDF differs from the golden")

-- Draft: the driver sends text, printed in the printer's own draft font
print_directory(327)
machine.scheduler.run(200000000)
echo(F"draft: ${machine.printer.bytes} bytes, jobs ${machine.printer.jobs}, ${machine.printer.last_job_pages} page(s), ${machine.printer.last_outcome}, crc ${machine.printer.last_pdf_crc}")
assert(machine.printer.jobs == 3, "the Draft print did not become a document")
assert(machine.printer.last_outcome == "ok", "the Draft job used the placeholder font or failed")
assert(machine.printer.last_pdf_crc == 0xbe977215, "the Draft PDF differs from the golden")

-- Faster again through the simulated 2 KB buffer, printing at about the
-- printer's speed: the driver keeps ahead of it without losing a byte (the
-- Plus does not outrun it; imagewriter-handshake fills the buffer)
machine.printer.buffer_model = "2k"
print_directory(227)
n = 0
while machine.printer.jobs < 4 and n < 120 do
    machine.scheduler.run(10000000)
    n = n + 1
end
echo(F"faster, 2k buffer: ${machine.printer.bytes} bytes, peak ${machine.printer.buffer_peak}, ${machine.printer.buffer_waits} waits, ${machine.printer.dropped} dropped, ${machine.printer.last_job_pages} page(s), crc ${machine.printer.last_pdf_crc}")
assert(machine.printer.jobs == 4, "the buffered Faster print did not become a document")
assert(machine.printer.buffer_peak > 0, "nothing waited in the buffer")
assert(machine.printer.dropped == 0, "the driver sent into a full buffer")
assert(machine.printer.last_pdf_crc == 0x0f4f3a4e, "the buffered Faster PDF differs from the unbuffered one")

echo("PASS: mac-imagewriter")
quit()
