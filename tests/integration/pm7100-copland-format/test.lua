-- Integration test: Power Macintosh 7100 — format Copland's target volume.
--
-- Phases 1-2 of the Copland install: boot the host environment, then
-- initialize the blank Apple 230 MB drive with Drive Setup 2.0d5c2 off the DDK
-- CD and publish the result.  `pm7100-copland-install` picks that volume up and
-- installs System 7.5.0 and Copland onto it.  See config.mk for the phase map.
--
-- --- Phase 1: the host environment -------------------------------------------
--
-- Boot the pm7100 from the prepared System 7.5.0 volume the PDM suite already
-- uses, with two more devices on the Curio bus:
--
--   SCSI 0   system_7_5_0_77mb_mode32_24ac.img   the host we boot (read/write)
--   SCSI 1   vars.WORK_DIR/copland.img (HD230SC)     the blank target volume
--   SCSI 3   the Mac OS 8 DDK 0.4 CD             Drive Setup 2.0d5c2 + Install Mac OS
--
-- What the phase has to establish, and what each assertion is for:
--
--   * the target drive is the Apple-branded 230 MB mechanism Copland's
--     installer demands.  Its rule 204 refuses any volume under 230 MB and its
--     rule 207 refuses a disk Apple's own formatter never touched, and before
--     HD230SC existed the drive catalog topped out at 169 MB.  The INQUIRY
--     identity and the exact image size are what
--     se30-format-hd-apple230 pins on the SE/30; asserting them here says the
--     drive this test hands to Drive Setup is that same mechanism.
--   * the drive is still RAW — no partition map, so nothing has formatted it and
--     the Finder cannot have mounted it.  Phase 2 starts from a blank disk.
--   * the DDK disc is a read-only CD-typed device with 2048-byte blocks taken
--     from the disc's own Driver Descriptor Map, and — the part that matters —
--     the booted System mounts it.  The prepared 7.5 image carries Apple CD-ROM,
--     Foreign File Access and ISO 9660 File Access, so the CD mounts and the
--     Finder auto-opens it; that window is what makes Drive Setup reachable in
--     phase 2, and the golden is what proves it arrived.
--
-- The boot recipe is suite-pdm's boot_pdm_75(): pinned RTC, then ~1.56 G
-- instructions through chip init, the bus scan (no drive-spin-up wait: the
-- machine's PRAM disables it), boot blocks, CFM init, the extensions parade
-- and the Finder.

local mac = dofile("../lib/mac.lua")

-- Media.  The Copland media is not redistributable and not part of the test
-- data; it is read from $GS_EXTRA_MEDIA_DIR/copland/, every path here is
-- guarded, and the test skips rather than fails where it is absent.
local copland_root = F"${vars.EXTRA_MEDIA}/copland"
local ddk_cd = F"${copland_root}/images/copland_d11e4_jun_1996_mac_os_8_ddk_0.4_original_cd_image.dmg"
local ssw75 = F"${copland_root}/media/ssw75-1.4M"
-- The 7.5.0 host volume: genuine 7.5.0, boots on all three PDMs, and Apple is
-- explicit that the volume you install FROM does not matter.
local host_hd = "../../data/systems/system_7_5_0_77mb_mode32_24ac.img"
local target = F"${vars.WORK_DIR}/copland.img"

-- Phase 1 — boot the host environment with the target drive and the CD attached.
local function phase1_host_desktop()
    -- HD230SC = Quantum ProDrive LPS 240S, the Apple 230 MB SKU: the smallest
    -- catalog entry above the installer's 230 MB floor.  The label form (not a
    -- raw byte count) makes the image exactly the mechanism's capacity, so
    -- READ CAPACITY and the INQUIRY product ID agree.
    assert(files.create(target, "hd", "HD230SC"), "files.create HD230SC failed")
    assert(files.path_size(target) == 245427200, "HD230SC wrong image size")

    -- Clock set AFTER boot (machine.boot reseeds the RTC from the host wall
    -- clock, discarding a pre-boot value).  The three install phases use
    -- ASCENDING bases — format 0xE0000000 < install 0xE0080000 < install-os8
    -- 0xE0100000, gaps of ~6 days >> any phase — so timestamps are monotonic
    -- across the whole install: a file created in an earlier phase and
    -- modified in a later one keeps crDat < mdDat, which Copland's HFS
    -- ValidCatalogEntry requires (a violation hangs any app launch).
    -- Reproducible and correct.
    machine.boot{model = "pm7100", ram = 24576, rom = vars.ROM}
    machine.board.amic.rtc.time = 0xE0000000
    machine.board.amic.scsi[0].bus.attach_hd(host_hd, 0)
    machine.board.amic.scsi[0].bus.attach_hd(target, 1)
    machine.board.amic.scsi[0].bus.attach_cdrom(ddk_cd, 3)

    -- The bus, before anything boots: what Drive Setup and the installer will
    -- each be handed.  The blank drive is the Apple-branded mechanism...
    assert(machine.board.amic.scsi[0].bus.device[1].type == "hd", "SCSI 1 is not a hard disk")
    assert(machine.board.amic.scsi[0].bus.device[1].vendor == "QUANTUM ", "SCSI 1 unexpected vendor")
    assert(machine.board.amic.scsi[0].bus.device[1].product == "LP240S GM240S01X", "SCSI 1 unexpected product")
    assert(not machine.board.amic.scsi[0].bus.device[1].read_only, "SCSI 1 target drive is read-only")
    -- ...and the disc is a CD, read-only, with the block size a CD-ROM drive
    -- powers on with: 2048, the Mode 1 sector, whatever unit the disc's own
    -- Driver Descriptor Map addresses its partition map in.
    assert(machine.board.amic.scsi[0].bus.device[3].type == "cd", "SCSI 3 is not a CD-ROM")
    assert(machine.board.amic.scsi[0].bus.device[3].read_only, "SCSI 3 CD-ROM is not read-only")
    assert(machine.board.amic.scsi[0].bus.device[3].present, "SCSI 3 has no medium")
    assert(machine.board.amic.scsi[0].bus.device[3].block_size == 2048, F"SCSI 3 block_size ${machine.board.amic.scsi[0].bus.device[3].block_size}, want 2048 (a CD-ROM's Mode 1 sector)")

    -- Chip init, bus scan, driver load, DQE post; parks in WaitForPollDrive.
    machine.scheduler.run(360000000)
    -- Boot blocks -> CFM init -> extensions parade -> Finder desktop.
    machine.scheduler.run(1200000000)
    mac.wait_stable(900000000)

    -- The machine Copland's rule 200 gates on, and the video it wants.
    assert(machine.id == "pm7100", "machine.id != pm7100")
    assert(machine.ram == 24576, "machine.ram != 24576")
    assert(machine.screen.source.width == 640, "screen.width != 640")
    assert(machine.screen.source.height == 480, "screen.height != 480")
    assert(machine.screen.source.depth == 8, "screen.depth != 8")
    -- DynamicBoxFlag identity, read through the user-context window (so park in
    -- USER mode first) — 106 is the 7100, the value suite-pdm pins.
    while (machine.cpu.msr & 0x4000) == 0 do machine.scheduler.run(1000) end
    assert(machine.cpu.mmu.peek(0xCB3, 1) == 106, F"BoxFlag ${machine.cpu.mmu.peek(0xCB3, 1)}, want 106 (pm7100)")
    -- It booted from SCSI 0, and nothing raised a system error on the way.
    assert(machine.debug.mac.globals.read("BootDrive") ~= 0, "BootDrive == 0 (no startup device)")
    assert(machine.cpu.mmu.peek(0xAF0, 2) == 0, F"system error ${machine.cpu.mmu.peek(0xAF0, 2)} during boot")

    -- The target drive is untouched: no partition map at all, so Apple's
    -- formatter has not run on it and the Finder cannot have mounted it.
    assert(not gs.ok(function() return files.partmap(target) end), "the target drive already carries a partition map")

    -- Still 2048 after the mount: Apple's CD driver works the drive at the
    -- Mode 1 sector and leaves it there.  This no longer PROVES the disc was
    -- mounted — it did when the bay attached at the DDM's 512 and the driver
    -- re-blocked it — but the auto-opened CD window in the golden below does,
    -- and phase 2 needs that anyway since Drive Setup 2.0d5c2 is read off it.
    assert(machine.board.amic.scsi[0].bus.device[3].block_size == 2048, F"SCSI 3 block_size ${machine.board.amic.scsi[0].bus.device[3].block_size}, want 2048 (the CD driver re-blocked it)")

    -- The desktop: `Macintosh HD`, the auto-opened `Mac OS 8 DDK 0.4` CD window
    -- with its 9 items, and NO icon for the unformatted target drive.  The
    -- menu-bar clock is masked the way every other 7.5 golden in the suite
    -- masks it.
    mac.check_ex("host-desktop.png", 0, 440, 20, 640)
    mac.report_perf("pm7100-copland-install/phase1", machine.scheduler.instr_count)
