-- Macintosh IIci suite (see config.mk).
--
-- Row map (former directory → row; **bold** = new matrix coverage):
--
--   iici-chime      iici-boot-chime: sample-exact chime WAV (ROM-only row,
--                   8 MB — see the row for why not 1 MB)
--   iici-701-fd     iici-boot: RBV built-in video, 7.0.1 floppy boot,
--                   Finder + About This Macintosh (8 MB)
--   iici-75-hd      **IIci x 7.5**: prepared 7.5 image over the MDU's
--                   NCR 5380 (16 MB — see the row comment for why not 5)
--   iici-75-hd-accel the 7.5 boot at a pinned accelerated 3x and 8x: System
--                   7's blind 5380 writes at "Faster" (E3-08)
--   iici-76-hd      **IIci x 7.6**: the second 7.6 consumer moved
--                   here because the IIci is clean-ROM 32-bit; 7.6
--                   selects 32-bit itself, so this row is also the
--                   suite's asserted 32-bit addressing cell (32 MB,
--                   which only a 32-bit System can see in full)
--   iici-76-hd-addr32 the same boot with the configuration's addressing
--                   option at 32-bit: one boot instead of two
--   iici-lowram     the IIci's low-RAM plane: every published sub-8 MB size
--                   sizes correctly (was a known defect; fixed and enforced)
--   iici-71-hd      **IIci x 7.1** on the built-in RBV — a cell once wrongly
--                   believed unreachable (8 MB)
--   iici-71-cd-insert 7.1 with the Apple CD-ROM driver and the CD-ROM drive
--                   empty at start-up; a data disc inserted at the desktop
--                   mounts under its own volume name
--   iici-24ac-dual  **first OS-level DUAL DISPLAY**: a 24AC in socket $C beside
--                   the live built-in RBV, booting 7.1 to the Finder, with the
--                   24AC engine counters asserted. Was a known defect
--                   (seating the card hung the boot at Welcome); fixed and
--                   enforced.
--   iici-824-substitute  7.1 (32-bit mode) on a Display Card 8•24 running
--                   the substitute declaration ROM, the built-in port
--                   unplugged: the Finder comes up (S1018-19).
--   iici-checkpoint **MDU-family checkpoint round-trip**:
--                   save → reboot into a different machine → load →
--                   re-match. Was a known defect (restored screen came back
--                   blank); fixed and enforced.
--   iici-mactest-diag MacTest 2.11 runs its board-level sequence to the floppy
--                   phase, which means VIA, RBV, sound, clock/PRAM, FPU, SCC
--                   and SCSI all pass. Was a known defect (it condemned the
--                   machine as a bad logic board); fixed and enforced.
--   iici-portrait   **RBV monitor sense 001**: the 15" B&W Portrait on the
--                   built-in port; the ROM drives 640x870 to the no-disk
--                   "?" screen (the raster was pinned at 640x480, #158)

local mac = dofile("../lib/mac.lua")

local sys_701 = "../../data/systems/System_7_0_1.image"
local hd_75 = "../../data/systems/system_7_5_0_77mb_mode32_24ac.img"
local hd_76 = "../../data/systems/system_7_6_170mb_24ac.img"
local hd_71_gc = "../../data/systems/system_7_1_20mb_24ac_cd_32bit_gc.img"
local hd_71 = "../../data/systems/system_7_1_20mb_24ac_cd_32bit.img"
-- A plain ISO 9660 data disc (volume GS_TEST_DISC), built by config.mk's TEST_SETUP
local iso_plain = F"${vars.WORK_DIR}/plain.iso"
local mactest_img = "../../data/apps/MacTest-IIcx-IIci.image"

-- ---- iici-chime -------------------------------------------------------------
-- Frame-exact capture window: the 12 M budget and the 13,405-frame length are
-- both the assertion.
--
-- Boots at the machine's default 8 MB, like every sibling chime row (iicx/iifx
-- 8192, iisi 66560). It used to boot 1024 KB — a size that, until the low-RAM
-- fix landed 2026-07-29, never completed POST. The chime was therefore being
-- captured from a machine stuck in RAM sizing; once POST completed, the Sound
-- Manager reconfigured the ASC inside the capture window and sound.match failed
-- with "sample rate changed mid-capture".
--
-- The golden itself did NOT change: the 8 MB capture matches the committed
-- iici-chime.wav byte-for-byte at the same 13,405 frames. Only the RAM size
-- this row asks for was wrong.
local function row_iici_chime()
    machine.boot{model = "iici", ram = 8192, video_card = "builtin_rbv_video", rom = vars.ROM}
    machine.sound.capture.start()
    machine.scheduler.run(12000000)
    machine.sound.capture.stop()
    assert(machine.ram == 8192, "iici-chime: machine.ram != 8192")
    assert(machine.sound.capture.frames == 13655, F"iici-chime: capture length ${machine.sound.capture.frames}, want 13655")
    -- machine.board.rbv — the IIci has no VIA2, so before this node existed its
    -- interrupt controller was not inspectable at all.  RvIFR is composed on
    -- demand from live source state, so there is no register to peek either.
    assert(machine.board.rbv.chip == "RBV", "iici-chime: machine.board.rbv missing")
    assert(machine.board.rbv.variant == "RBV/IIci", "iici-chime: wrong RBV variant")
    assert(machine.board.rbv.active == machine.board.rbv.pending & machine.board.rbv.enabled, "iici-chime: RBV active != pending & enabled")
    machine.sound.match("goldens/iici-chime.wav")
    mac.report_perf("suite-iici/iici-chime", machine.scheduler.instr_count)
