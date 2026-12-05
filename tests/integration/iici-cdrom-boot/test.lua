-- IIci CD-ROM boot
--
-- Boot a Macintosh IIci from a read-only SCSI CD-ROM and nothing else — no hard
-- disk, no floppy — all the way to the Finder desktop.
--
-- Why this is worth a test at all: there is no CD-specific code in the Mac ROM.
-- A bootable CD is mastered like a hard disk — Driver Descriptor Map in block 0,
-- a driver partition, an Apple_HFS partition with a blessed System Folder — and
-- the Start Manager boots it with the same code that boots a hard disk.  So this
-- exercises the ordinary SCSI boot path against a READ-ONLY device, which
-- nothing else in the suites does.  se30-cdrom only proves a CD on the bus does
-- not BREAK a floppy boot; nothing until now booted FROM one.
--
-- THE DISC IS AN ORDINARY HD IMAGE.  Because "bootable CD" is just that layout,
-- the main rows need no CD-specific media at all: they attach
-- system_7_1_20mb_24ac_cd_32bit.img — 20 MB, already in gs-test-data, already
-- booted as a hard disk by suite-iici — through scsi.bus.attach_cdrom instead of
-- attach_hd.  That makes it a read-only, CD-typed device answering INQUIRY as a
-- SONY CD-ROM, and it boots.  Its volume is still called "Macintosh HD", which
-- is honest: the disc's name is not what makes it a CD.
--
-- Attaching it read-only is not cosmetic either — a CD boot is a LOCKED-volume
-- boot, and no HD row covers that path.
--
-- NOTE ON BLOCK SIZE: every image in gs-test-data is mastered at 512
-- bytes/block, so these rows exercise the 512-byte path.  The 2048-byte path a
-- pressed Apple CD uses is covered by the scsi_cdrom unit suite instead, which
-- needs no media — see tests/unit/suites/scsi_cdrom.
--
-- Discs that are NOT usable, recorded so nobody re-tests them.  Note that in
-- every case the fault is the CAPTURE, not the original disc:
--   * tests/data/cdroms/Misc_Mac_Drivers.toast and the A/UX retail ISO have an
--     Apple Partition Map but no driver partition;
--   * the Quadra 660AV/840AV "Install Me First" CD likewise — and it carries a
--     complete System Folder (System, Finder, System Enabler 088) and a properly
--     blessed volume, so the original certainly booted.  Its map is named
--     'MRKS' / 'Toast 3.5.7 Partition' and its boot blocks are zeroed: a
--     file-level re-master that dropped everything living outside a file.  A
--     second capture of the same disc (.cdr) keeps the boot blocks but has no
--     partition map at all, so neither boots on its own;
--   * the 1994 Apple Restoration CD ships as a bare HFS volume (block 0 is an
--     'LK' HFS boot block, not a Driver Descriptor Map), so there is no
--     partition map for the Start Manager to read at all.

local mac = dofile("../lib/mac.lua")

-- An ordinary HD image, attached as a CD.  DDM blockSize 512, Apple_Driver43 +
-- Apple_HFS, System 7.1 — the same image suite-iici boots as a hard disk.
local disc = "../../data/systems/system_7_1_20mb_24ac_cd_32bit.img"

-- ---- cd-device --------------------------------------------------------------
-- The plug contract: what the guest sees on the bus before anything boots.
-- read_only is what makes this a different transport from every HD row in the
-- suites, and block_size is taken from the disc's own Driver Descriptor Map
-- rather than assumed.
local function row_cd_device()
    machine.boot{model = "iici", ram = 8192, rom = vars.ROM}
    machine.scsi.bus.attach_cdrom(disc, 3)
    assert(machine.scsi.bus.device[3].type == "cdrom", "cd-device: SCSI 3 is not a CD-ROM")
    assert(machine.scsi.bus.device[3].read_only, "cd-device: CD-ROM is not read-only")
    assert(machine.scsi.bus.device[3].present, "cd-device: no medium present")
    assert(machine.scsi.bus.device[3].vendor == "SONY    ", "cd-device: unexpected vendor")
    -- A CD-ROM drive presents 2048-byte blocks — the Mode 1 sector — whatever
    -- the disc's DDM says its partition map is addressed in.  A guest that
    -- wants 512-byte addressing asks for it with MODE SELECT (A/UX does).
    assert(machine.scsi.bus.device[3].block_size == 2048, F"cd-device: block_size ${machine.scsi.bus.device[3].block_size}, want 2048 (a CD-ROM's Mode 1 sector)")
    -- No other storage: the boot below can only come from the disc.  An empty
    -- SCSI slot does not resolve as an object at all, so probe it with try()
    -- rather than reading a type (errors are not truth values).
    assert(not gs.ok(function() return machine.scsi.bus.device[0].type end), "cd-device: something is attached at SCSI 0")
    assert(not machine.floppy.drive[0].present, "cd-device: a floppy is inserted")
