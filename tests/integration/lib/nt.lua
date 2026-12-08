local mac = dofile("mac.lua") -- NOTE: no direct mac.lua include (this file is included by another); the library runs once per chunk
-- tests/integration/lib/nt.lua — shared helpers for the Windows NT rows on
-- the Apple Network Server (ans-nt-install, ans-nt-installed-boot).
--
-- Pull in after mac.lua and ans.lua:
--
--     include "../lib/mac.lua"
--     include "../lib/ans.lua"
--     include "../lib/nt.lua"
--
-- NT on this machine comes from the powermac-nt-hal boot floppy
-- (github.com/pappadf/powermac-nt-hal): two Open Firmware scripts on it
-- (boot.of, bootdisk.of), each started with two typed lines,
--
--     load fd:,\<script>
--     load-base loadsize eval
--
-- on the serial console.  The firmware stays in its factory big-endian mode
-- and nothing is stored in NVRAM: the floppy's first stage switches the 604
-- and the bridges to little-endian itself, until the next reset.  Until NT's
-- kernel runs, SETUPLDR and the ARC firmware draw on ttya; from the kernel on
-- NT draws only on the 54M30 and reads only the ADB keyboard.  These helpers
-- are that split.

-- --- Keys ---------------------------------------------------------------------

-- One ADB key, down and up in separate auto-polls.  Not keyboard.press()
-- (both transitions in one Talk R0 packet) and not keyboard.type() (4 ms
-- spacing, inside one 11 ms poll): NT's ADB path acts on the first
-- transition of a packet and drops the rest.  Codes are the Apple Extended
-- Keyboard's on the wire — the arrows in particular are 0x3B-0x3E, not the
-- 0x7B-0x7E virtual codes the Mac OS uses, which NT does not map.
function nt_key(code)
    machine.input.keyboard.down(code)
    machine.scheduler.run(3000000)
    machine.input.keyboard.up(code)
    machine.scheduler.run(3000000)
end

-- `n` presses of one key, with the guest given time to act on each.
function nt_keys(code, n)
    local k = 0
    while k < n do
        nt_key(code)
        machine.scheduler.run(60000000)
        k = k + 1
    end
end

K_RETURN = "0x24"
K_ESCAPE = "0x35"
K_PGDN = "0x79"
K_F8 = "0x64"
K_UP = "0x3E"
K_DOWN = "0x3D"

-- --- Open Firmware on ttya ---------------------------------------------------

-- Run until the prompt comes back, returning everything printed on the way.
-- Drain first: a stale "0 > " from the previous command would end the wait
-- before the command had even run.
function nt_prompt(ceiling)
    local out = mac.run_until_sent("a", "0 > ", 250000, ceiling)
    assert(gs.contains(out, "0 > "), F"Open Firmware never came back to its prompt: ${out}")
    return out
end

-- Type `load fd:,\<file>` and then `load-base loadsize eval` (the file name
-- comes in two pieces, `chunk1` and `chunk2`, from when the console was fed
-- seven characters at a time).  Returns what the eval printed within `run`
-- instructions; the caller waits for whatever the script starts.
function nt_load_eval(chunk1, chunk2, run)
    local junk = machine.board.pci_bridge[0].gc.serial.a.sent()
    ans_send(F"load fd:,\\${chunk1}${chunk2}")
    machine.board.pci_bridge[0].gc.serial.a.receive("\r")
    local loaded = nt_prompt(600000000)
    assert(gs.contains(loaded, " ok"), F"load fd:,\\${chunk1}${chunk2} failed: ${loaded}")
    ans_send("load-base loadsize eval")
    machine.board.pci_bridge[0].gc.serial.a.receive("\r")
    local out = ""
    local spent = 0
    while spent < run do
        machine.scheduler.run(20000000)
        spent = spent + 20000000
        out = F"${out}${machine.board.pci_bridge[0].gc.serial.a.sent()}"
    end
    return out
end

-- --- SETUPLDR, which draws on ttya ------------------------------------------
--
-- machine.board.pci_bridge[0].gc.serial.a.sent() returns the bytes ESCAPED (ESC as \x1B, a backslash
-- doubled), so the markers below avoid backslashes rather than guess at
-- how many to write.

