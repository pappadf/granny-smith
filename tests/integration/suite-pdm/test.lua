local run_pdm_75
-- PDM family suite — the family's acceptance rows.
--
-- Row map:
--
--   6100-75-hd   pm6100 × 7.5: SCSI cold boot to the Finder desktop,
--                desktop + About goldens, BootDrive set, BoxFlag identity
--   7100-75-hd   pm7100 × 7.5: same coverage on the 7100 board profile
--   8100-75-hd   pm8100 × 7.5: same, booting from the internal hard disk
--                on the fast bus (the 53CF96, AMIC DMA channel B).
--                16 MB — 24 MB is not in the 8100's ram_options (8 MB
--                soldered + paired 16 MB SIMMs), so this row also spreads
--                the RAM axis.
--   8100-75-24ac pm8100 x 7.5 with a Macintosh Display Card 24AC seated in
--                NuBus slot $C: the card's declaration ROM is enumerated by
--                the Slot Manager, its own video driver runs, and the OS
--                carries it as a second screen while the built-in video
--                keeps the menu bar.  The BART acceptance row.
--   8100-75-tfb  pm8100 x 7.5 with the Macintosh II Video Card on the
--                substitute ROM in slot $C, second screen again.
--   8100-75-24ac-slot-b  pm8100 x 7.5, the 24AC in slot $B as the only
--                screen: its slot interrupt (bit 2) is enabled and serviced,
--                so the cursor task in its slot queue runs.
--   pdm-nubus-empty  pm8100, ROM only, no card in any socket: the three
--                sockets enumerate as EMPTY and the ROM still reaches its
--                gray desktop.  Boot-media-free, so it is cheap; it guards
--                what matters most on this bridge (an empty slot that
--                answers $FF instead of faulting looks like a BROKEN card to
--                the Slot Manager, not like an empty one).
--   pdm-nubus-checkpoint  pm8100 + 24AC, ROM only: save/restore keeps the
--                machine, the card and the picture — the guard on the
--                checkpoint stream's BART and card-state blocks.
--   pdm-sound-in-device  The AWACS input engine, driven as .AppleSoundInput's
--                StartHardware programs it: the tone source lands in the
--                +$C000 half through the codec's mux and A/D gain, the
--                half's flag rises, the CD input reads silence.  Boot-free.
--   pdm-cd-device  A CD-ROM plugs into the Curio bus: CD-typed, read-only,
--                medium present, block size from the disc's own DDM.  This
--                is what the profile's has_cdrom:true rests on.  Boot-free,
--                so it does not disturb the desktop goldens above.
--
-- All three rows share one recipe (boot_pdm_75):
--
--   * machine.board.amic.rtc.time is pinned AFTER machine.boot (boot reseeds the RTC
--     from the host wall clock, so a pre-boot set is discarded).  Setting it
--     after boot makes the menu-bar clock byte-deterministic run to run —
--     it shows a fixed 0xE0000000 time instead of the host's, once the
--     Cuda Mode3Clock tick delivers the RTC to the OS (the clock region is
--     masked by check_ex regardless, but a deterministic clock is correct).
--   * No drive-spin-up wait.  On blank PRAM the Start Manager's
--     WaitForPollDrive polls ITTBOOT every 15 ticks until a 20 s timeout —
--     and on these single-Curio machines the poll can never succeed, so the
--     wait would always run to expiry.  The machine is built with PRAM that
--     disables the wait ($01 bit 7, rtc.h pram_defaults_t), as the web
--     build boots, so BootDrive is set by 450 M.  The disk's SCSI id
--     is named as the startup device through machine.board.amic.rtc.pram.boot_device;
--     the 7100 row puts its disk at id 2 to keep that honest.
--   * ~1.1 G more instructions cover boot blocks, CFM init, the
--     extensions parade, and the Finder through drawing the desktop;
--     wait_stable absorbs the tail.
--
-- The desktop goldens are pixel-identical across the three models (same
-- RAM, monitor, System) — About is what differs: Gestalt machine identity
-- renders the model name, so the About golden is the per-model proof.
-- Both checks exclude the menu-bar right corner (the 7.5 clock).

local mac = dofile("../lib/mac.lua")

local hd_75 = "../../data/systems/system_7_5_0_77mb_mode32_24ac.img"
-- An ordinary HD image served through attach_cdrom: "CD" is the device
-- type, not the mastering (see iici-cdrom-boot).  Already in gs-test-data.
local cd_disc = "../../data/systems/system_7_1_20mb_24ac_cd_32bit.img"
-- Floppy fixtures.  The 1.44 MB disk is Symantec's "Utilities Disk 2" — the
-- same image the IIcx row mounts, which is what makes it the cross-machine
-- positive control: if a PDM floppy row goes red while iicx-24ac-sysinfo
-- stays green, the fault is in this family's datapath and nowhere else.
-- It also carries two applications built differently on purpose — Fast Find
-- is a FAT binary (68k CODE resources plus a 190 KB PowerPC PEF in its data
-- fork) and System Info is PowerPC-only — so launching one reads a real PEF
-- off the floppy and hands it to CFM.
local fd_144 = "../../data/apps/Norton-Utils-Disk-2.image"
local fd_800 = "../../data/systems/SSW-6.08-800K/SSW 6.0.8-800k Disk1of4"
local fd_boot = "../../data/systems/SSW-7.6-1.4M/Install 1.img"

-- Boot `model` from the prepared 7.5 image, at SCSI id `id`, to a stable
-- Finder desktop.
local function boot_pdm_75(model, ram_kb, id)
    machine.boot{model = model, ram = ram_kb, rom = vars.ROM}
    run_pdm_75(model, id)
end

