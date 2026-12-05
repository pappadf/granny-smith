-- AppleTalk AFP mount — Chooser → AppleShare → mount a host-shared volume.
--
-- Boots System 6 from the SCSI HD, publishes a host directory as an
-- AppleShare volume (appletalk.afp.volumes.add — the same call the frontends
-- make), then drives the guest Chooser with injected mouse input through the
-- whole client flow:
--
--   1. Apple menu → Chooser.
--   2. Click AppleShare → "AppleShare requires AppleTalk" dialog → OK
--      (activates AppleTalk).
--   3. NBP discovery lists the emulated "Shared Folders" server —
--      pinned by chooser-server-listed.png.
--   4. Select it → OK → "Connect as Guest" → OK → the ASP session opens,
--      FPLogin negotiates AFP 2.0 and FPGetSrvrParms enumerates the shared
--      volume ("My Volume") — pinned by volume-list.png.
--   5. Select the volume → OK → close the Chooser → the AFP volume icon sits
--      mounted on the desktop — pinned by desktop-mounted.png.
--   6. Double-click the volume → its window lists the staged file, drawn from
--      FPEnumerate/FPGetFileDirParms replies — pinned by volume-window.png.
--
-- The run then asserts on the object model's observability subtrees
-- (appletalk.afp.stats / .sessions / .volumes) rather than grepping the log,
-- so a flow that silently stops talking to the server fails the suite instead
-- of quietly matching an idle screen.
--
-- All budgets are instruction-exact and the wall clock is pinned, so every
-- match is bitwise (verified identical across runs from a clean image).
-- Mouse coordinates are Mac global (512x342); each press/release is
-- bracketed by short runs so the guest polls the transitions.

local mac = dofile("../lib/mac.lua")
dofile("../lib/afp.lua")

machine.rtc.time = "2026-04-26T21:30:36"

-- Boot to the Finder desktop (same budget as the scsi test).
machine.scheduler.run(30000000)

-- Publish the host share BEFORE AppleTalk activates, as the legacy UI did.
-- add() returns the volume it created, so one call both registers and
-- verifies — no re-enumeration of the collection needed.
assert(appletalk.afp.volumes.add("My Volume", F"${vars.WORK_DIR}/share").path == F"${vars.WORK_DIR}/share", "share not registered")
assert(appletalk.afp.volumes["My Volume"].vol_id > 0, "volume id not assigned")
assert(appletalk.afp.volumes["My Volume"].cnid_count == 1, "a fresh catalog holds only the root")

-- Nothing has talked to the server yet.
assert(appletalk.afp.stats.commands_served == 0, "AFP traffic before the client ran")
assert(appletalk.afp.sessions.count == 0, "an ASP session exists before the Chooser ran")

-- Apple menu → Chooser → AppleShare → the server → Guest: the volume list
-- (lib/afp.lua), checking the screens on the way.
afp_chooser_to_volumes("chooser-server-listed.png", "volume-list.png")

-- The session is up and speaking AFP 2.0 before a single volume is mounted.
assert(appletalk.afp.sessions[0].afp_version == "AFPVersion 2.0", "System 6 negotiates AFP 2.0")
assert(appletalk.afp.stats.commands_served > 0, "no AFP commands were served")

-- Select "My Volume", then OK — the mount itself — and close the Chooser.
afp_mount_and_close()
mac.check("desktop-mounted.png")

-- Open the volume's window. The gap between the two clicks has to fit inside
-- DoubleTime, so it is a fraction of the budgets used for single clicks.
machine.input.mouse.move(468, 108)
machine.scheduler.run(2000000)
machine.input.mouse.click(true)
machine.input.mouse.click(false)
mac.wait_mouse_taken(100000000)
machine.scheduler.run(80000)
machine.input.mouse.click(true)
machine.input.mouse.click(false)
mac.wait_mouse_taken(100000000)
machine.scheduler.run(60000000)
-- The window's info bar carries the volume's free space, which the server
-- now reports honestly from the host filesystem — so it is excluded from the
-- match while the listing itself stays pinned.
mac.check_ex("volume-window.png", 58, 140, 80, 420)

-- The object-model observability subtrees carry what the wire did, so the
-- suite asserts on them instead of grepping the log.
assert(appletalk.afp.stats.commands_served > 20, "the volume window served no catalog calls")
assert(appletalk.afp.sessions[0].session_ref > 0, "no ASP session after the mount")
assert(appletalk.afp.sessions.count == 1, "expected exactly one ASP session")
assert(appletalk.afp.sessions[0].client_node > 0, "session has no client node")
assert(appletalk.afp.volumes["My Volume"].sessions_using == 1, "the mount is not counted on the volume")

-- Listing the volume adopted the staged file into the CNID catalog, and the
-- generation is unchanged because adoption is an append, not a sweep.
assert(appletalk.afp.volumes["My Volume"].cnid_count == 2, "the staged file was not adopted into the catalog")
assert(appletalk.afp.volumes["My Volume"].catalog_generation == 2, "catalog generation moved unexpectedly")

-- Browsing opens no forks: the client read parameters, not file data.
assert(appletalk.afp.volumes["My Volume"].open_forks == 0, "browsing leaked an open fork")
assert(appletalk.afp.stats.open_forks == 0, "a fork is open server-wide after browsing")

-- The client builds an HFS volume record for the share from Bytes Total.  An
-- AFP 2.0 session is told less than 1 GB, so the record has 16 KB allocation
-- blocks: at 32 KB System 6's Finder calls every file about 2 GB on disk.
-- The AFP volume is the second VCB in the queue (VCBQHdr.qHead = $358).
local afp_vcb = machine.memory.peek.l(machine.memory.peek.l(0x358))
assert(machine.memory.peek.l(afp_vcb + 28) == 16384, "the AFP volume's allocation block is not 16 KB")

-- Select README, File > Get Info (Cmd-I): "17 bytes used, 16K on disk".  The
-- dates are the host file's, and the free space behind is the host disk's, so
-- both are left out.
machine.input.mouse.move(110, 100)
machine.scheduler.run(2000000)
machine.input.mouse.click(true)
machine.input.mouse.click(false)
mac.wait_mouse_taken(100000000)
machine.scheduler.run(10000000)
machine.input.keyboard.down(0x37)
machine.scheduler.run(2000000)
machine.input.keyboard.press(0x22)
machine.scheduler.run(2000000)
machine.input.keyboard.up(0x37)
mac.wait_keys_taken(100000000)
machine.scheduler.run(60000000)
mac.check_ex2("readme-info.png", 165, 70, 190, 245, 60, 250, 80, 440)

quit()
