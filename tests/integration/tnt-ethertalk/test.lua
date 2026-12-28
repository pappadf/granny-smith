-- pm7500 + System 7.6: the MACE over EtherTalk (see config.mk).
-- Coordinates are global, on the 640x480 desktop.

local mac = dofile("../lib/mac.lua")

-- Click at global (x, y).
local function gclick(x, y)
    machine.input.mouse.move(x, y, "global")
    machine.scheduler.run(20000000)
    machine.input.mouse.click(true)
    machine.scheduler.run(5000000)
    machine.input.mouse.click(false)
    machine.scheduler.run(20000000)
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
        machine.input.mouse.move(220, y, "global")
        machine.scheduler.run(20000000)
        machine.input.mouse.move(sx, sy, "global")
        machine.scheduler.run(30000000)
    end
    machine.input.mouse.click(false)
end

machine.boot{model = "pm7500", ram = 32768, rom = vars.ROM}
machine.board.pci_bridge[0].gc.rtc.time = "2026-04-26T21:30:36"
machine.board.pci_bridge[0].gc.scsi[1].bus.attach_hd(F"${vars.WORK_DIR}/hd.img", 0)
assert(appletalk.afp.volumes.add("Shared", F"${vars.WORK_DIR}/share").path == F"${vars.WORK_DIR}/share", "share not registered")

-- The Ethernet address PROM: Apple's layout, both checksums
local function prom(n) return machine.memory.peek.b(0xF3019000 + n * 0x10) end
assert(prom(6) == 0xAA and prom(14) == 0x55, "the Ethernet PROM's bit-order signatures")
local x = 0
for n = 0, 6 do x = x ~ prom(n) end
assert(prom(7) == (~x & 0xFF), "the Ethernet PROM's first checksum")

-- --- Boot to the Finder; dismiss the Energy Saver first-boot message --------
machine.scheduler.run(2500000000)
assert(machine.debug.mac.globals.read("DSErrCode") == 0, "system error during startup")
machine.input.keyboard.press(0x24)
machine.scheduler.run(300000000)
assert(appletalk.stats.elap_rx == 0, "EtherTalk traffic before Ethernet was chosen")

-- --- AppleTalk control panel: Connect via Ethernet ---------------------------
apple_menu(150, 250, 107) -- Control Panels -> AppleTalk
machine.scheduler.run(400000000)
machine.input.mouse.move(173, 72, "global") -- the "Connect via" pop-up
machine.scheduler.run(20000000)
machine.input.mouse.click(true)
machine.scheduler.run(60000000)
machine.input.mouse.move(130, 47, "global") -- Ethernet
machine.scheduler.run(30000000)
machine.input.mouse.click(false)
-- Choosing it opens the driver: its loopback self-tests go out on channel 2
-- and come back through channel 3
machine.scheduler.run(300000000)
gclick(21, 40) -- close box: "Save changes to the current configuration?"
machine.scheduler.run(300000000)
machine.input.keyboard.press(0x24) -- Save
machine.scheduler.run(400000000)
assert(appletalk.stats.elap_rx > 0, "the guest's EtherTalk sent nothing to the network")
-- The MACE as the driver left it: transmitter and receiver on
assert(machine.memory.peek.b(0xF30110D0) & 0x03 == 0x03, "the MACE is not enabled")

-- --- Chooser -> AppleShare: the server over Ethernet ------------------------
apple_menu(132) -- Chooser
machine.scheduler.run(300000000)
gclick(148, 110) -- AppleShare
mac.run_until_match("server-listed.png", 400000000, 5000000)
mac.check("server-listed.png")
assert(appletalk.stats.elap_tx > 0, "the server answered nothing over Ethernet")
echo(F"tnt-ethertalk: ${appletalk.stats.elap_rx} frames in, ${appletalk.stats.elap_tx} out")
mac.report_row("7.6", "control", "ethertalk chooser")
mac.report_perf("tnt-ethertalk/chooser", machine.scheduler.instr_count)
quit()