-- The same, on the machine just booted (a row whose document says more than
-- model and RAM boots it itself, then runs this).
function run_pdm_75(model, id)
    machine.board.amic.rtc.time = 0xE0000000
    -- The internal hard disk's bus: the 8100's fast bus behind the 53CF96
    -- (scsi[1], SCSI Manager bus 0), the Curio's on the 6100 and 7100
    local bus = model == "pm8100" and 1 or 0
    machine.board.amic.scsi[bus].bus.attach_hd(hd_75, id)
    -- The Start Manager's default startup device is the disk's own id --
    -- the core writes the PRAM bytes, as the web page asks it to.
    machine.board.amic.rtc.pram.boot_device = id
    -- Chip init, bus scan, driver load, DQE post -- and no spin-up wait: the
    -- machine's PRAM disables it (see header).  The Start Manager has
    -- committed to the disk by 450 M.
    machine.scheduler.run(450000000)
    assert(machine.debug.mac.globals.read("BootDrive") ~= 0, F"${model}: no startup device by 450 M")
    -- Boot blocks -> CFM init -> extensions parade -> Finder desktop.
    mac.wait_desktop(1500000000)
end

-- BARTExists — the ROM's own record of whether it found a NuBus bridge.
-- `TestForBart` reads $F0000000 under a bus-error handler at start-up and
-- clears the bit when the read faults, and the ROM's _HWPriv selector 12
-- tests it as `BTST #2,$2402` (AddrMapFlags, 68k logical low memory).  So
-- this reads the guest's conclusion, not ours: set on the 7100/8100, clear
-- on a 6100, whose bridge lives on an adapter card we do not model.
local function bart_exists()
    return (machine.cpu.mmu.peek(0x2402, 1) & 0x04) ~= 0
end

-- Shared post-boot facts + the two goldens for one model row.
local function pdm_75_row(model, ram_kb, boxflag, want_bart, id, finder, about)
    local t0 = machine.scheduler.host_user_ns
    boot_pdm_75(model, ram_kb, id)
    assert(machine.id == model, F"${model}: machine.id != ${model}")
    assert(machine.ram == ram_kb, F"${model}: machine.ram != ${ram_kb}")
    assert(machine.screen.source.width == 640, F"${model}: not in 640x480")
    assert(machine.screen.source.height == 480, F"${model}: not in 640x480")
    assert(machine.screen.source.depth == 8, F"${model}: not 8 bpp")
    -- The Start Manager committed to the SCSI drive.
    assert(machine.debug.mac.globals.read("BootDrive") ~= 0, F"${model}: BootDrive == 0 (no startup device)")
    -- DynamicBoxFlag identity (ladder L16 mechanism, per-model value) —
    -- read through the user-context window, so park in USER mode first.
    while (machine.cpu.msr & 0x4000) == 0 do machine.scheduler.run(1000) end
    assert(machine.cpu.mmu.peek(0xCB3, 1) == boxflag, F"${model}: BoxFlag ${machine.cpu.mmu.peek(0xCB3, 1)}, want ${boxflag}")
    -- ...and, read the same way, what the ROM concluded about BART.
    assert(bart_exists() == want_bart, F"${model}: BARTExists ${bart_exists()}, want ${want_bart}")
    mac.check_ex(finder, 0, 440, 20, 640)
    -- About This Macintosh: the Gestalt machine name end-to-end.
    mac.about_box()
    mac.check_about_clock(about)
    -- Phase 0 throughput floor of the predecoded-cores proposal: the 601
    -- interpreter under the 68K emulator, MMU on: measured 76 MIPS on the
    -- assert-enabled build, floor well below.
    mac.mips_floor(F"${model}-75-hd", t0, 20)
    mac.report_row("7.5", "ariel", "hd-boot 53c96 about")
    mac.report_perf(F"suite-pdm/${model}-75-hd", machine.scheduler.instr_count)
end

-- golden-collision-ok: pm6100-7.5-640x480-finder.png pm7100-7.5-640x480-finder.png pm8100-7.5-640x480-finder.png — the same System 7.5 Finder desktop on the same 640x480x8 Ariel raster; pdm_75_row asserts each machine's BoxFlag and BART presence, and the three About-box goldens (which name the model) differ.
-- The 6100 is the row where BART must be ABSENT: its bridge ships on an
-- optional PDS adapter, so the probe faults and the machine boots anyway.
local function row_6100_75_hd() pdm_75_row("pm6100", 24576, 69, false, 0, "goldens/pm6100-7.5-640x480-finder.png", "goldens/pm6100-7.5-640x480-about.png") end
-- The disk at id 2, not 0: the startup device follows it.
local function row_7100_75_hd() pdm_75_row("pm7100", 24576, 106, true, 2, "goldens/pm7100-7.5-640x480-finder.png", "goldens/pm7100-7.5-640x480-about.png") end
local function row_8100_75_hd() pdm_75_row("pm8100", 16384, 59, true, 0, "goldens/pm8100-7.5-640x480-finder.png", "goldens/pm8100-7.5-640x480-about.png") end