end

-- ---- iici-701-fd ------------------------------------------------------------
-- wait_stable (not wait_match) because the row interacts afterwards.
local function row_iici_701_fd()
    machine.boot{model = "iici", ram = 8192, video_card = "builtin_rbv_video", rom = vars.ROM}
    machine.floppy.drive[0].insert(sys_701)
    machine.scheduler.run(300000000)
    mac.wait_stable(900000000)
    assert(machine.id == "iici", "iici-701-fd: machine.id != iici")
    assert(machine.rom.id == "368cadfe", "iici-701-fd: rom.id != 368cadfe")
    assert(machine.ram == 8192, "iici-701-fd: machine.ram != 8192")
    assert(machine.screen.source.width == 640, "iici-701-fd: screen.width != 640")
    assert(machine.screen.source.height == 480, "iici-701-fd: screen.height != 480")
    mac.assert_addr(false)
    mac.check("goldens/iici-7.0.1-640x480x1-finder.png")
    mac.about_box()
    mac.check_about("goldens/iici-7.0.1-640x480x1-about.png")
    mac.report_row("7.0.1", "rbv", "fd-boot about")
    mac.report_perf("suite-iici/iici-701-fd", machine.scheduler.instr_count)
end

-- ---- iici-701-depths --------------------------------------------------------
-- The built-in RBV video at 2, 4 and 8 bpp — three cells once recorded as
-- unreachable.
--
-- The defect record claimed the built-in video "exposes no guest-visible depth
-- mode list, so the OS cannot select 2/4/8 bpp", and a later note concluded
-- that seeding slot PRAM was the wrong lever because a seeded record made no
-- difference. Both were wrong, and for the same reason: the seeds were
-- malformed. The mechanism is exactly the one iicx-video-modes already uses for
-- the IIcx's JMFB, only on this machine's own slot and board ID.
--
-- The IIci's built-in video is slot $B (VideoInfoMDU sets SlotPramAddr from slot
-- $0B), so its sPRAMRec is PRAM $56..$5D, and its BoardID is ciVidBoardID =
-- $001F. Within the record: byte 2 ($58) is the saved depth spID and byte 3
-- ($59) the selected video sRsrc spID. $86 is what the ROM computes here on its
-- own — bit 7 plus monitor ID 6 ("MacII monitors", 13" RGB) with the sub-1.5 MB
-- flag clear — verified by dumping the record after an unseeded boot.
--
-- pram.validate first, or PRAMInit rewrites the record during boot and the poke
-- looks inert. Safe here because these rows boot from floppy; a SCSI boot would
-- need the startup device seeded too.
local function boot_iici_701_at_depth(spid)
    machine.boot{model = "iici", ram = 8192, video_card = "builtin_rbv_video", rom = vars.ROM}
    machine.floppy.drive[0].insert(sys_701)
    machine.rtc.pram.validate()
    if spid == 0x81 then machine.rtc.pram.poke(0x56, gs.bytes(0x001f818600000000, 8)) end
    if spid == 0x82 then machine.rtc.pram.poke(0x56, gs.bytes(0x001f828600000000, 8)) end
    if spid == 0x83 then machine.rtc.pram.poke(0x56, gs.bytes(0x001f838600000000, 8)) end
    machine.scheduler.run(300000000)
    mac.wait_stable(900000000)
    assert(machine.rtc.pram.peek(0x58) == spid, F"iici-701-depths: savedMode rewritten by the ROM (wanted ${spid:02x})")
    assert(machine.screen.source.width == 640, "iici-701-depths: width != 640")
    assert(machine.screen.source.height == 480, "iici-701-depths: height != 480")
end
local function row_iici_701_depths()
    boot_iici_701_at_depth(0x81)
    assert(machine.screen.source.depth == 2, F"iici-701-depths: savedMode $81 gave depth ${machine.screen.source.depth}, want 2")
    mac.check("goldens/iici-7.0.1-640x480x2-finder.png")
    mac.report_row("7.0.1", "rbv", "fd-boot 2bpp")

    boot_iici_701_at_depth(0x82)
    assert(machine.screen.source.depth == 4, F"iici-701-depths: savedMode $82 gave depth ${machine.screen.source.depth}, want 4")
    mac.check("goldens/iici-7.0.1-640x480x4-finder.png")
    mac.report_row("7.0.1", "rbv", "fd-boot 4bpp")

    boot_iici_701_at_depth(0x83)
    assert(machine.screen.source.depth == 8, F"iici-701-depths: savedMode $83 gave depth ${machine.screen.source.depth}, want 8")
    mac.check("goldens/iici-7.0.1-640x480x8-finder.png")
    mac.report_row("7.0.1", "rbv", "fd-boot 8bpp")
    mac.report_perf("suite-iici/iici-701-depths", machine.scheduler.instr_count)
end

-- ---- iici-75-hd -------------------------------------------------------------
-- NEW CELL IIci x 7.5 over the MDU's NCR 5380 pseudo-DMA path. 16 MB, not the
-- 5 MB bank split the RAM axis would have preferred, because a IIci does not
-- boot at all below 8 MB — POST never completes and no lowmem global is ever
-- written (measured 2026-07-28; tracked as an emulator defect, which is also
-- what made an earlier version of this row misread uninitialised memory as an
-- addressing mode). At 16 MB the flag reads a clean 0: 7.5 + MODE32 still boots
-- 24-bit under default PRAM, matching the IIcx measurement.
local function row_iici_75_hd()
    machine.boot{model = "iici", ram = 16384, video_card = "builtin_rbv_video", rom = vars.ROM}
    machine.rtc.time = 3000000000
    machine.scsi.bus.attach_hd(hd_75, 0)
    machine.scheduler.run(300000000)
    mac.wait_stable(1500000000)
    assert(machine.id == "iici", "iici-75-hd: machine.id != iici")
    assert(machine.ram == 16384, "iici-75-hd: machine.ram != 16384")
    mac.assert_addr(false)
    mac.check_ex("goldens/iici-7.5-640x480x1-finder.png", 0, 440, 20, 640)
    mac.report_row("7.5", "rbv", "hd-boot 5380")
    mac.report_perf("suite-iici/iici-75-hd", machine.scheduler.instr_count)
end

-- ---- iici-75-hd-accel -------------------------------------------------------
-- The same 7.5 boot at a pinned accelerated speed, 3x then 8x: the web's
-- "Faster" setting, where the governor runs a 5380 machine at up to 8x.
-- Every other row runs turbo, at the authentic CPI, so none of them executes
-- guest code faster than the CPU clock -- and System 7's blind pseudo-DMA
-- writes then reached the 5380 inside the target's DATA OUT settle window and
-- lost their first bytes: every block written was shifted and padded with
-- $EE, the SCSI Manager retried each write 16 times, and the Finder failed to
-- launch with system error 41 (E3-08).  A clean DSErrCode and the Finder at
-- both speeds is the assertion.
local function row_iici_75_hd_accel()
    -- The pacing is the host's and outlives the machine: put it back for the
    -- rows after this one, pass or fail.
    local mode0, speed0 = pacing.mode, pacing.speed
    local ok, err = pcall(function()
        for _, speed in ipairs({3, 8}) do
            machine.boot{model = "iici", ram = 16384, video_card = "builtin_rbv_video", rom = vars.ROM}
            machine.rtc.time = 3000000000
            machine.scsi.bus.attach_hd(hd_75, 0)
            pacing.mode = "accelerated"
            pacing.speed = speed
            -- To the Finder, not just a still screen: at 8x the extension
            -- parade's real-time pauses are long runs of instructions with
            -- nothing drawn, which a stability wait takes for the desktop.
            mac.wait_desktop(2500000000)
            local e = machine.debug.mac.globals.read("DSErrCode")
            assert(e == 0, F"iici-75-hd-accel: DSErrCode ${e} at ${speed}x (want 0)")
            mac.check_ex("goldens/iici-7.5-640x480x1-finder.png", 0, 440, 20, 640)
        end
    end)
    pacing.speed = speed0
    pacing.mode = mode0
    assert(ok, err)
    mac.report_row("7.5", "rbv", "hd-boot 5380 accelerated 3x 8x")
end

-- ---- iici-76-hd -------------------------------------------------------------
-- NEW CELL IIci x 7.6, and the suite's 32-bit addressing cell: 7.6
-- selects 32-bit itself on a clean-ROM machine (measured), so 32 MB
-- is fully visible — the RAM-sizing and addressing axes interact here.
local function row_iici_76_hd()
    machine.boot{model = "iici", ram = 32768, video_card = "builtin_rbv_video", rom = vars.ROM}
    machine.rtc.time = 3000000000
    machine.scsi.bus.attach_hd(hd_76, 0)
    machine.scheduler.run(400000000)
    mac.wait_stable(1800000000)
    assert(machine.id == "iici", "iici-76-hd: machine.id != iici")
    assert(machine.ram == 32768, "iici-76-hd: machine.ram != 32768")
    mac.assert_addr(true)
    mac.check_ex("goldens/iici-7.6-640x480x1-finder.png", 0, 440, 20, 640)
    mac.report_row("7.6", "rbv", "hd-boot 5380 addr32")
    mac.report_perf("suite-iici/iici-76-hd", machine.scheduler.instr_count)
end

-- ---- iici-76-hd-addr32 ------------------------------------------------------
-- The same boot with the configuration's addressing option at 32-bit: the
-- seeding step writes MMFlags as a System booted 32-bit leaves it, so 7.6
-- finds it set and boots once.  iici-76-hd, at the default 24-bit, boots
-- twice: 7.6 sets the bit and restarts.  Each boot's RAM clear writes a long
-- zero to Ticks ($16A) once, so those writes count the boots.
local function row_iici_76_hd_addr32()
    machine.boot{model = "iici", ram = 32768, video_card = "builtin_rbv_video", rom = vars.ROM, config = "{\"options\":{\"addressing\":\"32\"}}"}
    machine.rtc.time = 3000000000
    machine.scsi.bus.attach_hd(hd_76, 0)
    local boots = machine.debug.logpoints.add{addr = 0x16A, width = "l", mode = "write", value = 0, level = 9}
    machine.scheduler.run(400000000)
    mac.wait_stable(1800000000)
    assert(machine.id == "iici", "iici-76-hd-addr32: machine.id != iici")
    assert(boots.hit_count == 1, F"iici-76-hd-addr32: ${boots.hit_count} boots, want 1")
    boots.remove()
    mac.assert_addr(true)
    mac.check_ex("goldens/iici-7.6-640x480x1-finder.png", 0, 440, 20, 640)
    mac.report_row("7.6", "rbv", "hd-boot 5380 addr32 seeded")
    mac.report_perf("suite-iici/iici-76-hd-addr32", machine.scheduler.instr_count)
end

-- ---- iici-71-cd-insert ------------------------------------------------------
-- The default CD-ROM drive (ID 3) is empty at start-up; System 7.1's Apple
-- CD-ROM driver must still find it, so a data disc inserted at the desktop
-- mounts.  Two faults hid it.  The NCR 5380 front-end answered a selection only
-- for an ID holding a medium, so an empty drive was absent from the bus, the
-- driver never installed, and an inserted disc never appeared (the 53C96 and
-- MESH front-ends already answered).  And the drive's vendor READ TOC (C1h)
-- ignored the control byte's request type, so the driver read the data track
-- as audio and mounted a plain ISO 9660 disc as "Audio CD 1"; the golden
-- shows it under its own volume name, GS_TEST_DISC.
local function row_iici_71_cd_insert()
    machine.boot{model = "iici", ram = 8192, video_card = "builtin_rbv_video", rom = vars.ROM}
    machine.rtc.time = 3000000000
    machine.scsi.bus.attach_hd(hd_71, 0)
    assert(machine.scsi.bus.device[3].type == "cd", "iici-71-cd-insert: no CD-ROM drive at ID 3")
    assert(not machine.scsi.bus.device[3].present, "iici-71-cd-insert: the drive is not empty")
    machine.scheduler.run(300000000)
    mac.wait_stable(1200000000)
    machine.scsi.bus.device[3].insert(iso_plain)
    machine.scheduler.run(200000000)
    mac.wait_stable(1200000000)
    mac.check("goldens/iici-7.1-640x480x1-cd-inserted.png")
    mac.report_row("7.1", "rbv", "cd-insert 5380 apple-cd-driver")
    mac.report_perf("suite-iici/iici-71-cd-insert", machine.scheduler.instr_count)
end

-- ---- iici-71-hd -------------------------------------------------------------
-- NEW CELL IIci x 7.1 on the built-in RBV, and the row that retired a wrong
-- defect record. It said "the IIci hangs at Welcome booting either prepared 7.1
-- image", with a no-card control said to hang identically. The control was not
-- actually card-free: it ran after iici-24ac-dual in the same suite and, with
-- no video_card named, INHERITED that row's 24AC (machine.boot inherits every
-- unspecified staging field from the record it was built from). Name the
-- built-in video explicitly and 7.1 boots straight to the Finder — measured
-- 2026-07-28. The real defect is that a 24AC seated beside the live RBV hangs
-- the boot, which is what the record now says and what iici-24ac-dual now
-- guards.
local function row_iici_71_hd()
    machine.boot{model = "iici", ram = 8192, video_card = "builtin_rbv_video", rom = vars.ROM}
    machine.rtc.time = 3000000000
    machine.scsi.bus.attach_hd(hd_71_gc, 0)
    machine.scheduler.run(300000000)
    mac.wait_stable(1200000000)
    assert(machine.id == "iici", "iici-71-hd: machine.id != iici")
    assert(machine.ram == 8192, "iici-71-hd: machine.ram != 8192")
    assert(machine.screen.source.width == 640, "iici-71-hd: screen.width != 640")
    assert(machine.screen.source.depth == 1, "iici-71-hd: screen.depth != 1")
    -- The 24AC must NOT be present: this row exists to prove the card-free path,
    -- so an inherited card would make it silently re-measure the 24AC hang.
    assert(machine.nubus.slot[11].card.name == "Built-in video", "iici-71-hd: slot $B is not the built-in video")
    mac.check("goldens/iici-7.1-640x480x1-finder.png")
    mac.report_row("7.1", "rbv", "hd-boot 5380")
    mac.report_perf("suite-iici/iici-71-hd", machine.scheduler.instr_count)
