-- IIci + 24AC (Apple ROM): depth and resolution from the Control Strip (see
-- config.mk).
local mac = dofile("../lib/mac.lua")

machine.boot{model = "iici", ram = 32768, rom = vars.ROM,
             config = '{"options":{"addressing":"32"},"cards":[{"slot":"nubus_c","card":"display_card_24ac"}],' ..
                 '"displays":{"builtin":{"monitor":"none"},"nubus_c":{"monitor":"13in_rgb","mode":"640x480x8"}}}'}
machine.rtc.time = 3000000000
machine.scsi.bus.attach_hd(vars.HD, 0)
machine.scheduler.run(500000000)

-- Choose the row at height `y` in the pop-up of the strip's module at `x`
local function pick(x, y)
    machine.input.mouse.move(x, 468, "global")
    mac.run_ticks(15)
    machine.input.mouse.click(true)
    mac.run_ticks(60)
    machine.input.mouse.move(x + 30, y, "global")
    mac.run_ticks(20)
    machine.input.mouse.click(false)
    mac.run_ticks(300)
end

local function check(what, width, height, depth, golden)
    local s = machine.screen.source
    assert(s.width == width and s.height == height and s.depth == depth,
           F"${what}: the card scans ${s.width}x${s.height}x${s.depth}")
    mac.check(golden)
end

pick(104, 399)
check("16 Colors", 640, 480, 4, "16-colors.png")
pick(135, 438)
check("832 x 624", 832, 624, 4, "832x624.png")

-- Special > Restart: the size and the depth are the ones of the slot's PRAM
machine.input.mouse.move(231, 9, "global")
mac.run_ticks(15)
machine.input.mouse.click(true)
mac.run_ticks(30)
machine.input.mouse.move(231, 124, "global")
mac.run_ticks(15)
machine.input.mouse.click(false)
local reset = false
for _ = 1, 40 do
    machine.scheduler.run(5000000)
    reset = machine.screen.source.depth ~= 4
    if reset then break end
end
assert(reset, "Special > Restart did not reset the card")
machine.scheduler.run(600000000)
check("restarted", 832, 624, 4, "restarted.png")

echo("PASS: iici-24ac-modes")
quit()
