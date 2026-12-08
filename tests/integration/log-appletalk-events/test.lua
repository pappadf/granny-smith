-- AppleTalk structured-log events: the appletalk-afp mount, logged.
--
-- Boots System 6, publishes a share, turns every class under `appletalk` up
-- to level 3 into a JSON-lines file and starts a pcapng capture, then walks
-- the Chooser to the volume list (lib/afp.lua).  check.py (run.sh) judges
-- the file and the capture.

local mac = dofile("../lib/mac.lua")
dofile("../lib/afp.lua")

machine.rtc.time = "2026-04-26T21:30:36"
machine.scheduler.run(30000000)

appletalk.afp.volumes.add("My Volume", F"${vars.WORK_DIR}/share")

-- Every class with a gate under the network: the link, DDP, ATP, NBP, ASP,
-- AFP, the printers, ADSP.  The network is a process object, so the path
-- needs no machine.
log.set{path = "appletalk", level = 3, stdout = false, file = F"${vars.WORK_DIR}/atalk.jsonl", format = "jsonl"}
assert(not appletalk.capturing, "a capture before one was started")
appletalk.capture(F"${vars.WORK_DIR}/atalk.pcapng")
assert(appletalk.capturing, "the capture did not start")

afp_chooser_to_volumes("", "")
assert(appletalk.afp.sessions.count == 1, "the mount opened no ASP session")

appletalk.capture()
assert(not appletalk.capturing, "the capture did not stop")
log.set{path = "appletalk", file = "off"}
print("log-appletalk-events: done")
quit()
