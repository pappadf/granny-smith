-- AppleTalk AFP through the IIfx's SCC IOP -- appletalk-afp-sys7's session
-- (Chooser -> AppleShare 3.5 -> mount -> copy), on a IIfx.
--
-- The IIfx's AppleTalk runs its LocalTalk link in the SCC IOP: the System's
-- IOP LocalTalk 'ltlk' downloads the IOP LocalTalk driver, acquires a node
-- through it (lapENQ), and passes every LLAP frame through the IOP's
-- mailboxes.  Each step below exercises that path end to end; the steps and
-- their measurements are appletalk-afp-sys7's, and its notes apply here:
--
--   1. Publish a share holding a 40-character name and a 31-character control.
--   2. Apple menu -> Chooser -> AppleShare: the server is listed.
--   3. Select it -> OK -> Guest -> OK: FPLogin at AFP 2.1, the volume list.
--   4. OK -> close the Chooser: the volume is mounted.
--   5. Open it: the 40-character name is listed as 31 characters ending
--      "#<CNID>".
--   6. Drag that file onto Macintosh HD and open the disk: the copy is there,
--      its six bytes read over AFP.
--   7. Make an alias of the 31-character file on the server (FPCreateID),
--      rename the original "Moved", and open the alias: the Alias Manager
--      finds the renamed file by its ID (FPResolveID) -- the Finder's "could
--      not be opened" names "Moved", since the file has no creator.  Both
--      calls are asserted through appletalk.afp.stats.ok_by_command.
--
-- Find File is not driven here.  Its FPCatSearch now parses (it was
-- ParamErr), but how this client wants the last matches and the end of the
-- search delivered is not settled.
--
-- The long-name case on System 7, measured with the shortening removed: the client cuts the
-- 40-character name to 31 itself, then asks for the file by the cut name --
-- which does not exist -- and the Finder refuses the copy: "You cannot copy
-- ... because it cannot be found", no bytes read.  So step 6 fails without the
-- server's shortening, as appletalk-afp-longname does on System 6.
--
-- Mouse positions use the "global" routing mode (7.5 accelerates deltas), and
-- a double-click's transitions are 1M instructions apart, as in the aevt rows.

local mac = dofile("../lib/mac.lua")

machine.rtc.time = "2026-04-26T21:30:36"

machine.scheduler.run(250000000)

assert(appletalk.afp.volumes.add("My Volume", F"${vars.WORK_DIR}/share").path == F"${vars.WORK_DIR}/share", "share not registered")
assert(appletalk.afp.sessions.count == 0, "an ASP session exists before the Chooser ran")

-- --- 2. Chooser -> AppleShare ----------------------------------------------

machine.input.mouse.move(300, 300, "global")
mac.wait_cursor(20)
machine.input.mouse.move(15, 8, "global")
mac.wait_cursor(20)
machine.input.mouse.click(true)
machine.scheduler.run(8000000)
machine.input.mouse.move(60, 114, "global")
machine.scheduler.run(6000000)
machine.input.mouse.click(false)
machine.scheduler.run(150000000)

-- AppleTalk is already active on this system; AppleShare's NBP lookup lists
-- the emulated server.
machine.input.mouse.move(147, 118, "global")
mac.wait_cursor(20)
machine.input.mouse.click(true)
machine.input.mouse.click(false)
mac.wait_mouse_taken(100000000)
mac.run_until_match("sys7-server-listed.png", 120000000, 5000000)
mac.check("sys7-server-listed.png")

-- --- 3. Select the server, OK, connect as Guest -----------------------------

machine.input.mouse.move(380, 111, "global")
mac.wait_cursor(20)
machine.input.mouse.click(true)
machine.input.mouse.click(false)
mac.wait_mouse_taken(100000000)
machine.scheduler.run(10000000)
machine.input.mouse.move(428, 302, "global")
mac.wait_cursor(20)
machine.input.mouse.click(true)
machine.input.mouse.click(false)
mac.wait_mouse_taken(100000000)
machine.scheduler.run(80000000)
machine.input.mouse.move(453, 258, "global")
mac.wait_cursor(20)
machine.input.mouse.click(true)
machine.input.mouse.click(false)
mac.wait_mouse_taken(100000000)
mac.run_until_match("sys7-volume-list.png", 80000000, 5000000)
mac.check("sys7-volume-list.png")

assert(appletalk.afp.sessions.count == 1, "expected exactly one ASP session")
assert(appletalk.afp.sessions[0].afp_version == "AFPVersion 2.1", "System 7.5's AppleShare 3.5 negotiates AFP 2.1")

-- --- 4. Mount "My Volume", close the Chooser --------------------------------

machine.input.mouse.move(400, 258, "global")
mac.wait_cursor(20)
machine.input.mouse.click(true)
machine.input.mouse.click(false)
mac.wait_mouse_taken(100000000)
machine.scheduler.run(80000000)
machine.input.mouse.move(99, 67, "global")
mac.wait_cursor(20)
machine.input.mouse.click(true)
machine.input.mouse.click(false)
mac.wait_mouse_taken(100000000)
mac.run_until_match("sys7-mounted.png", 80000000, 5000000)
mac.check("sys7-mounted.png")
assert(appletalk.afp.volumes["My Volume"].sessions_using == 1, "the mount is not counted on the volume")

-- --- 5. Open the volume ------------------------------------------------------

