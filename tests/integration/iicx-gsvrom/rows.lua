local mac = dofile("../lib/mac.lua") -- NOTE: no direct mac.lua include (this file is included by another); the library runs once per chunk
-- Row bodies for iicx-gsvrom, transcribed BY SCRIPT from the four
-- directories this suite absorbed (iicx-gsvrom-video-modes, -24ac,
-- -824gc, -custom-mode). Mechanical edits only: the media insert that
-- used to come from each config's fd= now follows every machine.boot,
-- screen.match became the library's check()/check_ex() so REGEN works,
-- and a report_perf call was appended. The sweep's 10 cells and their
-- sense/PRAM seeding are byte-preserved — every row already names its
-- card and mode, so none of them can inherit staging from a row above.

function row_gsvrom_sweep()
    -- Integration test: IIcx Video Modes — the 8•24's substitute ROM
    --
    -- Clone of ../iicx-video-modes running the 8•24 on the emulator's
    -- substitute declaration ROM, the GS vROM (docs/internals/core/
    -- peripherals/nubus_generic_vrom.md).  Differences from the real-vROM
    -- suite:
    --
    --   * `rom=substitute` — no vROM file is consulted (the offer registry
    --     is bypassed by construction).
    --   * Mode selection via the slot's `mode=`; the seeding step writes the
    --     same slot-9 sPRAMRec bytes the real suite pokes by hand (savedMode
    --     $80..$83, sister $Ax).
    --   * Its own reference PNGs: the GS ROM ships identity gamma for every
    --     monitor, so 21" Kong renders neutral (no Apple gamma
    --     pre-correction to invert) and the gray desktop pattern comes from
    --     the GS driver's own GrayScreen fill.
    --
    -- Boot budget per cell: straight into the Welcome window, as in
    -- iicx-video-modes -- the machine's PRAM already skips the startup-drive
    -- wait.  Each budget is the middle of that cell's measured window
    -- (44..51M for most; 46..54M for the 15" and 21" 8 bpp cells).

    -- --- 13" RGB at 1/2/4/8 bpp --------------------------------------------------
    machine.boot{model = "iicx", ram = 8192, slots = "9=mdc_8_24,rom=substitute,mode=13in_rgb_1bpp", rom = vars.ROM}
    machine.floppy.drive[0].insert("../../data/systems/System_7_0_1.image")
    machine.scheduler.run(48000000)
    assert(machine.id == "iicx", "machine.id != iicx")
    assert(machine.screen.source.width == 640, "13in_rgb 1bpp width != 640")
    assert(machine.screen.source.height == 480, "13in_rgb 1bpp height != 480")
    assert(machine.rtc.pram.peek(0x48) == 0x80, "13in_rgb 1bpp savedMode != 0x80")
    assert(machine.rtc.pram.peek(0x49) == 0xa6, "13in_rgb 1bpp sister != 0xa6")
    assert(machine.memory.peek.l(0xf9200208, "physical") == 0x80, "13in_rgb 1bpp CLUTPBCR != 0x80")
    assert(machine.memory.peek.l(0xf920000c, "physical") == 0x14, "13in_rgb 1bpp RowWords != 0x14")
    mac.check("goldens/welcome-13in_rgb-640x480-1bpp.png")
    mac.report_row("7.0.1", "gsvrom", "rom-stage 640x480x1 13in_rgb")

    machine.boot{model = "iicx", ram = 8192, slots = "9=mdc_8_24,rom=substitute,mode=13in_rgb_2bpp", rom = vars.ROM}
    machine.floppy.drive[0].insert("../../data/systems/System_7_0_1.image")
    machine.scheduler.run(48000000)
    assert(machine.rtc.pram.peek(0x48) == 0x81, "13in_rgb 2bpp savedMode != 0x81")
    assert(machine.memory.peek.l(0xf9200208, "physical") == 0x88, "13in_rgb 2bpp CLUTPBCR != 0x88")
    assert(machine.memory.peek.l(0xf920000c, "physical") == 0x28, "13in_rgb 2bpp RowWords != 0x28")
    -- golden-collision-ok: welcome-13in_rgb-640x480-1bpp.png welcome-13in_rgb-640x480-2bpp.png
    -- - black-and-white splash, identical at both depths; the depth is proven by
    -- the savedMode/RowWords asserts above. Same pair as iicx-video-modes.
    mac.check("goldens/welcome-13in_rgb-640x480-2bpp.png")
    mac.report_row("7.0.1", "gsvrom", "rom-stage 640x480x2 13in_rgb")

    machine.boot{model = "iicx", ram = 8192, slots = "9=mdc_8_24,rom=substitute,mode=13in_rgb_4bpp", rom = vars.ROM}
    machine.floppy.drive[0].insert("../../data/systems/System_7_0_1.image")
    machine.scheduler.run(48000000)
    assert(machine.rtc.pram.peek(0x48) == 0x82, "13in_rgb 4bpp savedMode != 0x82")
    assert(machine.memory.peek.l(0xf9200208, "physical") == 0x90, "13in_rgb 4bpp CLUTPBCR != 0x90")
    assert(machine.memory.peek.l(0xf920000c, "physical") == 0x50, "13in_rgb 4bpp RowWords != 0x50")
    mac.check("goldens/welcome-13in_rgb-640x480-4bpp.png")
    mac.report_row("7.0.1", "gsvrom", "rom-stage 640x480x4 13in_rgb")

    machine.boot{model = "iicx", ram = 8192, slots = "9=mdc_8_24,rom=substitute,mode=13in_rgb_8bpp", rom = vars.ROM}
    machine.floppy.drive[0].insert("../../data/systems/System_7_0_1.image")
    machine.scheduler.run(48000000)
    assert(machine.rtc.pram.peek(0x48) == 0x83, "13in_rgb 8bpp savedMode != 0x83")
    assert(machine.memory.peek.l(0xf9200208, "physical") == 0x98, "13in_rgb 8bpp CLUTPBCR != 0x98")
    assert(machine.memory.peek.l(0xf920000c, "physical") == 0xa0, "13in_rgb 8bpp RowWords != 0xa0")
    mac.check("goldens/welcome-13in_rgb-640x480-8bpp.png")
    mac.report_row("7.0.1", "gsvrom", "rom-stage 640x480x8 13in_rgb")

    -- --- 12" RGB at 1/8 bpp ------------------------------------------------------
    machine.boot{model = "iicx", ram = 8192, slots = "9=mdc_8_24,rom=substitute,mode=12in_rgb_1bpp", rom = vars.ROM}
    machine.floppy.drive[0].insert("../../data/systems/System_7_0_1.image")
    machine.scheduler.run(48000000)
    assert(machine.screen.source.width == 512, "12in_rgb 1bpp width != 512")
    assert(machine.screen.source.height == 384, "12in_rgb 1bpp height != 384")
    assert(machine.rtc.pram.peek(0x48) == 0x80, "12in_rgb 1bpp savedMode != 0x80")
    assert(machine.rtc.pram.peek(0x49) == 0xa2, "12in_rgb 1bpp sister != 0xa2")
    mac.check("goldens/welcome-12in_rgb-512x384-1bpp.png")
    mac.report_row("7.0.1", "gsvrom", "rom-stage 512x384x1 12in_rgb")

    machine.boot{model = "iicx", ram = 8192, slots = "9=mdc_8_24,rom=substitute,mode=12in_rgb_8bpp", rom = vars.ROM}
    machine.floppy.drive[0].insert("../../data/systems/System_7_0_1.image")
    machine.scheduler.run(48000000)
    assert(machine.rtc.pram.peek(0x48) == 0x83, "12in_rgb 8bpp savedMode != 0x83")
    mac.check("goldens/welcome-12in_rgb-512x384-8bpp.png")
    mac.report_row("7.0.1", "gsvrom", "rom-stage 512x384x8 12in_rgb")

    -- --- 15" Portrait B&W at 1/8 bpp ---------------------------------------------
    machine.boot{model = "iicx", ram = 8192, slots = "9=mdc_8_24,rom=substitute,mode=15in_bw_1bpp", rom = vars.ROM}
    machine.floppy.drive[0].insert("../../data/systems/System_7_0_1.image")
    machine.scheduler.run(48000000)
    assert(machine.screen.source.width == 640, "15in_bw 1bpp width != 640")
    assert(machine.screen.source.height == 870, "15in_bw 1bpp height != 870")
    assert(machine.rtc.pram.peek(0x48) == 0x80, "15in_bw 1bpp savedMode != 0x80")
    assert(machine.rtc.pram.peek(0x49) == 0xa1, "15in_bw 1bpp sister != 0xa1")
    mac.check("goldens/welcome-15in_bw-640x870-1bpp.png")
    mac.report_row("7.0.1", "gsvrom", "rom-stage 640x870x1 15in_bw")

    machine.boot{model = "iicx", ram = 8192, slots = "9=mdc_8_24,rom=substitute,mode=15in_bw_8bpp", rom = vars.ROM}
    machine.floppy.drive[0].insert("../../data/systems/System_7_0_1.image")
    machine.scheduler.run(49000000)
    assert(machine.rtc.pram.peek(0x48) == 0x83, "15in_bw 8bpp savedMode != 0x83")
    mac.check("goldens/welcome-15in_bw-640x870-8bpp.png")
    mac.report_row("7.0.1", "gsvrom", "rom-stage 640x870x8 15in_bw")

    -- --- 21" RGB at 1/8 bpp (neutral grays — identity gamma, see header) ---------
    machine.boot{model = "iicx", ram = 8192, slots = "9=mdc_8_24,rom=substitute,mode=21in_rgb_1bpp", rom = vars.ROM}
    machine.floppy.drive[0].insert("../../data/systems/System_7_0_1.image")
    machine.scheduler.run(48000000)
    assert(machine.screen.source.width == 1152, "21in_rgb 1bpp width != 1152")
    assert(machine.screen.source.height == 870, "21in_rgb 1bpp height != 870")
    assert(machine.rtc.pram.peek(0x48) == 0x80, "21in_rgb 1bpp savedMode != 0x80")
    assert(machine.rtc.pram.peek(0x49) == 0xa7, "21in_rgb 1bpp sister != 0xa7")
    mac.check("goldens/welcome-21in_rgb-1152x870-1bpp.png")
    mac.report_row("7.0.1", "gsvrom", "rom-stage 1152x870x1 21in_rgb")

    machine.boot{model = "iicx", ram = 8192, slots = "9=mdc_8_24,rom=substitute,mode=21in_rgb_8bpp", rom = vars.ROM}
    machine.floppy.drive[0].insert("../../data/systems/System_7_0_1.image")
    machine.scheduler.run(50000000)
    assert(machine.rtc.pram.peek(0x48) == 0x83, "21in_rgb 8bpp savedMode != 0x83")
    mac.check("goldens/welcome-21in_rgb-1152x870-8bpp.png")
    mac.report_row("7.0.1", "gsvrom", "rom-stage 1152x870x8 21in_rgb")

    -- --- the card's declaration ROM is the generated blob, path-less, by CRC ----
    assert(machine.nubus.slot[9].card.id == "mdc_8_24", "slot $9 does not seat the 8•24")
    assert(machine.nubus.slot[9].card.substitute, "slot $9's 8•24 does not run its substitute ROM")
    assert(machine.nubus.slot[9].card.declrom.path == "builtin:mdc_8_24", "declaration ROM is not the generated one")
    assert(machine.nubus.slot[9].card.declrom.crc ~= 0, "the generated declaration ROM has no CRC")
    mac.report_perf("iicx-gsvrom/gsvrom-sweep", machine.scheduler.instr_count)
