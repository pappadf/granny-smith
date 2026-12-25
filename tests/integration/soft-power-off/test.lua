-- A guest Shut Down on a soft-power machine switches it off (config.mk).

local mac = dofile("../lib/mac.lua")

local roms = "../../data/roms/"
local sys_701 = "../../data/systems/System_7_0_1.image"
local av_hd = "../../data/systems/system_7_1_77mb_av.img"
local hd_75 = "../../data/systems/system_7_5_0_77mb_mode32_24ac.img"
local fd_608 = "../../data/systems/System_6_0_8.dsk"

-- Special > Shut Down: press on the Special title at (x, 10), drag down to
-- the item at row y, release.  Quadrature mice take plain moves, ADB mice
-- global warps (mac.about_box / about_box_quad).
local function shut_down(x, y, quad)
  local how = (not quad) and "global" or nil
  machine.input.mouse.move(50, 50, how)
  mac.run_ticks(30)
  machine.input.mouse.move(x, 10, how)
  mac.run_ticks(20)
  machine.input.mouse.click(true)
  mac.run_ticks(40)
  -- SNAP=1 saves the open menu (for finding the item's row)
  if vars.SNAP == "1" then machine.screen.save(mac.RESULTS_DIR .. "/menu.png") end
  machine.input.mouse.move(x + 10, y, how)
  mac.run_ticks(40)
  machine.input.mouse.click(false)
end

-- Run until the machine switches itself off: each run ends early when it does.
local function run_until_off(label)
  for _ = 1, 60 do
    if machine.powered_off then return end
    machine.scheduler.run(20000000)
  end
  error(F"${label}: Shut Down did not switch the machine off")
end

-- The machine is off: its run ends at once and it stays off, until
-- machine.restart switches it on and it boots again.
local function check_off_then_on(label)
  assert(machine.powered_off, F"${label}: machine.powered_off is false")
  local n = machine.scheduler.instr_count
  machine.scheduler.run(5000000)
  assert(machine.powered_off, F"${label}: a run switched the machine back on")
  machine.restart()
  assert(not machine.powered_off, F"${label}: machine.restart left the machine off")
  machine.scheduler.run(20000000)
  assert(machine.scheduler.instr_count > n, F"${label}: nothing ran after the power cycle")
end

mac.row("iici", function()
  machine.boot{model = "iici", ram = 8192, video_card = "builtin_rbv_video", rom = roms .. "iici-368cadfe.rom"}
  machine.floppy.drive[0].insert(sys_701)
  machine.scheduler.run(300000000)
  mac.wait_stable(900000000)
  assert(not machine.powered_off, "iici: off before the Shut Down")
  shut_down(230, 139)
  run_until_off("iici")
  check_off_then_on("iici")
end)

-- The IIsi: the Egret's PwrDown.
mac.row("iisi", function()
  machine.boot{model = "iisi", ram = 9216, rom = roms .. "iisi-36b7fb6c.rom"}
  machine.floppy.drive[0].insert(sys_701)
  machine.scheduler.run(300000000)
  mac.wait_stable(900000000)
  shut_down(230, 139)
  run_until_off("iisi")
  check_off_then_on("iisi")
end)

-- Known gaps, as milestones until they pass: the boards below switch off
-- when their power-off output fires (the IIx's VIA2 PB2, glue.c; Cuda's
-- PwrDown on the AV Quadras and the Power Macs), but the System they run
-- here never fires it: it shows its "It is now safe to switch off" box
-- instead (its Shut Down code does not take these models for soft-power
-- ones under the emulator; not yet found why).
mac.milestone("iix", function()
  machine.boot{model = "iix", ram = 8192, rom = roms .. "iix-iicx-se30-97221136.rom"}
  machine.floppy.drive[0].insert(sys_701)
  machine.scheduler.run(300000000)
  mac.wait_stable(900000000)
  shut_down(230, 139)
  run_until_off("iix")
  check_off_then_on("iix")
end)

mac.milestone("q660av", function()
  machine.boot{model = "q660av", ram = 8192, rom = roms .. "q840av-q660av-5bf10fd1.rom"}
  machine.attach_hd(av_hd, 0)
  machine.scheduler.run(300000000)
  mac.wait_stable(1500000000)
  shut_down(230, 139)
  run_until_off("q660av")
  check_off_then_on("q660av")
end)

mac.milestone("pm6100", function()
  machine.boot{model = "pm6100", rom = roms .. "pm6100-pm7100-pm8100-9feb69b3.rom"}
  machine.attach_hd(hd_75, 0)
  machine.scheduler.run(400000000)
  mac.wait_stable(2000000000)
  shut_down(230, 139)
  run_until_off("pm6100")
  check_off_then_on("pm6100")
end)

-- No soft power: the System shows its "safe to switch off" box and the
-- machine stays on.
mac.row("plus", function()
  machine.boot{model = "plus", ram = 4096, rom = roms .. "plus-v3-4d1f8172.rom"}
  machine.floppy.drive[0].insert(fd_608)
  machine.scheduler.run(100000000)
  mac.wait_stable(600000000)
  shut_down(180, 123, true)
  machine.scheduler.run(100000000)
  assert(not machine.powered_off, "plus: a Mac without soft power switched itself off")
  local ds = machine.debug.mac.globals.read("DSErrCode")
  assert(ds == 42, F"plus: DSErrCode ${ds}, want 42 (the Shut Down box)")
end)

mac.suite_done()
quit()