-- ---- 8100-75-24ac -----------------------------------------------------------
-- The BART acceptance row: a Macintosh Display Card 24AC in NuBus slot $C of
-- an 8100, booting 7.5 all the way to the Finder.
--
-- Staging is a two-step because `machine.nubus.slot[N]` only exists once a
-- machine with that socket is built: boot the 8100 (zero instructions), park
-- the pick in slot $C, boot again.  That is the per-slot channel the
-- configuration dialog drives, and it is what pins "$C", not just "some
-- socket".
--
-- What the assertions actually prove, in order of strength:
--   * the card's framebuffer node reports 640x480 at 1 bpp — the card powers
--     on at 8 bpp, so a depth of 1 means the OS ran the card's own vROM
--     video driver and set the mode;
--   * the card's VRAM carries the 1-bpp gray dither InitGDevices paints into
--     every secondary screen (the same contract iicx-dual-display pins);
--   * the built-in video still owns the menu bar — the emulated machine
--     always has a monitor strapped to its HDI-45, so the ROM allocates the
--     built-in framebuffer and makes it the main screen, and the card comes
--     up as screen two; the desktop golden here is the ON-BOARD framebuffer;
--   * the other two sockets stay empty next to a populated one.
local function row_8100_75_24ac()
    machine.boot{model = "pm8100", ram = 16384, rom = vars.ROM, slots = "12=display_card_24ac,rom=substitute"}
    run_pdm_75("pm8100", 0)

    assert(machine.board.nubus_bridge.slot[12].card.name == "Macintosh Display Card 24AC (substitute ROM)", "slot C card != 24AC")
    assert(machine.board.nubus_bridge.slot[12].card.declrom.present, "slot C declaration ROM not present")
    -- The empty sockets either side of it are still empty — what an
    -- unpopulated BART window must look like, to us and to the Slot
    -- Manager alike.
    assert(not gs.ok(function() return machine.board.nubus_bridge.slot[11].card.name end), "slot B is populated")
    assert(not gs.ok(function() return machine.board.nubus_bridge.slot[13].card.name end), "slot D is populated")

    -- The OS drove the card: geometry and depth come from its driver.
    assert(machine.board.nubus_bridge.slot[12].card.framebuffer.base == 0xFC000000, "slot C framebuffer base != 0xFC000000")
    assert(machine.board.nubus_bridge.slot[12].card.framebuffer.width == 640, "slot C framebuffer width != 640")
    assert(machine.board.nubus_bridge.slot[12].card.framebuffer.height == 480, "slot C framebuffer height != 480")
    assert(machine.board.nubus_bridge.slot[12].card.framebuffer.depth == 1, "slot C framebuffer depth != 1 (driver never set the mode)")
    -- ...and painted it: the secondary-screen dither in the card's own VRAM.
    assert(machine.memory.peek.l(0xFC000000) == 0xAAAAAAAA, "slot C fb: no gray dither at row 0")
    assert(machine.memory.peek.l(0xFC004000) == 0xAAAAAAAA, "slot C fb: no gray dither at row 128")

    -- The bridge the card sits behind, as the ROM sees it.
    while (machine.cpu.msr & 0x4000) == 0 do machine.scheduler.run(1000) end
    assert(bart_exists(), "pm8100+24AC: BARTExists clear")
    -- The built-in video keeps the menu bar, and it is the SAME desktop the
    -- cardless row produces — a second screen off the canvas changes
    -- nothing on the first — so this row reuses that golden deliberately:
    -- the identity is itself the assertion.
    assert(machine.screen.source.width == 640, "screen.width != 640")
    assert(machine.screen.source.depth == 8, "built-in screen not 8 bpp")
    mac.check_ex("goldens/pm8100-7.5-640x480-finder.png", 0, 440, 20, 640)
    mac.report_row("7.5", "24ac", "nubus slot C hd-boot")
    mac.report_perf("suite-pdm/pm8100-75-24ac", machine.scheduler.instr_count)
end

-- ---- 8100-75-tfb ------------------------------------------------------------
-- The Macintosh II Video Card on the substitute ROM: the machine's ROM puts
-- its own driver in the place of a version 0 one for this card, and System
-- 7.5 replaces that one in turn.  The card's VRAM has the secondary screen's
-- gray and the built-in screen the usual desktop.
local function row_8100_75_tfb()
    machine.boot{model = "pm8100", ram = 16384, rom = vars.ROM, slots = "12=mac_ii_video_card,rom=substitute"}
    run_pdm_75("pm8100", 0)
    local c = machine.board.nubus_bridge.slot[12].card
    assert(c.substitute, "slot C card is not on the substitute ROM")
    assert(machine.memory.peek.l(0xFCC00020) == 0xAAAAAAAA, "slot C fb: no gray dither at row 0")
    mac.check_ex("goldens/pm8100-7.5-640x480-finder.png", 0, 440, 20, 640)
    mac.report_row("7.5", "tfb", "nubus slot C hd-boot")
end

-- ---- 8100-75-24ac-slot-b ----------------------------------------------------
-- A 24AC in the first connector, slot $B, as the ONLY screen (monitor=none).
-- The card's slot interrupt is on pseudo-VIA2 slot bit 2; the cursor VBL
-- task lives in that slot's queue, so it only runs when the bit's enable
-- holds.  A global mouse move sets CrsrNew and the task clears it: if the
-- slot interrupt is never serviced, CrsrNew stays set and the cursor freezes.
local function row_8100_75_24ac_slot_b()
    machine.boot{model = "pm8100", ram = 16384, rom = vars.ROM, monitor = "none", slots = "11=display_card_24ac,rom=substitute"}
    run_pdm_75("pm8100", 0)
    local c = machine.board.nubus_bridge.slot[11].card
    assert(c.name == "Macintosh Display Card 24AC (substitute ROM)", "slot B card != 24AC")
    assert(c.framebuffer.base == 0xFB000000, "slot B framebuffer base != 0xFB000000")
    assert((machine.board.amic.slot_ier & 0x04) ~= 0, "slot B interrupt enable (bit 2) not set by the ROM")
    for i, xy in ipairs({{200, 200}, {300, 250}, {250, 150}}) do
        machine.input.mouse.move(xy[1], xy[2], "global")
        mac.wait_cursor(30)
        assert(machine.debug.mac.globals.read("CrsrNew") == 0, F"move ${i}: CrsrNew stuck (slot B interrupt not serviced)")
    end
    mac.report_row("7.5", "24ac", "nubus slot B main-screen cursor")