machine.input.mouse.move(600, 92, "global")
mac.wait_cursor(20)
machine.input.mouse.click(true)
machine.input.mouse.click(false)
mac.wait_mouse_taken(100000000)
machine.scheduler.run(1000000)
machine.input.mouse.click(true)
machine.input.mouse.click(false)
mac.wait_mouse_taken(100000000)
machine.scheduler.run(120000000)
-- The info bar's space figures ("in disk", "available") are the host
-- filesystem's, so they are left out.
mac.check_ex("sys7-volume-window.png", 46, 100, 60, 412)
assert(appletalk.afp.volumes["My Volume"].cnid_count == 3, "the two files were not listed")

-- --- 6. Copy the 40-character file to the Mac's disk, and look -------------

machine.input.mouse.move(38, 90, "global")
mac.wait_cursor(20)
machine.input.mouse.click(true)
machine.scheduler.run(4000000)
machine.input.mouse.move(200, 150, "global")
machine.scheduler.run(2000000)
machine.input.mouse.move(500, 100, "global")
machine.scheduler.run(2000000)
machine.input.mouse.move(600, 52, "global")
machine.scheduler.run(6000000)
machine.input.mouse.click(false)
machine.scheduler.run(250000000)
assert(appletalk.afp.stats.bytes_read == 6, "the long-named file's data was not read for the copy")
assert(appletalk.afp.stats.open_forks == 0, "the copy left a fork open")

machine.input.mouse.move(600, 50, "global")
mac.wait_cursor(20)
machine.input.mouse.click(true)
machine.input.mouse.click(false)
mac.wait_mouse_taken(100000000)
machine.scheduler.run(1000000)
machine.input.mouse.click(true)
machine.input.mouse.click(false)
mac.wait_mouse_taken(100000000)
machine.scheduler.run(150000000)
-- Macintosh HD's window lists the copy under its 31-character name; the
-- volume window behind it still shows the host's free space.
mac.check_ex("sys7-copied.png", 46, 100, 60, 412)

-- --- 7. An alias on the server, resolved by file ID ------------------------

-- Close Macintosh HD's window; select the 31-character file; Make Alias.
machine.input.keyboard.down(0x37)
machine.scheduler.run(2000000)
machine.input.keyboard.press(0x0D)
machine.scheduler.run(2000000)
machine.input.keyboard.up(0x37)
mac.wait_keys_taken(100000000)
machine.scheduler.run(40000000)
machine.input.mouse.move(230, 90, "global")
mac.wait_cursor(20)
machine.input.mouse.click(true)
machine.input.mouse.click(false)
mac.wait_mouse_taken(100000000)
machine.scheduler.run(10000000)
machine.input.keyboard.down(0x37)
machine.scheduler.run(2000000)
machine.input.keyboard.press(0x2E)
machine.scheduler.run(2000000)
machine.input.keyboard.up(0x37)
mac.wait_keys_taken(100000000)
machine.scheduler.run(350000000)
-- Accept the name the Finder gave it (cut to 31: "...ex alias").
machine.input.keyboard.press(0x24)
mac.run_until_match_ex("sys7-alias.png", 46, 100, 60, 412, 60000000, 5000000)
mac.check_ex("sys7-alias.png", 46, 100, 60, 412)
assert(appletalk.afp.stats.ok_by_command["FPCreateID"] >= 1, "making the alias did not get a file ID")

-- Rename the original "Moved": select it, Return, type, Return.
machine.input.mouse.move(226, 80, "global")
mac.wait_cursor(20)
machine.input.mouse.click(true)
machine.input.mouse.click(false)
mac.wait_mouse_taken(100000000)
machine.scheduler.run(20000000)
machine.input.keyboard.press(0x24)
mac.wait_keys_taken(100000000)
machine.scheduler.run(20000000)
machine.input.keyboard.down(0x38)
machine.scheduler.run(1000000)
machine.input.keyboard.press(0x2E)
machine.scheduler.run(1000000)
machine.input.keyboard.up(0x38)
machine.scheduler.run(1000000)
machine.input.keyboard.press(0x1F)
machine.scheduler.run(1000000)
machine.input.keyboard.press(0x09)
machine.scheduler.run(1000000)
machine.input.keyboard.press(0x0E)
machine.scheduler.run(1000000)
machine.input.keyboard.press(0x02)
machine.scheduler.run(1000000)
machine.input.keyboard.press(0x24)
mac.wait_keys_taken(100000000)
machine.scheduler.run(80000000)

-- Open the alias.  Its path names nothing now; the client asks FPResolveID.
machine.input.mouse.move(248, 100, "global")
mac.wait_cursor(20)
machine.input.mouse.click(true)
machine.input.mouse.click(false)
mac.wait_mouse_taken(100000000)
machine.scheduler.run(1000000)
machine.input.mouse.click(true)
machine.input.mouse.click(false)
mac.wait_mouse_taken(100000000)
mac.run_until_match_ex("sys7-alias-resolved.png", 46, 100, 60, 412, 400000000, 10000000)
mac.check_ex("sys7-alias-resolved.png", 46, 100, 60, 412)
-- The frame alone would pass without FPResolveID: the Alias Manager falls
-- back to searching the alias's folder for the file number it recorded, and a
-- rename leaves the file there.  So the call itself is asserted.
assert(appletalk.afp.stats.ok_by_command["FPResolveID"] >= 1, "the alias was not resolved by its file ID")
assert(appletalk.afp.stats.open_forks == 0, "resolving the alias left a fork open")

quit()
