-- Integration test: Power Macintosh 7100 — install System 7.5.0 onto the volume
-- Copland D11E4 will be installed into.
--
-- Phase 3 of the Copland install.  See config.mk for the phase map and why
-- this is a separate test from pm7100-copland-format.
--
-- MEDIA: not redistributable and not part of the test data.  Everything below
-- `copland_root` is read from $GS_EXTRA_MEDIA_DIR/copland/, and the test skips
-- cleanly without it.
--
-- The bus:
--
--   SCSI 0   system_7_5_0_77mb_mode32_24ac.img       the host we boot from
--   SCSI 1   copland_target_formatted_230mb.img      the target, formatted and
--                                                    empty, from phase 2
--   SCSI 3   the Mac OS 8 DDK 0.4 CD                 for phase 4's Install Mac OS
--   FD0      the seven System 7.5.0 install floppies, fed one at a time
--
-- Both SCSI volumes and the floppies are attached read/write and accumulate
-- delta writes.  Under the harness those land in the per-test GS_STORAGE_CACHE,
-- so the published formatted image and tests/data are left untouched and the
-- run is repeatable.  Driving this by hand without GS_STORAGE_CACHE set would
-- write through to them.

local mac = dofile("../lib/mac.lua")

local copland_root = F"${vars.EXTRA_MEDIA}/copland"
local media = F"${copland_root}/media"
local ddk_cd = F"${copland_root}/images/copland_d11e4_jun_1996_mac_os_8_ddk_0.4_original_cd_image.dmg"
local ssw75 = F"${media}/ssw75-1.4M"
local target = F"${media}/copland_target_formatted_230mb.img"
local host_hd = "../../data/systems/system_7_5_0_77mb_mode32_24ac.img"

-- Poll the DEVICE for a pending disk swap, then prove WHICH disk by matching a
-- golden before inserting it — the iifx-install-76 pattern, and its header
-- records why reading the request out of guest memory was abandoned (ParamText's
-- ^0 slot goes empty exactly when a request is pending).  Do not re-derive that.
--
-- The ceiling is a hang detector, not a tuning knob, and it has to be generous:
-- the Installer's "Preparing to install..." phase alone runs ~2.5 G instructions
-- before it touches the floppy at all (measured), and each disk is read over an
-- emulated 1.44 MB drive.  1500 polls = 30 G instructions.
local function await_request_named(n, golden)
    local k = 0
    while machine.board.amic.floppy.drive[0].present do
        assert(k < 1500, F"disk ${n:d}: the Installer never ejected the previous disk")
        machine.scheduler.run(20000000)
        k = k + 1
    end
    mac.wait_stable(900000000)
    mac.check_ex(golden, 0, 440, 20, 640)
end

local function await_request(n)
    await_request_named(n, F"insert-disk${n:d}.png")
end

local function hand_over(n)
    await_request(n)
    assert(machine.board.amic.floppy.drive[0].insert(tostring(ssw75) .. "/Install Disk " .. ("%d"):format(n) .. ".img", true) == true, F"insert of Install Disk ${n:d} failed")
end