end

-- Pick an item from an open pop-up menu: press on the pop-up, move onto the
-- item, release.  A plain click() cannot do this — the Menu Manager tracks the
-- selection while the button is held, and a press-and-release in place just
-- re-picks the current item.
local function popup_pick(px, py, ix, iy)
    machine.input.mouse.move(px, py, "global")
    mac.run_ticks(30)
    machine.input.mouse.click(true)
    mac.run_ticks(40)
    machine.input.mouse.move(ix, iy, "global")
    mac.run_ticks(40)
    machine.input.mouse.click(false)
end

-- Phase 2 — initialize the target with Drive Setup 2.0d5c2 off the DDK CD.
--
-- 2.0d5c2 and not System 7.5's own Drive Setup 1.0.2: Apple names
-- 2.0d5c2 as the version to use, calls 1.0.4 the oldest acceptable fallback,
-- and — the reason that decides it — initializing with 2.0d5c2 writes the
-- secondary loader partition that the Copland installer's rule 207 ("Check for
-- Secondary Ldr Partn") demands, in one operation, with no separate "Update for
-- Mac OS 8" step.  That partition is why the disk cannot simply be handed to
-- the installer as a plain HFS image.
--
-- Every coordinate below was discovered by hand against a live daemon; the
-- goldens are both the synchronisation points and the assertions, exactly as in
-- iifx-install-76.
local function phase2_format_target()
    -- Into the CD: Mac OS 8 Runtime SW -> Drive Setup 2.0d5c2 -> Drive Setup.
    -- The Finder auto-opened the disc's root window in phase 1, so the folder
    -- icons are where the phase-1 golden shows them.
    mac.double_click(152, 193)
    mac.wait_stable(600000000)
    mac.check_ex("cd-runtime-sw.png", 0, 440, 20, 640)

    mac.double_click(93, 165)
    mac.wait_stable(600000000)
    mac.check_ex("cd-drive-setup-folder.png", 0, 440, 20, 640)

    -- Launching it raises Apple's confidential-release notice — which is itself
    -- the proof that the binary that came off the CD is the DR1 build, not 7.5's
    -- Drive Setup 1.0.2.
    mac.double_click(186, 137)
    mac.wait_stable(2000000000)
    mac.check_ex("drive-setup-splash.png", 0, 440, 20, 640)
    mac.click(407, 138)

    -- The bus scan.  A fixed budget first: nothing on screen changes while Drive
    -- Setup walks the bus, so a bare stability wait would return during the scan
    -- with an empty list.
    machine.scheduler.run(400000000)
    mac.wait_stable(2000000000)
    -- "List of Drives": Macintosh HD at ID 0, <not initialized> at ID 1, and
    -- <CD-ROM drive> at ID 3.  Apple's own formatter enumerating our emulated
    -- HD230SC as an initializable mechanism is the acceptance test for that
    -- drive, now on the tool Copland actually requires rather than on 7.0.1's
    -- HD SC Setup.
    mac.check_ex("drive-setup-drivelist.png", 0, 440, 20, 640)

    -- Select the uninitialized drive; the status line must turn into "This disk
    -- can be initialized." with the Initialize... button enabled.  A drive the
    -- formatter rejects leaves that button greyed out.
    mac.click(60, 115)
    mac.wait_stable(600000000)
    mac.check_ex("drive-setup-selected.png", 0, 440, 20, 640)

    -- Initialize... -> Custom Setup..., and pick the partitioning scheme
    -- explicitly.  "1 Macintosh HFS" is already the default, but Apple's
    -- procedure names the step and a default is not something to depend on.
    mac.click(257, 249)
    mac.wait_stable(600000000)
    mac.click(92, 249)
    mac.wait_stable(600000000)
    -- Custom Setup reports the drive's own capacity: 234 MB, above the
    -- installer's 230 MB floor (rule 204/205).  That number is Drive Setup's
    -- verdict on the mechanism, not ours.
    mac.check_ex("custom-setup.png", 0, 440, 20, 640)

    popup_pick(255, 97, 240, 128)
    mac.wait_stable(600000000)
    -- One volume, "untitled", Apple HFS, spanning the whole drive, and OK live.
    mac.check_ex("custom-setup-1hfs.png", 0, 440, 20, 640)

    mac.click(340, 355)
    mac.wait_stable(600000000)
    -- THE STATUS LINE this step is after:
    --   New Partitioning: 1 Macintosh HFS
    --   Initialization Options: None
    mac.check_ex("ready-to-initialize.png", 0, 440, 20, 640)

    -- Write the driver, the partition map and the volume across 479,350 blocks.
    --
    -- A FIXED budget before the settle, and a large one: the initialize paints
    -- a status line and then works in silence, so its "Initializing volume -
    -- untitled" frame holds still for the better part of a billion
    -- instructions.  A bare wait_stable settles on THAT and captures a
    -- mid-format golden (measured).  1.1 G covers the whole operation; the
    -- settle then absorbs the mount and the Finder putting the new volume on
    -- the desktop.
    mac.click(280, 249)
    machine.scheduler.run(1100000000)
    mac.wait_stable(3000000000)
    -- "Initialization was successful.", the drive list now naming the volume
    -- `untitled` at SCSI ID 1, and its icon on the desktop.
    mac.check_ex("initialized.png", 0, 440, 20, 640)
    mac.report_perf("pm7100-copland-install/phase2", machine.scheduler.instr_count)