-- Send one key over the serial console and run until the next screen says
-- `want`.  A little more time after the text appears lets the screen finish
-- drawing and SETUPLDR get back to its keyboard poll.
function nt_ldr(key, want, ceiling, rung)
    local junk = machine.board.pci_bridge[0].gc.serial.a.sent()
    if key ~= "" then
        machine.board.pci_bridge[0].gc.serial.a.receive(key)
    end
    local out = ""
    local spent = 0
    while not gs.truthy(function() return gs.contains(out, want) end) do
        assert(spent < ceiling, F"${rung}: SETUPLDR never showed '${want}'")
        machine.scheduler.run(20000000)
        spent = spent + 20000000
        out = F"${out}${machine.board.pci_bridge[0].gc.serial.a.sent()}"
    end
    machine.scheduler.run(100000000)
    return (F"${out}${machine.board.pci_bridge[0].gc.serial.a.sent()}")
end

-- --- NT, which draws only on the 54M30 ----------------------------------------

-- Run until the screen is `golden`, in 20 M quanta, up to `ceiling`.
--
-- Verify mode polls screen.matches() and fails with the usual diff
-- artifacts at the ceiling.  REGEN mode waits for the picture to hold still
-- and captures it.  Two things about NT's screens make mac.lua's
-- wait_match unsuitable for that: its checksum covers the whole
-- framebuffer, whose off-screen stride padding NT's display driver uses as
-- scratch (so it churns under a still picture), and a focused edit control
-- blinks its caret, so a page waiting for input alternates between two
-- pictures for ever.  This one checksums the visible region and counts
-- either of the last two pictures as still.
function nt_screen(golden, ceiling)
    if mac.REGEN_MODE == "1" then
        local seen = 0
        local seen2 = 0
        local still = 0
        local spent = 0
        while still < 15 do
            assert(spent < ceiling, F"nt_screen(REGEN): ${golden}: the screen never settled")
            machine.scheduler.run(20000000)
            spent = spent + 20000000
            local now = machine.screen.checksum(0, 0, machine.screen.source.height, machine.screen.source.width)
            if now == seen or now == seen2 then
                still = still + 1
            else
                seen2 = seen
                seen = now
                still = 0
            end
        end
        machine.screen.save(golden)
        return spent
    end
    local spent = 0
    while spent < ceiling do
        machine.scheduler.run(20000000)
        spent = spent + 20000000
        if machine.screen.matches(golden) then return spent end
    end
    machine.screen.match(golden)
    return spent
end

-- --- Power-on, and the firmware as the factory left it -----------------------------

-- True when `out` carries the banner of a Network Server firmware NT runs
-- on: the production 1.1.22 ROM or the 2.26NT ROM.  Both print it when they
-- reach the prompt and after every reset.
function nt_firmware_banner(out)
    return gs.contains(out, "OpenFirmware1.1.22") or gs.contains(out, "OpenFirmware2.26")
end