end

-- ---- pdm-nubus-empty --------------------------------------------------------
-- Every socket empty, ROM only: the cheap guard for the fault semantics.
--
-- With no card, the Slot Manager's declaration-ROM probe of $FBFFFFFF /
-- $FCFFFFFF / $FDFFFFFF must take a RECOVERABLE bus error per slot and move
-- on, and the Start Manager's "VidReset" probe of the PDS window at
-- $FEFFFF00 must do the same before the Slot Manager even runs.  A window
-- that answered $FF instead would look like a broken card, and one that
-- faulted unrecoverably would never reach a desktop at all — so "the sockets
-- are declared, they are empty, and the ROM still gets to its gray desktop"
-- is exactly the shape of this contract.
local function row_pdm_nubus_empty()
    machine.boot{model = "pm8100", ram = 16384, rom = vars.ROM}
    machine.board.amic.rtc.time = 0xE0000000
    assert(not gs.ok(function() return machine.board.nubus_bridge.slot[12].card.name end), "slot C is populated")
    -- machine.board.amic — the AMIC has no per-source mask of its own, so
    -- `enabled` reports all six ICR sources and the masking that matters is
    -- one level down in the pseudo-VIA2 IERs, which the node also carries.
    assert(machine.board.amic.chip == "AMIC", "pdm-nubus-empty: machine.board.amic missing")
    assert(machine.board.amic.enabled == 0x3F, "pdm-nubus-empty: AMIC should report six ICR sources")
    assert(machine.board.amic.mode == 0, "pdm-nubus-empty: AMIC INTMODE should be 0 out of reset")

    -- The built-in Ethernet: the ID PROM at $50F08000 (one byte per 16-byte
    -- slot, read at $x1) holds the station address bit-reversed, its eight
    -- bytes XOR to $FF (.ENET's open checksum); the MACE in Curio at
    -- $50F0A000 answers with the B0 Curio's chip ID $0940 in CHIPID.
    local xor = 0
    for n = 0, 7 do xor = xor ~ machine.memory.peek.b(0x50F08001 + n * 0x10) end
    assert(xor == 0xFF, F"pdm: Ethernet ID PROM bytes XOR to ${xor}, want $FF")
    assert(machine.memory.peek.b(0x50F08001) == 0x40, "pdm: ID PROM byte 0 is not the bit-reversed $02")
    assert(machine.memory.peek.b(0x50F0A100) == 0x40 and machine.memory.peek.b(0x50F0A110) == 0x09, "pdm: MACE CHIPID is not $0940")
    assert(not gs.ok(function() return machine.board.nubus_bridge.slot[11].card.name end), "slot B is populated")
    assert(not gs.ok(function() return machine.board.nubus_bridge.slot[13].card.name end), "slot D is populated")
    -- The connectors are $B/$C/$D (pseudo-VIA2 slot bit = slot - 9, bits
    -- 2/3/4, each with its own enable); $E is the PDS video pseudo-slot,
    -- decoded by BART but not a socket.  A boot document can only seat a
    -- card in a declared socket, so a $E socket would make this boot succeed.
    assert(not gs.truthy(function() return machine.boot{model = "pm8100", ram = 16384, rom = vars.ROM, slots = "14=display_card_24ac"} end), "slot $E is declared a socket; the connectors are B/C/D (see pdm.c)")
    -- Chip init, the slot scan, and on to the "insert disk" gray desktop.
    machine.scheduler.run(360000000)
    while (machine.cpu.msr & 0x4000) == 0 do machine.scheduler.run(1000) end
    assert(bart_exists(), "pm8100: BARTExists clear with the bridge present")
    -- The Slot Manager got through the scan and built its sInfo list: the
    -- guest-side proof that the faults were RECOVERED, not merely taken.
    assert(machine.debug.mac.globals.read("SInfoPtr") ~= 0, "Slot Manager built no sInfo list")
    assert(machine.screen.checksum() ~= 0, "no picture after the slot scan")
    mac.report_row("rom", "bart", "rom-stage empty sockets")
end

-- ---- pdm-nubus-checkpoint ---------------------------------------------------
-- Save and restore an 8100 with a card seated, ROM only.
--
-- The PDM checkpoint tail grew a BART block and a card-state block with this
-- work, and a stream that reads back in the wrong order corrupts the HMC/AMIC
-- registers silently rather than loudly — so this row pins the round trip:
-- same machine, same card in the same socket on the same (substitute) ROM,
-- same picture, and it still runs afterwards.
local function row_pdm_nubus_checkpoint()
    machine.boot{model = "pm8100", ram = 16384, rom = vars.ROM, slots = "12=display_card_24ac,rom=substitute"}
    machine.board.amic.rtc.time = 0xE0000000
    assert(machine.board.nubus_bridge.slot[12].card.name == "Macintosh Display Card 24AC (substitute ROM)", "slot C did not seat the 24AC")
    machine.scheduler.run(360000000)
    local before = machine.screen.checksum()
    assert(checkpoint.save(F"${mac.RESULTS_DIR}/pdm-nubus.gs"), "checkpoint save failed")
    assert(checkpoint.load(F"${mac.RESULTS_DIR}/pdm-nubus.gs"), "checkpoint load failed")
    assert(machine.id == "pm8100", "restored machine is not a pm8100")
    assert(machine.ram == 16384, "restored machine lost its RAM size")
    assert(machine.board.nubus_bridge.slot[12].card.name == "Macintosh Display Card 24AC (substitute ROM)", "card gone after restore")
    assert(machine.screen.checksum() == before, "picture changed across the restore")
    -- ...and the restored machine is live, not frozen.
    machine.scheduler.run(20000000)
    assert(machine.screen.checksum() == before, "picture changed after running on")
    mac.report_row("rom", "24ac", "rom-stage nubus checkpoint")
end

-- ---- cd-device --------------------------------------------------------------
-- The plug contract for a CD-ROM on the Curio bus, which is what the profile's
-- has_cdrom claim rests on.  A CD is an ordinary SCSI target — no CD-specific
-- hardware sits behind it — so the assertions are the ones the IIci row makes:
-- CD-typed, read-only, medium present, and the 2048-byte Mode 1 sector a
-- CD-ROM drive presents regardless of how the disc's partition map is
-- addressed.
--
-- Deliberately device-level and boot-free: attaching a disc to a booting row
-- would put a CD icon on the desktop and invalidate the goldens above.
local function row_pdm_cd_device()
    machine.boot{model = "pm7100", ram = 24576, rom = vars.ROM}
    machine.board.amic.scsi[0].bus.attach_cdrom(cd_disc, 3)
    assert(machine.board.amic.scsi[0].bus.device[3].type == "cd", "cd-device: SCSI 3 is not a CD-ROM")
    assert(machine.board.amic.scsi[0].bus.device[3].read_only, "cd-device: CD-ROM is not read-only")
    assert(machine.board.amic.scsi[0].bus.device[3].present, "cd-device: no medium present")
    assert(machine.board.amic.scsi[0].bus.device[3].block_size == 2048, F"cd-device: block_size ${machine.board.amic.scsi[0].bus.device[3].block_size}, want 2048 (a CD-ROM's Mode 1 sector)")
    -- The HD slots the same bus already served must be undisturbed by it.
    assert(not machine.board.amic.scsi[0].bus.device[0].present, "cd-device: something is attached at SCSI 0")
    mac.report_row("rom", "curio", "rom-stage cd-device")
end

-- ---- pdm-floppy-mount -------------------------------------------------------
-- THE row this whole floppy datapath exists for: a 1.44 MB disk inserted into
-- a booted 7100 mounts in the Finder — and then an application launches off
-- it, which is a much stronger signal than a directory listing.
--
-- The application is "System Info", and which one it is matters.  The disk
-- carries two, built differently on purpose: Fast Find is a FAT binary (68k
-- CODE resources plus a PowerPC PEF in its data fork), and System Info is
-- PowerPC-ONLY — no CODE resource at all.  Launching the fat one would prove
-- the catalog and a fork read; launching the PowerPC-only one can only
-- succeed if a 237 KB PEF came off the floppy through the new datapath and
-- went into CFM, because there is no 68k code path for it to fall back to.
-- It is also something no 68k Mac in the fleet can do.
--
-- Read-only mount deliberately: a writable mount lets the Finder write back
-- window state, and the goldens should not depend on that.  Writes have their
-- own row below.
local function row_pdm_floppy_mount()
    boot_pdm_75("pm7100", 24576, 0)
    assert(machine.board.amic.floppy.type == "swim3", F"floppy controller type ${machine.board.amic.floppy.type}, want swim3")
    assert(not machine.board.amic.floppy.drive[0].present, "FD0 occupied before the insert")

    -- The family has ONE bay, so there is no drive 1 to put a disk in.
    assert(gs.try(function() return machine.board.amic.floppy.drive[1].present end, "none") == "none", "FD1 exists on a family with one bay")

    machine.board.amic.floppy.drive[0].insert(fd_144)
    assert(machine.board.amic.floppy.drive[0].present, "FD0 empty after insert")
    assert(machine.board.amic.floppy.drive[0].present, "FD0 disk node absent after insert")
    -- A fixed budget BEFORE the stability wait, deliberately: nothing on the
    -- desktop changes while the drive spins up, seeks and reads the volume,
    -- so a bare wait_stable would return three polls later having watched an
    -- idle screen.  600 M instructions covers the mount on this machine; the
    -- settle then absorbs the window opening.
    machine.scheduler.run(600000000)
    mac.wait_stable(900000000)
    -- No system error was raised mounting it (DSErrCode, 68k logical $AF0).
    assert(machine.cpu.mmu.peek(0xAF0, 2) == 0, F"system error ${machine.cpu.mmu.peek(0xAF0, 2)} mounting the floppy")
    mac.check_ex("goldens/pm7100-floppy-mount.png", 0, 440, 20, 640)

    -- System Info: the CFM-off-floppy check.  A FIXED budget, not a settle —
    -- this frame is deterministic (the RTC is pinned) but never quiescent,
    -- because the application animates, and a stability wait would either
    -- time out or land on an arbitrary frame.
    mac.double_click(264, 100)
    mac.run_until_match_ex("goldens/pm7100-floppy-sysinfo.png", 0, 440, 20, 640, 1500000000, 37000000)
    mac.check_ex("goldens/pm7100-floppy-sysinfo.png", 0, 440, 20, 640)
    mac.report_row("7.5", "swim3", "fd-mount ppc-launch")
    mac.report_perf("suite-pdm/pdm-floppy-mount", machine.scheduler.instr_count)
end

-- ---- pdm-floppy-800k --------------------------------------------------------
-- GCR, and the search order that gets there.  The driver's format detection
-- tries MFM1440K and MFM720K FIRST and every wrong-mode attempt must fail —
-- which on hardware it does by finding nothing it recognises, not by
-- returning a plausible wrong header.  The trace this row leaves behind shows
-- the drive strobed into MFM mode, no address header arriving, then strobed
-- into GCR mode and the headers starting; what the row asserts is the
-- outcome: an 800K System Tools disk mounts.
local function row_pdm_floppy_800k()
    boot_pdm_75("pm7100", 24576, 0)
    machine.board.amic.floppy.drive[0].insert(fd_800)
    assert(machine.board.amic.floppy.drive[0].present, "FD0 empty after insert")
    -- GCR: the driver's MFM attempts time out first, so the mount takes
    -- longer than the 1.44 MB one (see the note on the fixed budget above);
    -- the budget ends early once the mounted disk is on the screen.
    mac.run_until_match_ex("goldens/pm7100-floppy-800k.png", 0, 440, 20, 640, 900000000, 50000000)
    mac.wait_stable(1200000000)
    assert(machine.cpu.mmu.peek(0xAF0, 2) == 0, F"system error ${machine.cpu.mmu.peek(0xAF0, 2)} mounting the 800K disk")
    mac.check_ex("goldens/pm7100-floppy-800k.png", 0, 440, 20, 640)
    mac.report_row("7.5", "swim3", "fd-mount gcr800k")
    mac.report_perf("suite-pdm/pdm-floppy-800k", machine.scheduler.instr_count)
end

-- ---- pdm-floppy-write-eject -------------------------------------------------
-- Writes and the eject sequence.  The row makes the guest create a folder on
-- a writable floppy (File > New Folder) and then checks TWO things: that the
-- Finder shows it, and that the bytes reached the medium — the live image
-- instance's delta file grows, which it only can if the driver's escape-coded
-- write stream was parsed and its data field handed to image_write().
--
-- Why the delta and not an eject-and-re-insert round trip: the media layer
-- mints a FRESH instance for every writable mount, so re-inserting the same
-- base path would deliberately come back to the unmodified base.  The delta
-- is the medium, so it is the right thing to look at.
--
-- The eject half drives Special > Put Away on the disk icon: the driver seeks
-- away, strobes wEjectOn, and the volume leaves the desktop.  The medium is
-- inspected only AFTER that, deliberately — how much of a volume the Finder
-- has written back at any given instant is its business, and an 800K volume
-- was seen holding its writes long past the point where a 1.44 MB one had
-- flushed them.
local function row_pdm_floppy_write_eject()
    boot_pdm_75("pm7100", 24576, 0)
    machine.board.amic.floppy.drive[0].insert(fd_144, true)
    machine.scheduler.run(600000000)
    mac.wait_stable(900000000)
    local inst = machine.board.amic.floppy.drive[0].image.delta
    local delta = F"${inst}.delta"
    local before = files.path_size(delta)

    -- Activate the disk's window, then File > New Folder (cmd-N).
    mac.click(200, 140)
    machine.input.keyboard.down(0x37)
    machine.scheduler.run(2000000)
    machine.input.keyboard.press(0x2D)
    machine.scheduler.run(2000000)
    machine.input.keyboard.up(0x37)
    mac.wait_stable(600000000)
    assert(machine.cpu.mmu.peek(0xAF0, 2) == 0, F"system error ${machine.cpu.mmu.peek(0xAF0, 2)} writing to the floppy")
    mac.check_ex("goldens/pm7100-floppy-write.png", 0, 440, 20, 640)

    -- Select the disk icon on the desktop and Put Away (cmd-Y): the unmount
    -- flushes the volume and then the driver ejects it.
    mac.click(600, 95)
    machine.input.keyboard.down(0x37)
    machine.scheduler.run(2000000)
    machine.input.keyboard.press(0x10)
    machine.scheduler.run(2000000)
    machine.input.keyboard.up(0x37)
    mac.wait_stable(900000000)
    assert(not machine.board.amic.floppy.drive[0].present, "the disk is still in the drive after Put Away")
    -- ...and only NOW look at the medium.  Checking before the unmount would
    -- be checking the Finder's disk cache: how much of a volume it has
    -- written back at any given moment is its business, not ours.
    assert(files.path_size(delta) > before, F"nothing reached the medium (delta still ${before} bytes)")
    mac.report_row("7.5", "swim3", "fd-write fd-eject")
    mac.report_perf("suite-pdm/pdm-floppy-write-eject", machine.scheduler.instr_count)
end

-- ---- pdm-floppy-format ------------------------------------------------------
-- The whole-track format path, driven the way a user drives it: a blank
-- image goes in, the Finder offers to initialize it as "Macintosh 1.4 MB"
-- (which is itself the HD-media sense answering correctly), and the format
-- writes all 160 track images — 80 cylinders x 2 sides x 18 sectors.  Then
-- the OS verifies every sector it just laid down and writes a fresh HFS
-- volume, so the mounted, empty, writable disk at the end is the proof that
-- format and read agree with each other.
--
-- The longest row in the suite by a wide margin: the format and its verify
-- pass each cover the whole surface at 300 rpm, which is what they cost on
-- real hardware too.
local function row_pdm_floppy_format()
    boot_pdm_75("pm7100", 24576, 0)
    local blank = F"${vars.WORK_DIR}/pdm-blank-1440.img"
    assert(files.create(blank, "floppy", "1440K"), "could not create a blank 1.44 MB image")
    machine.board.amic.floppy.drive[0].insert(blank, true)
    mac.run_until_match_ex("goldens/pm7100-floppy-initdialog.png", 0, 440, 20, 640, 600000000, 50000000)
    mac.wait_stable(900000000)
    -- "This disk is unreadable... initialize?" -> Initialize -> Continue.
    mac.check_ex("goldens/pm7100-floppy-initdialog.png", 0, 440, 20, 640)
    mac.click(452, 232)
    mac.settle(300000000)
    mac.click(416, 168)
    mac.settle(12000000000)
    assert(machine.cpu.mmu.peek(0xAF0, 2) == 0, F"system error ${machine.cpu.mmu.peek(0xAF0, 2)} formatting the floppy")
    assert(machine.board.amic.floppy.drive[0].present, "the disk left the drive during the format")
    mac.check_ex("goldens/pm7100-floppy-format.png", 0, 440, 20, 640)
    mac.report_row("7.5", "swim3", "fd-format")
    mac.report_perf("suite-pdm/pdm-floppy-format", machine.scheduler.instr_count)
end

-- ---- pdm-floppy-boot --------------------------------------------------------
-- Cold boot from the floppy, with NO SCSI disk attached: the row that proves
-- the whole path rather than a piece of it.  The ROM's Start Manager finds the
-- drive, reads the boot blocks off it, and everything after that — the System
-- loading, its extensions, and the Mac OS 7.6 Installer coming up — is read
-- through the same datapath, one sector at a time, at 300 rpm.
--
-- Boot-media note: this is the 7.6 INSTALL disk, not Disk Tools.  Disk Tools 1
-- boots equally well and then refuses the machine ("This Disk Tools disk will
-- not work on this computer — use the disk labelled Disk Tools 2"), which is
-- Apple's own PowerPC-enabler gate and not something the emulator can help
-- with; Disk Tools 2 is not in the fixture set.  Reaching that alert is itself
-- a floppy boot, but the Installer is the one that keeps running.
local function row_pdm_floppy_boot()
    machine.boot{model = "pm7100", ram = 24576, rom = vars.ROM}
    machine.board.amic.rtc.time = 0xE0000000
    machine.board.amic.floppy.drive[0].insert(fd_boot)
    assert(machine.board.amic.floppy.drive[0].present, "boot floppy not in FD0")
    assert(not machine.board.amic.scsi[0].bus.device[0].present, "a SCSI disk is attached: this row must boot from the floppy")
    -- Boot blocks, System, extensions, then the Installer's welcome screen.
    -- A budget, not a settle: a floppy boot has long quiet stretches while
    -- the drive works, and a stability wait lands on the first of them — an
    -- empty menu bar, several billion instructions early.  The budget ends
    -- early once the Installer is on the screen.
    mac.run_until_match_ex("goldens/pm7100-floppy-boot.png", 0, 440, 20, 640, 7600000000, 250000000)
    mac.check_ex("goldens/pm7100-floppy-boot.png", 0, 440, 20, 640)
    mac.report_row("7.6", "swim3", "fd-boot")
    mac.report_perf("suite-pdm/pdm-floppy-boot", machine.scheduler.instr_count)
end

-- ---- row dispatch -----------------------------------------------------------

if mac.row_on("6100-75-hd") then
    if mac.have_media(hd_75) then
        mac.row("6100-75-hd", row_6100_75_hd)
    else
        echo("skip: 6100-75-hd (7.5 prepared image not fetched)")
    end
end
if mac.row_on("7100-75-hd") then
    if mac.have_media(hd_75) then
        mac.row("7100-75-hd", row_7100_75_hd)
    else
        echo("skip: 7100-75-hd (7.5 prepared image not fetched)")
    end
end
if mac.row_on("8100-75-hd") then
    if mac.have_media(hd_75) then
        mac.row("8100-75-hd", row_8100_75_hd)
    else
        echo("skip: 8100-75-hd (7.5 prepared image not fetched)")
    end
end

if mac.row_on("8100-75-24ac") then
    if mac.have_media(hd_75) then
        mac.row("8100-75-24ac", row_8100_75_24ac)
    else
        echo("skip: 8100-75-24ac (7.5 prepared image not fetched)")
    end
end

if mac.row_on("8100-75-tfb") then
    if mac.have_media(hd_75) then
        mac.row("8100-75-tfb", row_8100_75_tfb)
    else
        echo("skip: 8100-75-tfb (7.5 prepared image not fetched)")
    end
end
if mac.row_on("8100-75-24ac-slot-b") then
    if mac.have_media(hd_75) then
        mac.row("8100-75-24ac-slot-b", row_8100_75_24ac_slot_b)
    else
        echo("skip: 8100-75-24ac-slot-b (7.5 prepared image not fetched)")
    end
end

-- ---- pdm-swim3-reset --------------------------------------------------------
-- The SWIM3 is this family's floppy CONTROLLER, and it was the one controller
-- in the tree that survived a machine reset.  cfg->floppy (the drive and its
-- media) has always been reset by the shared chain; the chip in front of it was
-- not, on either PowerPC family.
--
-- Poke a non-zero Setup register (island $16000 + register 5 x $200), reset,
-- and require the documented power-on value back.  $24 is GCR + IBMDrive and
-- deliberately NOT $80, which is the self-clearing SoftReset bit and would
-- make the chip reset itself and prove nothing.
local function row_pdm_swim3_reset()
    machine.boot{model = "pm7100", ram = 24576, rom = vars.ROM}
    machine.scheduler.run(20000000)
    machine.memory.poke.b(0x50F16A00, 0x24)
    assert(machine.memory.peek.b(0x50F16A00) == 0x24, "pdm-swim3-reset: Setup did not take the poke")
    machine.reset()
    machine.scheduler.run(200000)
    assert(machine.memory.peek.b(0x50F16A00) == 0, "pdm-swim3-reset: SWIM3 Setup survived a machine reset")
    mac.report_perf("suite-pdm/pdm-swim3-reset", machine.scheduler.instr_count)
end

-- ---- pdm-sound-in-device -----------------------------------------------------
-- The AWACS input engine, programmed the way .AppleSoundInput's StartHardware
-- does: codec register 0 through the command port (mux and A/D gain), the
-- shared length (+$08/+$09) and rate (+$10), the flags cleared and both
-- buffer interrupts enabled (+$14), then input RUN (+$11 bit 7).  The DMA
-- window is placed at $40000.
local function codec_write(reg, value)
    machine.memory.poke.b(0x50F14001, (reg << 4) | ((value >> 8) & 0x0F))
    machine.memory.poke.b(0x50F14002, value & 0xFF)
    machine.memory.poke.b(0x50F14000, 0xC0)
end
local function be16s(addr)
    local v = machine.memory.peek.w(addr)
    return v >= 0x8000 and v - 0x10000 or v
end
local function row_pdm_sound_in_device()
    machine.boot{model = "pm7100", ram = 24576, rom = vars.ROM}
    machine.scheduler.run(5000000)
    local ain = machine.board.amic.sound.audioin
    assert(ain.source == "none" and ain.gain == 100, "pdm audioin: wrong defaults")
    assert(not machine.board.amic.sound.in_enabled, "pdm: sound input running out of reset")
    ain.source = "tone"
    machine.memory.poke.b(0x50F31000, 0x00)
    machine.memory.poke.b(0x50F31001, 0x04) -- the window at $40000
    codec_write(0, 0x400) -- the microphone, 0 dB on both channels
    machine.memory.poke.b(0x50F14008, 0x04)
    machine.memory.poke.b(0x50F14009, 0x00) -- 1024-frame halves
    machine.memory.poke.b(0x50F14010, 0x04) -- 44 100 Hz, output stopped
    machine.memory.poke.b(0x50F14014, 0xF0)
    machine.memory.poke.b(0x50F14014, 0x0C)
    machine.memory.poke.b(0x50F14011, 0x84) -- subframe 1, RUN
    assert(machine.board.amic.sound.in_enabled and ain.listening, "pdm: input RUN not seen")
    -- One half: 1024 frames at 44 100 Hz is 23.2 ms
    local spent = 0
    while (machine.memory.peek.b(0x50F14014) & 0x40) == 0 do
        assert(spent < 20000000, "pdm: the +$C000 half never completed")
        machine.scheduler.run(500000)
        spent = spent + 500000
    end
    -- The 600 Hz sawtooth from phase 0, through 0 dB: -12000 (+-1 dither)
    local first = be16s(0x4C000)
    assert(math.abs(first + 12000) <= 1, F"pdm sound in: first sample ${first}, want -12000")
    assert(math.abs(be16s(0x4C002) + 12000) <= 1, "pdm sound in: right channel")
    assert(ain.samples >= 1024, F"pdm audioin: ${ain.samples} frames pulled")
    -- Its DMA flag reaches the AMIC's summary ($50F2A00A bit 0)
    assert((machine.memory.peek.b(0x50F2A00A) & 0x01) ~= 0, "pdm: the sound-in flag is not in the DMA summary")
    -- The CD input: nothing drives it, the next half is silence
    codec_write(0, 0x200)
    machine.memory.poke.b(0x50F14014, 0x4C) -- ack half 0
    spent = 0
    while (machine.memory.peek.b(0x50F14014) & 0x80) == 0 do
        assert(spent < 20000000, "pdm: the +$E000 half never completed")
        machine.scheduler.run(500000)
        spent = spent + 500000
    end
    local loud = 0
    for i = 0, 63 do loud = math.max(loud, math.abs(be16s(0x4E000 + i * 4))) end
    assert(loud == 0, F"pdm sound in: the CD input carried ${loud}")
    machine.memory.poke.b(0x50F14011, 0x04)
    assert(not machine.board.amic.sound.in_enabled, "pdm: input RUN did not stop")
    mac.report_perf("suite-pdm/pdm-sound-in-device", machine.scheduler.instr_count)
end

mac.row("pdm-nubus-empty", row_pdm_nubus_empty)

mac.row("pdm-sound-in-device", row_pdm_sound_in_device)

mac.row("pdm-nubus-checkpoint", row_pdm_nubus_checkpoint)

if mac.row_on("pdm-floppy-mount") then
    if mac.have_media(hd_75) and mac.have_media(fd_144) then
        mac.row("pdm-floppy-mount", row_pdm_floppy_mount)
    else
        echo("skip: pdm-floppy-mount (7.5 image or the 1.44 MB floppy not fetched)")
    end
end

if mac.row_on("pdm-floppy-800k") then
    if mac.have_media(hd_75) and mac.have_media(fd_800) then
        mac.row("pdm-floppy-800k", row_pdm_floppy_800k)
    else
        echo("skip: pdm-floppy-800k (7.5 image or the 800K floppy not fetched)")
    end
end

if mac.row_on("pdm-floppy-write-eject") then
    if mac.have_media(hd_75) and mac.have_media(fd_144) then
        mac.row("pdm-floppy-write-eject", row_pdm_floppy_write_eject)
    else
        echo("skip: pdm-floppy-write-eject (7.5 image or the 1.44 MB floppy not fetched)")
    end
end

if mac.row_on("pdm-floppy-boot") then
    if mac.have_media(fd_boot) then
        mac.row("pdm-floppy-boot", row_pdm_floppy_boot)
    else
        echo("skip: pdm-floppy-boot (the 7.6 install floppy not fetched)")
    end
end

-- The format row is opt-in: it is minutes of emulated surface work and the
-- rest of the suite already covers the datapath it shares.  Run it with
--   make test-suite-pdm TEST_VARS="ROW=pdm-floppy-format"
if mac.ROW_FILTER == "pdm-floppy-format" then
    if mac.have_media(hd_75) then
        mac.row("pdm-floppy-format", row_pdm_floppy_format)
    else
        echo("skip: pdm-floppy-format (7.5 prepared image not fetched)")
    end
end

if mac.row_on("pdm-cd-device") then
    if mac.have_media(cd_disc) then
        mac.row("pdm-cd-device", row_pdm_cd_device)
    else
        echo("skip: pdm-cd-device (CD disc image not fetched)")
    end
end
mac.row("pdm-swim3-reset", row_pdm_swim3_reset)

mac.suite_done()
quit()
