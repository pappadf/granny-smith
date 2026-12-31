-- IIcx + 8•24 GC with 32-bit addressing and 32 MB (see config.mk).
local mac = dofile("../lib/mac.lua")

for _, depth in ipairs({8, 1}) do
    machine.boot{model = "iicx", ram = 32768, rom = vars.ROM,
                 config = '{"options":{"addressing":"32"},"cards":[{"slot":"nubus_9","card":"824gc"}],' ..
                     '"displays":{"nubus_9":{"mode":"640x480x' .. depth .. '"}}}'}
    machine.rtc.time = 3000000000
    machine.scsi.bus.attach_hd(vars.HD, 0)
    machine.scheduler.run(500000000)
    assert(machine.nubus.slot[9].card.gc.state == "gc-on", F"${depth} bpp: the accelerator is not on")
    assert(machine.screen.source.depth == depth, F"${depth} bpp: the display scans ${machine.screen.source.depth}")
    machine.input.keyboard.down("Command")
    mac.run_ticks(5)
    machine.input.keyboard.press("o")
    mac.run_ticks(10)
    machine.input.keyboard.up("Command")
    mac.run_ticks(600)
    mac.check(F"window-${depth}bpp.png")
end

quit()