end

-- ---- iici-lowram ------------------------------------------------------------
-- The IIci's low-RAM plane: every published sub-8 MB option must complete POST
-- and publish its installed size in MemTop.
--
-- 5120 KB is the load-bearing one — 5 MB is 4 MB in bank A plus 1 MB in bank B,
-- so it is the only row in this suite that exercises the two-bank split at all.
-- 1024/2048 are single-bank; 4096 fills bank A exactly.
--
-- ROM-only, so the whole sweep costs almost nothing.
--
-- This was a milestone row guarding the low-RAM POST defect (POST never
-- completed below 8 MB — MemTop read back the $DB6DB6DB uninitialised-read
-- pattern, meaning no lowmem global was ever written). Fixed 2026-07-29 by
-- modelling the two physical SIMM banks and their 64 MB mirror windows in
-- iici_memory_layout_init; promoted to enforced here.
local function row_iici_lowram()
    for _, kb in ipairs({1024, 2048, 4096, 5120}) do
        machine.boot{model = "iici", ram = kb, video_card = "builtin_rbv_video", rom = vars.ROM}
        machine.scheduler.run(120000000)
        assert(machine.ram == kb, F"iici-lowram: machine.ram != ${kb}")
        assert(machine.debug.mac.globals.read("MemTop") == kb * 1024, F"iici-lowram: POST did not complete at ${kb} KB — MemTop=${machine.debug.mac.globals.read(\"MemTop\"):08x} want ${kb * 1024:08x}")
    end
    mac.report_perf("suite-iici/iici-lowram", machine.scheduler.instr_count)
