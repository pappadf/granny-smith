-- IIcx + 8•24 GC: the card's drawing against QuickDraw's own (see config.mk).
local mac = dofile("../lib/mac.lua")

-- Move the pointer out of the picture's way and save the screen
local function shoot(tag, scene)
    machine.input.mouse.move(520, 400, "global")
    mac.run_ticks(60)
    machine.screen.save(F"${vars.WORK_DIR}/${tag}-${scene}.png")
end

-- Boot, set `depth` in Monitors, and take the scenes; `decline`: QuickDraw
-- draws everything.
local function run(depth, decline, tag)
    machine.boot{model = "iicx", ram = 8192, video_card = "824gc", video_mode = "gc_640x480_8bpp", rom = vars.ROM}
    machine.rtc.time = 3000000000
    machine.scsi.bus.attach_hd(vars.HD, 0)
    local gc = machine.nubus.slot[9].card.gc
    gc.force_decline = decline
    machine.scheduler.run(300000000)
    assert(gc.state == "gc-on", F"${tag}: the accelerator is not on")

    -- Apple menu > Control Panel; scroll its list to the end; Monitors
    machine.input.mouse.move(20, 10, "global")
    mac.run_ticks(10)
    machine.input.mouse.click(true)
    mac.run_ticks(40)
    machine.input.mouse.move(70, 140, "global")
    mac.run_ticks(10)
    machine.input.mouse.click(false)
    machine.scheduler.run(80000000)
    for _ = 1, 4 do
        mac.click(240, 321)
        mac.run_ticks(60)
    end
    mac.click(197, 115)
    machine.scheduler.run(60000000)

    -- The depth list shows 256 and Thousands; Millions is one line further
    if depth == 32 then
        mac.click(390, 157)
        mac.run_ticks(60)
    end
    mac.click(340, depth == 8 and 146 or 157)
    machine.scheduler.run(100000000)
    assert(machine.screen.source.depth == depth, F"${tag}: the screen is not at ${depth} bpp")
    shoot(tag, "monitors")

    -- The other icons of the list, then the desktop, then the Trash window
    for _ = 1, 4 do
        mac.click(240, 95)
        mac.run_ticks(90)
    end
    shoot(tag, "list")
    mac.click(174, 77)
    machine.scheduler.run(40000000)
    shoot(tag, "desktop")
    mac.double_click(600, 440)
    machine.scheduler.run(60000000)
    shoot(tag, "trash")
end

for _, depth in ipairs({32, 16, 8}) do
    run(depth, false, F"card-${depth}")
    assert(machine.nubus.slot[9].card.gc.queue_bytes > 0, F"${depth} bpp: the card drew nothing")
    run(depth, true, F"quickdraw-${depth}")
    for _, scene in ipairs({"monitors", "list", "desktop", "trash"}) do
        local at = files.path_compare(F"${vars.WORK_DIR}/card-${depth}-${scene}.png", F"${vars.WORK_DIR}/quickdraw-${depth}-${scene}.png")
        assert(at == -1, F"${depth} bpp, ${scene}: the card's picture differs from QuickDraw's (byte ${at})")
    end
end

echo("PASS: iicx-824gc-millions")
quit()