-- N1: a machine that has never been booted, on the given ROM (the production
-- 1.1.22 or the 2.26NT ROM: since powermac-nt-hal 1741579, 6 November 2026,
-- the firmware on the floppy needs nothing the NT ROM added), with 64 MB -- the
-- OEM disk boot.of reads into RAM for NT sits at 59 MB (powermac-nt-hal
-- include/oemdisk.h), so the 32 MB default cannot work.  Leaves the machine at `0 >`
-- on ttya and returns what the firmware printed.
function nt_power_on(rom)
    machine.boot{model = "ans500", ram = 65536, rom = rom}
    local fw = ""
    local spins = 0
    while not gs.truthy(function() return gs.contains(fw, "0 > ") end) and not gs.truthy(function() return gs.contains(fw, "install-console>") end) and spins < 24 do
        machine.scheduler.run(250000000)
        fw = F"${fw}${machine.board.pci_bridge[0].gc.serial.a.sent()}"
        spins = spins + 1
    end
    local settle = 0
    while not gs.truthy(function() return gs.contains(fw, "0 > ") end) and settle < 5 do
        machine.scheduler.run(250000000)
        fw = F"${fw}${machine.board.pci_bridge[0].gc.serial.a.sent()}"
        settle = settle + 1
    end
    -- The console on ttya.  From a virgin store 2.26NT, like the production
    -- ROM, comes up on the screen; Apple's documented terminal setup on the
    -- ADB keyboard and a power cycle move it, as ans_boot_serial does.
    if not gs.truthy(function() return gs.contains(fw, "0 > ") end) then
        mac.type_settle("setenv output-device ttya\n", 5000000, 400000000)
        mac.type_settle("setenv input-device ttya\n", 5000000, 400000000)
        local ignored = machine.board.pci_bridge[0].gc.serial.a.sent()
        machine.restart()
        fw = F"${fw}${nt_prompt(3000000000)}"
    end
    assert(nt_firmware_banner(fw), "N1: this is neither the 2.26NT nor the production 1.1.22 firmware")
    assert(gs.contains(fw, "0 > "), "N1: the firmware never reached its prompt")

    -- A fixed clock, set only now: the power cycle above builds a new RTC,
    -- seeded from the host.  The HAL reads the time from Cuda, NT shows it
    -- (the taskbar clock is in a golden) and stamps every file it writes
    -- with it, so the host's clock would make both depend on when the row
    -- ran.  After the date the gs-test-data disk was installed on, so
    -- nothing on it is from the future.
    machine.board.pci_bridge[0].gc.rtc.time = "2026-09-28T09:00:00"
    return fw
end

-- N2: the firmware as the factory left it.  Earlier floppies had a setup.of
-- that stored little-endian? true in NVRAM and reset -- a setting Apple never
-- supported, which has left real machines needing an NVRAM reset.  The
-- floppy now runs as an ordinary big-endian client and switches the machine
-- itself, so a row asserts the opposite of what it used to: the 604 is
-- big-endian at the prompt and little-endian? reads false.
function nt_factory_endian()
    assert((machine.cpu.msr & 1) == 0, "N2: the firmware is running little-endian at its prompt")
    ans_send("printenv little-endian?")
    local le = ans_go()
    assert(gs.contains(le, "false"), F"N2: little-endian? is not false: ${le}")
    echo("N2: the firmware is big-endian and little-endian? is false, as shipped")
end

-- --- The installed system, cold, to the desktop ------------------------------
--
-- Rungs B1-B5 of ans-nt-installed-boot and ans-nt-stock-boot, which differ
-- only in the ROM.  `row` names the caller for the perf row and the closing
-- line; the three goldens (logon screen, Logon Information dialog, desktop)
-- are the caller's, named in its own script so check-goldens.py sees them.

K_CONTROL = "0x36"
K_OPTION = "0x3A"
K_FWD_DELETE = "0x75"