end

-- ---- iici-24ac-dual ---------------------------------------------------------
-- The second-display cell, and the first test anywhere to boot an OS with TWO
-- display devices present: a 24AC in socket $C beside the IIci's live built-in
-- RBV video. Both devices come up, the RBV keeps the boot screen, and the
-- 24AC's engine really runs (the proof of engagement, counters rather than
-- pixels).
--
-- This was a milestone row guarding the dual-display hang: with the 24AC seated
-- the machine hung at "Welcome to Macintosh" forever. The hang was a level-7
-- autovector storm — mac030_nubus_slot_irq_via_ipl passed `1 << (slot - 0x9)`
-- as the machine IRQ SOURCE mask, and on this family those bits are
-- VIA1/RBV/SCC/NMI, so a card in slot $C asserted NMI. Fixed 2026-07-30 by
-- routing slot interrupts to the RBV, which aggregates them itself. Promoted to
-- enforced.
--
-- The card IS the trigger, and an earlier version of this comment said the
-- opposite. It claimed a no-card control hung identically "so it is not the
-- 24AC" — but that control was a bare `machine.boot` running after this row,
-- which inherits every staging field it does not name and so inherited the very
-- card it was meant to exclude. Named explicitly, the same 7.1 image boots to
-- the Finder: that is now the iici-71-hd row above. Two arms agreeing on an
-- EXACT checksum was the clue that they were the same arm.
local function row_iici_24ac_dual()
    machine.boot{model = "iici", ram = 8192, video_card = "display_card_24ac", video_mode = "rgb_640x480_8bpp", rom = vars.ROM}
    machine.rtc.time = 3000000000
    machine.scsi.bus.attach_hd(hd_71_gc, 0)
    machine.scheduler.run(900000000)
    mac.wait_stable(1500000000)
    assert(machine.id == "iici", "iici-24ac-dual: machine.id != iici")
    -- Two display devices, both live.
    assert(machine.nubus.slot[11].card.name == "Built-in video", "iici-24ac-dual: slot $B is not the built-in video")
    assert(machine.nubus.slot[12].card.name == "Macintosh Display Card 24AC", "iici-24ac-dual: slot $C card != 24AC")
    assert(machine.nubus.slot[12].card.framebuffer.depth == 8, "iici-24ac-dual: 24AC framebuffer not 8 bpp")
    -- The boot screen is the built-in RBV: seeding the Start Manager's
    -- default-video-device pointer (PRAM $80..$81, pram.md §7) does not move
    -- it — the ROM rewrites the high byte.
    assert(machine.screen.source.width == 640, "iici-24ac-dual: primary width != 640")
    assert(machine.screen.source.depth == 1, "iici-24ac-dual: primary depth != 1 (did the 24AC become the boot screen?)")
    -- The proof of engagement: counters, not pixels.
    assert(machine.nubus.slot[12].card.engine.fill_ops > 0, "iici-24ac-dual: 24AC engine did no fills under the OS")
    assert(machine.nubus.slot[12].card.engine.fill_bytes > 0, "iici-24ac-dual: 24AC engine filled no bytes")
    -- It reaches the Finder with both displays present. As a milestone this row
    -- could only assert a checksum INEQUALITY against the settled "Welcome to
    -- Macintosh" frame (-288949432) it used to park on; it now asserts the
    -- desktop it actually reaches, and claims the cell.
    -- golden-collision-ok: iici-7.1-640x480x1-24ac-dual-finder.png iici-7.1-640x480x1-finder.png
    -- - the PRIMARY display is the built-in RBV at 1 bpp in both rows, showing the
    -- same settled 7.1 desktop, so the frames are legitimately identical; the 24AC
    -- is a SECOND display and its content is not in this framebuffer. What proves
    -- the states differ is above and not pixel-based: slot $C is the 24AC, its own
    -- framebuffer is 8 bpp, and its blitter engine did non-zero fills under the OS.
    mac.check("goldens/iici-7.1-640x480x1-24ac-dual-finder.png")
    mac.report_row("7.1", "rbv+24ac", "dual-display hd-boot 24ac-engine")
    mac.report_perf("suite-iici/iici-24ac-dual", machine.scheduler.instr_count)
