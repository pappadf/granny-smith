-- IIcx + 24AC at Thousands and Millions (see config.mk).
local mac = dofile("../lib/mac.lua")

machine.boot{model = "iicx", ram = 8192, video_card = "display_card_24ac", video_mode = "rgb_640x480_8bpp", rom = vars.ROM}
machine.rtc.time = 3000000000
machine.scsi.bus.attach_hd(vars.HD, 0)
machine.scheduler.run(300000000)
assert(machine.screen.source.depth == 8, "boot: not 8 bpp")

-- Apple menu -> Control Panels, then open Monitors
machine.input.mouse.move(20, 10, "global")
mac.run_ticks(10)
machine.input.mouse.click(true)
mac.run_ticks(30)
machine.input.mouse.move(90, 132, "global")
mac.run_ticks(10)
machine.input.mouse.click(false)
machine.scheduler.run(80000000)
mac.double_click(124, 133)
machine.scheduler.run(80000000)

-- Millions, then Thousands: the depth list's last two rows
for _, pick in ipairs({{y = 130, depth = 32, golden = "millions.png"}, {y = 119, depth = 16, golden = "thousands.png"}}) do
    mac.click(198, pick.y)
    machine.scheduler.run(60000000)
    assert(machine.screen.source.depth == pick.depth, F"the screen is not at ${pick.depth} bpp")
    -- Leave out the menu bar and the depth list (the cursor rests there)
    machine.screen.match(pick.golden, 0, 0, 20, 640, 80, 160, 140, 250)
end

echo("PASS: iicx-24ac-direct-depths")
quit()
