-- Macintosh IIfx suite (see config.mk for the card and RAM rationale, and
-- for why the 24/32-bit pair is not here yet).
--
-- Row map (former directory → row; **bold** = new matrix coverage):
--
--   iifx-chime       iifx-boot-chime: sample-exact chime WAV (8 MB, a
--                    ROM-only row so the known 8 MB boot defect is not in
--                    play)
--   iifx-608-fd      **IIfx x 6.0.8**: the 800K floppy behind the SWIM
--                    IOP — the third floppy-transport row (the Plus has
--                    IWM, the SE/30 direct SWIM, this one the IOP
--                    mailbox path) and the cell that completes 6.0.8
--                    across every machine that supports it (32 MB)
--   iifx-701-fd      iifx-boot: JMFB Finder + About, plus the two lowmem
--                    regression asserts this test exists for (16 MB)
--   iifx-71-824gc    **IIfx x 7.1**: iifx-824gc re-media'd from 7.0.1
--                    — the 8•24 GC seated but declining (no GC
--                    software on Disk Tools), so the ROM/QuickDraw
--                    fallback renders (32 MB)
--   iifx-24ac-seat   iifx-24ac: 24AC card-seat contract, ROM-only
--   iifx-75-24ac-832 **IIfx x 7.5 x 24AC**: the card's 832x624x8 mode, the
--                    project's only non-640-wide colour raster
--   iifx-aux3-login  iifx-aux3-boot: A/UX 3.0.1 boots to the login
--                    prompt; the 1 bpp gate that stays on the deepest
--                    stack
--   iifx-8m          **MILESTONE**: the known 8 MB POST stall

local mac = dofile("../lib/mac.lua")

local ssw_608 = "../../data/systems/SSW-6.08-800K/SSW 6.0.8-800k Disk1of4"
local sys_701 = "../../data/systems/System_7_0_1.image"
local disk_tools_71 = "../../data/systems/SSW-7.1-1.4M/Disk Tools.img"
local hd_608 = "../../data/systems/system_6_0_8_20mb_8_24gc.img"
local hd_75 = "../../data/systems/system_7_5_0_77mb_mode32_24ac.img"
local hd_aux = "../../data/aux/aux_3.0.1/hd160-with-aux-301.img"

