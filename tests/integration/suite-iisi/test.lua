-- Macintosh IIsi suite (see config.mk).
--
-- Row map (former directory → row; **bold** = new matrix coverage):
--
--   iisi-chime      iisi-boot-chime: sample-exact chime WAV, on the
--                   65 MB maximum RAM option (a ROM-only row, so the
--                   biggest RAM config costs nothing here)
--   iisi-701-fd     iisi-boot: V8 built-in video, 7.0.1 floppy, 17 MB
--   iisi-608-hd     **IIsi x 6.0.8** (media re-assignment): the
--                   6.0.8 HD image on the 5 MB minimum — 6.0.8's HD
--                   rows all boot the prepared image
--   iisi-71-kbd     **IIsi x 7.1** and the re-hosted ADB keyboard test:
--                   Find dialog + typed text through ADB behind the
--                   EGRET transceiver (9 MB)
--   iisi-75-hd      **IIsi x 7.5**: the pure-redistribution gap that could
--                   not close by moving anything — one cheap boot row
--   iisi-701-depths **IIsi x 7.0.1 at 2, 4 and 8 bpp** on the V8
--   iisi-12in-rgb   **V8 monitor sense 010**: the 12" RGB, which only the
--                   IIsi's V8 decodes; the ROM drives 512x384 to the no-disk
--                   "?" screen (the raster was pinned at 640x480, #158)
--   iisi-checkpoint **checkpoint round-trip** with the frame buffer in Bank A:
--                   save → reboot at a different RAM size → load → re-match
--
-- The IIsi is builtin-video only, so every other row runs the V8 at 640x480.

local mac = dofile("../lib/mac.lua")

local sys_701 = "../../data/systems/System_7_0_1.image"
local disk_tools_71 = "../../data/systems/SSW-7.1-1.4M/Disk Tools.img"
local hd_608 = "../../data/systems/system_6_0_8_20mb_8_24gc.img"
local hd_75 = "../../data/systems/system_7_5_0_77mb_mode32_24ac.img"

-- ---- iisi-chime -------------------------------------------------------------
-- Frame-exact capture window: both the 12 M budget and the 13,444-frame length
-- are the assertion. Runs at the 65 MB maximum, so the ROM's RAM sizing covers
-- the largest supported configuration.
local function row_iisi_chime()
    machine.boot{model = "iisi", ram = 66560, rom = vars.ROM}
    machine.sound.capture.start()
    machine.scheduler.run(12000000)
    machine.sound.capture.stop()
    assert(machine.ram == 66560, "iisi-chime: machine.ram != 66560")
    assert(machine.sound.capture.frames == 13640, F"iisi-chime: capture length ${machine.sound.capture.frames}, want 13640")
    -- machine.board.rbv on the V8 superset — same node, same four attributes, and
    -- the variant is the part the node has to distinguish.
    assert(machine.board.rbv.chip == "RBV", "iisi-chime: machine.board.rbv missing")
    assert(machine.board.rbv.variant == "V8/IIsi", "iisi-chime: wrong RBV variant")
    machine.sound.match("goldens/iisi-chime.wav")
    mac.report_perf("suite-iisi/iisi-chime", machine.scheduler.instr_count)
end

-- ---- iisi-701-fd ------------------------------------------------------------
local function row_iisi_701_fd()
    machine.boot{model = "iisi", ram = 17408, rom = vars.ROM}
    machine.floppy.drive[0].insert(sys_701)
    -- Run past the early boot transient BEFORE waiting. The desktop pattern is
    -- painted long before the Finder draws its menu bar and icons, and that bare
    -- grey frame is static, so REGEN and verify agreed on a screen with nothing
    -- on it — this row's golden was such a frame until 2026-07-28. Same defect
    -- fixed in suite-iifx's two floppy rows. The real Finder is up by ~200 M.
    machine.scheduler.run(200000000)
    local spent = mac.wait_match("goldens/iisi-7.0.1-640x480x1-finder.png", 800000000, 20000000)
    assert(machine.id == "iisi", "iisi-701-fd: machine.id != iisi")
    assert(machine.rom.id == "36b7fb6c", "iisi-701-fd: rom.id != 36b7fb6c")
    assert(machine.ram == 17408, "iisi-701-fd: machine.ram != 17408")
    assert(machine.screen.source.width == 640, "iisi-701-fd: screen.width != 640")
    assert(machine.screen.source.height == 480, "iisi-701-fd: screen.height != 480")
    mac.assert_addr(false)
    mac.report_row("7.0.1", "v8", "fd-boot")
    -- Total row spend, not $spent: with the 200 M pre-run above the wait matches
    -- on its first poll, so $spent would be a constant 20 M and signal nothing.
    mac.report_perf("suite-iisi/iisi-701-fd", machine.scheduler.instr_count)
end

-- ---- iisi-608-hd -----------------------------------------------------------
-- NEW CELL IIsi x 6.0.8 on the 5 MB minimum (1+4 two-bank split).
local function row_iisi_608_hd()
    machine.boot{model = "iisi", ram = 5120, rom = vars.ROM}
    machine.rtc.time = 3000000000
    machine.scsi.bus.attach_hd(hd_608, 0)
    local spent = mac.wait_match("goldens/iisi-6.0.8-640x480x1-finder.png", 900000000, 20000000)
    assert(machine.ram == 5120, "iisi-608-hd: machine.ram != 5120")
    assert(machine.screen.source.width == 640, "iisi-608-hd: screen.width != 640")
    mac.assert_addr(false)
    mac.report_row("6.0.8", "v8", "hd-boot scsi")
    mac.report_perf("suite-iisi/iisi-608-hd", spent)
end

-- ---- iisi-71-kbd -----------------------------------------------------------
-- NEW CELL IIsi x 7.1, and the ADB keyboard test re-hosted here so the
-- keystroke path runs through the Egret transceiver. The regression it
-- guards: the ADB keyboard used to drop roughly every other keystroke,
-- so typing into the Find dialog and matching the result pixel-exactly
-- is the assertion.
local function row_iisi_71_kbd()
    machine.boot{model = "iisi", ram = 9216, rom = vars.ROM}
    machine.rtc.time = 3000000000
    machine.floppy.drive[0].insert(disk_tools_71)
    machine.scheduler.run(60000000)
    mac.wait_stable(900000000)
    assert(machine.ram == 9216, "iisi-71-kbd: machine.ram != 9216")
    assert(machine.screen.source.width == 640, "iisi-71-kbd: screen.width != 640")
    -- golden-collision-ok: iisi-7.1-640x480x1-desktop.png iisi-7.0.1-640x480x1-finder.png
    -- - System_7_0_1.image and the 7.1 Disk Tools disk are both volumes named
    -- "Disk Tools", so at 640x480x1 the two Finders draw an identical desktop
    -- (the same frame appears in suite-iifx and suite-se30 for the same reason).
    -- Neither golden is what proves its row: this one exists as the stable
    -- starting point for the ADB keystroke choreography that follows.
    mac.check("goldens/iisi-7.1-640x480x1-desktop.png")

    -- File → Find… (drag the File menu open and release on the item).
    machine.input.mouse.move(50, 50, "global")
    mac.run_ticks(30)
    machine.input.mouse.move(38, 7, "global")
    mac.run_ticks(20)
    machine.input.mouse.click(true)
    mac.run_ticks(40)
    machine.input.mouse.move(38, 200, "global")
    mac.run_ticks(40)
    machine.input.mouse.click(false)
    -- Fixed guest-time window, not a settle: the Find dialog blinks a
    -- text caret, so the screen never holds still and the golden is
    -- caret-phase-sensitive.
    mac.run_ticks(90)
    mac.check("goldens/iisi-7.1-640x480x1-find-dialog.png")

    -- Type "macintosh" one key at a time — every keystroke must land.
    machine.input.keyboard.press(0x2E)
    machine.input.keyboard.press(0x00)
    machine.input.keyboard.press(0x08)
    machine.input.keyboard.press(0x22)
    machine.input.keyboard.press(0x2D)
    machine.input.keyboard.press(0x11)
    machine.input.keyboard.press(0x1F)
    machine.input.keyboard.press(0x01)
    machine.input.keyboard.press(0x04)
    mac.run_ticks(90)
    mac.check("goldens/iisi-7.1-640x480x1-typed.png")
    mac.report_row("7.1", "v8", "fd-boot adb-egret keyboard")
    mac.report_perf("suite-iisi/iisi-71-kbd", machine.scheduler.instr_count)
end

-- ---- iisi-75-hd ------------------------------------------------------------
-- NEW CELL IIsi x 7.5 — the one cell pure redistribution could not close,
-- so it is a plain cheap boot row.
local function row_iisi_75_hd()
    machine.boot{model = "iisi", ram = 17408, rom = vars.ROM}
    machine.rtc.time = 3000000000
    machine.scsi.bus.attach_hd(hd_75, 0)
    machine.scheduler.run(300000000)
    mac.wait_stable(1500000000)
    assert(machine.id == "iisi", "iisi-75-hd: machine.id != iisi")
    assert(machine.screen.source.width == 640, "iisi-75-hd: screen.width != 640")
    mac.assert_addr(false)
    mac.check_ex("goldens/iisi-7.5-640x480x1-finder.png", 0, 440, 20, 640)
    mac.report_row("7.5", "v8", "hd-boot scsi")
    mac.report_perf("suite-iisi/iisi-75-hd", machine.scheduler.instr_count)
end

-- ---- row dispatch -----------------------------------------------------------

-- ---- iisi-701-depths --------------------------------------------------------
-- The V8 built-in video at 2, 4 and 8 bpp.  These were once recorded as
-- unreachable ("built-in video exposes no depth mode list"), because seeds
-- written for the IIci did nothing here.  The IIsi's record is elsewhere:
-- its built-in video is slot $E, so its sPRAMRec is PRAM $6E..$75, and its
-- BoardID is $0028.  Within the record, byte 2 ($70) is the saved depth spID
-- and byte 3 ($71) the video sRsrc spID; an unseeded 7.0.1 boot leaves
-- 00 28 80 86 there, $86 being what the ROM computes for this monitor.
--
-- pram.validate first, or PRAMInit rewrites the record during boot.
local function boot_iisi_701_at_depth(spid)
    machine.boot{model = "iisi", ram = 17408, rom = vars.ROM}
    machine.floppy.drive[0].insert(sys_701)
    machine.rtc.pram.validate()
    if spid == 0x81 then machine.rtc.pram.poke(0x6E, gs.bytes(0x0028818600000000, 8)) end
    if spid == 0x82 then machine.rtc.pram.poke(0x6E, gs.bytes(0x0028828600000000, 8)) end
    if spid == 0x83 then machine.rtc.pram.poke(0x6E, gs.bytes(0x0028838600000000, 8)) end
    machine.scheduler.run(300000000)
    mac.wait_stable(900000000)
    assert(machine.rtc.pram.peek(0x70) == spid, F"iisi-701-depths: savedMode rewritten by the ROM (wanted ${spid:02x})")
    assert(machine.screen.source.width == 640, "iisi-701-depths: width != 640")
    assert(machine.screen.source.height == 480, "iisi-701-depths: height != 480")
end
local function row_iisi_701_depths()
    boot_iisi_701_at_depth(0x81)
    assert(machine.screen.source.depth == 2, F"iisi-701-depths: savedMode $81 gave depth ${machine.screen.source.depth}, want 2")
    mac.check("goldens/iisi-7.0.1-640x480x2-finder.png")
    mac.report_row("7.0.1", "v8", "fd-boot 2bpp")

    boot_iisi_701_at_depth(0x82)
    assert(machine.screen.source.depth == 4, F"iisi-701-depths: savedMode $82 gave depth ${machine.screen.source.depth}, want 4")
    mac.check("goldens/iisi-7.0.1-640x480x4-finder.png")
    mac.report_row("7.0.1", "v8", "fd-boot 4bpp")

    boot_iisi_701_at_depth(0x83)
    assert(machine.screen.source.depth == 8, F"iisi-701-depths: savedMode $83 gave depth ${machine.screen.source.depth}, want 8")
    mac.check("goldens/iisi-7.0.1-640x480x8-finder.png")
    mac.report_row("7.0.1", "v8", "fd-boot 8bpp")
    mac.report_perf("suite-iisi/iisi-701-depths", machine.scheduler.instr_count)
end

-- ---- iisi-12in-rgb ----------------------------------------------------------
-- The built-in port with the 12" RGB on it (sense 010, live on the V8 only):
-- the raster follows the latched code and the ROM brings the screen up at
-- 512x384 (ScreenRow 64 at 1 bpp), the "?" disk centred on it.  ROM-only.
local function row_iisi_12in_rgb()
    machine.boot{model = "iisi", ram = 17408, rom = vars.ROM, config = "{\"displays\":{\"builtin\":{\"monitor\":\"12in_rgb\"}}}"}
    assert(machine.nubus.slot[14].card.monitor == "12in_rgb", "iisi-12in-rgb: the built-in port's monitor")
    assert(machine.nubus.slot[14].card.sense == 2, "iisi-12in-rgb: the built-in port's sense code")
    assert(((machine.board.rbv.monp >> 3) & 7) == 2, "iisi-12in-rgb: RvMonP does not latch sense 2")
    assert(machine.screen.source.width == 512, "iisi-12in-rgb: screen.width != 512")
    assert(machine.screen.source.height == 384, "iisi-12in-rgb: screen.height != 384")
    machine.scheduler.run(150000000)
    -- The "?" disk blinks, so the screen never settles for wait_match's REGEN
    -- path: capture a fixed frame, and match by polling.
    if mac.REGEN_MODE == "1" then
        machine.scheduler.run(50000000)
        machine.screen.save("goldens/iisi-512x384x1-no-disk.png")
    else
        mac.wait_match("goldens/iisi-512x384x1-no-disk.png", 400000000, 10000000)
    end
    assert(machine.screen.source.height == 384, "iisi-12in-rgb: screen.height != 384 after boot")
    assert(machine.cpu.mmu.peek(0x106, 2) == 64, "iisi-12in-rgb: ScreenRow != 64")
    mac.report_perf("suite-iisi/iisi-12in-rgb", machine.scheduler.instr_count)
end

-- ---- iisi-checkpoint --------------------------------------------------------
-- Checkpoint round-trip on the IIsi, whose V8 scans its frame buffer out of the
-- bottom of Bank A (physical 0) while the ROM's PMMU tables start logical 0
-- past it: boot to the Finder, save, reboot at a different RAM size, load, and
-- re-match the pre-save golden.
--
-- Guards the restore order (machine_part_pmmu): VIA1 is re-driven while the
-- PMMU is still the fresh, disabled one.  Re-driving it after the PMMU restore
-- left the overlay's identity entries for the low pages in the SoA arrays, so
-- the restored guest's low-memory writes (Ticks, the cursor globals) landed in
-- the top of the screen -- the IIci had the fix, the IIsi did not.
local function row_iisi_checkpoint()
    machine.boot{model = "iisi", ram = 17408, rom = vars.ROM}
    machine.floppy.drive[0].insert(sys_701)
    machine.scheduler.run(200000000)
    mac.wait_match("goldens/iisi-7.0.1-640x480x1-finder.png", 800000000, 20000000)
    assert(checkpoint.save(F"${vars.WORK_DIR}/suite-iisi.gsc"), "iisi-checkpoint: save failed")
    machine.boot{model = "iisi", ram = 5120, rom = vars.ROM}
    assert(checkpoint.load(F"${vars.WORK_DIR}/suite-iisi.gsc"), "iisi-checkpoint: load failed")
    machine.scheduler.run(5000000)
    mac.wait_stable(400000000)
    assert(machine.ram == 17408, "iisi-checkpoint: restored RAM size wrong")
    -- A settled frame only: the restored guest runs a few million
    -- instructions before it is quiescent again.
    mac.check("goldens/iisi-7.0.1-640x480x1-finder.png")
    mac.report_perf("suite-iisi/iisi-checkpoint", machine.scheduler.instr_count)
end

mac.row("iisi-chime", row_iisi_chime)
mac.row("iisi-701-fd", row_iisi_701_fd)
mac.row("iisi-608-hd", row_iisi_608_hd)
mac.row("iisi-71-kbd", row_iisi_71_kbd)
mac.row("iisi-701-depths", row_iisi_701_depths)
mac.row("iisi-12in-rgb", row_iisi_12in_rgb)
mac.row("iisi-checkpoint", row_iisi_checkpoint)
if mac.row_on("iisi-75-hd") then
    if mac.have_media(hd_75) then
        mac.row("iisi-75-hd", row_iisi_75_hd)
    else
        echo("skip: iisi-75-hd (7.5 prepared image not fetched)")
    end
end

mac.suite_done()
quit()
