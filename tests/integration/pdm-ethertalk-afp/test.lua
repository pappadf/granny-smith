-- pm6100 + Mac OS 8.1: AppleShare over the built-in Ethernet (see config.mk).
-- Coordinates are global, on the 640x480 desktop.
--
--   1. Boot 8.1 to the Finder; dismiss the image's two first-boot notices.
--   2. Apple menu -> Control Panels -> AppleTalk; "Connect via" -> Ethernet;
--      close the panel and Save.  Open Transport opens the MACE: from here
--      the guest's AppleTalk is ELAP frames through the AMIC's transmit set
--      and its receive ring.
--   3. Chooser -> AppleShare: "Shared Folders" comes back over Ethernet.
--   4. Guest login, mount "Shared", open it, drag payload.image to the
--      desktop, and wait for every byte.

local mac = dofile("../lib/mac.lua")

local img = F"${vars.WORK_DIR}/macos81.img"
if mac.have_media(img) then

-- Click at global (x, y).
local function gclick(x, y)
    machine.input.mouse.move(x, y, "global")
    machine.scheduler.run(20000000)
    machine.input.mouse.click(true)
    machine.input.mouse.click(false)
    mac.wait_mouse_taken(100000000)
end

-- Press the Apple menu, follow it to the item at global y (and on into a
-- submenu's item at (sx, sy) when given), release.
local function apple_menu(y, sx, sy)
    machine.input.mouse.move(50, 50, "global")
    machine.scheduler.run(20000000)
    machine.input.mouse.move(12, 8, "global")
    machine.scheduler.run(20000000)
    machine.input.mouse.click(true)
    machine.scheduler.run(30000000)
    machine.input.mouse.move(73, y, "global")
    machine.scheduler.run(60000000)
    if sx then
        machine.input.mouse.move(230, y, "global")
        machine.scheduler.run(20000000)
        machine.input.mouse.move(sx, sy, "global")
        machine.scheduler.run(30000000)
    end
    machine.input.mouse.click(false)
end

machine.boot{model = "pm6100", ram = 24576, rom = vars.ROM}
machine.board.amic.rtc.time = "2026-04-26T21:30:36"
machine.board.amic.scsi[0].bus.attach_hd(img, 0)
machine.board.amic.rtc.pram.boot_device = 0
assert(appletalk.afp.volumes.add("Shared", F"${vars.WORK_DIR}/share").path == F"${vars.WORK_DIR}/share", "share not registered")

-- --- 1. Boot to the Finder ---------------------------------------------------
machine.scheduler.run(3500000000)
assert(machine.debug.mac.globals.read("DSErrCode") == 0, "system error during startup")
machine.input.keyboard.press(0x24)
machine.scheduler.run(300000000)
machine.input.keyboard.press(0x24)
machine.scheduler.run(300000000)
assert(appletalk.stats.elap_rx == 0, "EtherTalk traffic before Ethernet was chosen")

-- --- 2. AppleTalk control panel: Connect via Ethernet ------------------------
apple_menu(176, 270, 107) -- Control Panels -> AppleTalk
machine.scheduler.run(300000000)
machine.input.mouse.move(173, 72, "global") -- the "Connect via" pop-up
machine.scheduler.run(20000000)
machine.input.mouse.click(true)
machine.scheduler.run(60000000)
machine.input.mouse.move(130, 47, "global") -- Ethernet
machine.scheduler.run(30000000)
machine.input.mouse.click(false)
machine.scheduler.run(300000000)
gclick(15, 38) -- close box: "Save changes to the current configuration?"
machine.scheduler.run(200000000)
machine.input.keyboard.press(0x24) -- Save
machine.scheduler.run(400000000)
assert(appletalk.stats.elap_rx > 0, "the guest's EtherTalk sent nothing to the network")
-- The MACE as Open Transport left it: transmitter and receiver on, and the
-- AMIC's receive ring running
assert(machine.memory.peek.b(0x50F0A0D0) & 0x03 == 0x03, "the MACE is not enabled")
assert(machine.memory.peek.b(0x50F32028) & 0x02 ~= 0, "the AMIC Ethernet receive channel is not running")

-- --- 3. Chooser -> AppleShare: the server over Ethernet ------------------------
apple_menu(140) -- Chooser
machine.scheduler.run(150000000)
gclick(148, 110) -- AppleShare
mac.run_until_match("server-listed.png", 400000000, 5000000)
mac.check("server-listed.png")
assert(appletalk.stats.elap_tx > 0, "the server answered nothing over Ethernet")

-- --- 4. Guest, mount, copy ---------------------------------------------------
-- Double-click "Shared Folders" -> the login dialog.
gclick(380, 112)
machine.scheduler.run(3000000)
machine.input.mouse.click(true)
machine.input.mouse.click(false)
mac.wait_mouse_taken(100000000)
machine.scheduler.run(150000000)
gclick(454, 306) -- Guest -> OK
machine.scheduler.run(150000000)
assert(appletalk.afp.sessions.count == 1, "expected exactly one ASP session after the login")
gclick(399, 306) -- the one volume is preselected: OK mounts it
machine.scheduler.run(150000000)
assert(appletalk.afp.volumes["Shared"].sessions_using == 1, "the mount is not counted on the volume")
gclick(95, 66) -- close the Chooser
machine.scheduler.run(100000000)
-- Open the volume.
gclick(591, 112)
machine.scheduler.run(3000000)
machine.input.mouse.click(true)
machine.input.mouse.click(false)
mac.wait_mouse_taken(100000000)
machine.scheduler.run(150000000)
assert(appletalk.afp.volumes["Shared"].cnid_count == 2, "the payload was not listed")

-- Drag payload.image to the desktop: the Finder copies it to the startup
-- disk, every byte coming in through the AMIC's receive ring.
local payload_size = files.path_size(F"${vars.WORK_DIR}/share/payload.image")
local bytes0 = appletalk.afp.stats.bytes_read
machine.input.mouse.move(47, 88, "global")
machine.scheduler.run(20000000)
machine.input.mouse.click(true)
machine.scheduler.run(5000000)
machine.input.mouse.move(120, 150, "global")
machine.scheduler.run(5000000)
machine.input.mouse.move(150, 250, "global")
machine.scheduler.run(5000000)
machine.input.mouse.move(120, 340, "global")
machine.scheduler.run(5000000)
machine.input.mouse.move(100, 380, "global")
machine.scheduler.run(5000000)
machine.input.mouse.click(false)
local spent = 0
while appletalk.afp.stats.bytes_read - bytes0 < payload_size do
    assert(spent < 4000000000, F"the copy stalled: ${appletalk.afp.stats.bytes_read - bytes0} of ${payload_size} bytes read")
    machine.scheduler.run(20000000)
    spent = spent + 20000000
end
while appletalk.afp.stats.open_forks ~= 0 do
    assert(spent < 4600000000, "the copy never closed its fork")
    machine.scheduler.run(20000000)
    spent = spent + 20000000
end
machine.scheduler.run(100000000)
assert(appletalk.afp.stats.bytes_read - bytes0 == payload_size, F"read ${appletalk.afp.stats.bytes_read - bytes0} of ${payload_size} bytes")
assert(machine.debug.mac.globals.read("DSErrCode") == 0, "system error during the copy")
echo(F"pdm-ethertalk-afp: ${payload_size} bytes copied over EtherTalk (${appletalk.stats.elap_rx} frames in, ${appletalk.stats.elap_tx} out)")
mac.report_row("8.1", "ariel", "ethertalk afp-copy")
mac.report_perf("pdm-ethertalk-afp/copy", machine.scheduler.instr_count)

else
    mac.skip_test(F"needs ${img} (gs-test-data extended media apps/quake_8_1_voodoo2.img)")
end
quit()
