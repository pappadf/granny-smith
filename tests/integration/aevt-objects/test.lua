-- gs.aevt (src/core/lua/lib/aevt.lua) against the Scriptable Finder of
-- System 7.5: every assertion is a value the guest computed, or a change it
-- made and reads back.  docs/internals/core/lua/lua.md §3.7.

local mac = dofile("../lib/mac.lua")

machine.rtc.time = "2026-04-26T21:30:36"
machine.scheduler.run(300000000)

local function eq(got, want, what)
  assert(got == want, F"${what}: got ${gs.str(got)}, expected ${gs.str(want)}")
end

-- fn must raise; its error's text has `text`, and its number is `errn`.
local function refused(fn, text, errn)
  local ok, e = pcall(fn)
  assert(not ok, F"nothing was refused (expected '${text}')")
  assert(gs.contains(tostring(e), text), F"expected '${text}', got '${tostring(e)}'")
  if errn then eq(e.errn, errn, text) end
end

-- --- Finding applications ------------------------------------------------------

eq(appletalk.ppc.ports.count, 0, "ports before any browse")
local finder = gs.aevt.app("Finder") -- browses by itself
eq(appletalk.ppc.stats.browses, 1, "app() did not browse once")
gs.aevt.app("Finder")
eq(appletalk.ppc.stats.browses, 1, "app() browsed for a port it knew")
gs.aevt.app("Finder", "gs75")
refused(function() gs.aevt.app("Finder", "elsewhere") end, "'Finder' was not found on 'elsewhere'")
refused(function() gs.aevt.app("SimpleText") end, "'SimpleText' was not found on the network")

-- --- Reading ---------------------------------------------------------------------

local disk = finder.startup_disk
local sent = appletalk.aevt.stats.sent
eq(tostring(disk.items["SimpleText"].name), 'Finder: startup_disk.items["SimpleText"].name', "a reference as text")
eq(appletalk.aevt.stats.sent, sent, "naming something sent an event")

eq(disk.name:get(), "Macintosh HD", "the startup disk's name")
eq(finder.disks["Macintosh HD"].name:get(), "Macintosh HD", "a disk by name")
eq(finder.disks[1].name:get(), "Macintosh HD", "a disk by number")
eq(finder.disks.count, 1, "the number of disks")
eq(finder.version:get(), "1.2", "the Finder's version")
eq(disk.capacity:get(), 79997952, "the disk's capacity")
eq(finder.frontmost:get(), true, "whether the Finder is in front")
eq(disk:elements("cobj")("SimpleText"):prop("fcrt"):get(), "ttxt", "by four-character code")

local names = disk.items.every.name:get()
eq(table.concat(names, ","), "System Folder,Apple Extras,SimpleText,System 7.5 --Read Me", "every item's name")
eq(disk.items[-1].name:get(), names[#names], "the last item")
eq(disk.folders["Apple Extras"].items.count, 4, "the items of a folder")

-- An object comes back as a reference that works.
eq(disk.items[1]:get().name:get(), names[1], "the name of an object the Finder answered with")
local at = disk.position:get()
assert(at.x > 500 and at.y < 100, F"the startup disk's icon is at ${gs.str(at)}")

-- --- Changing --------------------------------------------------------------------

local app = disk.items["SimpleText"]
app.comment:set('50%s, "quoted" \\ café')
eq(app.comment:get(), '50%s, "quoted" \\ café', "a comment written and read back")
app.label:set(2)
eq(app.label:get(), 2, "a label written and read back")
disk.name:set("Renamed")
eq(finder.disks[1].name:get(), "Renamed", "the disk's new name")
disk.name:set("Macintosh HD")

disk.folders["System Folder"]:open()
eq(finder.windows[1].name:get(), "System Folder", "the window that opened")
finder.windows[1].position:set{x = 60, y = 70}
local b = finder.windows[1].bounds:get()
assert(b.left == 60 and b.top == 70, F"the window moved to ${gs.str(b)}")

-- --- Launching and quitting ----------------------------------------------------------

disk.folders["System Folder"].folders["Apple Menu Items"].items["Find File"]:open()
mac.wait_until(function() return #gs.aevt.browse() == 2 end, 1000000, 20000000, "Find File's port")
eq(table.concat(finder.processes.every.name:get(), ","), "Find File", "the running applications")
-- It answers, but has no core suite to answer with.
refused(function() gs.aevt.app("Find File").name:get() end, "does not handle this event", -1708)
gs.aevt.quit("Find File")
mac.wait_until(function() return finder.processes.count == 0 end, 1000000, 20000000, "Find File to quit")
refused(function() gs.aevt.ask("Find File", "zzzz/zzzz") end, "Find File: ")

-- --- Errors ------------------------------------------------------------------------

refused(function() finder.disks["Nope"].name:get() end, 'disks["Nope"].name: no such object', -1728)
refused(function() return finder.nosuch end, "no property or class is called 'nosuch'")
refused(function() finder.disks[1].name = "x" end, "use disks[1].name:set(value)")
refused(function() disk.label:set(1.5) end, "cannot send a fraction")
refused(function() gs.aevt.ask("Finder", "core/") end, "")
-- ask() hands the error number over instead.
local _, errn = gs.aevt.ask("Finder", "zzzz/zzzz")
eq(errn, -1708, "an event nobody handles")
-- A running Finder never answers Open Application (ppc_appleevents.md §3.5.4).
refused(function() gs.aevt.ask("Finder", "aevt/oapp", {budget = 20000000}) end, "no reply within the instruction budget")

-- Where the script cannot wait for a running Mac, nothing is sent.
-- The condition is read where the idle Finder keeps coming; its error counts
-- as true, so the machine stops there.
sent = appletalk.aevt.stats.sent
machine.debug.breakpoints.add(machine.cpu.pc, 'gs.aevt.ask("Finder", "zzzz/zzzz") == 1')
local from = machine.scheduler.instr_count
machine.scheduler.run(50000000)
assert(machine.scheduler.instr_count - from < 50000000, "the breakpoint was never reached")
machine.debug.breakpoints.clear()
eq(appletalk.aevt.stats.sent, sent, "a breakpoint condition sent an event")

-- --- More events than the connection holds ---------------------------------------------

-- 256 is the table's size; failures and timeouts give their place back too.
for i = 1, 300 do
  if i % 50 == 0 then
    gs.ok(function() gs.aevt.ask("Finder", "aevt/oapp", {budget = 1000000}) end)
    gs.ok(function() gs.aevt.ask("Find File", "zzzz/zzzz") end)
  end
  eq(finder.disks.count, 1, F"round ${i}")
end
eq(appletalk.aevt.events.count, 0, "events left behind")
local mine = 0
for slot = 0, 7 do
  if gs.try(function() return appletalk.ppc.sessions[slot].role end) == "initiator" then mine = mine + 1 end
end
eq(mine, 0, "sessions left open")

-- --- Restart and Shut Down ----------------------------------------------------------------

local before = machine.debug.mac.globals.read("Ticks")
gs.aevt.restart()
mac.wait_until(function() return machine.debug.mac.globals.read("Ticks") < before end, 5000000, 600000000,
  "the Mac to restart")
mac.wait_desktop(1500000000)
eq(gs.aevt.app("Finder").disks.count, 1, "the Finder after Restart")

gs.aevt.shutdown()
machine.scheduler.run(300000000)
refused(function() return finder.disks.count end, "the Mac is not running")

quit()
