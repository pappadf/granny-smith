local mac = dofile("../lib/mac.lua") -- NOTE: no direct mac.lua include (this file is included by another); the library runs once per chunk
-- Row bodies for suite-lisa, transcribed VERBATIM from the six test
-- scripts this suite absorbed (lisa-profile-boot, lisa-xenix-hdinit,
-- lisa-xenix-boot, lisa-xenix-nofloppy, xl-boot, xl-no-media). The only
-- edits are mechanical: a machine.boot line per row so the suite
-- re-instantiates between rows, screen.match rewritten to the library's
-- check()/check_ex() so REGEN works, goldens renamed to the suite golden
-- grammar (docs/guide/TESTING.md), and a report_perf call. The COPS
-- keyboard choreographies — long exact scan-code sequences — were copied
-- by script, not retyped.  The rows that start up from a floppy boot a
-- configuration with no startup device ("startup": null): the default one
-- names the ProFile, which would send the boot ROM to an empty disk.

function row_lisa_los31_profile()
    machine.boot{model = "lisa", ram = 2048, rom = "../../data/roms/lisa2-revh-098917b2.rom"}
    -- Cold-boot LOS from the installed ProFile hard disk (no floppy), relying on the
    -- image's OWN on-disk PRAM snapshot.  See config.mk + docs/reference/machines/lisa/pram.md.
    --
    -- The ProFile image is the one the lisa-los-profile install test produces (copied
    -- to a writable scratch path by TEST_SETUP).  The PRAM (also from TEST_SETUP, via
    -- machine.disk.pram_init(2, false)) is intentionally invalid: BootVol=2 so the ROM boots
    -- the ProFile, but an empty device table + corrupted checksum so the OS computes
    -- pm_good=false and restores the device configuration from the boot volume's MDDF
    -- snapshot (the copy written at a clean shutdown FROM the ProFile).  A good image
    -- resolves the ProFile from that snapshot and boots; a non-clean-shutdown image
    -- leaves a floppy-only snapshot and fails with error 10738.

    machine.disk.insert(F"${vars.WORK_DIR}/profile.image")
    assert(machine.id == "lisa", "machine.id != lisa")
    assert(machine.rom.id == "3f7b", "rom.id != 3f7b (rev-H)")
    assert(machine.disk.present == true, "ProFile should be attached")

    -- Seed the parameter memory before the ROM reads it at startup, IN THE
    -- MODEL -- BootVol=2 (the parallel-port ProFile) and a deliberately
    -- non-verifying checksum, i.e. a machine whose battery was just replaced.
    --
    -- This used to load a 64-byte file that tests/integration/suite-lisa/
    -- seed_pram.py synthesised at make time: 90 lines of Python outside the
    -- emulator that reimplemented the ROM's own VFYCHKSM checksum and packed the
    -- device-configuration table by hand.  The store is now synthesised by the
    -- device model that owns it.
    assert(machine.disk.pram_init(2, false), "pram_init failed")

    -- The ROM reads PRAM -> BootVol=2 -> PROBOOT the ProFile -> loader -> SYSTEM.OS;
    -- pm_good=false, so INIT_CONFIG restores the on-disk MDDF snapshot and FIND_PM_IDS
    -- resolves the ProFile (cd_paraport) from it.  By ~100M instructions LOS has booted
    -- to the clean Office System desktop: the menu bar (Desk / File-Print / Edit /
    -- Housekeeping) with the Preferences / Wastebasket / Clipboard / Disk icons.
    --
    -- Until 2026-09-21 it booted to a "Lisa clock/calendar is not set properly" note
    -- instead, because the COPS clock read all zeros -- not merely unset but impossible,
    -- since day-of-year is 1-based and year 0 is 1980, below the Office System's floor.
    -- This row dismissed it by warping the cursor onto the OK button and clicking.  The
    -- COPS clock powers up at 1 January 1984 now, so there is no note and nothing to
    -- dismiss; the golden is the same desktop, differing only in where the cursor is
    -- parked.
    mac.run_until_match("goldens/lisa-los3.1-720x364x1-office.png", 112000000, 5000000)
    mac.check("goldens/lisa-los3.1-720x364x1-office.png")
    -- Not Mac OS: no MMU32bit global to report (report_row_foreign); the
    -- Mac globals refuse on a Lisa running its own system (machine.debug.mac.mode).
    -- Not Mac OS either for the machine watch: its Mac OS detectors (system
    -- error, Ticks frozen) would read arbitrary memory here.
    assert(not machine.debug.mac.os, "machine.debug.mac.os under the Lisa Office System")
    mac.report_row_foreign("LOS 3.1", "builtin", "profile-boot own-pram")
    mac.report_perf("suite-lisa/lisa-los31-profile", machine.scheduler.instr_count)
