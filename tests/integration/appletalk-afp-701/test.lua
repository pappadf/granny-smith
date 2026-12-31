-- System 7.0.1 mounts the share, and its Finder still has memory afterwards
-- (see config.mk).

local mac = dofile("../lib/mac.lua")

local function gclick(x, y)
    machine.input.mouse.move(x, y, "global")
    mac.wait_cursor(20)
    machine.input.mouse.click(true)
    machine.input.mouse.click(false)
    mac.wait_mouse_taken(100000000)
end

-- The size of the system heap: SysZone's bkLim, less its start.
local function system_heap_size()
    local zone = machine.memory.peek.l(0x2A6) & 0xFFFFFF
    return (machine.memory.peek.l(zone) & 0xFFFFFF) - zone
end

machine.scheduler.run(400000000)
assert(appletalk.afp.volumes.add("Shared", F"${vars.WORK_DIR}/share").path == F"${vars.WORK_DIR}/share", "share not registered")
local heap = system_heap_size()

-- Apple menu -> Chooser; AppleTalk is active on this system.
machine.input.mouse.move(15, 8, "global")
mac.wait_cursor(20)
machine.input.mouse.click(true)
machine.scheduler.run(8000000)
machine.input.mouse.move(70, 97, "global")
machine.scheduler.run(6000000)
machine.input.mouse.click(false)
machine.scheduler.run(150000000)

gclick(95, 75) -- AppleShare
machine.scheduler.run(150000000)
gclick(300, 76) -- the server
machine.scheduler.run(20000000)
machine.input.keyboard.press("return")
machine.scheduler.run(100000000)
machine.input.keyboard.press("return") -- as Guest
machine.scheduler.run(150000000)
assert(appletalk.afp.sessions.count == 1, "no AFP session")
machine.input.keyboard.press("return") -- the one volume
machine.scheduler.run(200000000)
gclick(38, 33) -- close the Chooser
machine.scheduler.run(200000000)

-- With its blocks overwritten the heap grew until it held all the memory.
local grown = system_heap_size() - heap
assert(grown < 0x40000, F"the system heap grew by ${grown} bytes in the mount")

-- The Finder opens the volume: it lists the folder.
local listed = appletalk.afp.stats.ok_by_command["FPEnumerate"] or 0
mac.double_click(472, 95)
machine.scheduler.run(200000000)
machine.screen.save(F"${vars.TEST_RESULTS_DIR}/opened.png")
assert((appletalk.afp.stats.ok_by_command["FPEnumerate"] or 0) > listed, "the Finder did not list the volume")

echo("done")
quit()