function nt_installed_boot_rungs(nt_rom, nt_disk, nt_floppy, row, g_logon, g_info, g_desktop)
    -- B1
    local fw = nt_power_on(nt_rom)

    -- The disk at id 0 on the second fast/wide controller, where bootdisk.of
    -- points /chosen bootpath (/bandit/53c825@12/sd@0,0).  The golden image
    -- is never written: NT's writes (the page file, the profile, the event
    -- logs) go to the row's scratch delta.
    machine.board.pci_bridge[0].scsi[1].bus.attach_hd(nt_disk, 0)
    machine.board.pci_bridge[0].gc.floppy.drive[0].insert(nt_floppy)
    assert(machine.board.pci_bridge[0].scsi[1].bus.device[0].type == "hd", "the installed NT disk is not at id 0 on the second controller")
    assert(machine.board.pci_bridge[0].gc.floppy.drive[0].present, "the boot floppy is not in the drive")

    -- B2
    nt_factory_endian()

    -- B3 — marks from the HAL's and the driver's own serial trace.
    -- (sent() escapes backslashes, so the matches avoid them.)
    local boot = nt_load_eval("bootdisk", ".of", 20000000)
    boot = F"${boot}${nt_ldr(\"\", \"system path -> 'D:\", 400000000000, \"B3\")}"
    assert(gs.contains(boot, "starting the installed Windows NT"), "B3: bootdisk.of did not run")
    assert(gs.contains(boot, "Arcfw 0.1"), "B3: arcfw did not start")
    assert(gs.contains(boot, "adbport: keyboard class connected"), "B3: NT's keyboard class never connected to the ADB driver")
    assert(gs.contains(boot, "adbport: mouse class connected"), "B3: NT's mouse class never connected to the ADB driver")
    assert(gs.contains(boot, "Partition2' -> D:"), "B3: NT did not boot from the installed volume")
    echo("B3: the installed NT is running on the HAL, booted from D:")

    -- B4
    nt_screen(g_logon, 400000000000)
    echo("B4: the logon screen is up")

    -- B5 — the secure attention sequence, held the way a person holds it,
    -- every transition in an auto-poll of its own.
    machine.input.keyboard.down(K_CONTROL)
    machine.scheduler.run(3000000)
    machine.input.keyboard.down(K_OPTION)
    machine.scheduler.run(3000000)
    machine.input.keyboard.down(K_FWD_DELETE)
    machine.scheduler.run(3000000)
    machine.input.keyboard.up(K_FWD_DELETE)
    machine.scheduler.run(3000000)
    machine.input.keyboard.up(K_OPTION)
    machine.scheduler.run(3000000)
    machine.input.keyboard.up(K_CONTROL)
    machine.scheduler.run(3000000)
    nt_screen(g_info, 40000000000)
    nt_key(K_RETURN)
    nt_screen(g_desktop, 400000000000)
    echo("B5: Ctrl+Alt+Del from the ADB keyboard; Administrator is logged on to the desktop")
    mac.report_perf(F"${row}/desktop", machine.scheduler.instr_count)

    echo(F"${row}: an installed Windows NT 4.0 cold-boots through the powermac-nt-hal floppy's bootdisk.of to its logon screen, and Administrator logs on from the ADB keyboard (rung B5)")
end

-- --- The Power Macintosh 8500 ------------------------------------------------
--
-- powermac-nt-hal v1.3 (PRs #10 and #11) also installs and boots NT on a
-- Power Macintosh 7500/8500 as it shipped: its own MESH SCSI driver
-- (mesh.sys) and Control video driver (pmctrl.sys) are on the floppy, and
-- the floppy's scripts find the internal bus themselves when no Network
-- Server controller or Symbios card is there.  The disk goes at ID 0 and
-- the CD-ROM at ID 3 on MESH (machine.board.pci_bridge[0].gc.scsi[1]).

-- Open Firmware 1.0.5's banner, which it prints at the prompt and after
-- every reset (NT's restart included).
function nt_pm8500_banner(out)
    return gs.contains(out, "Open Firmware, 1.0.5")
end

-- A stock 8500 with 64 MB (boot.of reads the floppy into RAM at 59 MB), its
-- Open Firmware console on ttya and auto-boot? off, so it stops at `0 >`
-- instead of starting the Mac OS: the NVRAM settings Apple's own
-- documentation gives for a serial console, seeded by the machine
-- document.  Returns what the firmware printed up to the prompt.
function nt_power_on_pm8500(rom)
    assert(machine.boot{model = "pm8500", rom = rom, config = "{\"model\":\"pm8500\",\"options\":{\"memory\":\"65536\"},\"nvram\":{\"auto-boot?\":\"false\",\"input-device\":\"ttya\",\"output-device\":\"ttya\"}}"}, "the 8500 did not build")
    assert(machine.ram == 65536, F"the 8500 has ${machine.ram} KB, not 64 MB")
    local fw = nt_prompt(5000000000)
    assert(nt_pm8500_banner(fw), F"N1: no Open Firmware 1.0.5 banner on ttya: ${fw}")
    -- The same fixed clock as nt_power_on: Cuda's RTC is seeded from the
    -- host, and NT shows the time (the taskbar clock is in a golden) and
    -- stamps every file it writes with it.
    machine.board.pci_bridge[0].gc.rtc.time = "2026-09-28T09:00:00"
    return fw
end
