-- The tnt-voodoo2-glide row's launch (glide.lua, glide_to_launch), for the
-- browser: Mac OS 8.1 to the Finder, then Quake 3Dfx opened by type-select
-- and Cmd-O.  The spec prepends V2GGPU_IMG (the staged disk) and runs it
-- with dofile; the helpers stand in for lib/mac.lua's wait_keys_taken and
-- settle.
local CARD = machine.board.pci_bridge[0].slot[1].card
local function wait_keys()
  local spent = 0
  while machine.input.keyboard.pending and spent < 100000000 do
    machine.scheduler.run(250000); spent = spent + 250000
  end
end
local function settle(ceiling)
  local spent, still = 0, 0
  local previous = machine.screen.checksum()
  local t = machine.debug.mac.globals.read("Ticks")
  while still < 4 and spent < ceiling do
    machine.scheduler.run(200000)
    spent = spent + 200000
    if machine.debug.mac.globals.read("Ticks") >= t + 5 then
      t = machine.debug.mac.globals.read("Ticks")
      local now = machine.screen.checksum()
      if now == previous then still = still + 1 else still = 0 end
      previous = now
    end
  end
end
local function open_item(name)
  machine.input.keyboard.type(name)
  wait_keys(); settle(50000000)
  machine.input.keyboard.down(0x37); machine.scheduler.run(2000000)
  machine.input.keyboard.press(0x1F); machine.scheduler.run(2000000)
  machine.input.keyboard.up(0x37)
  wait_keys()
end
echo("V2GGPU raster=" .. tostring(CARD.regs.raster) .. " present=" .. tostring(CARD.regs.gpu_present))
machine.board.pci_bridge[0].gc.rtc.time = "2026-04-26T21:30:36"
machine.board.pci_bridge[0].gc.scsi[1].bus.attach_hd(V2GGPU_IMG, 0)
machine.scheduler.run(2600000000)
echo("V2GGPU booted BootDrive=" .. tostring(machine.debug.mac.globals.read("BootDrive")))
machine.input.keyboard.press(0x24); machine.scheduler.run(300000000)
machine.input.keyboard.press(0x24); machine.scheduler.run(300000000)
machine.input.mouse.move(60, 380, "global"); machine.scheduler.run(5000000)
machine.input.mouse.click(true); machine.scheduler.run(2000000)
machine.input.mouse.click(false); machine.scheduler.run(20000000)
machine.input.keyboard.type("Macintosh HD"); wait_keys(); settle(50000000)
machine.input.keyboard.down(0x37); machine.scheduler.run(2000000)
machine.input.keyboard.press(0x1F); machine.scheduler.run(2000000)
machine.input.keyboard.up(0x37); wait_keys(); settle(200000000)
open_item("Quake"); settle(200000000)
open_item("Quake 3Dfx")
echo("V2GGPU launched")
