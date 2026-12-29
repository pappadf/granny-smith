-- IIcx + 8•24 GC: depth changes in Monitors keep the slot VBL running (see
-- config.mk).
local mac = dofile("../lib/mac.lua")

-- On the genuine declaration ROM and on the substitute one
for _, rom in ipairs{"", ",rom=substitute"} do
    machine.boot{model = "iicx", ram = 8192, slots = "9=824gc,mode=gc_640x480_8bpp" .. rom, rom = vars.ROM}
    machine.rtc.time = 3000000000
    machine.scsi.bus.attach_hd(vars.HD, 0)
    machine.scheduler.run(300000000)
    assert(machine.screen.source.depth == 8, "boot: not 8 bpp")
    assert(machine.nubus.slot[9].card.gc.state == "gc-on", "the accelerator is not on")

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

    -- The depth list's rows: Black & White, 4, 16, 256, Thousands
    local rows = {[1] = 86, [2] = 97, [4] = 108, [8] = 119, [16] = 130}
    for i, depth in ipairs({1, 2, 4, 8, 16, 1, 2}) do
        mac.click(198, rows[depth])
        machine.scheduler.run(60000000)
        assert(machine.screen.source.depth == depth, F"change ${i}: the screen is not at ${depth} bpp")
        -- The cursor task runs off the slot VBL: a move clears CrsrNew
        machine.input.mouse.move(300 + i * 7, 300, "global")
        mac.wait_cursor(30)
        assert(machine.debug.mac.globals.read("CrsrNew") == 0,
            F"change ${i} (to ${depth} bpp): the pointer froze (slot VBL off)")
    end
end

echo("PASS: iicx-824gc-depth-switch")
quit()
