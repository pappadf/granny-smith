-- Integration test: boot MkLinux DR3 on every PowerPC machine we model.
--
-- One published image — `systems/mklinux_dr3_76_single_169mb.img`, 169 MB —
-- carrying Mac OS 7.6 *and* MkLinux DR3 on one Apple partition map:
--
--   1  Apple            Apple_partition_map        63 @ 1
--   2  Macintosh        Apple_Driver43             54 @ 64
--   3  Macintosh        Apple_Driver43             74 @ 118
--   4  Patch Partition  Apple_Patches             512 @ 192
--   5  untitled         Apple_HFS               81920 @ 704       (40.0M)  Mac OS 7.6
--   6  root             Apple_UNIX_SVR2        196608 @ 82624     (96.0M)  ext2, /
--   7  swap             Apple_UNIX_SVR2         32768 @ 279232    (16.0M)
--   8  Extra            Apple_Free              34230 @ 312000    (16.7M)
--
-- Mac OS is the boot path on this hardware generation — MkLinux never boots the
-- machine itself.  The MkLinux Booter extension in the System Folder on
-- partition 5 puts up a splash, and its ten-second timeout (installed default
-- `bootos=MkLinux`) loads `Mach Kernel` and hands over.  Nobody clicks
-- anything.
--
-- ONE IMAGE, FOUR MACHINES.  The console DR3 prints is identical on the three
-- NuBus models — same kernel, same userland, nothing machine-specific on the
-- disk — so the same `mklinux-login.png` is the success criterion on all of
-- them.  That is the strongest statement this suite can make about the image
-- being machine-independent, and the reason it is worth running on every commit
-- rather than nightly.
--
-- The 7500 is the fourth machine and the reason the image carries 7.6 rather
-- than 7.5: a PCI Power Mac refuses a 7.5 startup volume with DSErrCode $66
-- (dsOldSystem) before the Booter is ever reached.  It runs the same disk and
-- the same kernel, and is asserted WITHOUT a golden — see row_pm7500().
--
-- WAIT FOR THE SCREEN, DO NOT BUDGET FOR IT.  Every row uses wait_match, which
-- returns on the first quantum whose frame equals the golden.  A fixed budget
-- would pay for the slowest machine on every row and then keep running after
-- the screen it wanted was already up; the ceilings below are hang detectors,
-- not runtimes.  (wait_stable is the wrong tool here: the Booter's splash
-- counts down in seconds and the Linux console blinks its cursor, so nothing
-- on screen ever holds still.)
--
-- RAM IS PER MODEL, and it is not cosmetic.  Each machine gets its own
-- ram_default: 24 MB on the 6100 and 7100, 40 MB on the 8100 (whose ladder has
-- no 24 MB rung at all — asking for one is a hard error, not a rounding).  At
-- 40 MB the 6100 never brings up 8-bit video and MkLinux's console is
-- invisible, which reads exactly like a boot failure and is not one.

local mac = dofile("../lib/mac.lua")

-- In gs-test-data since 9e807e1 — `systems/mklinux_dr3_76_single_169mb.img.7z`,
-- extracted in place by fetch-test-data.sh.  No have_media() guard: the data is
-- part of the pinned corpus, so a missing image is a failure to report.
local disk = "../../data/systems/mklinux_dr3_76_single_169mb.img"

-- The 7500 needs its own ROM, so it cannot come through TEST_ROM/vars.ROM.  Same
-- fixture suite-tnt uses: the 1995-08 TNT ROM v1.
local tnt_rom = "../../data/roms/pm7500-pm8500-pm9500-96cd923d.rom"

-- Power on with the disk attached and run to the point where the Booter's
-- splash is up.  The RTC is seeded AFTER machine.boot (which reseeds it from
-- the host clock) and later than the install's base, so the installed files are
-- in the past.
-- The installed disk's bay: the SCSI device holding it, on whichever bus the
-- model gives its startup disk (the Curio's on PDM, MESH's on TNT).
local function disk_bay()
    for _, d in ipairs(find{role = "scsi_device"}) do
        if d.present and d.image.source == disk then return d end
    end
    error("the MkLinux disk is in no SCSI bay")
end

local function power_on(model, ram_kb)
    machine.boot{model = model, ram = ram_kb, rom = vars.ROM}
    find{role = "rtc"}[1].time = 0xE1200000
    machine.attach_hd(disk, 0)
    -- suite-pdm's boot_pdm_75() head: chip init and bus scan (no drive-spin-up
    -- wait: the machine's PRAM disables it).
    machine.scheduler.run(360000000)
end

-- Same, for the PCI machine: its own ROM, and no PDM PRAM -- the TNT's NVRAM
-- is Open Firmware's, and its boot path does not perform the NuBus SCSI
-- scan's wait in the first place.
local function power_on_tnt(model, ram_kb)
    machine.boot{model = model, ram = ram_kb, rom = tnt_rom}
    find{role = "rtc"}[1].time = 0xE1200000
    machine.attach_hd(disk, 0)
