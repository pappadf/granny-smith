-- AppleShare from the beige G3: Chooser -> AppleShare over LocalTalk.
-- See config.mk.  Coordinates are global, on the 640x480 desktop.

local mac = dofile("../lib/mac.lua")

local hd = "../../data/systems/mac_os_9_2_1_516mb_g3.img"

if mac.have_media(hd) then
    machine.boot{model = "pmg3dt", ram = 65536, rom = vars.ROM}
    machine.board.grackle.heathrow.rtc.time = "2026-10-01T12:00:00"
    machine.board.grackle.heathrow.scsi.bus.attach_hd(hd, 0)
    assert(appletalk.afp.volumes.add("Shared", F"${vars.WORK_DIR}/share").path == F"${vars.WORK_DIR}/share", "share not registered")
    -- The desktop with the Setup Assistant open (suite-gossamer's g3dt-hd).
    machine.scheduler.run(24000000000)

    -- Apple menu -> Chooser
    machine.input.mouse.move(300, 300, "global")
    mac.wait_cursor(20)
    machine.input.mouse.move(20, 8, "global")
    mac.wait_cursor(20)
    machine.input.mouse.click(true)
    machine.scheduler.run(60000000)
    machine.input.mouse.move(75, 86, "global")
    machine.scheduler.run(20000000)
    machine.input.mouse.click(false)
    machine.scheduler.run(1200000000)

    -- AppleShare: the NBP lookup goes out by DBDMA, the reply comes back in
    machine.input.mouse.move(148, 110, "global")
    mac.wait_cursor(20)
    machine.input.mouse.click(true)
    machine.input.mouse.click(false)
    mac.run_until_match("server-listed.png", 6000000000, 100000000)
    gs.try(function() return machine.screen.save(F"${mac.RESULTS_DIR}/server-listed.png") end, nil)
    mac.check("server-listed.png")
    assert(appletalk.stats.ddp_in > 0, "no DDP frame came from the guest")
    assert(appletalk.stats.llap_tx > 0, "the server answered nothing")

    -- Shared Folders -> OK -> Guest -> Connect: ASP over the same path, and
    -- the volume list
    machine.input.mouse.move(383, 111, "global")
    mac.wait_cursor(20)
    machine.input.mouse.click(true)
    machine.input.mouse.click(false)
    machine.scheduler.run(40000000)
    machine.input.mouse.move(510, 301, "global")
    mac.wait_cursor(20)
    machine.input.mouse.click(true)
    machine.input.mouse.click(false)
    machine.scheduler.run(3000000000)
    machine.input.mouse.move(461, 310, "global")
    mac.wait_cursor(20)
    machine.input.mouse.click(true)
    machine.input.mouse.click(false)
    mac.run_until_match("volume-list.png", 6000000000, 100000000)
    gs.try(function() return machine.screen.save(F"${mac.RESULTS_DIR}/volume-list.png") end, nil)
    mac.check("volume-list.png")
    assert(appletalk.afp.sessions.count == 1, "the G3 opened no ASP session")

    -- Mount it, close the Chooser, open the volume and drag its file to the
    -- hard disk: a run of full-size frames, each taken by the receive DMA
    machine.input.keyboard.press(0x24)
    machine.scheduler.run(3000000000)
    local function to(x, y)
        machine.input.mouse.move(x, y, "global")
        machine.scheduler.run(100000000)
    end
    local function click()
        machine.input.mouse.click(true)
        machine.scheduler.run(20000000)
        machine.input.mouse.click(false)
        machine.scheduler.run(20000000)
    end
    to(94, 66)
    click()
    machine.scheduler.run(500000000)
    to(592, 105)
    click()
    click()
    machine.scheduler.run(3000000000)
    local before = appletalk.afp.stats.bytes_read
    to(46, 88)
    machine.input.mouse.click(true)
    machine.scheduler.run(50000000)
    to(60, 120)
    to(300, 200)
    to(560, 60)
    to(592, 54)
    machine.input.mouse.click(false)
    machine.scheduler.run(8000000000)
    gs.try(function() return machine.screen.save(F"${mac.RESULTS_DIR}/copied.png") end, nil)
    local read = appletalk.afp.stats.bytes_read - before
    assert(read >= 200000, F"only ${read} of 200000 bytes were read in eight seconds")
else
    mac.skip_test(F"needs ${hd}")
end

quit()