end

function row_gsvrom_24ac()
    -- The 24AC's substitute ROM: video modes ride the same PRAM-seeding path
    -- as the other cards; the extended-sense probe in the GS ROM picks the
    -- monitor.
    machine.boot{model = "iicx", ram = 8192, slots = "9=display_card_24ac,rom=substitute,mode=rgb_640x480_8bpp", rom = vars.ROM}
    machine.floppy.drive[0].insert("../../data/systems/System_7_0_1.image")
    machine.scheduler.run(48000000)
    assert(machine.screen.source.width == 640, "24ac 640x480 width != 640")
    assert(machine.screen.source.height == 480, "24ac 640x480 height != 480")
    assert(machine.rtc.pram.peek(0x48) == 0x82, "24ac savedMode != 0x82 (8bpp)")
    assert(machine.rtc.pram.peek(0x49) == 0x6b, "24ac sister != 0x6b")
    -- golden-collision-ok: welcome-13in_rgb-640x480-8bpp.png welcome-24ac-640x480-8bpp.png
    -- - two different cards driving the same 640x480x8 geometry render the same
    -- splash. Card identity is proven by the sPRAMRec asserts above (sister byte
    -- 0x6b is the 24AC), not by the pixels.
    mac.check("goldens/welcome-24ac-640x480-8bpp.png")
    mac.report_row("7.0.1", "gsvrom", "rom-stage 640x480x8 24ac")

    machine.boot{model = "iicx", ram = 8192, slots = "9=display_card_24ac,rom=substitute,mode=rgb_832x624_8bpp", rom = vars.ROM}
    machine.floppy.drive[0].insert("../../data/systems/System_7_0_1.image")
    machine.scheduler.run(58000000)
    assert(machine.screen.source.width == 832, "24ac 832x624 width != 832")
    assert(machine.screen.source.height == 624, "24ac 832x624 height != 624")
    assert(machine.rtc.pram.peek(0x48) == 0x82, "24ac savedMode != 0x82 (8bpp)")
    assert(machine.rtc.pram.peek(0x49) == 0x6c, "24ac sister != 0x6c")
    mac.check("goldens/welcome-24ac-832x624-8bpp.png")
    mac.report_row("7.0.1", "gsvrom", "rom-stage 832x624x8 24ac")
    mac.report_perf("iicx-gsvrom/gsvrom-24ac", machine.scheduler.instr_count)