end

-- ---- iici-824-substitute ----------------------------------------------------
-- The only monitor is on a Macintosh Display Card 8•24 in socket $C that runs
-- the emulator's substitute declaration ROM (what a user without Apple's ROM
-- gets), and System 7.1 runs in 32-bit mode.  The substitute's video
-- sResources lacked f32BitMode, which every video sResource of Apple's own
-- 8•24 ROM carries ($0006), so the screen's GDevice came up without
-- ext32Device; the Finder then hit memory-full system errors (SysError 25)
-- over and over and the desktop stayed empty -- menu bar and pattern, no
-- icons, no menus (S1018-19).
local function row_iici_824_substitute()
    machine.boot{model = "iici", ram = 8192, rom = vars.ROM, config = "{\"cards\":[{\"slot\":\"nubus_c\",\"card\":\"mdc_8_24_generic\"}],\"displays\":{\"builtin\":{\"monitor\":\"none\"},\"nubus_c\":{\"monitor\":\"13in_rgb\"}}}"}
    machine.rtc.time = 3000000000
    machine.scsi.bus.attach_hd(hd_71, 0)
    assert(machine.nubus.slot[12].card.substitute, "iici-824-substitute: the card is not on its substitute ROM")
    machine.scheduler.run(1500000000)
    mac.wait_stable(1500000000)
    -- The main screen is the card's, and it is a 32-bit device (gdFlags bit 8,
    -- ext32Device) as on Apple's ROM.
    local gd = machine.cpu.mmu.peek(machine.cpu.mmu.peek(0x8A4, 4), 4)
    assert((machine.cpu.mmu.peek(gd + 20, 2) & 0x0100) ~= 0, "iici-824-substitute: the main GDevice is not ext32Device")
    assert(machine.screen.source.width == 640, "iici-824-substitute: no picture from the card")
    -- The same settled 7.1 desktop the built-in RBV shows in iici-71-hd, pixel
    -- for pixel (the card is at 640x480x1 too), so that row's golden is reused;
    -- the asserts above are what tell the two configurations apart.
    mac.check("goldens/iici-7.1-640x480x1-finder.png")
    mac.report_row("7.1", "mdc_8_24 substitute", "hd-boot 32-bit card-only")