end

-- Wait for a golden WITHOUT ever writing it.  mac.lua's wait_match captures
-- under REGEN=1, which is right for the row that owns a golden and wrong for
-- every other row: a row that is failing would quietly record its own failure
-- as the reference.  Only the pm7100 row owns the login golden; the rest wait
-- on it with this, which cannot write anything.  (Row order matters for the
-- same reason — pm7100 runs first so the golden exists.)
local function wait_for(golden, ceiling)
    local spent = 0
    while spent < ceiling do
        machine.scheduler.run(20000000)
        spent = spent + 20000000
        if machine.screen.matches(golden) then return spent end
    end
    machine.screen.match(golden)
    return spent
end

-- MkLinux reached a shell AND its own filesystem is under it.
--
-- Run on the pm7100 row only, and that is enough for all three: every row is
-- matched against the SAME golden, so a golden that is secretly a mid-boot
-- frame (which REGEN has produced twice now) fails here and takes the whole
-- suite with it.  Paying for it on every row would cost the login typing and
-- two 169 MB exports three times over for no extra coverage.
--
-- The baseline is taken at the login prompt, not before the boot: Mac OS mounts
-- the HFS partition on the way through and writes its volume metadata, so a
-- comparison against the published image is satisfied by Mac OS alone — which
-- is exactly the false green this row reported the first time it was written.
-- Between the login prompt and this `sync` nothing but MkLinux is running, so
-- any difference at all is MkLinux writing to /dev/sda6.
local function prove_root_is_mounted(model)
    disk_bay().image.export(F"${vars.WORK_DIR}/${model}-at-login.img")
    -- Each line runs until the keys are taken and the console holds still
    -- (the old fixed budgets are the ceilings): the password prompt, the
    -- shell's prompt after the login, and the prompt back after sync.
    mac.type_settle("root\n", 10000000, 250000000)
    mac.type_settle("mklinux\n", 10000000, 800000000)
    mac.type_settle("sync\n", 10000000, 700000000)
    disk_bay().image.export(F"${vars.WORK_DIR}/${model}-after-sync.img")
    local moved = files.path_compare(F"${vars.WORK_DIR}/${model}-at-login.img", F"${vars.WORK_DIR}/${model}-after-sync.img")
    echo(F"${model}: the disk moved at offset ${moved} between the login prompt and sync")
    assert(moved ~= -1, F"${model}: logging in and syncing wrote nothing — no root filesystem is mounted")
end

-- Ride the splash timeout to the login prompt and stop the moment it appears.
-- Measured arrivals: 0.3 G on the 7100, 1.4 G on the 6100, 2.1 G on the 8100.
-- 4 G is a hang detector with room, not a runtime — every row stops the moment
-- the prompt is on screen.
-- The built-in Ethernet, as the Mach kernel left it: its MACE driver found
-- the controller (the ID PROM's station address loaded into PADR) and
-- brought the interface up -- MACCC with the transmitter and receiver on --
-- and runs the AMIC's receive ring channel.  Mac OS (LocalTalk on this
-- disk) never opens .ENET, so both are the kernel's.
local function prove_ethernet_up(model)
    local maccc = machine.memory.peek.b(0x50F0A0D0)
    assert(maccc & 0x03 == 0x03, F"${model}: MACE MACCC ${maccc}, want ENXMT|ENRCV -- MkLinux did not bring Ethernet up")
    assert(machine.memory.peek.b(0x50F32028) & 0x02 ~= 0, F"${model}: the AMIC Ethernet receive channel is not running")
end

local function ride_to_login(model, ram_kb)
    power_on(model, ram_kb)
    local spent = wait_for("mklinux-login.png", 4000000000)
    echo(F"${model}: login prompt after ${spent} instructions")
    -- Structural corroboration, so a failure says WHERE it stopped rather than
    -- only that a golden did not match: the 68k address space is gone.  A 7.5
    -- boot answers low memory; a machine running the Mach kernel does not.
    assert(not gs.ok(function() return machine.cpu.mmu.peek(0x17B, 1) end), F"${model}: still in the 68k address space — the Booter never handed off")
    assert(machine.screen.source.depth == 8, F"${model}: ${machine.screen.source.depth} bpp, want 8 — MkLinux's console needs the 256-colour mode")
    prove_ethernet_up(model)
    mac.report_row_foreign("DR3", "ariel", "mklinux-boot single-disk login")
    mac.report_perf(F"mklinux-boot/${model}", machine.scheduler.instr_count)
end

