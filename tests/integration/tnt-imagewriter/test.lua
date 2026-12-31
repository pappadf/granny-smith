-- pm7500 + Mac OS 8.1 prints a Finder window to the ImageWriter II on the
-- modem port.  See config.mk.  Coordinates are the 640x480 desktop's.

local mac = dofile("../lib/mac.lua")

-- Click at (x, y)
local function click(x, y)
    machine.input.mouse.move(x, y, "global")
    machine.scheduler.run(20000000)
    machine.input.mouse.click(true)
    machine.input.mouse.click(false)
    mac.wait_mouse_taken(100000000)
end

-- Pull down the menu at (x, y) and choose the item at (ix, iy)
local function menu(x, y, ix, iy)
    machine.input.mouse.move(x, y, "global")
    machine.scheduler.run(20000000)
    machine.input.mouse.click(true)
    machine.scheduler.run(30000000)
    machine.input.mouse.move(ix, iy, "global")
    machine.scheduler.run(30000000)
    machine.input.mouse.click(false)
    machine.scheduler.run(300000000)
end

-- Press a key and give the Mac `n` instructions
local function key(k, n)
    machine.input.keyboard.press(k)
    machine.scheduler.run(n)
end

local img = F"${vars.WORK_DIR}/macos81.img"
if mac.have_media(img) then

machine.boot{model = "pm7500", ram = 32768, rom = vars.ROM}
mac.role("rtc").time = "2026-04-26T21:30:36"
machine.board.pci_bridge[0].gc.scsi[1].bus.attach_hd(img, 0)
machine.printer.connection = "serial-a"

-- The Finder; the notices the image comes up with close on Return
machine.scheduler.run(2600000000)
key("Return", 300000000)
key("Return", 300000000)

-- Apple menu -> Chooser -> ImageWriter (the modem port is its default), close
menu(12, 8, 73, 140)
click(148, 220)
machine.scheduler.run(200000000)
click(95, 66)
machine.scheduler.run(200000000)
key("Return", 200000000)

-- Open the disk's window, File -> Print Window..., Print
click(591, 52)
machine.scheduler.run(3000000)
machine.input.mouse.click(true)
machine.input.mouse.click(false)
mac.wait_mouse_taken(100000000)
machine.scheduler.run(300000000)
menu(52, 8, 60, 269)
key("Return", 50000000)

for _ = 1, 40 do
    if machine.printer.jobs == 1 then break end
    local t = machine.debug.mac.globals.read("Ticks")
    machine.scheduler.run(50000000)
    assert(machine.debug.mac.globals.read("Ticks") > t + 10, "Ticks stopped while the Mac printed")
end
echo(F"tnt-imagewriter: ${machine.printer.bytes} bytes, jobs ${machine.printer.jobs}, ${machine.printer.last_job_pages} page(s), ${machine.printer.last_outcome}")
assert(machine.printer.jobs == 1, "the print did not become one document")
assert(machine.printer.last_job_pages == 1, "the window listing is one page")
assert(machine.printer.last_outcome == "ok", "the job did not finish cleanly")

else
    mac.skip_test("tnt-imagewriter (tests/data/apps/quake_8_1.img not fetched - gs-test-data extended media)")
end
echo("PASS: tnt-imagewriter")
quit()