end

-- The Office System must stay responsive once its disk goes quiet.  LOS's
-- ProFile driver arms VIA2 Timer 2 as a 0.1 s poll while a request waits,
-- and on every interrupt kills it by loading 0 and then clearing T2's IFR
-- bit, counting on the zeroed one-shot to have expired first -- a race the
-- real machine wins because the clearing write is an E-synchronized VMA
-- cycle at least two E behind the load.
-- Without the Lisa's E-synchronized VIA cycles the clear landed first: the
-- flag stood, the poll chain ran on after every request, and 12.8 s later
-- its timeout left a flag nothing cleared, so the level-1 handler called
-- the driver ~33,000 times in a row -- the screen and pointer frozen for
-- 3-4 s.  The oracle is the symptom: over 20 s of idle after boot (its
-- disk traffic ends just before the desktop appears) the CPU is never held
-- at interrupt level 1 for half a second.
function row_lisa_los31_idle()
    machine.boot{model = "lisa", ram = 2048, rom = "../../data/roms/lisa2-revh-098917b2.rom"}
    machine.disk.insert(F"${vars.WORK_DIR}/profile-idle.image")
    assert(machine.disk.pram_init(2, false), "pram_init failed")
    mac.run_until_match("goldens/lisa-los3.1-720x364x1-office.png", 112000000, 5000000)
    mac.check("goldens/lisa-los3.1-720x364x1-office.png")
    -- 2000 samples 10 ms apart (5094 instructions at 10 per cycle-slot of the
    -- 5.09375 MHz CPU); track the longest unbroken run spent at level 1.
    local run = 0
    local longest = 0
    local i = 0
    while i < 2000 do
        machine.scheduler.run(5094)
        if (machine.cpu.sr & 0x0700) == 0x0100 then
            run = run + 1
        else
            run = 0
        end
        if run > longest then
            longest = run
        end
        i = i + 1
    end
    echo(F"lisa-los31-idle: longest level-1 run ${longest} x 10 ms")
    assert(longest < 50, F"level-1 handler held the CPU ${longest}0 ms (ProFile Timer-2 storm)")
    mac.report_perf("suite-lisa/lisa-los31-idle", machine.scheduler.instr_count)
end