-- The 7100 row carries the extras, so the suite pays for three boots and not
-- five: the Booter's splash (which is Mac OS running, and therefore the control
-- that separates "MkLinux broke" from "the disk broke"), and a real session.
local function row_pm7100()
    power_on("pm7100", 24576)
    -- `Root Device: /dev/sda6` is the install's lilo.conf edit, read back by
    -- the software that consumes it.  The countdown line is masked — it is a
    -- live clock — which is why this one is a match-with-mask and not a
    -- wait_match.
    mac.run_until_match_ex("booter-splash.png", 300, 420, 340, 570, 450000000, 11000000)
    mac.check_ex("booter-splash.png", 300, 420, 340, 570)

    -- This row OWNS the login golden, and it captures it on a FIXED budget
    -- rather than with wait_match.  wait_match under REGEN=1 stops as soon as
    -- the screen holds still for three polls — and the Mach kernel's early
    -- console holds perfectly still while the SCSI probe runs, so it captures
    -- `asc1: NCR 53C94 20 mhz SCSI ID 7` and calls that the login screen.  Both
    -- other rows then "match" it and the suite goes green on a mid-boot frame.
    -- (Measured: that is exactly what happened.)  This is a fixed budget with
    -- room, ~19 s of wall clock, and the only row that pays it.
    --
    -- It went from 1.5 G to 2.4 G when the CD bay joined the bus (system_create
    -- now carries the drive from power-on, empty or not): Linux probes the
    -- empty drive and waits out its NOT READY, which moved the prompt's
    -- arrival from well inside the old budget to a measured 2.61 G total.
    mac.run_until_match("mklinux-login.png", 2400000000, 60000000)
    mac.check("mklinux-login.png")
    assert(not gs.ok(function() return machine.cpu.mmu.peek(0x17B, 1) end), "pm7100: still in the 68k address space")
    assert(machine.screen.source.depth == 8, F"pm7100: ${machine.screen.source.depth} bpp, want 8")
    prove_root_is_mounted("pm7100")
    prove_ethernet_up("pm7100")
    mac.report_row_foreign("DR3", "ariel", "mklinux-boot single-disk login")
    mac.report_perf("mklinux-boot/pm7100", machine.scheduler.instr_count)
end

local function row_pm6100() ride_to_login("pm6100", 24576) end
local function row_pm8100() ride_to_login("pm8100", 40960) end

-- The PCI machine, and the row the 7.6 image exists for.
--
-- NO GOLDEN, DELIBERATELY.  The 7500 comes up in 32-bit colour and MkLinux's
-- console is drawn very dark there — the text is legible and identical in
-- content to the other three, but nothing like `mklinux-login.png`, so this row
-- cannot share it.  Nor does it get one of its own: we believe that rendering
-- is a Control-video palette bug, and a golden of it would enshrine the bug as
-- the expected result and go red on the day it is fixed.  Until that is
-- understood, this row asserts what is not in doubt — the machine left the 68k
-- address space, and the root filesystem takes writes.
--
-- It therefore runs a FIXED budget instead of waiting on a frame, which is
-- safe here for two reasons.  The emulator is deterministic, so a measured
-- figure holds; and a budget that is too short cannot produce a false green —
-- the login typing lands nowhere, nothing is written, and prove_root_is_mounted
-- fails loudly.  Measured on this image: the 68k address space is still
-- answering at 0.5 G and gone by 1.0 G, and the console reaches its final state
-- by 2.0 G (screen checksum identical at 2.0, 2.5 and 3.0 G).  So the row runs
-- 2 G and then waits for the console to hold still (up to 1 G more, the old
-- 3 G total).
--
-- Do NOT convert this back into a poll on the address-space check.  Written
-- that way it broke on the first iteration and reported a hand-off 20 M
-- instructions in, which is an order of magnitude too early to be real: the
-- check is only meaningful once Mac OS has had a chance to set low memory up,
-- so as a loop condition it fires on the pre-boot state instead.  As an
-- assertion AFTER the run it says exactly what it should.
local function row_pm7500()
    power_on_tnt("pm7500", 32768)
    machine.scheduler.run(2000000000)
    mac.wait_stable(1000000000)
    assert(not gs.ok(function() return machine.cpu.mmu.peek(0x17B, 1) end), "pm7500: still in the 68k address space — the Booter never handed off")
    assert(machine.screen.source.depth == 32, F"pm7500: ${machine.screen.source.depth} bpp, want 32")
    prove_root_is_mounted("pm7500")
    mac.report_row_foreign("DR3", "control", "mklinux-boot single-disk login")
    mac.report_perf("mklinux-boot/pm7500", machine.scheduler.instr_count)
end

-- pm7100 first: it owns the login golden the other NuBus rows wait on.
mac.row("pm7100", row_pm7100)
mac.row("pm6100", row_pm6100)
mac.row("pm8100", row_pm8100)
mac.row("pm7500", row_pm7500)
mac.suite_done()

quit()
