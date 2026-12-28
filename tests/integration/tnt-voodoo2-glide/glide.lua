local mac = dofile("../lib/mac.lua") -- NOTE: no direct mac.lua include (this file is included by another); the library runs once per chunk
-- The tnt-voodoo2-glide flow, as two functions: tnt-voodoo2-glide runs them
-- back to back, tnt-voodoo2-glide-sw plays the second from a checkpoint.

-- Boot Mac OS 8.1 with the Voodoo2 on backend `raster` and launch Quake 3Dfx
-- from the Finder: on return the launch is in the guest's queue.
function glide_to_launch(raster)
    -- The 8 MB board: the golden was captured on it (texture memory size
    -- changes where Glide places textures, so the command stream).
    machine.boot{model = "pm7500", ram = 65536, rom = vars.ROM, pci_card = "voodoo2", pci_option = F"raster=${raster},memory=8m"}
    assert(machine.board.pci_bridge[0].slot[1].card.regs.raster == raster, "the requested raster backend is installed")
    machine.board.pci_bridge[0].gc.rtc.time = "2026-04-26T21:30:36"
    machine.board.pci_bridge[0].gc.scsi[1].bus.attach_hd(img, 0)

    -- Mac OS 8.1 to the Finder with the ROM-less card seated the whole way.
    machine.scheduler.run(2600000000)
    assert(machine.debug.mac.globals.read("BootDrive") == 0x8023, "BootDrive not set (driver match / mount failed)")
    assert(machine.debug.mac.globals.read("DSErrCode") == 0, "system error during startup")

    -- --- Exactly ONE 3DfxGlideLib2.x fragment is registered. --------------------
    -- The Quake CD ships a Voodoo1-era library under the SAME fragment name;
    -- with both installed CFM may bind Glide to the library that cannot see
    -- a Voodoo2, and the failure is silent.  The shipped image has the
    -- collision removed; this pins it.  The CFM registry lives in the system
    -- heap — one entry, holding the fragment name, in this window.
    assert(#machine.debug.find.str("3DfxGlideLib2.x", 0x100000, 0x300000) == 1, "exactly one 3DfxGlideLib2.x registration")
    -- ...and registered-not-prepared: no Glide code is resident at boot
    -- (nothing imports it until a client launches).
    assert(#machine.debug.find.str("MacCheckBoardsInSystem", 0x0, 0x4000000) == 0, "Glide code is not resident before a client runs")

    -- The card is untouched: Mac OS loads no driver for a ROM-less card.
    assert(machine.board.pci_bridge[0].slot[1].card.regs.init_enable == 0x00014000, "initEnable untouched before the client runs (rev 4 CVG, fab 1)")
    assert((machine.board.pci_bridge[0].slot[1].card.config.command & 0x0002) == 0, "Memory Space still clear — nobody enabled it")

    -- --- Launch Quake 3Dfx from the Finder. -------------------------------------
    -- Dismiss the image's dirty-shutdown notice and the Energy Saver
    -- first-boot message (both close on Return), then navigate by
    -- type-select + Cmd-O: volume -> Quake folder -> the app.
    -- (Fixed budgets, not settle(): the Finder is still starting up behind
    -- a desktop that holds still, and the notices come up inside them.)
    machine.input.keyboard.press(0x24)
    machine.scheduler.run(300000000)
    machine.input.keyboard.press(0x24)
    machine.scheduler.run(300000000)
    machine.input.mouse.move(60, 380, "global")
    machine.scheduler.run(5000000)
    machine.input.mouse.click(true)
    machine.scheduler.run(2000000)
    machine.input.mouse.click(false)
    machine.scheduler.run(20000000)
    machine.input.keyboard.type("Macintosh HD")
    mac.wait_keys_taken(100000000)
    mac.settle(50000000)
    machine.input.keyboard.down(0x37)
    machine.scheduler.run(2000000)
    machine.input.keyboard.press(0x1F)
    machine.scheduler.run(2000000)
    machine.input.keyboard.up(0x37)
    mac.wait_keys_taken(100000000)
    mac.settle(200000000)
    machine.input.keyboard.type("Quake")
    mac.wait_keys_taken(100000000)
    mac.settle(50000000)
    machine.input.keyboard.down(0x37)
    machine.scheduler.run(2000000)
    machine.input.keyboard.press(0x1F)
    machine.scheduler.run(2000000)
    machine.input.keyboard.up(0x37)
    mac.wait_keys_taken(100000000)
    mac.settle(200000000)
    machine.input.keyboard.type("Quake 3Dfx")
    mac.wait_keys_taken(100000000)
    mac.settle(50000000)
    machine.input.keyboard.down(0x37)
    machine.scheduler.run(2000000)
    machine.input.keyboard.press(0x1F)
    machine.scheduler.run(2000000)
    machine.input.keyboard.up(0x37)
end

-- From the launch: the driver's detection against the model, then the game,
-- ending on the in-game frame `golden`; `perf_row` names the @@PERF record.
function glide_play(golden, raster, perf_row)
    -- Give the client its whole detection run: CFM prepares GlideLib2.x,
    -- MacCheckBoardsInSystem walks the Name Registry, and
    -- grSstQueryHardware drives the full bring-up and self-tests.
    machine.scheduler.run(3500000000)

    -- --- The REAL driver drove the card. ----------------------------------------
    -- (No string-residency check here: under the image's virtual memory the
    -- library's loader strings need not be physically resident after the
    -- prepare — the card state below is the evidence that it ran.)
    -- It enabled Memory Space itself through the Expansion Manager
    -- (Apple p.97: cleared before the OS loads; the driver's job)...
    assert((machine.board.pci_bridge[0].slot[1].card.config.command & 0x0002) ~= 0, "the driver enabled Memory Space itself")
    -- ...opened both initEnable gates (fbiInit writes + PCI FIFO)...
    assert((machine.board.pci_bridge[0].slot[1].card.regs.init_enable & 0x3) == 0x3, "initEnable[1:0] opened by the driver")
    -- ...enabled the PPC byte-swizzle register path, exactly as 3dfx said a
    -- big-endian host should (V2 p.52)...
    assert((machine.board.pci_bridge[0].slot[1].card.regs.fbi_init0 & 0x8) ~= 0, "fbiInit0[3]: the PPC driver enabled byte swizzling")
    -- ...enabled LFB reads for its memory probes...
    assert((machine.board.pci_bridge[0].slot[1].card.regs.fbi_init1 & 0x8) ~= 0, "fbiInit1[3]: LFB reads enabled")
    -- ...detected the ICS5342 and — the query does not stall anywhere, so
    -- by this point grSstWinOpen has already run — programmed the FULL
    -- graphics clock (the 16 MHz bring-up clock was an earlier step of the
    -- same guest-driven PLL sequence) — 50 + fbiInit7[7:2] MHz from the
    -- read-only fb_data straps, the ~90 MHz core of the strapped board...
    local GKHZ = machine.board.pci_bridge[0].slot[1].card.dac.graphics_khz
    assert(GKHZ > 80000 and GKHZ < 100000, "the DAC runs the full graphics clock grSstWinOpen programmed")
    -- ...and ran its render-based self-tests through the rasteriser: the
    -- dither calibration (256 flat triangles, unique un-dither sums), the
    -- TMU census (send-config triangles) and both TMUs' memory sensing.
    assert(machine.board.pci_bridge[0].slot[1].card.regs.read(0x25C) > 200, "the driver's self-tests drew hundreds of triangles")
    assert(machine.board.pci_bridge[0].slot[1].card.regs.read(0x15C) > 100000, "...and they filled pixels through the pipeline")
    -- The idle contract held the whole way: every one of the driver's
    -- unbounded status polls returned, or this row would never have reached
    -- this line.
    assert((machine.board.pci_bridge[0].slot[1].card.regs.status & 0x380) == 0, "the card reports idle after the whole detection")

    echo(F"tnt-voodoo2-glide: grSstQueryHardware completed against the model (raster=${raster})")

    -- --- ...and then the game RENDERS. ------------------------------------------
    -- Keep running to the same instruction count as the reference frame:
    -- by now Quake has opened the screen (grSstWinOpen), taken over the
    -- monitor, and is deep in its attract demo, drawing thousands of
    -- textured triangles per frame through the CMDFIFO's setup path.
    machine.scheduler.run(1300000000)
    assert(machine.board.pci_bridge[0].slot[1].card.video.drives_monitor, "the Voodoo drives the monitor in-game (pass-through switched)")
    assert((machine.board.pci_bridge[0].slot[1].card.regs.read(0x24C) & 0x100) ~= 0, "fbiInit7[8]: the guest enabled the CMDFIFO")
    assert(machine.board.pci_bridge[0].slot[1].card.regs.read(0x25C) > 1000000, "the demo pushed over a million setup-path submissions")
    assert(machine.board.pci_bridge[0].slot[1].card.regs.read(0x15C) > 100000, "...rasterised through the pixel pipeline")
    -- The frame itself: a lit, textured, mip-mapped, dithered in-game demo
    -- frame — inspected by hand at capture (health 83, 11 shells, the full
    -- status bar, the LOADING plaque of the demo's next map over the last
    -- frame drawn).  Deterministic: the whole launch is scripted and the
    -- scheduler is instruction-exact — so the frame moves whenever the
    -- guest's work before this count does (recaptured when Grand
    -- Central's Ethernet PROM let Quake's network start-up open the MACE).
    -- (Played from a restored checkpoint the demo is a few frames
    -- elsewhere at this count, so the -sw row's golden is its own: see
    -- that row.)
    -- A mismatch keeps the frame it got, as fail-<golden> in the results
    -- directory (CI uploads it), so a recapture can be reviewed.
    if mac.REGEN_MODE == "1" then
        mac.check(golden)
    else
        assert(machine.screen.match_or_save(golden, F"${mac.RESULTS_DIR}/fail-${golden}"), F"screen does not match '${golden}'")
    end
    mac.report_perf(perf_row, machine.scheduler.instr_count)

    echo(F"tnt-voodoo2-glide: Quake renders in-game frames through the model (raster=${raster})")
end
