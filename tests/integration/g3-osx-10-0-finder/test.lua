-- Mac OS X 10.0.3 -> Finder on a beige Power Macintosh G3, from ATA.
--
-- The disk is gs-test-data `systems/mac_os_x_10_0_3_2gb_g3_minimal.dmg`: a
-- 2 GB HFS+ volume with no Apple driver partition, so the emulator wraps it
-- with the GSDisk driver and the volume is partition 3: the configuration's
-- startup partition, which the G3's seeding makes boot-device
-- (`ide@20000/@0:3`) beside Apple's Mac OS X patch.  It is attached writable over a delta,
-- so the checked-in image is never written.
--
-- MEDIA-GATED on that disk: the row skips when the fetched test data
-- predates it (tests/data-version pins an earlier gs-test-data commit).
--
-- The chain: Open Firmware runs Apple's seeded nvramrc patch and `0 bootr`, loads
-- BootX from the HFS+ startup file, BootX loads mach_kernel and the kexts
-- from /System/Library/Extensions (10.0 has no Extensions.mkext); the
-- kernel finds the root on HeathrowATA, the Rage Pro's ROM ndrv senses the
-- 17" multiple-scan display (Apple's extended code $0B) and SystemStarter
-- brings up NetInfo; loginwindow logs `mini` in automatically and the
-- Finder opens the volume's window at 1024 x 768, the mode the disk
-- remembers for that display.
--
-- The disk carries no menu-bar clock (it lived in /Applications), and the
-- clock is pinned anyway.

local mac = dofile("../lib/mac.lua")

local hd = "../../data/systems/mac_os_x_10_0_3_2gb_g3_minimal.dmg"

if mac.have_media(hd) then
    machine.board.grackle.heathrow.rtc.time = "2026-10-01T12:00:00"
    machine.board.grackle.heathrow.ata.channel[0].device[0].insert(hd)
    assert(machine.board.grackle.heathrow.ata.channel[0].device[0].type == "hd", "the disk is not ATA bus 0's master")
    assert(gs.try(function() return machine.board.grackle.heathrow.ata.channel[0].device[1].type end, "none") == "none", "the disk is not ATA bus 0's master")
    assert(gs.try(function() return machine.board.grackle.heathrow.ata.channel[1].device[0].type end, "none") == "none", "the disk is not ATA bus 0's master")
    assert(gs.try(function() return machine.board.grackle.heathrow.ata.channel[1].device[1].type end, "none") == "none", "the disk is not ATA bus 0's master")
    assert(machine.board.grackle.display.monitor.id == "multiscan_17", "the configuration's 17\" monitor is not strapped")
    -- No nvram block in the configuration: the seeding wrote the patch and
    -- the startup partition's boot-device.
    local boot_device = machine.board.grackle.heathrow.nvram.getenv("boot-device")
    assert(boot_device == "/pci@80000000/mac-io@10/ide@20000/@0:3", "boot-device is " .. gs.str(boot_device))
    assert(machine.board.grackle.heathrow.nvram.getenv("boot-command") == "0 bootr", "the Mac OS X patch's boot-command is not seeded")

    -- Open Firmware, BootX, the kernel and its kexts, SystemStarter,
    -- loginwindow and the Finder: one 20 G run, then polls every 500 M up to
    -- 60 G.  The head start is one run in both modes because the boot is not
    -- indifferent to being sliced: polled every 500 M from power-on, the
    -- Finder's window comes up inactive.  Stay well inside 90 G, where the
    -- idle machine's Energy Saver puts the display to sleep.  The screen is
    -- Open Firmware's 640 x 480 until the ndrv sets the 17"'s 1024 x 768, and
    -- matching a golden of another size is an error, not a mismatch, so the
    -- match waits for the mode.
    machine.scheduler.run(20000000000)
    if mac.REGEN_MODE == "1" then
        mac.wait_stable(20000000000)
    else
        local spent = 20000000000
        local up = false
        if machine.screen.source.width == 1024 then up = machine.screen.matches("finder.png") end
        while spent < 60000000000 and not up do
            machine.scheduler.run(500000000)
            spent = spent + 500000000
            if machine.screen.source.width == 1024 then up = machine.screen.matches("finder.png") end
        end
        echo(F"the Finder after ${spent} of scheduler time")
    end
    -- The Finder's window is ACTIVE in the golden.  Which process holds
    -- the front when the window opens is a race in the login sequence, and
    -- it moves with boot timing (see the head start above); it went
    -- inactive when the DBDMA engine began writing every command's result
    -- word, as the architecture says, not only an interrupting one's, and
    -- active again when a DEC write stopped cancelling a latched
    -- decrementer request.  Both outcomes are a Finder at 1024 x 768; the
    -- golden pins today's.
    gs.try(function() return machine.screen.save(F"${mac.RESULTS_DIR}/finder.png") end, nil)

    -- The ndrv drives the Rage Pro at 1024 x 768 and the Finder is up.
    assert(machine.board.grackle.display.monitor.sensed_extended == 0x0B, F"the ndrv sensed extended code ${machine.board.grackle.display.monitor.sensed_extended:02x}, not the 17\"'s $0B")
    mac.check("finder.png")
    mac.report_perf("g3-osx-10-0-finder/finder", machine.scheduler.instr_count)
    echo("g3-osx-10-0-finder: Mac OS X 10.0.3 at the Finder")
else
    -- The perf gate reads this row's own skip line; skip_test marks the test.
    echo("skip: finder (the disk is not in this checkout's test data)")
    mac.skip_test("g3-osx-10-0-finder (systems/mac_os_x_10_0_3_2gb_g3_minimal.dmg is not in the fetched test data -- see this row's header)")
end
quit()