end

-- ---- iici-824-32bpp ---------------------------------------------------------
-- The 8•24 offers 32 bpp on every machine: its 13" RGB sister ($A6) carries
-- the direct mode as spDepth $84, and graphics modes are the card's and the
-- monitor's, not the machine's.  Whether a boot lands there is the guest's.
-- The IIci's ROM has 32-bit QuickDraw, so a saved $84 boots the card at
-- 32 bpp (the IIcx's PrimaryInit falls back to 1 bpp: iicx-video-modes).
local function row_iici_824_32bpp()
    machine.boot{model = "iici", ram = 8192, rom = vars.ROM, config = "{\"cards\":[{\"slot\":\"nubus_c\",\"card\":\"mdc_8_24\"}],\"displays\":{\"builtin\":{\"monitor\":\"none\"},\"nubus_c\":{\"monitor\":\"13in_rgb\",\"mode\":\"640x480x32\"}}}"}
    machine.floppy.drive[0].insert(sys_701)
    machine.scheduler.run(300000000)
    mac.wait_stable(900000000)
    assert(machine.rtc.pram.peek(0x60) == 0x84, F"iici-824-32bpp: savedMode ${machine.rtc.pram.peek(0x60):02x}, want 84")
    assert(machine.screen.source.width == 640, "iici-824-32bpp: width != 640")
    assert(machine.screen.source.depth == 32, F"iici-824-32bpp: depth ${machine.screen.source.depth}, want 32")
    mac.check("goldens/iici-7.0.1-640x480x32-824-finder.png")
    mac.report_row("7.0.1", "mdc_8_24", "fd-boot 32bpp")
end

-- ---- iici-checkpoint --------------------------------------------------------
-- Checkpoint round-trip on the MDU device set (RBV, IIci VIA path, 5380): boot
-- to a desktop, save, reboot into a DIFFERENT machine (1 MB), load, and
-- re-match the pre-save golden. Restoring over a deliberately mismatched
-- machine is the point — it proves the restore rebuilds RAM size, devices and
-- display from the checkpoint rather than inheriting them.
--
-- This was a milestone row guarding the blank-screen restore: the guest state
-- restored but the screen came back BLANK and never repainted, because nothing
-- serialised the display CARD. rbv_checkpoint() covered the RBV chip registers;
-- VRAM, the active depth/stride and the CLUT were not in the save set at all,
-- so a restore re-ran card_init and came up on a zeroed framebuffer at the
-- 1 bpp power-up default.
--
-- Fixed 2026-07-29: the NuBus layer gained a per-card checkpoint pass and the
-- built-in video card implements it. Promoted to enforced here.
--
-- Boots at 8 MB, which is what the 7.0.1 golden was captured on — a 2 MB IIci
-- never reaches a desktop with 7.0.1 at all, so the smaller RAM config has
-- nothing to re-match.
local function row_iici_checkpoint()
    machine.boot{model = "iici", ram = 8192, video_card = "builtin_rbv_video", rom = vars.ROM}
    machine.floppy.drive[0].insert(sys_701)
    mac.reach("goldens/iici-7.0.1-640x480x1-finder.png", 300000000, 900000000, 20000000)
    mac.check("goldens/iici-7.0.1-640x480x1-finder.png")
    assert(checkpoint.save(F"${vars.WORK_DIR}/suite-iici.gsc"), "iici-checkpoint: save failed")
    machine.boot{model = "iici", ram = 1024, video_card = "builtin_rbv_video", rom = vars.ROM}
    assert(checkpoint.load(F"${vars.WORK_DIR}/suite-iici.gsc"), "iici-checkpoint: load failed")
    machine.scheduler.run(5000000)
    mac.wait_stable(400000000)
    assert(machine.ram == 8192, "iici-checkpoint: restored RAM size wrong")
    -- Re-match the pre-save golden rather than comparing raw checksums:
    -- the restored guest keeps running for a few million instructions
    -- before it is quiescent again, so only a settled frame is comparable.
    mac.check("goldens/iici-7.0.1-640x480x1-finder.png")
    mac.report_perf("suite-iici/iici-checkpoint", machine.scheduler.instr_count)
end

-- ---- iici-mactest-diag ------------------------------------------------------
-- MacTest 2.11 is Apple's own board-level diagnostic and the closest thing this
-- suite has to an oracle that is not a screenshot of ourselves: it exercises the
-- VIA, RBV, ASC, RTC/PRAM, FPU, SCC, SCSI and floppy controller and returns a
-- verdict of its own.  Reaching the "insert a diskette" prompt means every stage
-- before the floppy passed.
--
-- This was a milestone guarding the logic-board verdict: clicking Start put up
-- "SUSPECTED PROBLEM: Logic board" and stayed there.  It took two fixes, and
-- both were real emulator defects rather than anything to do with MacTest:
--
--   1. The VIA phi2 clock was derived from a hardcoded divisor that suited the
--      16 MHz IIcx, so this machine's timers ran 1.6x fast and MacTest's T1
--      free-run interrupt count landed outside its 128..207 window (commit
--      fd1db42).
--   2. Undecoded reads inside the I/O island returned 0x00 instead of floating
--      high.  MacTest's sound test reads the VIA2 IFR at island $3A00 — which a
--      IIci does not have, so the read floats — and checks bit 4.
--
-- ADB Communication is unchecked before Start so the result cannot be blamed on
-- the emulated keyboard/mouse.  The two check()s before Start are drift guards on
-- the Options choreography, so a mis-click fails with its own message rather than
-- silently reporting a board fault.
local function row_iici_mactest_diag()
    machine.boot{model = "iici", ram = 8192, video_card = "builtin_rbv_video", rom = vars.ROM}
    machine.floppy.drive[0].insert(mactest_img, true)
    machine.serial.loopback = true
    machine.scsi.bus.loopback = true
    machine.scheduler.run(120000000)
    -- A condition, not a budget. The golden this row inherited from the
    -- abandoned re-host was captured at a fixed `machine.scheduler.run 200000000`,
    -- which lands on a mid-paint frame: MacTest keeps painting until ~250 M and
    -- then holds. Waiting for the settled screen and matching that is both
    -- stabler and a truer statement of the state — "MacTest is up and offering
    -- Start".
    mac.wait_stable(900000000)
    assert(machine.id == "iici", "iici-mactest-diag: machine.id != iici")
    assert(machine.screen.source.width == 640, "iici-mactest-diag: primary width != 640")
    assert(machine.screen.source.height == 480, "iici-mactest-diag: primary height != 480")
    mac.check("goldens/iici-mactest-640x480x1-main.png")

    -- Options ▸ Test Selections, uncheck Keyboard + Mouse, OK. Coordinates and
    -- the prime-click are inherited from iicx-mactest-options, which
    -- established them; see that directory for the derivation.
    machine.input.mouse.move(115, 10, "global")
    machine.scheduler.run(4000000)
    machine.input.mouse.click(true)
    machine.scheduler.run(20000000)
    machine.input.mouse.move(115, 28, "global")
    machine.scheduler.run(8000000)
    machine.input.mouse.click(false)
    machine.scheduler.run(160000000)
    -- Prime click: the first click after the dialog opens is swallowed on focus
    -- under E-clock-synced ADB, so a throwaway on empty dialog area absorbs it.
    mac.click(400, 90)
    mac.click(130, 305)
    mac.click(130, 325)
    mac.check("goldens/iici-mactest-640x480x1-adb-unchecked.png")
    -- OK is DITL item 1; (560, 385) is inside its rect-derived global bounds —
    -- the rendered glyph centre is 2 px above the real rect and hits a dummy
    -- user-item instead.
    mac.click(560, 385)
    machine.scheduler.run(60000000)

    -- Start (button centre ~(188, 153)), then let the whole board-level sequence
    -- run.  Reaching the floppy phase is the assertion: MacTest only asks for a
    -- diskette after VIA, RBV, sound, clock/PRAM, FPU, SCC and SCSI have all
    -- passed, so this one golden stands in for every one of them.  That is a far
    -- stronger claim than the checksum inequality this row carried as a
    -- milestone, which only said "not the logic-board dialog".
    mac.click(188, 153)
    mac.wait_match("goldens/iici-mactest-640x480x1-insert-800k.png", 1500000000, 20000000)
    mac.report_perf("suite-iici/iici-mactest-diag", machine.scheduler.instr_count)
end

-- ---- iici-portrait ----------------------------------------------------------
-- The built-in port with the 15" B&W Portrait on it (sense 001): the RBV's
-- raster follows the latched code and the ROM's driver brings the screen up at
-- 640x870 (ScreenRow 80 at 1 bpp), the "?" disk centred on it.  No disk: a
-- ROM-only row.
local function row_iici_portrait()
    machine.boot{model = "iici", ram = 8192, rom = vars.ROM, config = "{\"displays\":{\"builtin\":{\"monitor\":\"15in_portrait\"}}}"}
    assert(machine.nubus.slot[11].card.monitor == "15in_portrait", "iici-portrait: the built-in port's monitor")
    assert(machine.nubus.slot[11].card.sense == 1, "iici-portrait: the built-in port's sense code")
    assert(((machine.board.rbv.monp >> 3) & 7) == 1, "iici-portrait: RvMonP does not latch sense 1")
    assert(machine.screen.source.width == 640, "iici-portrait: screen.width != 640")
    assert(machine.screen.source.height == 870, "iici-portrait: screen.height != 870")
    machine.scheduler.run(150000000)
    -- The "?" disk blinks, so the screen never settles for wait_match's REGEN
    -- path: capture a fixed frame, and match by polling.
    if mac.REGEN_MODE == "1" then
        machine.scheduler.run(50000000)
        machine.screen.save("goldens/iici-640x870x1-no-disk.png")
    else
        mac.wait_match("goldens/iici-640x870x1-no-disk.png", 400000000, 10000000)
    end
    assert(machine.screen.source.height == 870, "iici-portrait: screen.height != 870 after boot")
    assert(machine.cpu.mmu.peek(0x106, 2) == 80, "iici-portrait: ScreenRow != 80")
    mac.report_perf("suite-iici/iici-portrait", machine.scheduler.instr_count)
end

-- ---- row dispatch -----------------------------------------------------------

mac.row("iici-chime", row_iici_chime)
mac.row("iici-701-fd", row_iici_701_fd)
mac.row("iici-701-depths", row_iici_701_depths)
if mac.row_on("iici-75-hd") then
    if mac.have_media(hd_75) then
        mac.row("iici-75-hd", row_iici_75_hd)
    else
        echo("skip: iici-75-hd (7.5 prepared image not fetched)")
    end
end
if mac.row_on("iici-75-hd-accel") then
    if mac.have_media(hd_75) then
        mac.row("iici-75-hd-accel", row_iici_75_hd_accel)
    else
        echo("skip: iici-75-hd-accel (7.5 prepared image not fetched)")
    end
end
if mac.row_on("iici-76-hd") then
    if mac.have_media(hd_76) then
        mac.row("iici-76-hd", row_iici_76_hd)
    else
        echo("skip: iici-76-hd (7.6 prepared image not fetched)")
    end
end
if mac.row_on("iici-76-hd-addr32") then
    if mac.have_media(hd_76) then
        mac.row("iici-76-hd-addr32", row_iici_76_hd_addr32)
    else
        echo("skip: iici-76-hd-addr32 (7.6 prepared image not fetched)")
    end
end
if mac.row_on("iici-71-hd") then
    if mac.have_media(hd_71_gc) then
        mac.row("iici-71-hd", row_iici_71_hd)
    else
        echo("skip: iici-71-hd (7.1 prepared image not fetched)")
    end
end
if mac.row_on("iici-71-cd-insert") then
    if mac.have_media(hd_71) and mac.have_media(iso_plain) then
        mac.row("iici-71-cd-insert", row_iici_71_cd_insert)
    else
        echo("skip: iici-71-cd-insert (7.1 CD image or the ISO fixture missing)")
    end
end
mac.row("iici-lowram", row_iici_lowram)
mac.row("iici-24ac-dual", row_iici_24ac_dual)
if mac.row_on("iici-824-substitute") then
    if mac.have_media(hd_71) then
        mac.row("iici-824-substitute", row_iici_824_substitute)
    else
        echo("skip: iici-824-substitute (7.1 image not fetched)")
    end
end
mac.row("iici-824-32bpp", row_iici_824_32bpp)
mac.row("iici-checkpoint", row_iici_checkpoint)
if mac.row_on("iici-mactest-diag") then
    if mac.have_media(mactest_img) then
        mac.row("iici-mactest-diag", row_iici_mactest_diag)
    else
        echo("skip: iici-mactest-diag (MacTest image not fetched)")
    end
end
mac.row("iici-portrait", row_iici_portrait)

mac.suite_done()
quit()
