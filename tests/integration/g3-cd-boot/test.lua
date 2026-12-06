-- Mac OS 9.2.1 install CD -> Finder on a beige Power Macintosh G3, twice.
--
-- C1  the CD on the MESH bus as a SCSI CD-ROM (id 3, the profile's CD bay):
--     the ROM's SCSI Manager finds it, loads the disc's own CD driver, and
--     the 9.2.1 System on the CD runs to the Finder.  Exercises MESH's
--     select / command / data-in / status / message cycle under Apple's
--     driver (ACK held on the status byte), DBDMA channel 0, the NanoKernel's
--     decrementer re-post, and the Rage Pro accelerator through the
--     ATI extensions on the CD.
-- C2  the same disc as an ATAPI CD-ROM on ATA cell 0, device 1: the ROM's
--     ATA Manager probes the channel (signatures, IDENTIFY PACKET DEVICE),
--     reads the disc with READ(12) over DBDMA channel 11, and the disc's
--     driver asks MODE SENSE(10) page $2A; the long reads stream through a
--     short descriptor program re-armed on a parked channel.
--
-- MEDIA-GATED: $GS_EXTRA_MEDIA_DIR/macos-9.2.1/macos921.iso (the retail
-- Mac OS 9.2.1 CD as a 2048-byte-sector image).  The row skips without it.
--
-- The clock is pinned so the frames are reproducible; the menu-bar clock is
-- excluded from the match anyway.

local mac = dofile("../lib/mac.lua")

local cd = F"${vars.EXTRA_MEDIA}/macos-9.2.1/macos921.iso"

local function finder(label, golden)
    -- ~26 G instructions: Open Firmware, the 68k Start Manager's media hunt,
    -- the CD's System and extensions, the Finder opening the disc's window.
    machine.scheduler.run(26000000000)
    gs.try(function() return machine.screen.save(F"${mac.RESULTS_DIR}/${label}.png") end, nil)
    mac.check_ex(golden, 0, 440, 20, 640)
end

if mac.have_media(cd) then
    -- --- C1: SCSI CD-ROM on MESH ------------------------------------------------
    machine.boot{model = "pmg3dt", ram = 65536, rom = vars.ROM}
    machine.board.grackle.heathrow.rtc.time = "2026-10-01T12:00:00"
    assert(machine.board.grackle.heathrow.scsi.bus.attach_cdrom(cd, 3), "C1: attach the CD at SCSI id 3")
    finder("c1-scsi", "finder-cd.png")

    -- --- C2: ATAPI CD-ROM on ATA cell 0, device 1 -------------------------------
    machine.boot{model = "pmg3dt", ram = 65536, rom = vars.ROM}
    machine.board.grackle.heathrow.rtc.time = "2026-10-01T12:00:00"
    assert(machine.board.grackle.heathrow.ata.attach_cdrom(cd, 1), "C2: attach the CD as ATAPI unit 1")
    assert(gs.try(function() return machine.board.grackle.heathrow.ata.channel[0].device[0].type end, "none") == "none", "C2: the ATAPI drive is not on cell 0 device 1")
    assert(machine.board.grackle.heathrow.ata.channel[0].device[1].type == "cd", "C2: the ATAPI drive is not on cell 0 device 1")
    assert(gs.try(function() return machine.board.grackle.heathrow.ata.channel[1].device[0].type end, "none") == "none", "C2: the ATAPI drive is not on cell 0 device 1")
    assert(gs.try(function() return machine.board.grackle.heathrow.ata.channel[1].device[1].type end, "none") == "none", "C2: the ATAPI drive is not on cell 0 device 1")
    finder("c2-atapi", "finder-cd.png")
else
    mac.skip_test("g3-cd-boot (the Mac OS 9.2.1 CD is not under GS_EXTRA_MEDIA_DIR/macos-9.2.1/ -- see this row's header)")
end

quit()
