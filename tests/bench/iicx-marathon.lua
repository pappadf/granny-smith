-- iicx-marathon — an application workload: Marathon 1.2 on a IIcx with the
-- Display Card 8•24 GC at 640x480x8, at its main menu (iicx-marathon-music's
-- choreography).  The window runs from the menu into the self-running demo.
-- Drawing to the card's framebuffer is slow-path by design, so this row's
-- ceiling is above the default (rows.json).

function bench_boot()
    machine.boot{model = "iicx", ram = 8192, video_card = "824gc", video_mode = "gc_640x480_8bpp", rom = F"${vars.TEST_DATA}/roms/iix-iicx-se30-97221136.rom"}
    machine.rtc.time = 3000000000
    machine.scsi.attach_hd(F"${vars.TEST_DATA}/apps/marathon_8_24gc.img", 0)
    machine.scheduler.run(200000000)
    -- Double-click Marathon in the folder window the image opens with.
    machine.input.mouse.move(237, 157, "global")
    mac.wait_cursor(20)
    machine.input.mouse.click(true)
    machine.input.mouse.click(false)
    mac.wait_mouse_taken(100000000)
    machine.scheduler.run(1000000)
    machine.input.mouse.click(true)
    machine.input.mouse.click(false)
    mac.wait_mouse_taken(100000000)
    -- Mid-window of the main menu: drawn by +75 M, demo from +100 M.
    machine.scheduler.run(85000000)
    machine.screen.match(F"${vars.BENCH_DIR}/../integration/iicx-marathon-music/marathon-menu-8bpp-640x480.png")
    bench_guard()
end

-- Marathon is the current application, still at 8 bpp.
function bench_guard()
    assert(not gs.truthy(function() return bench_app_is(0x0646696E, 0x6465) end), "iicx-marathon: back at the Finder")
    assert(machine.nubus.slot[9].card.framebuffer.depth == 8, "iicx-marathon: the GC left 8 bpp")
    assert(machine.debug.mac.globals.read("ApplZone") ~= machine.debug.mac.globals.read("SysZone"), "iicx-marathon: no application heap")
end