end

function row_gsvrom_824gc()
    -- GC bring-up on the substitute ROM: boot the 6.0.8 GC system; the 8•24 GC
    -- extension matches the GS ROM's identity records and starts GC-OS on the
    -- card.
    machine.boot{model = "iicx", ram = 8192, slots = "9=824gc,rom=substitute", rom = vars.ROM}
    machine.rtc.time = 3000000000
    machine.scsi.bus.attach_hd("../../data/systems/system_6_0_8_20mb_8_24gc.img", 0)
    machine.scheduler.run(200000000)
    assert(machine.nubus.slot[9].card.gc.on == true, "accelerator did not turn on")
    assert(machine.nubus.slot[9].card.gc.state == "gc-on", "accelerator state != gc-on")
    assert(machine.nubus.slot[9].card.gc.error == 0, "accelerator posted an error")
    assert(machine.nubus.slot[9].card.gc.rpc_count > 0, "no RPCs serviced (bring-up never engaged)")
    mac.report_perf("iicx-gsvrom/gsvrom-824gc", machine.scheduler.instr_count)
end

function row_gsvrom_custom_mode()
    -- The 8•24 at a custom resolution, which takes its substitute ROM: the
    -- declaration ROM is generated
    -- with an 800x600 video sResource (the default 13" monitor's slot), the
    -- custom depth (8bpp) is PRAM-seeded, and the Welcome screen paints
    -- at 800x600, and the row runs on to the Finder.
    machine.boot{model = "iicx", ram = 8192, slots = "9=mdc_8_24,custom=800x600x8", rom = vars.ROM}
    machine.floppy.drive[0].insert("../../data/systems/System_7_0_1.image")
    machine.scheduler.run(130000000)
    assert(machine.screen.source.width == 800, "custom width != 800")
    assert(machine.screen.source.height == 600, "custom height != 600")
    assert(machine.rtc.pram.peek(0x48) == 0x83, "savedMode != 0x83 (8bpp)")
    assert(machine.rtc.pram.peek(0x49) == 0xa6, "sister != 0xa6 (default monitor)")
    mac.check("goldens/finder-custom-800x600-8bpp.png")
    -- A desktop cell, not a ROM-stage one: this row boots all the way to the
    -- Finder at a custom geometry the mode tables do not carry.
    mac.report_row("7.0.1", "gsvrom", "fd-boot custom-mode 800x600x8")
    mac.report_perf("iicx-gsvrom/gsvrom-custom-mode", machine.scheduler.instr_count)
end
