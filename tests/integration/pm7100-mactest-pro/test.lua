-- MacTest Pro (PPC) CD v11.0 (12/15/98) on a Power Macintosh 7100/66: every
-- test the Power Macintosh configuration offers must pass.
--
-- The CD alone, at SCSI id 3: the ROM loads the disc's own CD driver and
-- boots its Mac OS 8.1 System Folder to the Finder.  The Finder opens the
-- disc, "Run MacTest Pro (PPC)", and the "Power Macintosh" configuration,
-- which launches MacTest Pro for Power Macintosh 1.0.9.  Its main window
-- must name the machine "Power Macintosh 7100/66", ID 112 (main-window.png).
--
-- Three NuBus display cards ride along so the run also covers them: a
-- Macintosh Display Card 8*24 in slot $B, a Display Card 24AC in slot $C and
-- an 8*24 GC in slot $D (the three connectors), each with its monitor.
-- MacTest Pro offers Expansion Card Tests for all three ("4*8/8*24 Display
-- Card - slot $B", "24AC Display Card - slot $C", "8*24GC Display Card -
-- slot $D").
--
-- Select All picks the ten tests: the three Expansion Card tests, Floppy
-- Drive 1 Tests, Comprehensive Hardware Info, Logic Board Components (Power
-- Macintosh Tests Vol. 1), RAM Tests, Video RAM Tests, Comprehensive
-- Software Info, and the MacTest Pro (PPC) system software test.  The
-- floppy test runs after the card tests and asks for "a known good disk (all data on the disk will be erased)"
-- (insert-disk.png): a blank 1.44 MB disk goes into the internal drive, and
-- the test formats, writes and verifies it.  The run must end with
-- "All selected tests passed." (passed.png).
--
-- What it leans on, by sub-test (each was a failure once):
--   Logic Board Components / Sound Status -- the AWACS codec status bytes:
--     A/D valid with error 0, and revision 2 / manufacturer 1 ($21).
--   Logic Board Components / Keyboard Controller -- Cuda RdTime round trips
--     at the real part's pace: the test waits for two RTC ticks out of one
--     4096-call budget.
--   Expansion Card / 24AC -- the card's monitor-sense register answers a
--     longword read at its odd address $C8000D byte by byte, as the bus
--     splits it; read whole, the lines said "no monitor" and the card was
--     not offered.
--   The 8*24 at all -- Mac OS 8.1 polls its Stopwatch status with a
--     misaligned longword read at +$C3; read whole, the boot hung at
--     "Welcome to Mac OS".
--   Expansion Card / 8*24GC -- writing a sense register drives its line,
--     as MacTest's extended-sense probe expects; with only the $2C/$30/$34
--     drives honoured it read "no monitor" and skipped the card.
--
-- Window and icon positions come from the read-only disc's Finder data and
-- MacTest Pro's defaults, so they are the same every run; the clock is
-- pinned.

local mac = dofile("../lib/mac.lua")

local cd = "../../data/apps/mactest_pro_ppc_dec_1998.iso"

if mac.have_media(cd) then
    machine.boot{model = "pm7100", ram = 32768, slots = "11=mdc_8_24;12=display_card_24ac;13=824gc", rom = vars.ROM}
    machine.board.amic.rtc.time = "2026-10-01T12:00:00"
    assert(machine.board.amic.scsi[0].bus.attach_cdrom(cd, 3), "attach the CD at SCSI id 3")

    -- The disc's Finder: ~0.8 G instructions.
    mac.wait_desktop(3000000000)
    mac.check("finder.png")

    mac.double_click_fixed(598, 42) -- the "MacTest Pro (PPC)" disc
    mac.wait_match("cd-window.png", 1000000000, 50000000)
    mac.double_click_fixed(72, 196) -- "Run MacTest Pro (PPC)"
    mac.wait_match("run-folder.png", 1000000000, 50000000)
    mac.double_click_fixed(209, 112) -- the "Power Macintosh" configuration

    -- Loading MacTest Pro holds still for long stretches ("Creating Log
    -- Window", "Validating Test Modules and Help"), so a stability wait alone
    -- stops early: ~4 G instructions to the main window.
    mac.reach("main-window.png", 5000000000, 2000000000, 100000000)
    mac.check("main-window.png")

    mac.click_fixed(225, 217) -- Select All
    mac.click_fixed(107, 98) -- Test

    -- The floppy test's disk request, then a blank HD disk for it.
    mac.reach("insert-disk.png", 1000000000, 1000000000, 50000000)
    mac.check("insert-disk.png")
    -- The prompt is up before the floppy test reliably takes the disk: with
    -- the Expansion Card tests ahead of it, a disk inserted at once -- or at
    -- some later moments -- went to MacTest's own event loop, which offered
    -- to initialize it ("This disk is unreadable") and the test never saw
    -- it.  3 G instructions after the prompt is a moment that works.
    machine.scheduler.run(3000000000)
    local blank = F"${vars.WORK_DIR}/blank-hd.dsk"
    assert(files.create(blank, "floppy", "1440K"), "could not create a blank 1.44 MB image")
    machine.board.amic.floppy.drive[0].insert(blank, true)

    -- ~20 G instructions for the ten tests.
    mac.run_until_match("passed.png", 40000000000, 500000000)
    mac.check("passed.png")
else
    mac.skip_test("pm7100-mactest-pro (tests/data/apps/mactest_pro_ppc_dec_1998.iso is not fetched -- scripts/fetch-test-data.sh)")
end

quit()
