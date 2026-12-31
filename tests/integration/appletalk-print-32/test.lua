-- LaserWriter 3.1 (System 3.2) print over AppleTalk.  See config.mk.

local mac = dofile("../lib/mac.lua")

machine.floppy.drive[0].insert(vars.FLOPPY, true)
machine.scheduler.run(60000000)

appletalk.printer.enabled = true
if appletalk.printer.interpreter == false then
    echo("SKIP: this headless binary has no PostScript interpreter (build with PLATEN=1)")
    quit()
end

local function click(x, y, run)
    machine.input.mouse.move(x, y)
    machine.scheduler.run(4000000)
    machine.input.mouse.click(true)
    machine.scheduler.run(2000000)
    machine.input.mouse.click(false)
    machine.scheduler.run(run)
end
local function menu(x, y, run)
    machine.input.mouse.move(x, 10)
    machine.scheduler.run(4000000)
    machine.input.mouse.click(true)
    machine.scheduler.run(8000000)
    machine.input.mouse.move(x + 7, y)
    machine.scheduler.run(8000000)
    machine.input.mouse.click(false)
    machine.scheduler.run(run)
end

-- Apple menu -> Chooser: a user name, the LaserWriter icon, the printer
menu(16, 60, 60000000)
machine.input.keyboard.press(0x00)
machine.scheduler.run(10000000)
click(125, 210, 100000000)
click(245, 137, 60000000)
click(113, 91, 40000000) -- close box

-- Open the disk, File -> Print Catalog, OK
click(470, 40, 60000000)
menu(53, 43, 100000000)
menu(53, 187, 100000000)
gs.try(function() return machine.screen.save(F"${mac.RESULTS_DIR}/dialog.png") end, nil)
machine.input.keyboard.press(0x24)

local n = 0
while appletalk.printer.documents == 0 and n < 60 do
    machine.scheduler.run(10000000)
    n = n + 1
end
gs.try(function() return machine.screen.save(F"${mac.RESULTS_DIR}/after.png") end, nil)
assert(appletalk.printer.documents == 1, F"no document; the printer says '${appletalk.printer.status}'")
assert(appletalk.printer.last_outcome == "ok", F"the job ended '${appletalk.printer.last_outcome}'")
assert(appletalk.printer.last_pages == 1, F"${appletalk.printer.last_pages} pages, not 1")
quit()