-- Phase 3 — the System 7.5.0 install.
local function phase3_install_75()
    -- Clock AFTER boot, ascending base (see the format test's note): this is
    -- phase 2, so 0xE0080000, above the format phase and below install-os8, so
    -- every timestamp is monotonic across the chain and crDat <= mdDat.
    machine.boot{model = "pm7100", ram = 24576, rom = vars.ROM}
    machine.board.amic.rtc.time = 0xE0080000
    machine.board.amic.scsi[0].bus.attach_hd(host_hd, 0)
    machine.board.amic.scsi[0].bus.attach_hd(target, 1)
    machine.board.amic.scsi[0].bus.attach_cdrom(ddk_cd, 3)

    -- suite-pdm's boot_pdm_75() recipe: chip init and bus scan (no spin-up
    -- wait: the machine's PRAM disables it), then boot blocks to the Finder.
    machine.scheduler.run(360000000)
    machine.scheduler.run(1200000000)
    mac.wait_stable(900000000)
    assert(machine.cpu.mmu.peek(0xAF0, 2) == 0, F"system error ${machine.cpu.mmu.peek(0xAF0, 2)} during boot")

    -- The formatted target mounts as `untitled` beside the host volume and the
    -- CD — phase 2's work, seen from the guest for the first time.
    machine.board.amic.floppy.drive[0].insert(tostring(ssw75) .. "/Install Disk 1.img", true)
    machine.scheduler.run(600000000)
    mac.wait_stable(900000000)
    mac.check_ex("host-with-target.png", 0, 440, 20, 640)

    -- The floppy's window auto-opens on its single Installer.
    mac.double_click(153, 95)
    machine.scheduler.run(800000000)
    mac.wait_stable(3000000000)
    mac.check_ex("welcome.png", 0, 440, 20, 640)

    mac.click(470, 366)
    mac.wait_stable(2000000000)
    -- "Easy Install", and the destination the Installer picked by itself: the
    -- volume we booted from.  Wrong — hence the two Switch Disk clicks below.
    mac.check_ex("easy-install-wrong-disk.png", 0, 440, 20, 640)

    -- Switch Disk cycles the mounted volumes: Macintosh HD -> Mac OS 8 DDK 0.4
    -- (locked, and it says so) -> untitled.  The intervening move is required,
    -- not cosmetic: a same-spot warp emits no ADB motion, so a second click at
    -- the same pixel has no fresh position event to bind to and is dropped
    -- (../lib/mac.lua, click()).
    mac.click(307, 355)
    mac.wait_stable(1000000000)
    machine.input.mouse.move(420, 300, "global")
    mac.run_ticks(10)
    mac.click(307, 355)
    mac.wait_stable(1000000000)
    -- Destination Disk: untitled, and Install is live again.
    mac.check_ex("easy-install-untitled.png", 0, 440, 20, 640)

    mac.click(471, 359)
    -- Disks 2-7.  Each request is matched pixel-exact before the disk goes in,
    -- so the golden is both the synchronisation point and the assertion that
    -- the Installer asked for that particular disk.
    for n = 2, 7 do
        hand_over(n)
    end

    -- Install Disk 1 goes back in at the end.  The Installer asks for it after
    -- the last source disk, to write the boot blocks and update the volume
    -- ("Updating disk..."), exactly the way 7.6's does — iifx-install-76 feeds
    -- "Install 1" back for the same reason.  Same await/prove/insert shape as
    -- the source disks, and the same generous ceiling: the Installer works for
    -- a long time after disk 7 goes in (measured: 2 G instructions later it was
    -- still reading AppleScript resources) before it asks.
    await_request_named(1, "insert-disk1-again.png")
    assert(machine.board.amic.floppy.drive[0].insert(tostring(ssw75) .. "/Install Disk 1.img", true) == true, "re-insert of Install Disk 1 failed")

    -- ...and then it writes the volume out.  A stability wait, with a ceiling
    -- sized for the real thing rather than a guess: the whole install is ~91 G
    -- instructions, and a 6 G ceiling here timed out with "screen never
    -- settled" while the run was still going — which is what a too-small
    -- ceiling looks like, not a hang.
    machine.scheduler.run(600000000)
    mac.wait_stable(30000000000)
    -- NOT the end.  7.5's Installer stops on an advisory about QuickDraw GX and
    -- PowerTalk that has to be dismissed before it reports anything.  Treating
    -- this frame as the finish line was the mistake that made an earlier
    -- version of this test quit mid-install: the volume looked plausible (a
    -- System Folder was there) while the Installer had not written the boot
    -- blocks or its own verdict yet.
    mac.check_ex("quickdraw-gx-notice.png", 0, 440, 20, 640)
    mac.click(445, 360)

    -- NOW it finishes.
    machine.scheduler.run(600000000)
    mac.wait_stable(30000000000)
    -- Always leave the frame behind, so a golden mismatch is diagnosable from
    -- the run's artifacts rather than needing a 25-minute re-run.
    gs.try(function() return machine.screen.save(F"${mac.RESULTS_DIR}/tail.png") end, nil)
    mac.check_ex("installed.png", 0, 440, 20, 640)
    mac.report_perf("pm7100-copland-install/phase3", machine.scheduler.instr_count)
end

-- Prove the System landed, and publish the volume for phase 4.
local function phase3_export()
    machine.board.amic.scsi[0].bus.device[1].image.export(F"${vars.WORK_DIR}/installed.img")
    local root = files.list(F"${vars.WORK_DIR}/installed.img/partition6")
    echo(F"target root: ${root}")
    local sysfolder = files.list(F"${vars.WORK_DIR}/installed.img/partition6/System Folder")
    echo(F"System Folder: ${#sysfolder} items")
    -- THE ANTI-TRUNCATION CHECK.  `installed.png` matching the Installer's
    -- "Installation was successful." dialog is the primary proof, but a golden
    -- only says what the screen looked like — and a quiet screen is not a
    -- finished install.  Two earlier versions of this test passed while the
    -- install was still running (one stopped at "Reading AppleScript...", one at
    -- the "Updating disk..." request for Install Disk 1) because a stability
    -- wait returned on a static progress frame, and both published a
    -- half-installed volume that looked plausible: a System Folder was there.
    --
    -- These name the files the Installer writes LAST, measured by diffing a
    -- truncated run against a complete one.  Truncated: 4 root items, 9 in the
    -- System Folder.  Complete: 8 and 10.
    --
    -- NOT " Installer Temp": the Installer leaves its own scratch folder behind
    -- even on a fully successful run (verified against the completed volume), so
    -- its absence is not a completion marker however much it looks like one.
    assert(files.path_exists(F"${vars.WORK_DIR}/installed.img/partition6/SimpleText"), "no SimpleText at the volume root — the install stopped before its last files")
    assert(files.path_exists(F"${vars.WORK_DIR}/installed.img/partition6/System 7.5 --Read Me"), "no 'System 7.5 --Read Me' — the install stopped before its last files")
    assert(files.path_exists(F"${vars.WORK_DIR}/installed.img/partition6/System Folder/Scrapbook File"), "no Scrapbook File in the System Folder — the install stopped before its last files")
    -- Name the two files that make a System Folder bootable rather than
    -- counting entries: 7.5's Easy Install lays down nine items here (System,
    -- Finder, Apple Menu Items, Control Panels, Extensions, Fonts, Launcher
    -- Items, Preferences and the Installer's own " Installer Temp"), and a
    -- count is both weaker evidence and more brittle than this.
    assert(files.path_exists(F"${vars.WORK_DIR}/installed.img/partition6/System Folder/System"), "no System file — the install did not land")
    assert(files.path_exists(F"${vars.WORK_DIR}/installed.img/partition6/System Folder/Finder"), "no Finder — the install did not land")
    -- The loader partition Drive Setup 2.0d5c2 wrote must still be there: the
    -- 7.5 Installer writes a volume, it does not re-partition the drive, and
    -- Copland's rule 207 will look for this again in phase 4.
    files.partmap(F"${vars.WORK_DIR}/installed.img")
    -- (a listing names only the readable partitions; every map entry is a path)
    assert(files.path_exists(F"${vars.WORK_DIR}/installed.img/partition7") and not gs.truthy(function()
        return files.path_exists(F"${vars.WORK_DIR}/installed.img/partition8")
    end), "the install disturbed the partition map")

    files.cp(F"${vars.WORK_DIR}/installed.img", tostring(media) .. "/copland_target_75_230mb.img")
    assert(files.path_exists(tostring(media) .. "/copland_target_75_230mb.img"), "the installed volume was not published to media/")
end

if mac.have_media(target) and mac.have_media(F"${ssw75}/Install Disk 7.img") and mac.have_media(ddk_cd) and mac.have_media(host_hd) then
    phase3_install_75()
    phase3_export()
    mac.report_row("7.5", "ariel", "copland-install-phase3 ssw75-floppy-install")
else
    mac.skip_test("pm7100-copland-install (Copland media not present — set GS_EXTRA_MEDIA_DIR)")
end

quit()
