-- Quadra family suite — the pilot of the family-suite layout.
--
-- Row map (former directory → row; **bold** rows are new matrix cells):
--
--   q700-chime      q700-boot-chime: EASC chime window, MemTop sizing,
--                   overlay drop, Ticks alive (8 MB)
--   q700-71-fd      q700-boot-finder: 7.1 Disk Tools floppy (direct
--                   SWIM) to Finder, pixel golden + cursor move (4 MB —
--                   RAM axis)
--   q700-75-hd      **Q700 × 7.5**: prepared 7.5 HD image over the
--                   53C96 (absorbs q700-boot-hd's SCSI-boot + About
--                   machine-identity coverage on fresher media)
--   q700-20m        Q700 RAM sizing across every published bank
--                   arrangement, 4-68 MB (was a milestone for the 20/36 MB
--                   stall the RAM axis found; fixed and enforced)
--   **tower-256m**  Q900 + Q950 RAM sizing to the Eclipse board's 256 MB
--                   ceiling (4 / 128 / 256 MB), the one range both share
--   q700-dafb-senses The DAFB's whole monitor-sense range, ROM-only: the
--                   passive codes AND the extended (tie-matrix) ones
--   q700-75-monitors **Q700 x 7.5 x 832x624 and x 1152x870**: the two new
--                   built-in-video rasters, booted to the Finder
--   q900-76-fd      **Q900 × 7.6**: Disk Tools 1 through the SWIM IOP
--                   mailbox path (q900-boot-floppy re-media'd)
--   q900-75-hd      **Q900 × 7.5**: tower Caboose+IOPs+53C96 HD boot +
--                   About (absorbs q900-boot-hd's coverage; 16 MB)
--   q950-71-hd      q950-boot-hd: 33 MHz tower boot, Monitors switch to
--                   Thousands (AC842a x555), About in 16bpp
--   q950-76-hd      **Q950 × 7.6**: 7.6 HD boot, 32-bit asserted (32 MB)
--   q700-checkpoint **MCU-family checkpoint round-trip**:
--                   boot → save → fresh boot → load → re-match
--
-- The 7.5/7.6 rows skip (with an echo) when the prepared image has not
-- been fetched — the landable-before-data pattern.
--
-- "Which monitors can the built-in Quadra video actually drive?" is answered
-- here: every geometry the Q700 ROM has timings for is asserted by
-- q700-dafb-senses, and the two that are worth a desktop are pixel-matched by
-- q700-75-monitors.

local mac = dofile("../lib/mac.lua")

-- The internal SCSI bus: machine.scsi[0] on the MCU boards (Q700, Q900,
-- Q950), machine.scsi on the others.
local function scsi_bus()
    local id = machine.id
    if id == "q700" or id == "q900" or id == "q950" then return machine.scsi[0].bus end
    return machine.scsi.bus
end

local disk_tools_71 = "../../data/systems/SSW-7.1-1.4M/Disk Tools.img"
local disk_tools_76 = "../../data/systems/SSW-7.6-1.4M/Disk Tools 1.img"
local hd_71 = "../../data/systems/system_7_1_20mb_24ac_cd_32bit.img"
local hd_75 = "../../data/systems/system_7_5_0_77mb_mode32_24ac.img"
local hd_76 = "../../data/systems/system_7_6_170mb_24ac.img"
local quadra_rom = "../../data/roms/q700-q900-420dbff3.rom"
local q950_rom = "../../data/roms/q950-3dc27823.rom"

-- ---- q700-chime -------------------------------------------------------------
-- The chime's observables. The capture window is frame-exact: the constants
-- are load-bearing, not padding.
--
-- An open question asked whether pinning rtc.time plus a fixed power-on phase
-- could make this capture sample-exact, or whether the window assert had to
-- stay. Measured 2026-07-28, and the premise was wrong in both directions:
--
--   * The capture is ALREADY bit-reproducible, and rtc.time is irrelevant to
--     it. Three separate processes with the clock pinned and three more with it
--     untouched all produced the same frame count and a byte-identical WAV —
--     six runs, one md5. The believed +-1 frame RTC-phase sensitivity does not
--     reproduce. (The count was 62,362 when measured; it became 58,777 when the
--     VIA phi2 clock was corrected — this substrate had been running its timers
--     1.6x fast, so a fixed instruction budget now spans different guest time.
--     Reproducibility is unchanged; only the constant moved.)
--
--     It moved once more, to 58,779, when mcu_init adopted via_set_exact_clock.
--     The integer divisor via_freq_factor_for_clock returns for 25 MHz is 32,
--     giving phi2 = 781,250 Hz — 0.27% slow against the true 783,360 Hz;
--     the exact rational removes that residue. Two frames in 58,777. Confirmed
--     bit-reproducible at the new value the same way as the old: three separate
--     processes, same count.
--
--     It became 62,104 when the 68040 machines moved from CPI 4 to CPI 1.  The
--     budget went from 30 M to 120 M slots so the window spans the same 120 M
--     cycles of guest time; the ROM now reaches the chime sooner within it,
--     because its code before the chime runs four times faster.
--   * A sample-exact golden is nevertheless impossible here, for an unrelated
--     reason: sound.match refuses the comparison with "sample rate changed
--     mid-capture". The ASC reads a steady 22,257 Hz whenever it is sampled, so
--     the change is a transient inside the capture; starting the capture 500 K
--     or 2 M instructions later does not clear it either.
--
-- So the window assert stays, but it becomes an EXACT frame count rather than a
-- 5,000-frame range — which the reproducibility measurement earns. If the ASC
-- transient is ever tracked down, this row can adopt check_sound() unchanged.
local function row_q700_chime()
    machine.boot{model = "q700", ram = 8192, rom = quadra_rom}
    machine.sound.capture.start()
    machine.scheduler.run(120000000)
    machine.sound.capture.stop()
    assert(machine.sound.capture.frames == 62104, F"q700-chime: capture length ${machine.sound.capture.frames}, want 62104 (bit-reproducible across processes — a change here is a real change)")
    assert(machine.debug.mac.globals.read("MemTop") == 0x800000, "q700-chime: RAM sizing wrong")
    assert(machine.debug.mac.globals.read("ROMBase") == 0x40800000, "q700-chime: ROMBase wrong")
    local t0 = machine.debug.mac.globals.read("Ticks")
    machine.scheduler.run(10000000)
    assert(machine.debug.mac.globals.read("Ticks") > t0, "q700-chime: Ticks stalled")
    mac.report_perf("suite-quadra/q700-chime", machine.scheduler.instr_count)
end

-- ---- q700-71-fd -------------------------------------------------------------
-- Disk Tools over the direct (non-IOP) SWIM, DAFB 640x480 pixel-exact.
-- 4 MB is the Q700 minimum RAM option (the RAM axis).
local function boot_q700_fd()
    machine.boot{model = "q700", ram = 4096, rom = quadra_rom}
    machine.floppy.drive[0].insert(disk_tools_71)
    local spent = mac.wait_match("goldens/q700-7.1-640x480-finder.png", 500000000, 20000000)
    assert(machine.id == "q700", "q700-71-fd: machine.id != q700")
    assert(machine.ram == 4096, "q700-71-fd: machine.ram != 4096")
    assert(machine.screen.source.width == 640, "q700-71-fd: not in 640x480")
    assert(machine.screen.source.height == 480, "q700-71-fd: not in 640x480")
    return spent
end
local function row_q700_71_fd()
    local t0 = machine.scheduler.host_user_ns
    boot_q700_fd()
    -- ADB alive: a mouse move changes the frame (cursor redraw).
    local before = machine.screen.checksum()
    machine.input.mouse.move(320, 240)
    mac.wait_change(before, 60000000)
    mac.mips_floor("q700-71-fd", t0, 3)
    mac.report_row("7.1", "dafb", "fd-boot swim-direct")
    mac.report_perf("suite-quadra/q700-71-fd", machine.scheduler.instr_count)
end

-- ---- q700-75-hd -------------------------------------------------------------
-- NEW CELL Q700 × 7.5: the prepared universal 7.5 image over the 53C96
-- (SCSI-boot coverage formerly q700-boot-hd's; About proves Gestalt
-- machine identity end-to-end). System 7.5 puts a clock in the menu
-- bar, so desktop/About goldens exclude the menu-bar right corner and
-- the RTC is pinned for determinism.
local function row_q700_75_hd()
    machine.boot{model = "q700", ram = 8192, rom = quadra_rom}
    machine.rtc.time = 3000000000
    scsi_bus().attach_hd(hd_75, 0)
    mac.wait_desktop(1500000000)
    assert(machine.id == "q700", "q700-75-hd: machine.id != q700")
    assert(machine.ram == 8192, "q700-75-hd: machine.ram != 8192")
    assert(machine.screen.source.width == 640, "q700-75-hd: not in 640x480")
    -- 7.5's About box says just "Macintosh" (no Gestalt name string in
    -- the minimal install), so machine identity rides on BoxFlag:
    -- boxQuadra700 = 16.
    assert(machine.debug.mac.globals.read("MMUFluff") == 16, "q700-75-hd: not identified as Quadra 700")
    -- Measured: under default PRAM the towers boot 7.5 in 24-bit
    -- compatibility mode; deliberately selecting 32-bit is a PRAM
    -- follow-up.
    mac.assert_addr(false)
    mac.check_ex("goldens/q700-7.5-640x480-finder.png", 0, 440, 20, 640)
    mac.about_box()
    mac.check_about_clock("goldens/q700-7.5-640x480-about.png")
    mac.report_row("7.5", "dafb", "hd-boot 53c96 about")
    mac.report_perf("suite-quadra/q700-75-hd", machine.scheduler.instr_count)
end

-- ---- q700-20m ---------------------------------------------------------------
-- The Q700's whole published RAM range must complete sizing and publish the
-- installed size in MemTop. Every size here is a distinct bank arrangement:
--
--   4 MB   bank A only (the soldered 4 MB; no SIMMs)
--   8 MB   A + four 1 MB SIMMs
--   20 MB  A + four 4 MB SIMMs   — Apple's largest official configuration
--   36 MB  A + four 8 MB SIMMs   — unofficial, but real and widely used
--   68 MB  A + four 16 MB SIMMs  — ditto
--
-- 20 and 36 MB are the ones that used to fail, and they are the interesting
-- ones: they are the totals that are NOT a power-of-two multiple of the bank
-- size, which is exactly what the ROM's sizing maths cannot express until the
-- two banks are decoded separately.
--
-- This was a milestone row guarding the bank-sizing stall (MemTop stayed 0 and
-- POST spun at $4084BBF8 forever). Fixed 2026-07-29 by implementing the Orwell
-- memory controller's bank-start registers, so the banks decode in their own
-- 64 MB windows while the ROM probes them and then merge contiguous when it
-- latches the computed starts. Promoted to enforced.
local function row_q700_20m()
    for _, kb in ipairs({4096, 8192, 20480, 36864, 69632}) do
        machine.boot{model = "q700", ram = kb, rom = quadra_rom}
        machine.scheduler.run(100000000)
        assert(machine.ram == kb, F"q700-20m: machine.ram != ${kb}")
        assert(machine.debug.mac.globals.read("MemTop") == kb * 1024, F"q700-20m: RAM sizing incomplete at ${kb} KB (MemTop=${machine.debug.mac.globals.read(\"MemTop\"):08x}, want ${kb * 1024:08x}, PC=${machine.cpu.pc:08x})")
    end
    mac.report_perf("suite-quadra/q700-20m", machine.scheduler.instr_count)
end

-- ---- tower-256m -------------------------------------------------------------
-- The Q900 and Q950 share the Eclipse board, and so one RAM range (#184): four
-- banks of four equal SIMMs, each bank on its own 64 MB window, 4 MB to 256 MB
-- (sixteen 16 MB SIMMs).  Both towers must size every arrangement to MemTop:
-- one bank of 1 MB SIMMs, two full banks of 16 MB SIMMs, all four.
local function tower_sizes(m, rom)
    for _, kb in ipairs({4096, 131072, 262144}) do
        machine.boot{model = m, ram = kb, rom = rom}
        -- POST's memory test scales with the size: ~190 M instructions to
        -- publish 128 MB, ~340 M for 256 MB.
        local n = 0
        while machine.debug.mac.globals.read("MemTop") ~= kb * 1024 and n < 12 do
            machine.scheduler.run(50000000)
            n = n + 1
        end
        assert(machine.ram == kb, F"tower-256m: ${m} machine.ram != ${kb}")
        assert(machine.debug.mac.globals.read("MemTop") == kb * 1024, F"tower-256m: ${m} RAM sizing incomplete at ${kb} KB (MemTop=${machine.debug.mac.globals.read(\"MemTop\"):08x}, want ${kb * 1024:08x}, PC=${machine.cpu.pc:08x})")
    end
end
local function row_tower_256m()
    tower_sizes("q900", quadra_rom)
    tower_sizes("q950", q950_rom)
    mac.report_perf("suite-quadra/tower-256m", machine.scheduler.instr_count)
end

-- ---- q700-dafb-senses -------------------------------------------------------
-- Every monitor the Q700's built-in DAFB can be told is plugged in, ROM-only
-- (so the whole sweep is nearly free). video_sense= takes Apple's INDEXED
-- numbering (DepVideoEqu.a): 0..7 is the passive 3-bit code, 8..14 name the
-- monitors that answer the EXTENDED tie-matrix probe instead.
--
-- This was a milestone row guarding a defect where only sense 6 produced a real
-- monitor's raster — the others came up 72x870, 160x870 and 512x385. The width
-- figures were the tell: the SWATCH horizontal counts are in CHARACTER ticks,
-- not dots, and the RAMDAC's PixClk/1,/2,/4 tap says how many dots each tick
-- carries. The code divided by that factor instead of multiplying, so exactly
-- the modes that run the CRTC below the dot clock — every monitor wider or
-- taller than 640x480 — came out 1/4 or 1/2 size. Fixed 2026-07-30; promoted to
-- enforced.
--
-- The table below is measured, not aspirational. Codes 4, 8, 9 and 11-14 are
-- real Apple monitors with no timing entry in THIS 1991 ROM, so the driver
-- falls back to 640x480; that fallback is asserted too, because it is the
-- difference between "unsupported" and "silently wrong".
local function sense_is(code, w, h, what)
    machine.boot{model = "q700", ram = 8192, rom = quadra_rom, video_sense = code}
    machine.scheduler.run(60000000)
    assert(machine.screen.source.width == w, F"q700-dafb-senses: sense ${code} (${what}) gave width ${machine.screen.source.width}, want ${w}")
    assert(machine.screen.source.height == h, F"q700-dafb-senses: sense ${code} (${what}) gave height ${machine.screen.source.height}, want ${h}")
end

local function row_q700_dafb_senses()
    sense_is(6, 640, 480, "13in RGB")
    sense_is(0, 1152, 870, "21in two-page colour")
    sense_is(3, 1152, 870, "21in two-page mono")
    sense_is(1, 640, 870, "portrait")
    sense_is(5, 640, 870, "RGB full-page")
    sense_is(10, 832, 624, "16in, extended sense $2D")
    -- The 12" RGB is the one monitor whose CRTC programming and declared mode
    -- disagree: the ROM programs 385 active lines for a 512x384 display (its
    -- own GDevice bounds say 384). Asserted literally rather than trimmed —
    -- see the note in dafb.c's reconfigure().
    sense_is(2, 512, 385, "12in RGB")
    -- No timing entry in this 1991 ROM -> the driver falls back to 640x480.
    -- Asserted so an unsupported monitor stays distinguishable from a broken one.
    sense_is(7, 640, 480, "no connect")
    sense_is(4, 640, 480, "NTSC")
    sense_is(8, 640, 480, "VGA (extended $17)")
    sense_is(9, 640, 480, "PAL (extended $30)")
    sense_is(11, 640, 480, "19in (extended $3A)")
    sense_is(14, 640, 480, "multiscan band 3 (extended $23)")
    mac.report_perf("suite-quadra/q700-dafb-senses", machine.scheduler.instr_count)
end

-- ---- q700-75-monitors -------------------------------------------------------
-- NEW CELLS Q700 x 7.5 x 832x624 and Q700 x 7.5 x 1152x870 — the first
-- coverage of the built-in Quadra video driving anything other than a 13" RGB,
-- and the largest raster anywhere in the suites.
--
-- 832x624 comes from the Apple 16" display, which is an EXTENDED-sense monitor
-- (raw code $2D, "GoldFish"): the pins read as no-connect and the ROM then runs
-- the three-drive tie-matrix probe. That probe had no model at all at first,
-- and modelling it is the second half of the fix — the geometry fix alone gets
-- you the passive monitors, but not this one.
--
-- Both boot at 1 bpp, which is what this ROM + media give on the built-in video
-- (so does the existing 640x480 row). The excluded strip is the menu-bar clock,
-- same convention as the other 7.5/7.6 rows, scaled to each raster.
local function row_q700_75_monitors()
    machine.boot{model = "q700", ram = 8192, rom = quadra_rom, video_sense = 10}
    machine.rtc.time = 3000000000
    scsi_bus().attach_hd(hd_75, 0)
    machine.scheduler.run(400000000)
    mac.wait_stable(1200000000)
    assert(machine.screen.source.width == 832, F"q700-75-monitors: 16in width ${machine.screen.source.width}, want 832")
    assert(machine.screen.source.height == 624, F"q700-75-monitors: 16in height ${machine.screen.source.height}, want 624")
    mac.check_ex("goldens/q700-7.5-832x624-finder.png", 0, 632, 20, 832)
    mac.report_row("7.5", "dafb", "hd-boot 832x624 16in-extended-sense")

    machine.boot{model = "q700", ram = 8192, rom = quadra_rom, video_sense = 0}
    scsi_bus().attach_hd(hd_75, 0)
    machine.scheduler.run(400000000)
    mac.wait_stable(1200000000)
    assert(machine.screen.source.width == 1152, F"q700-75-monitors: 2-page width ${machine.screen.source.width}, want 1152")
    assert(machine.screen.source.height == 870, F"q700-75-monitors: 2-page height ${machine.screen.source.height}, want 870")
    mac.check_ex("goldens/q700-7.5-1152x870-finder.png", 0, 952, 20, 1152)
    mac.report_row("7.5", "dafb", "hd-boot 1152x870 two-page")
    mac.report_perf("suite-quadra/q700-75-monitors", machine.scheduler.instr_count)
end

-- ---- q900-76-fd -------------------------------------------------------------
-- NEW CELL Q900 × 7.6: every tower floppy transfer is a SWIM IOP
-- mailbox transaction — the transport row, re-media'd (Q900 ×
-- 7.1 stays lit via q900-checkpoint).
local function row_q900_76_fd()
    machine.boot{model = "q900", ram = 8192, rom = quadra_rom}
    machine.rtc.time = 3000000000
    machine.floppy.drive[0].insert(disk_tools_76)
    machine.scheduler.run(300000000)
    mac.wait_stable(900000000)
    assert(machine.id == "q900", "q900-76-fd: machine.id != q900")
    assert(machine.screen.source.width == 640, "q900-76-fd: not in 640x480")
    -- The 7.6 *floppy* system runs 24-bit (measured — unlike the installed
    -- volume, which selects 32-bit itself).
    mac.assert_addr(false)
    mac.check_ex("goldens/q900-7.6-640x480-finder.png", 0, 440, 20, 640)
    mac.report_row("7.6", "dafb", "fd-boot swim-iop")
    mac.report_perf("suite-quadra/q900-76-fd", machine.scheduler.instr_count)
end

-- ---- q900-75-hd -------------------------------------------------------------
-- NEW CELL Q900 × 7.5: the full tower device set (Caboose RTC/PRAM,
-- IOP firmware + mailboxes, dual 53C96) under 7.5; About proves the
-- Gestalt identity ("Macintosh Quadra 900") and the 16 MB RAM option.
local function row_q900_75_hd()
    machine.boot{model = "q900", ram = 16384, rom = quadra_rom}
    machine.rtc.time = 3000000000
    scsi_bus().attach_hd(hd_75, 0)
    -- The Q900 is the only 68k machine with two SCSI buses, and both used to
    -- mount as `machine.scsi`.  object_attach head-pushes and the lookup takes
    -- the first match, so `machine.scsi` silently addressed the *external*
    -- chain: the disk this row just attached went on the empty bus, while a
    -- `hd=` disk went on the internal one and was unreachable from the object
    -- tree entirely.  Both boot -- the ROM probes both 53C96s -- which is
    -- exactly why nothing caught it.  Pin the two buses as distinct and
    -- correctly addressed.
    assert(machine.scsi[0].bus.device[0].unit == 0, "q900-75-hd: boot disk not on machine.scsi[0]")
    -- `machine.scsi[1]` must resolve as its own node -- that it is reachable at
    -- all is the proof the second bus no longer shares the first one's name.
    -- (Its device slots are deliberately not asserted: the external chain is
    -- empty, and an empty slot does not resolve.)
    local _ = machine.scsi[1]
    mac.wait_desktop(1500000000)
    assert(machine.id == "q900", "q900-75-hd: machine.id != q900")
    assert(machine.ram == 16384, "q900-75-hd: machine.ram != 16384")
    assert(machine.debug.mac.globals.read("MMUFluff") == 14, "q900-75-hd: not identified as Quadra 900")
    mac.assert_addr(false)
    mac.check_ex("goldens/q900-7.5-640x480-finder.png", 0, 440, 20, 640)
    mac.about_box()
    mac.check_about_clock("goldens/q900-7.5-640x480-about.png")
    mac.report_row("7.5", "dafb", "hd-boot caboose iop about")
    mac.report_perf("suite-quadra/q900-75-hd", machine.scheduler.instr_count)
end

-- ---- q950-71-hd -------------------------------------------------------------
-- DAFB 3 + AC842a. Monitors lists "Thousands" only if
-- PrimaryInit's PCBR1 presence probe passed; clicking it switches the
-- scanout to big-endian x555 16bpp, matched pixel-exactly, then About
-- renders over it. Mouse choreography is guest-tick-timed (run_ticks)
-- so it is CPU-clock independent.
local function row_q950_71_hd()
    machine.boot{model = "q950", ram = 8192, rom = q950_rom}
    scsi_bus().attach_hd(hd_71, 0)
    machine.scheduler.run(700000000)
    mac.wait_stable(1400000000)
    assert(machine.debug.mac.globals.read("MMUFluff") == 20, "q950-71-hd: not identified as Quadra 950")
    assert(machine.screen.source.width == 640, "q950-71-hd: not in 640x480")
    -- Apple menu → Control Panels (press on the title, drag down, release).
    machine.input.mouse.move(14, 5, "global")
    mac.run_ticks(8)
    machine.input.mouse.click(true)
    mac.run_ticks(12)
    machine.input.mouse.move(80, 132, "global")
    mac.run_ticks(12)
    machine.input.mouse.click(false)
    mac.wait_stable(400000000)
    -- Double-click the Monitors control panel icon.
    mac.double_click(124, 137)
    mac.settle(500000000)
    -- Click "Thousands": the driver writes PCBR1=$C0, scanout goes x555.
    machine.input.mouse.move(189, 130, "global")
    mac.run_ticks(8)
    machine.input.mouse.click(true)
    mac.run_ticks(4)
    machine.input.mouse.click(false)
    mac.wait_stable(500000000)
    mac.check("goldens/q950-7.1-640x480x16-thousands.png")
    mac.about_box()
    mac.check_about("goldens/q950-7.1-640x480x16-about.png")
    mac.report_row("7.1", "dafb", "hd-boot thousands x555 about")
    mac.report_perf("suite-quadra/q950-71-hd", machine.scheduler.instr_count)
end

-- ---- q950-76-hd -------------------------------------------------------------
-- NEW CELL Q950 × 7.6. 7.6 selects 32-bit addressing itself (measured, here
-- and on the IIfx).  AppleTalk comes up with the desktop: the System's IOP
-- LocalTalk driver runs in the SCC IOP, and when nothing answers its node
-- probes it keeps the first node it tries, as a real Q950 with nothing
-- plugged in does.  (Until the SCC IOP modelled that driver every probe read
-- as "taken", and 7.6 put up "AppleTalk cannot be used because no AppleTalk
-- address is available" -- which this row used to dismiss.)
local function row_q950_76_hd()
    machine.boot{model = "q950", ram = 32768, rom = q950_rom}
    machine.rtc.time = 3000000000
    scsi_bus().attach_hd(hd_76, 0)
    machine.scheduler.run(700000000)
    mac.wait_stable(1600000000)
    assert(machine.debug.mac.globals.read("MMUFluff") == 20, "q950-76-hd: not identified as Quadra 950")
    assert(machine.ram == 32768, "q950-76-hd: machine.ram != 32768")
    mac.assert_addr(true)
    assert(appletalk.stats.llap_rx > 0, "q950-76-hd: AppleTalk never reached the wire")
    mac.check_ex("goldens/q950-7.6-640x480-finder.png", 0, 440, 20, 640)
    mac.report_row("7.6", "dafb", "hd-boot")
    mac.report_perf("suite-quadra/q950-76-hd", machine.scheduler.instr_count)
end

-- ---- q700-checkpoint --------------------------------------------------------
-- Checkpoint round-trip on the MCU family (previously only exercised via
-- q900-checkpoint's two-process flow). Save the booted Finder state, wipe it
-- with a fresh machine.boot, load it back, and re-match the same golden
-- in-process.
local function row_q700_checkpoint()
    boot_q700_fd()
    assert(checkpoint.save(F"${vars.WORK_DIR}/suite-quadra.gsc"), "q700-checkpoint: save failed")
    machine.boot{model = "q700", ram = 4096, rom = quadra_rom}
    assert(checkpoint.load(F"${vars.WORK_DIR}/suite-quadra.gsc"), "q700-checkpoint: load failed")
    machine.scheduler.run(2000000)
    mac.check("goldens/q700-7.1-640x480-finder.png")
    mac.report_perf("suite-quadra/q700-checkpoint", machine.scheduler.instr_count)
end

-- ---- q700-sense-checkpoint --------------------------------------------------
-- Regression for the boot/restore asymmetry in the monitor sense: a Quadra
-- booted with a non-default video_sense once came back from a restore
-- reporting the hardcoded default (6) on its sense pins, because the restore
-- path handed the sense to the JMFB and not the DAFB.  The strap is a
-- construction argument of the DAFB: a boot takes it from the document, a
-- restore from the DAFB's own part of the checkpoint -- sense pins are
-- passive, so the guest cannot change them.
--
-- ROM-only, so it costs a few million instructions. Reading the sense register
-- ($F9800000 + $1C) needs the drive bits released first ($7 = tristate);
-- the register then presents the monitor code INVERTED, so sense 1 reads as
-- ~1 & 7 = 6. Before the fix the second read returned ~6 & 7 = 1 (measured).
local function row_q700_sense_checkpoint()
    machine.boot{model = "q700", ram = 4096, rom = quadra_rom, video_sense = 1}
    machine.scheduler.run(5000000)
    machine.memory.poke.l(0xf980001c, 0x7)
    assert(machine.memory.peek.l(0xf980001c) == 0x6, F"q700-sense-checkpoint: sense reg reads ${machine.memory.peek.l(0xf980001c):x} at boot, want 6 (video_sense=1 inverted)")
    assert(checkpoint.save(F"${vars.WORK_DIR}/suite-quadra-sense.gsc"), "q700-sense-checkpoint: save failed")
    -- Rebuild at the DEFAULT sense, so a restore that fails to re-stage leaves
    -- the default in place and the assert below catches it.
    machine.boot{model = "q700", ram = 4096, rom = quadra_rom}
    assert(checkpoint.load(F"${vars.WORK_DIR}/suite-quadra-sense.gsc"), "q700-sense-checkpoint: load failed")
    machine.scheduler.run(2000000)
    machine.memory.poke.l(0xf980001c, 0x7)
    assert(machine.memory.peek.l(0xf980001c) == 0x6, F"q700-sense-checkpoint: sense reg reads ${machine.memory.peek.l(0xf980001c):x} after restore, want 6 — the restore path dropped video_sense and fell back to the default")
    mac.report_perf("suite-quadra/q700-sense-checkpoint", machine.scheduler.instr_count)
end

-- ---- row dispatch -----------------------------------------------------------

mac.row("q700-chime", row_q700_chime)
mac.row("q700-71-fd", row_q700_71_fd)
if mac.row_on("q700-75-hd") then
    if mac.have_media(hd_75) then
        mac.row("q700-75-hd", row_q700_75_hd)
    else
        echo("skip: q700-75-hd (7.5 prepared image not fetched)")
    end
end
mac.row("q700-20m", row_q700_20m)
mac.row("tower-256m", row_tower_256m)
if mac.row_on("q900-76-fd") then
    if mac.have_media(disk_tools_76) then
        mac.row("q900-76-fd", row_q900_76_fd)
    else
        echo("skip: q900-76-fd (7.6 Disk Tools not fetched)")
    end
end
if mac.row_on("q900-75-hd") then
    if mac.have_media(hd_75) then
        mac.row("q900-75-hd", row_q900_75_hd)
    else
        echo("skip: q900-75-hd (7.5 prepared image not fetched)")
    end
end
mac.row("q950-71-hd", row_q950_71_hd)
if mac.row_on("q950-76-hd") then
    if mac.have_media(hd_76) then
        mac.row("q950-76-hd", row_q950_76_hd)
    else
        echo("skip: q950-76-hd (7.6 prepared image not fetched)")
    end
end
mac.row("q700-checkpoint", row_q700_checkpoint)
mac.row("q700-sense-checkpoint", row_q700_sense_checkpoint)

-- The two monitor-sense rows run last.  machine.boot inherits nothing, so
-- their non-default senses cannot reach another row; they were once moved
-- here because it did (that is how they first broke q900-76-fd).
if mac.row_on("q700-75-monitors") then
    if mac.have_media(hd_75) then
        mac.row("q700-75-monitors", row_q700_75_monitors)
    else
        echo("skip: q700-75-monitors (7.5 prepared image not fetched)")
    end
end
mac.row("q700-dafb-senses", row_q700_dafb_senses)

mac.suite_done()
quit()