end

-- Export the formatted volume and prove, host-side, that Drive Setup 2.0d5c2
-- wrote what Copland's installer requires.
--
-- The partition map is the whole point of using 2.0d5c2.  Flattened
-- base+delta, it reads:
--
--   1  SecondaryLoader   Apple_MacOSPrep          64      16
--   2  Apple             Apple_partition_map       1      63
--   3  Macintosh         Apple_Driver43           80      64
--   4  Macintosh         Apple_Driver43          144      64
--   5  Patch Partition   Apple_Patches           208     512
--   6  untitled          Apple_HFS               720  478620
--   7  Extra             Apple_Free           479340      10
--
-- `SecondaryLoader` / `Apple_MacOSPrep` is what installer rule 207 ("Check for
-- Secondary Ldr Partn") looks for, and its absence is what makes a plain HFS
-- image unusable.  Seven entries is the
-- signature of a 2.0d5c2 format: System 7.5's own HD SC Setup produces four
-- (iifx-install-76 asserts exactly that count on its HD160SC).  files.partmap
-- prints the table into the test log, so a change of layout is readable as a
-- diff rather than only as a count going wrong.
local function phase2_export_formatted()
    machine.board.amic.scsi[0].bus.device[1].image.export(F"${vars.WORK_DIR}/formatted.img")
    files.partmap(F"${vars.WORK_DIR}/formatted.img")
    -- (a listing names only the readable partitions; every map entry is a path)
    assert(files.path_exists(F"${vars.WORK_DIR}/formatted.img/partition7") and not gs.truthy(function()
        return files.path_exists(F"${vars.WORK_DIR}/formatted.img/partition8")
    end), "formatted drive does not have 7 partitions (a Drive Setup 2.0d5c2 map)")
    -- The HFS volume is real and readable: a freshly initialized one, so its
    -- root is empty apart from whatever the mount wrote back.
    local root = files.list(F"${vars.WORK_DIR}/formatted.img/partition6")
    echo(F"formatted volume root: ${root}")
    assert(#root < 5, "the formatted volume is not a fresh empty HFS root")

    -- Hand-off: the next test installs System 7.5 and Copland onto this
    -- volume, and cannot read another test's WORK_DIR — the harness wipes it.  The format is slow, deterministic and rarely changes, so it is
    -- published once, here, next to the rest of the Copland media.
    files.cp(F"${vars.WORK_DIR}/formatted.img", tostring(copland_root) .. "/media/copland_target_formatted_230mb.img")
    assert(files.path_exists(tostring(copland_root) .. "/media/copland_target_formatted_230mb.img"), "the formatted volume was not published to media/")
end

-- Skip cleanly where the Copland media is absent: it is not redistributable
-- and not part of the test data (see GS_EXTRA_MEDIA_DIR above).
if mac.have_media(ddk_cd) and mac.have_media(F"${ssw75}/Install Disk 1.img") and mac.have_media(host_hd) then
    phase1_host_desktop()
    phase2_format_target()
    phase2_export_formatted()
    mac.report_row("7.5", "ariel", "copland-install-phase1 hd-boot cd-mount drive-setup-2.0d5c2")
else
    mac.skip_test("pm7100-copland-format (Copland media not present — set GS_EXTRA_MEDIA_DIR)")
end

quit()