-- ---- iifx-chime -------------------------------------------------------------
-- Frame-exact capture window: the 12 M budget and the 12,516-frame length
-- are both the assertion.
local function row_iifx_chime()
    machine.boot{model = "iifx", ram = 8192, video_card = "mdc_8_24", rom = vars.ROM}
    machine.sound.capture.start()
    machine.scheduler.run(12000000)
    machine.sound.capture.stop()
    assert(machine.id == "iifx", "iifx-chime: machine.id != iifx")
    assert(machine.sound.capture.frames == 12777, F"iifx-chime: capture length ${machine.sound.capture.frames}, want 12777")
    -- machine.board.oss — the IIfx has no VIA2 and no RBV, so the OSS *is* its
    -- interrupt controller.  The OSS has no mask register: a source is enabled
    -- exactly when its level register is non-zero, which is what `enabled` has
    -- to mean here.
    assert(machine.board.oss.chip == "OSS", "iifx-chime: machine.board.oss missing")
    assert(machine.board.oss.active == machine.board.oss.pending & machine.board.oss.enabled, "iifx-chime: OSS active != pending & enabled")
    assert(#machine.board.oss.levels == 7, "iifx-chime: OSS level map is not IPL 1..7")
    assert(machine.board.oss.levels[1].ipl == 1, "iifx-chime: OSS level map does not start at IPL 1")
    assert(#machine.board.oss.source_levels == 15, "iifx-chime: OSS has 15 sources")
    machine.sound.match("goldens/iifx-chime.wav")
    mac.report_perf("suite-iifx/iifx-chime", machine.scheduler.instr_count)
end

-- ---- iifx-608-fd ------------------------------------------------------------
-- NEW CELL IIfx x 6.0.8, and the SWIM-IOP floppy transport row: on this
-- machine every floppy transfer is an IOP mailbox transaction rather than
-- direct SWIM register access, so the same 800K media exercises a third
-- distinct transport (cf. suite-plus's IWM row and suite-se30's direct
-- SWIM row).
local function row_iifx_608_fd()
    machine.boot{model = "iifx", ram = 32768, video_card = "mdc_8_24", rom = vars.ROM}
    machine.rtc.time = 3000000000
    machine.floppy.drive[0].insert(ssw_608)
    -- Run past the early boot transient BEFORE waiting. The desktop pattern is
    -- painted long before the Finder draws its menu bar and icons, and that bare
    -- grey frame is static for tens of millions of instructions — so both this
    -- row's REGEN and its verify used to settle on it, self-consistently, and
    -- the row claimed its coverage cell against a screen with nothing on it.
    -- Found by scripts/check-goldens.py once it learned to see wait_match
    -- goldens. The real Finder is up by ~400 M here.
    machine.scheduler.run(300000000)
    local spent = mac.wait_match("goldens/iifx-6.0.8-640x480x1-finder.png", 900000000, 20000000)
    assert(machine.id == "iifx", "iifx-608-fd: machine.id != iifx")
    assert(machine.ram == 32768, "iifx-608-fd: machine.ram != 32768")
    assert(machine.screen.source.width == 640, "iifx-608-fd: screen.width != 640")
    assert(machine.screen.source.height == 480, "iifx-608-fd: screen.height != 480")
    mac.assert_addr(false)
    mac.report_row("6.0.8", "jmfb", "fd-boot swim-iop 800k-gcr")
    -- Total row spend, not $spent: with the 300 M pre-run above, the wait
    -- matches on its first poll, so $spent would be a constant 20 M and
    -- signal nothing. instr_count still moves if the boot changes.
    mac.report_perf("suite-iifx/iifx-608-fd", machine.scheduler.instr_count)
end

-- ---- iifx-701-fd ------------------------------------------------------------
-- The two lowmem asserts are why this test exists: fDBInit ($5405) must
-- be cleared and AddrMapFlags' RPUExists bit (bit 20 of $0DD0) must stay
-- clear, both IIfx-specific ROM-init regressions. wait_stable (not
-- wait_match) because the row goes on to interact.
local function row_iifx_701_fd()
    machine.boot{model = "iifx", ram = 16384, video_card = "mdc_8_24", rom = vars.ROM}
    machine.floppy.drive[0].insert(sys_701)
    machine.scheduler.run(200000000)
    mac.wait_stable(900000000)
    assert(machine.id == "iifx", "iifx-701-fd: machine.id != iifx")
    assert(machine.rom.id == "4147dd77", "iifx-701-fd: rom.id != 4147dd77")
    assert(machine.ram == 16384, "iifx-701-fd: machine.ram != 16384")
    assert(machine.screen.source.width == 640, "iifx-701-fd: screen.width != 640")
    assert(machine.screen.source.height == 480, "iifx-701-fd: screen.height != 480")
    assert(machine.memory.peek.b(0x5405) == 0x04, "iifx-701-fd: fDBInit still set ($5405 != 0x04)")
    assert((machine.memory.peek.l(0x0DD0) & 0x100000) == 0, "iifx-701-fd: RPUExists bit 20 of AddrMapFlags still set")
    mac.assert_addr(false)
    -- golden-collision-ok: iifx-7.0.1-640x480x1-finder.png iifx-7.1-640x480x1-824gc-finder.png
    -- - System_7_0_1.image and the 7.1 Disk Tools disk are both volumes named
    -- "Disk Tools", so at 640x480x1 the two Finders draw an identical desktop,
    -- and at 1 bpp the JMFB and the 8*24 GC put out the same raster. Neither
    -- golden is what proves its row: this one is pinned by the fDBInit and
    -- RPUExists lowmem asserts above, and the 824gc row by its card-identity and
    -- gc.state == "reset" asserts.
    mac.check("goldens/iifx-7.0.1-640x480x1-finder.png")
    mac.about_box()
    mac.check_about("goldens/iifx-7.0.1-640x480x1-about.png")
    mac.report_row("7.0.1", "jmfb", "fd-boot lowmem about")
    mac.report_perf("suite-iifx/iifx-701-fd", machine.scheduler.instr_count)
end

-- ---- iifx-71-824gc ----------------------------------------------------------
-- NEW CELL IIfx x 7.1. The 8•24 GC is seated but its accelerator stays in
-- reset because Disk Tools carries no GC software — so this row pins the
-- card's ROM/QuickDraw fallback rendering path under a System, which is
-- the half of the accel/decline oracle that does not need the GC driver.
local function row_iifx_71_824gc()
    machine.boot{model = "iifx", ram = 32768, video_card = "824gc", rom = vars.ROM}
    machine.rtc.time = 3000000000
    machine.floppy.drive[0].insert(disk_tools_71)
    -- Run past the early boot transient BEFORE waiting. The desktop pattern is
    -- painted long before the Finder draws its menu bar and icons, and that bare
    -- grey frame is static for tens of millions of instructions — so both this
    -- row's REGEN and its verify used to settle on it, self-consistently, and
    -- the row claimed its coverage cell against a screen with nothing on it.
    -- Found by scripts/check-goldens.py once it learned to see wait_match
    -- goldens. The real Finder is up by ~400 M here.
    machine.scheduler.run(300000000)
    local spent = mac.wait_match("goldens/iifx-7.1-640x480x1-824gc-finder.png", 900000000, 20000000)
    assert(machine.id == "iifx", "iifx-71-824gc: machine.id != iifx")
    assert(machine.nubus.slot[9].card.name == "Macintosh Display Card 8•24 GC", "iifx-71-824gc: slot $9 card != 8•24 GC")
    assert(machine.nubus.slot[9].card.declrom.present, "iifx-71-824gc: declaration ROM not present")
    assert(machine.nubus.slot[9].card.gc.state == "reset", "iifx-71-824gc: gc.state != reset (no GC software on Disk Tools)")
    assert(machine.screen.source.width == 640, "iifx-71-824gc: screen.width != 640")
    mac.assert_addr(false)
    mac.report_row("7.1", "824gc", "fd-boot gc-declined")
    -- Total row spend, not $spent: with the 300 M pre-run above, the wait
    -- matches on its first poll, so $spent would be a constant 20 M and
    -- signal nothing. instr_count still moves if the boot changes.
    mac.report_perf("suite-iifx/iifx-71-824gc", machine.scheduler.instr_count)
end

-- ---- iifx-24ac-seat ---------------------------------------------------------
-- Card-seat contract, ROM-only: name, declaration ROM, and a painted boot
-- screen at the card's default mode.
local function row_iifx_24ac_seat()
    machine.boot{model = "iifx", ram = 16384, video_card = "display_card_24ac", rom = vars.ROM}
    -- Power-on blank is no longer all-zero (display sources cold-boot black),
    -- so compare against this machine's own blank rather than against 0.
    local blank = machine.screen.checksum()
    machine.scheduler.run(100000000)
    assert(machine.id == "iifx", "iifx-24ac-seat: machine.id != iifx")
    assert(machine.nubus.slot[9].card.name == "Macintosh Display Card 24AC", "iifx-24ac-seat: slot $9 card != 24AC")
    assert(machine.nubus.slot[9].card.declrom.present, "iifx-24ac-seat: declaration ROM not present")
    assert(machine.screen.source.width == 640, "iifx-24ac-seat: screen.width != 640")
    assert(machine.screen.source.height == 480, "iifx-24ac-seat: screen.height != 480")
    assert(machine.screen.checksum() ~= blank, "iifx-24ac-seat: boot screen not visible")
    mac.report_perf("suite-iifx/iifx-24ac-seat", machine.scheduler.instr_count)
end

-- ---- iifx-75-24ac-832 -------------------------------------------------------
-- 7.5 on the 24AC at 832x624x8 — the only raster in the whole matrix that
-- is neither 640 nor 1152 wide, and the widest colour desktop the suites
-- assert.
--
-- This row was a documented defect: the geometry and depth applied, but
-- the picture was noise rows over dither, so the row stopped short of a
-- golden and claimed no cell.  The cause was not the stride the comment
-- guessed at — the card was reporting the WRONG MONITOR on the sense
-- lines, so the vrom programmed the guest for a 1152x870 GDevice over an
-- 832x624 scanout.
local function row_iifx_75_24ac_832()
    machine.boot{model = "iifx", ram = 32768, video_card = "display_card_24ac", video_mode = "rgb_832x624_8bpp", rom = vars.ROM}
    machine.rtc.time = 3000000000
    machine.scsi.bus.attach_hd(hd_75, 0)
    machine.scheduler.run(400000000)
    mac.wait_stable(1800000000)
    assert(machine.id == "iifx", "iifx-75-24ac-832: machine.id != iifx")
    assert(machine.nubus.slot[9].card.name == "Macintosh Display Card 24AC", "iifx-75-24ac-832: slot $9 card != 24AC")
    assert(machine.screen.source.width == 832, "iifx-75-24ac-832: screen.width != 832 (mode not applied?)")
    assert(machine.screen.source.height == 624, "iifx-75-24ac-832: screen.height != 624")
    assert(machine.screen.source.depth == 8, "iifx-75-24ac-832: screen.depth != 8")
    -- The excluded strip is the menu-bar clock, same convention as the
    -- suite-quadra 7.5/7.6 rows — scaled to this row's 832-wide raster.
    -- It is NOT decoration: machine.boot re-seeds the RTC from host time,
    -- so the `machine.rtc.time =` above it is a no-op and the minute digit
    -- tracks the wall clock (measured 2026-07-30).
    mac.check_ex("goldens/iifx-7.5-832x624x8-24ac-finder.png", 0, 632, 20, 832)
    mac.report_row("7.5", "24ac", "hd-boot 832x624x8")
    mac.report_perf("suite-iifx/iifx-75-24ac-832", machine.scheduler.instr_count)
end

-- ---- iifx-aux3-login --------------------------------------------------------
-- A/UX 3.0.1 from the installed image to the login prompt. The exclude
-- rectangle covers the blinking cursor — the golden is otherwise exact,
-- and A/UX owns the MMU outright so the addressing axis does not apply.
-- The RTC is pinned to the timestamp the golden was captured with.
local function row_iifx_aux3_login()
    machine.boot{model = "iifx", ram = 16384, video_card = "mdc_8_24", rom = vars.ROM}
    machine.rtc.time = "2026-04-26T21:30:36"
    machine.scsi.bus.attach_hd(hd_aux, 0)
    machine.scheduler.run(1500000000)
    assert(machine.id == "iifx", "iifx-aux3-login: machine.id != iifx")
    assert(machine.rom.id == "4147dd77", "iifx-aux3-login: rom.id != 4147dd77")
    assert(machine.screen.source.width == 640, "iifx-aux3-login: screen.width != 640")
    assert(machine.screen.source.height == 480, "iifx-aux3-login: screen.height != 480")
    mac.check_ex("goldens/iifx-aux3-640x480x1-login.png", 240, 318, 258, 323)
    mac.report_row("A/UX 3.0.1", "jmfb", "hd-boot login-prompt")
    mac.report_perf("suite-iifx/iifx-aux3-login", machine.scheduler.instr_count)
end

-- ---- iifx-8m ----------------------------------------------------------------
-- The IIfx at 8 MB — its smallest two-SIMM-bank RAM option — completes POST,
-- publishes MemTop, and boots 6.0.8 to the Finder desktop.
--
-- This was a milestone row guarding the 8 MB POST stall, the oldest known
-- defect: before the test rework, iifx-boot simply pinned 16 MB with the source
-- comment "ram=8192 currently regresses the boot (stalls in POST at $40843F96)"
-- and "tracked separately" — i.e. by nothing. POST never wrote MemTop, which
-- read back the $B6DB6DB6 uninitialised-read pattern. Fixed 2026-07-29 by
-- mirroring installed RAM throughout the IIfx's 64 MB RAM decode window so the
-- ROM's descending sizing probe reads a wrap instead of unmapped $FF; promoted
-- to enforced here.
--
-- The desktop assertion is what makes this more than a MemTop check: it proves
-- the sized memory is actually usable, not merely counted.
local function row_iifx_8m()
    machine.boot{model = "iifx", ram = 8192, video_card = "mdc_8_24", rom = vars.ROM}
    machine.scsi.bus.attach_hd(hd_608, 0)
    machine.scheduler.run(400000000)
    assert(machine.ram == 8192, "iifx-8m: machine.ram != 8192")
    assert(machine.debug.mac.globals.read("MemTop") == 0x800000, F"iifx-8m: RAM sizing incomplete (MemTop=${machine.debug.mac.globals.read(\"MemTop\"):08x}, PC=${machine.cpu.pc:08x})")
    mac.wait_stable(900000000)
    assert(machine.screen.source.width == 640, "iifx-8m: screen.width != 640")
    assert(machine.screen.source.height == 480, "iifx-8m: screen.height != 480")
    assert(machine.screen.source.depth == 1, "iifx-8m: screen.depth != 1")
    mac.check("goldens/iifx-6.0.8-640x480x1-8m-finder.png")
    mac.report_row("6.0.8", "mdc_8_24", "hd-boot 8m-post")
    mac.report_perf("suite-iifx/iifx-8m", machine.scheduler.instr_count)
end

-- ---- iifx-checkpoint ---------------------------------------------------------
-- The IIfx had no checkpoint round-trip anywhere in the tree, and it was broken:
-- iifx_checkpoint_save wrote asc -> adb -> floppy while iifx_init restores
-- asc -> floppy -> adb.  The stream is positional with no per-block tag, so the
-- blocks cross-loaded and every load died with
--   "expected 9840 at floppy.c:708 but file contains 336 at adb.c:891".
-- A save/restore pair is the only thing that catches that class of mistake, so
-- the family that had the bug is now the family that tests for it.
--
-- Modelled on suite-iici's checkpoint row: save a settled desktop, boot a
-- DIFFERENT configuration so a stale machine cannot pass by accident, load, and
-- re-match the pre-save golden once the restored guest is quiescent again.
local function row_iifx_checkpoint()
    machine.boot{model = "iifx", ram = 16384, video_card = "mdc_8_24", rom = vars.ROM}
    machine.floppy.drive[0].insert(sys_701)
    mac.reach("goldens/iifx-7.0.1-640x480x1-finder.png", 200000000, 900000000, 20000000)
    mac.check("goldens/iifx-7.0.1-640x480x1-finder.png")
    assert(checkpoint.save(F"${vars.WORK_DIR}/suite-iifx.gsc"), "iifx-checkpoint: save failed")
    -- A different RAM size, so a restore that quietly kept the old machine fails
    -- the assert below rather than passing on the golden.
    machine.boot{model = "iifx", ram = 8192, video_card = "mdc_8_24", rom = vars.ROM}
    assert(checkpoint.load(F"${vars.WORK_DIR}/suite-iifx.gsc"), "iifx-checkpoint: load failed")
    assert(machine.ram == 16384, "iifx-checkpoint: restored RAM size wrong")
    assert(machine.id == "iifx", "iifx-checkpoint: restored machine.id wrong")
    machine.scheduler.run(5000000)
    mac.wait_stable(400000000)
    mac.check("goldens/iifx-7.0.1-640x480x1-finder.png")
    mac.report_perf("suite-iifx/iifx-checkpoint", machine.scheduler.instr_count)
end

-- ---- row dispatch -----------------------------------------------------------

mac.row("iifx-chime", row_iifx_chime)
mac.row("iifx-608-fd", row_iifx_608_fd)
mac.row("iifx-701-fd", row_iifx_701_fd)
mac.row("iifx-71-824gc", row_iifx_71_824gc)
mac.row("iifx-24ac-seat", row_iifx_24ac_seat)
if mac.row_on("iifx-75-24ac-832") then
    if mac.have_media(hd_75) then
        mac.row("iifx-75-24ac-832", row_iifx_75_24ac_832)
    else
        echo("skip: iifx-75-24ac-832 (7.5 prepared image not fetched)")
    end
end
if mac.row_on("iifx-aux3-login") then
    if mac.have_media(hd_aux) then
        mac.row("iifx-aux3-login", row_iifx_aux3_login)
    else
        echo("skip: iifx-aux3-login (A/UX installed image not fetched)")
    end
end
mac.row("iifx-8m", row_iifx_8m)
mac.row("iifx-checkpoint", row_iifx_checkpoint)

mac.suite_done()
quit()