function row_lisa_xenix_hdinit()
    machine.boot{model = "lisa", ram = 2048, rom = "../../data/roms/lisa2-revh-098917b2.rom", config = "{\"startup\":null}"}
    machine.floppy.drive[0].insert("../../data/Lisa/Xenix-3.0/Xenix-3.0-Boot-XProFile.dc42")
    -- SCO Xenix 3.0 — hard-disk initialization (hdinit) on the Apple Lisa 2.
    -- See config.mk for the procedure (XENIX Installation Guide May-1984 §1.5.1-1.5.2).
    --
    -- Keyboard input here is raw Lisa COPS scancodes via keyboard.raw, which sends
    -- one wire byte exactly as given: a key is pressed (down = 0x80|keycode) then
    -- released (up = keycode) back-to-back, with a short run between characters.
    -- Holding a key (running between down and up) would trip Xenix's software
    -- auto-repeat, so the down/up pairs are always adjacent.
    -- Keycodes: h=6b d=7b i=53 n=6f t=66 y=67 5=64 Return=48 (so down = +0x80).
    --
    -- keyboard.press/down/up take a key NAME or an ADB keycode and work on every
    -- machine (the Lisa translates from the boot ROM's own key table), and the
    -- lines below that type text use them.  keyboard.raw is for the rows that are
    -- testing the wire itself -- which is what the boot-menu and installer
    -- sequences here are doing.

    -- Attach a blank in-memory ProFile to the parallel port (the Lisa 2/5 install
    -- target).  Without it the kernel panics "pf0 not on line".
    machine.disk.insert()
    assert(machine.id == "lisa", "machine.id != lisa")
    assert(machine.rom.id == "3f7b", "rom.id != 3f7b (rev-H)")
    assert(machine.disk.present == true, "ProFile should be attached")

    -- (§1.5.1) Boot the floppy to the loader's "boot :" prompt (a COPS poll loop).
    mac.run_until_match("goldens/lisa-xenix3.0-720x364x1-hdinit-bootprompt.png", 60000000, 5000000)
    mac.check("goldens/lisa-xenix3.0-720x364x1-hdinit-bootprompt.png")

    -- The ROM's pre-handoff COPS re-init leaves the loader's protocol decoder in its
    -- 3-byte-report state, so the first injected key is swallowed; send a dummy key to
    -- clear it, then RETURN to load the kernel from fd(2,0)xenix.
    machine.input.keyboard.raw(0xC8)
    machine.scheduler.run(3000000)
    machine.input.keyboard.raw(0xC8)
    machine.input.keyboard.raw(0x48)
    machine.scheduler.run(120000000)
    -- Kernel booted to the boot-floppy single-user shell ("<BootFloppy>").
    mac.check("goldens/lisa-xenix3.0-720x364x1-hdinit-bootfloppy.png")

    -- (§1.5.2) Type "hdinit" + RETURN.
    --
    -- One call, and it is the end-to-end proof for two changes at once.
    -- This used to be twelve lines of hand-assembled COPS bytes, because
    -- lisa_input_key took only "0xNN" and dropped the key-up leg; then six
    -- keyboard.press calls by name; and now keyboard.type, which until
    -- 2026-09-21 answered "the machine has no keyboard" anywhere but an ADB
    -- Mac.  Each step was drift, not hardware.
    --
    -- What it exercises: ASCII resolves to ADB keycodes, those translate to
    -- COPS keycodes through the boot ROM's own key table, and the transitions
    -- are paced 4 ms apart by a scheduler source that belongs to this machine
    -- rather than to an adb_t the Lisa has not got.  "hdinit\n" is 7
    -- characters = 14 bytes, inside the keyboard.type budget.
    machine.input.keyboard.type("hdinit\n")
    machine.scheduler.run(34000000)
    -- A line over the budget is refused rather than half-typed.  The Lisa
    -- used to have a 24-byte budget of its own, sized as if a whole line sat
    -- in the 32-byte COPS FIFO at once; the transitions are paced 4 ms apart
    -- and the OS drains each byte as it arrives, so it takes the default 96
    -- bytes now (lisa.c).  49 characters is 98 bytes: refused.
    assert(not gs.ok(function() return machine.input.keyboard.type("abcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvw") end), "the Lisa accepted a line over the keyboard.type budget")
    -- "WARNING: ... Do you want to continue <y/n>?"
    mac.check("goldens/lisa-xenix3.0-720x364x1-hdinit-continue.png")

    -- Answer "y" + RETURN.
    machine.input.keyboard.press("y")
    machine.input.keyboard.press("return")
    machine.scheduler.run(20000000)
    -- "Enter size of hard disk (5 or 10):"
    mac.check("goldens/lisa-xenix3.0-720x364x1-hdinit-size.png")

    -- Answer "5" (5 MB ProFile) + RETURN.  hdinit builds the filesystem, runs fsck,
    -- writes the boot block, then shuts the system down.
    machine.input.keyboard.raw(0xE4)
    machine.input.keyboard.raw(0x64)
    machine.input.keyboard.raw(0xC8)
    machine.input.keyboard.raw(0x48)
    machine.scheduler.run(150000000)
    -- "Disk initialization complete. / ** Normal System Shutdown **"
    mac.check("goldens/lisa-xenix3.0-720x364x1-hdinit-complete.png")
    mac.report_perf("suite-lisa/lisa-xenix-hdinit", machine.scheduler.instr_count)
end

function row_lisa_xenix_boot()
    machine.boot{model = "lisa", ram = 2048, rom = "../../data/roms/lisa2-revh-098917b2.rom", config = "{\"startup\":null}"}
    machine.floppy.drive[0].insert("../../data/Lisa/Xenix-3.0/Xenix-3.0-Boot-XProFile.dc42")
    -- Boot SCO Xenix 3.0 from the installed ProFile (Apple Lisa 2).
    -- See config.mk for the procedure.  The installed ProFile (writable scratch copy
    -- from TEST_SETUP) is attached; the "Boot XProFile Patch" floppy (config.mk fd=)
    -- supplies the loader.  At the loader "boot :" prompt we type "pf(0,0)xenix" to
    -- load the kernel from the hard disk.
    --
    -- Keyboard input is raw Lisa COPS scancodes (down = 0x80|kc, then release); the
    -- parens in "pf(0,0)xenix" hold SHIFT (kc 0x7e) around the digit with a short
    -- settle.  Keycodes: p=44 f=69 e=60 x=7a 0=51 9=50 comma=5d Return=48 shift=7e.

    machine.disk.insert(F"${vars.WORK_DIR}/xenix-profile.image")
    assert(machine.id == "lisa", "machine.id != lisa")
    assert(machine.rom.id == "3f7b", "rom.id != 3f7b (rev-H)")
    assert(machine.disk.present == true, "ProFile should be attached")

    -- Boot the floppy loader to its "boot :" prompt.
    machine.scheduler.run(60000000)

    -- Dummy key clears the loader's COPS state-3, then type "pf(0,0)xenix" + RETURN.
    machine.input.keyboard.raw(0xC8)
    machine.scheduler.run(3000000)
    machine.input.keyboard.raw(0xC4)
    machine.input.keyboard.raw(0x44)
    machine.scheduler.run(600000)
    machine.input.keyboard.raw(0xE9)
    machine.input.keyboard.raw(0x69)
    machine.scheduler.run(600000)
    machine.input.keyboard.raw(0xFE)
    machine.scheduler.run(300000)
    machine.input.keyboard.raw(0xD0)
    machine.input.keyboard.raw(0x50)
    machine.scheduler.run(300000)
    machine.input.keyboard.raw(0x7E)
    machine.scheduler.run(600000)
    machine.input.keyboard.raw(0xD1)
    machine.input.keyboard.raw(0x51)
    machine.scheduler.run(600000)
    machine.input.keyboard.raw(0xDD)
    machine.input.keyboard.raw(0x5D)
    machine.scheduler.run(600000)
    machine.input.keyboard.raw(0xD1)
    machine.input.keyboard.raw(0x51)
    machine.scheduler.run(600000)
    machine.input.keyboard.raw(0xFE)
    machine.scheduler.run(300000)
    machine.input.keyboard.raw(0xD1)
    machine.input.keyboard.raw(0x51)
    machine.scheduler.run(300000)
    machine.input.keyboard.raw(0x7E)
    machine.scheduler.run(600000)
    machine.input.keyboard.raw(0xFA)
    machine.input.keyboard.raw(0x7A)
    machine.scheduler.run(600000)
    machine.input.keyboard.raw(0xE0)
    machine.input.keyboard.raw(0x60)
    machine.scheduler.run(600000)
    machine.input.keyboard.raw(0xEF)
    machine.input.keyboard.raw(0x6F)
    machine.scheduler.run(600000)
    machine.input.keyboard.raw(0xD3)
    machine.input.keyboard.raw(0x53)
    machine.scheduler.run(600000)
    machine.input.keyboard.raw(0xFA)
    machine.input.keyboard.raw(0x7A)
    machine.scheduler.run(600000)
    machine.input.keyboard.raw(0xC8)
    machine.input.keyboard.raw(0x48)
    machine.scheduler.run(120000000)
    -- The installed Xenix has booted to its multi-user startup prompt
    -- ("Type CONTROL-d to proceed with normal startup, / or give root password ...").
    mac.check("goldens/lisa-xenix3.0-720x364x1-startup.png")
    -- Not Mac OS: no MMU32bit global to report (report_row_foreign).
    -- Not Mac OS for the machine watch: under Xenix $16A and $AF0 change
    -- freely, which its Mac OS detectors reported as a crashed, hung guest.
    assert(not machine.debug.mac.os, "machine.debug.mac.os under Xenix")
    mac.report_row_foreign("Xenix 3.0", "builtin", "fd-boot cops-typing profile")
    mac.report_perf("suite-lisa/lisa-xenix-boot", machine.scheduler.instr_count)
end

function row_lisa_xenix_nofloppy()
    machine.boot{model = "lisa", ram = 2048, rom = "../../data/roms/lisa2-revh-098917b2.rom", config = "{\"startup\":null}"}
    -- Apple Lisa 2 — boot SCO Xenix 3.0 from the ProFile with NO floppy (see config.mk).
    --
    -- Keyboard input is raw Lisa COPS scancodes via keyboard.press (down = 0x80|kc,
    -- release = kc).  The ROM STARTUP FROM picker is driven with Apple-N hotkeys
    -- (Apple = COPS 0xFF down / 0x7F up; digit 3 = 0xF2 down / 0x72 up); the loader's
    -- "boot :" prompt is pre-filled with the default pf(0,0)xenix, so a bare Return
    -- (0xC8/0x48) boots it.

    machine.disk.insert(F"${vars.WORK_DIR}/xenix-profile.image")
    assert(machine.id == "lisa", "machine.id != lisa")
    assert(machine.rom.id == "3f7b", "rom.id != 3f7b (rev-H)")
    assert(machine.disk.present == true, "ProFile should be attached")

    -- === No floppy: the ROM "insert diskette / STARTUP FROM…" screen =============
    mac.run_until_match("goldens/lisa-xenix3.0-720x364x1-nofloppy.png", 200000000, 5000000)
    mac.check("goldens/lisa-xenix3.0-720x364x1-nofloppy.png")

    -- === Apple-3 → the ROM STARTUP FROM device picker ===========================
    machine.input.keyboard.raw(0xFF)
    machine.scheduler.run(200000)
    machine.input.keyboard.raw(0xF2)
    machine.scheduler.run(200000)
    machine.input.keyboard.raw(0x72)
    machine.scheduler.run(200000)
    machine.input.keyboard.raw(0x7F)
    machine.scheduler.run(5000000)
    -- Picker shows two boot devices: ▣2 (floppy) and ▣3 (the parallel-port ProFile).
    mac.check("goldens/lisa-xenix3.0-720x364x1-nofloppy-startupfrom.png")

    -- === Apple-3 → select the ProFile (▣3); its on-disk loader boots ============
    machine.input.keyboard.raw(0xFF)
    machine.scheduler.run(200000)
    machine.input.keyboard.raw(0xF2)
    machine.scheduler.run(200000)
    machine.input.keyboard.raw(0x72)
    machine.scheduler.run(200000)
    machine.input.keyboard.raw(0x7F)
    -- The ProFile's loader reaches its "boot :" prompt (default cmd: pf(0,0)xenix).
    machine.scheduler.run(60000000)

    -- === Accept the loader default (pf(0,0)xenix) and boot ======================
    -- Dummy Return first clears the loader's COPS state-3, then Return boots the
    -- kernel off the ProFile.  Completing the read depends on the deferred BSY/CA1
    -- data-ready edge (lisa_profile.c pro_complete); without it this hangs forever.
    machine.input.keyboard.raw(0xC8)
    machine.scheduler.run(300000)
    machine.input.keyboard.raw(0x48)
    machine.scheduler.run(5000000)
    machine.input.keyboard.raw(0xC8)
    machine.scheduler.run(300000)
    machine.input.keyboard.raw(0x48)

    -- Xenix boots to its multi-user startup prompt ("Type CONTROL-d to proceed with
    -- normal startup, / or give root password for system maintenance").
    mac.run_until_match("goldens/lisa-xenix3.0-720x364x1-startup.png", 120000000, 5000000)
    mac.check("goldens/lisa-xenix3.0-720x364x1-startup.png")
    mac.report_perf("suite-lisa/lisa-xenix-nofloppy", machine.scheduler.instr_count)
end

function row_xl_macworks_boot()
    machine.boot{model = "macxl", ram = 1024, rom = "../../data/roms/macxl-3a-094c82f0.rom", config = "{\"startup\":null}"}
    machine.floppy.drive[0].insert("../../data/Lisa/MacWorksXL/MacWorksXL_3.0_May1985.dc42")
    -- Integration test: Macintosh XL — MacWorks XL boot to the Finder desktop.
    --
    -- MacWorks XL ships as a two-disk set.  The loader disk (inserted via config.mk)
    -- brings up the Mac environment on the Lisa hardware, then EJECTS itself (the
    -- 6504A "unclamp" command — the Lisa drive is software-eject) and the Mac ROM
    -- sits on its blinking-"?" disk, waiting for a system disk.  We drive that the
    -- way a person would: run until the drive is empty, then insert the system disk.
    -- Inserting raises the controller's disk-insertion interrupt (FDIR/IPL 1), the
    -- Mac ROM re-reads the new disk, finds a valid boot block, and boots its System
    -- and Finder.  Nothing special triggers the boot — just the plain insert.

    -- Run until MacWorks has loaded and ejected the loader disk (drive empty).
    machine.scheduler.run(200000000)

    assert(machine.id == "macxl", "machine.id != macxl")
    assert(machine.rom.id == "d905", "rom.id != d905")
    -- Macintosh XL screen-modification raster (square pixels), not the Lisa 2's 720x364.
    assert(machine.screen.source.width == 608, "screen.width != 608")
    assert(machine.screen.source.height == 431, "screen.height != 431")
    -- The loader disk has ejected itself and the machine is waiting for a system disk.
    assert(machine.floppy.drive[0].present == false, "loader disk should have ejected")
    -- The diskette MacWorks ejected itself can still be saved, from the
    -- machine's image list.
    local loader_saved = false
    local li = 0
    while li < 32 do
        if gs.try(function() return files.images[li].source end, "") == "../../data/Lisa/MacWorksXL/MacWorksXL_3.0_May1985.dc42" then
            loader_saved = files.images[li].export(F"${vars.WORK_DIR}/macworks-loader.dc42")
        end
        li = li + 1
    end
    assert(loader_saved, "the loader diskette MacWorks ejected could not be exported")

    -- Insert the MacWorks XL system disk, as a user would at the "?" prompt.
    machine.floppy.drive[0].insert("../../data/Lisa/MacWorksXL/MacWorksXL_Sys_Disk.dc42")
    assert(machine.floppy.drive[0].present == true, "system disk should be inserted")

    -- Boot the Mac System + Finder from the system disk.
    machine.scheduler.run(550000000)

    -- Verify the Finder desktop: menu bar (File/Edit/View/Special), the open
    -- "MacWorks System Disk" window with its icons, the Trash, and the gray desktop.
    mac.check("goldens/xl-macworks3.0-608x431x1-finder.png")
    -- Under MacWorks the Lisa hardware runs the Macintosh system, so the
    -- debugger's Macintosh views apply (machine.debug.mac.mode "auto").
    assert(machine.debug.mac.active, "machine.debug.mac does not apply under MacWorks")
    assert(machine.debug.mac.atrap(0xA022) == "_NewHandle", "no Macintosh trap names under MacWorks")
    assert(machine.debug.mac.os, "MacWorks runs Mac OS, but machine.debug.mac.os is false")
    -- The absolute mouse move steers the Macintosh cursor (the Mouse global,
    -- v then h) under MacWorks; it used to read the LOS cursor and do nothing.
    machine.input.mouse.move(300, 200, "global")
    machine.scheduler.run(10000000)
    local mw_mouse = machine.debug.mac.globals.read("Mouse")
    local mw_h = mw_mouse & 0xFFFF
    local mw_v = mw_mouse >> 16
    assert(mw_h >= 297 and mw_h <= 303 and mw_v >= 197 and mw_v <= 203, "the global mouse move missed under MacWorks")
    mac.report_row("MacWorks 3.0", "builtin", "fd-boot loader-eject")
    mac.report_perf("suite-lisa/xl-macworks-boot", machine.scheduler.instr_count)
end

function row_xl_no_media()
    machine.boot{model = "macxl", ram = 1024, rom = "../../data/roms/macxl-3a-094c82f0.rom", config = "{\"startup\":null}"}
    -- Integration test: Macintosh XL — no startup device ("insert a diskette" prompt).
    --
    -- Start the Macintosh XL with nothing to boot from: no floppy in the drive and no
    -- ProFile on the parallel port.  The "3A" boot ROM runs its startup-device scan,
    -- the Sony floppy controller reports DRVERR ("no disk in drive"), and the ROM
    -- settles on its no-media prompt — a disk-drive icon with an insert arrow and the
    -- drive id (2 = the internal upper Sony), with NO numeric error code, over the
    -- CONTINUE (Cmd-2) and STARTUP FROM... (Cmd-3) recovery buttons.  This is the
    -- no-media counterpart to xl-boot: same hardware and ROM, but with the media
    -- removed, so the ROM asks for a diskette instead of handing off to MacWorks XL.
    --
    -- (An empty drive must report DRVERR/$07, not $16 = clamp error — the latter is an
    -- I/O-board fault the ROM would paint as a crossed I/O-board icon.  See
    -- src/machines/lisa/lisa_fdc.c, fdc_execute_rwts.)

    -- Confirm we are on the Macintosh XL, on the "3A" boot ROM, before there is any media.
    assert(machine.id == "macxl", "machine.id != macxl")
    assert(machine.rom.id == "d905", "rom.id != d905")
    -- Macintosh XL screen-modification raster (square pixels), not the Lisa 2's 720x364.
    assert(machine.screen.source.width == 608, "screen.width != 608")
    assert(machine.screen.source.height == 431, "screen.height != 431")
    -- Nothing to boot from: the drive is empty and no ProFile is attached.
    assert(machine.floppy.drive[0].present == false, "no floppy should be present")
    assert(machine.disk.present == false, "no ProFile should be attached")

    -- Let the boot ROM run its startup scan and give up.  The prompt renders and stays
    -- put (a static idle loop) well before this budget; it is stable through 300M+
    -- instructions, so 120M leaves a comfortable margin while staying cheap.
    machine.scheduler.run(120000000)

    -- The "insert a diskette" prompt: disk-drive icon + insert arrow + drive id 2, no
    -- error code, with the CONTINUE and STARTUP FROM... buttons.  Pixel-exact match.
    mac.check("goldens/xl-608x431x1-no-media.png")
    mac.report_perf("suite-lisa/xl-no-media", machine.scheduler.instr_count)
end

-- ---- lisa-checkpoint --------------------------------------------------------
-- The Lisa/XL family had no checkpoint round-trip anywhere in the tree.  Neither
-- did the IIfx, and the IIfx's turned out to be broken -- its save wrote
-- asc -> adb -> floppy while its init restored asc -> floppy -> adb, and the
-- stream is positional with no per-block tag, so the blocks cross-loaded.
-- Nothing existed to catch it.  This row is the Lisa's guard against the same
-- class of mistake: the family serialises a segment MMU, COPS, its own FDC and
-- the ProFile parallel port, none of which was ever save/restore tested.
--
-- Deliberately lean, and no golden.  A positional-stream mismatch fails at
-- LOAD with a size error naming both sites -- it does not need a booted OS to
-- surface, which is exactly how the IIfx bug was found.  Booting LOS here would
-- mean duplicating the ProFile + PRAM setup lisa-los31-profile carries, for a
-- stronger raster oracle than this row's purpose needs.  If the Lisa ever grows
-- a state bug that only a running OS reveals, that is the row to extend.
function row_lisa_checkpoint()
    machine.boot{model = "lisa", ram = 2048, rom = "../../data/roms/lisa2-revh-098917b2.rom"}
    -- Run far enough that the ROM has PROGRAMMED the segment MMU and is running
    -- mapped code before the save.  At 5M instructions it has not: the MMU is
    -- still in power-on START mode with zeroed descriptors, which is exactly the
    -- state lisa_mmu_init recreates -- so a save/restore that dropped all 4 KiB
    -- of descriptor RAM was indistinguishable from a correct one, and this row
    -- passed against a checkpoint that was a literal no-op on both sides.
    -- Saving from a mapped state is what makes the round trip observable.
    machine.scheduler.run(60000000)
    -- Put COPS state in the machine BEFORE saving.  Until 2026-09-21
    -- cops_checkpoint was a no-op, so a restored Lisa came up with an empty
    -- response FIFO, the mouse disabled and any in-flight warp forgotten --
    -- and this row could not see it, because it saved a COPS that had never
    -- been touched.  A keypress and a mouse delta are enough to make the FIFO
    -- and the accumulated deltas non-empty at save time.
    machine.input.keyboard.raw(0xEB)
    machine.input.mouse.move(40, 24)
    machine.scheduler.run(2000000)
    assert(checkpoint.save(F"${vars.WORK_DIR}/suite-lisa.gsc"), "lisa-checkpoint: save failed")
    -- A different RAM size, so a restore that quietly kept the old machine fails
    -- the assert below rather than passing by accident.
    machine.boot{model = "lisa", ram = 1024, rom = "../../data/roms/lisa2-revh-098917b2.rom"}
    assert(checkpoint.load(F"${vars.WORK_DIR}/suite-lisa.gsc"), "lisa-checkpoint: load failed")
    assert(machine.id == "lisa", "lisa-checkpoint: restored machine.id wrong")
    assert(machine.ram == 2048, "lisa-checkpoint: restored RAM size wrong")
    assert(machine.rom.id == "3f7b", "lisa-checkpoint: restored rom.id wrong")
    -- The restored machine must keep executing, not just load.  With the COPS
    -- now in the stream, a mismatched save/restore pair fails HERE with a
    -- positional size error naming both sites, which is the failure mode this
    -- row exists to catch.
    --
    -- And it must keep executing THROUGH THE MMU.  A restore that lost the
    -- descriptor RAM resumes a mid-boot CPU against a power-on MMU -- start
    -- re-routes every low access to ROM/descriptor RAM and every mapped segment
    -- reads slr = 0, below ACC_MEM_RO_STK, so it faults immediately.  The screen
    -- match is the oracle: reaching the same raster the un-checkpointed boot
    -- reaches proves the translation state survived, which neither the load
    -- itself nor a size check can show.
    mac.run_until_match("goldens/lisa-checkpoint-720x364x1-restored.png", 40000000, 5000000)
    mac.check("goldens/lisa-checkpoint-720x364x1-restored.png")
    mac.report_perf("suite-lisa/lisa-checkpoint", machine.scheduler.instr_count)
end

function row_lisa_los31_lisaem()
    machine.boot{model = "lisa", ram = 2048, rom = "../../data/roms/lisa2-revh-098917b2.rom"}
    -- The same cold boot as lisa-los31-profile, from a LisaEm ProFile image
    -- -- a DiskCopy 4.2 file, 20 tag bytes per block, the blocks in the OS's
    -- logical order -- attached as it is (compatibility with LisaEm's disk
    -- images; archive.org's LisaEM_LOS3.1with7LisaApps).  This one is the
    -- Office System with LisaWrite, LisaDraw, LisaCalc and the rest
    -- installed.  The image
    -- layer's "lisaem" wrapper serves it as 532-byte ProFile blocks in
    -- drive order (format_registry.c, docs/internals/machines/lisa/profile.md).
    -- Writes land in the image's delta; the file itself is never written.
    machine.disk.insert("../../data/Lisa/LisaOfficeSystem-3.1/LOS-3.1-apps.dc42")
    assert(machine.disk.present == true, "ProFile should be attached")
    assert(machine.disk.pram_init(2, false), "pram_init failed")
    machine.scheduler.run(112000000)
    -- The clean Office System desktop, as lisa-los31-profile's.
    mac.check("goldens/lisa-los3.1-720x364x1-office.png")
    mac.report_perf("suite-lisa/lisa-los31-lisaem", machine.scheduler.instr_count)
end