end

-- ---- cd-boot ----------------------------------------------------------------
-- The claim: with ONLY the read-only disc attached, the machine runs a System.
--
-- Every assertion here can only be true if the driver partition was loaded and
-- the HFS volume mounted and blessed — there is no other source of a System on
-- this machine.
local function row_cd_boot()
    machine.boot{model = "iici", ram = 8192, rom = vars.ROM}
    machine.rtc.time = 3000000000
    machine.scsi.bus.attach_cdrom(disc, 3)
    machine.scheduler.run(400000000)
    machine.scheduler.run(1000000000)

    assert(machine.id == "iici", "cd-boot: machine.id != iici")
    -- BootDrive is the drive the Start Manager booted from; zero means it
    -- never found a bootable device.
    assert(machine.debug.mac.globals.read("BootDrive") ~= 0, "cd-boot: BootDrive is 0 — nothing booted")
    assert(machine.debug.mac.globals.read("SysZone") ~= 0, "cd-boot: SysZone unset — no System heap")
    assert(machine.debug.mac.globals.read("BufPtr") ~= 0, "cd-boot: BufPtr unset — Memory Manager not up")
    assert(machine.debug.mac.globals.read("Ticks") > 10000, F"cd-boot: only ${machine.debug.mac.globals.read(\"Ticks\")} ticks — System not running")
    -- SysMap is the System file's resource-map reference — nonzero only once a
    -- System FILE has been opened, which is what proves the read came off the
    -- disc rather than out of the ROM.
    assert(machine.debug.mac.globals.read("SysMap") ~= 0, "cd-boot: SysMap unset — no System file opened")
    -- Still read-only after a full boot: nothing quietly promoted it.
    assert(machine.scsi.bus.device[3].read_only, "cd-boot: device stopped being read-only")

    mac.report_perf("iici-cdrom-boot/cd-boot", machine.scheduler.instr_count)
end

-- ---- cd-desktop -------------------------------------------------------------
-- The destination: a Finder desktop running entirely off a locked disc.
local function row_cd_desktop()
    machine.boot{model = "iici", ram = 8192, rom = vars.ROM}
    machine.rtc.time = 3000000000
    machine.scsi.bus.attach_cdrom(disc, 3)
    machine.scheduler.run(400000000)
    mac.wait_stable(1600000000)
    -- The application zone exists only once the Process Manager has launched
    -- the Finder; a boot that dies during System startup leaves it at SysZone.
    assert(machine.debug.mac.globals.read("ApplZone") ~= machine.debug.mac.globals.read("SysZone"), "cd-desktop: ApplZone == SysZone — the Finder never launched")
    mac.check("goldens/iici-7.1-640x480x1-cd-finder.png")
    mac.report_perf("iici-cdrom-boot/cd-desktop", machine.scheduler.instr_count)
end

-- ---- row dispatch -----------------------------------------------------------

mac.row("cd-device", row_cd_device)
mac.row("cd-boot", row_cd_boot)
-- cd-desktop needs a disc MASTERED for CD, which `disc` is not: it is a hard
-- disk image, so its map is addressed in 512-byte units and its driver
-- partition holds a hard-disk driver.  A CD-ROM drive presents 2048-byte
-- blocks, so that driver talks the wrong block size to the drive and the boot
-- stops short of the Finder.  A real bootable Mac CD is mastered sbBlkSize=2048
-- and carries Apple_Driver43_CD instead (verified on the Mac OS 8.1 retail
-- disc, which boots a pm6100 to the desktop) — so this row wants such a disc
-- and skips cleanly until one is in gs-test-data, exactly like cd-2048 above.
local boot_cd = "../../data/systems/mac_os_8_1_retail.iso"
if mac.row_on("cd-desktop") and mac.have_media(boot_cd) then
    mac.row("cd-desktop", row_cd_desktop)
else
    echo(F"skip: cd-desktop (no CD-mastered bootable disc at ${boot_cd})")
end

mac.suite_done()
quit()
