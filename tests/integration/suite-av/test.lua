-- AV family suite — Quadra 840AV (Cyclone) and Centris/Quadra 660AV (Tempest).
--
-- Row map:
--
--   av-identity     Both models come up on the shared 2 MB ROM and identify
--                   themselves through the YMCA machine-ID straps ($F vs $B)
--                   without entering the ROM's UnknownCPU self-loop, with the
--                   660AV's missing-MUNI bus-error path exercised.  ROM only —
--                   no media, so this row always runs.
--   av-ram-sizing   YMCA two-pass RAM sizing across the bank arrangements
--                   (8/16/32 MB), read back from the live MemTop.  ROM only.
--   av-video        CIVIC + Sebastian bring-up: the ROM's slot PrimaryInit
--                   senses the Hi-Res monitor, programs the timing generator
--                   and paints the gray boot pattern into CIVIC VRAM.  The
--                   assertions are the hardware truths (geometry, ScrnBase
--                   inside the VRAM aperture) — no golden, no media.
--   av-hd-device    The plug contract for the boot medium: a writable,
--                   disk-typed device answering at ID 0 with the block size
--                   adopted from the image's own Driver Descriptor Map.
--   av-chime        Power-on chime through the Singer output engine — the
--                   ROM's CycloneBeep PCM, captured at guest rate and
--                   sample-exact against the golden (the ROM's chime
--                   sample end to end).  ROM only.
--   av-dsp-boot     The DSP3210 comes alive: the RTM init releases the
--                   DSP, Apple's kernel boots out of the ROM's '3210'
--                   segments (three-stage handshake), the GPB calibration
--                   passes and the sound team stays signed in.  Hardware
--                   truths only.
--   av-dsp-determinism  Two identical boots through DSP start compare
--                   state fingerprints at an identical instruction budget.
--   av-audio-in-device  The microphone plug contract: machine.board.psc.sound.audioin
--                   surface, singerStat straps, and the tone source landing
--                   in the guest input double buffer.  ROM only.
--   q660av-nubus-adapter  The 660AV's NuBus adapter card is an option: without
--                   it slot $E does not exist; with it MUNI is on the bus and
--                   a 24AC seated in slot $E is enumerated by the ROM's Slot
--                   Manager and driven by its own video driver.  ROM only.
--   q840av-71-hd-desktop  840AV boots System 7.1 + System Enabler 088 from
--                   the hard disk to the Finder desktop; hardware truths
--                   first, then the byte-exact golden.
--   q660av-71-hd-desktop  Same for the 660AV.
--   q840av-71-video-in    The video digitizer end to end: no-signal default
--                   asserted, then the deterministic pattern source, Video
--                   Monitor launched from its desktop alias, capture-engine
--                   hardware truths, and a golden of the hardware-playthrough
--                   overlay showing the pattern.
--   q660av-71-video-in    Same for the 660AV (different clock → different
--                   captured frame at the golden instant, so no collision).
--   av-beep         SysBeep through the full RTM/DSP path: Sound cdev
--                   opened by mouse, volume raised, Simple Beep clicked —
--                   the sdev's AppleSRC task rate-converts the samples on
--                   the DSP and the capture is sample-exact against the
--                   golden.  The kernel must survive playback (emr stays
--                   $8000).
--   av-tts          Text-to-speech: TeachText 7.2 launched from
--                   the volume root, "hello" typed, File → Speak All
--                   (Cmd-H) — Speech Manager synthesis (pure 68040) plays
--                   through the same sdev/DSP path, captured sample-exact.
--   av-sound-in     The guest records: the Sound cdev's "Add…"
--                   dialog records the emulator's tone source through
--                   .AppleSoundInput, then plays it back out through the
--                   DSP — input and output paths in one round trip.
--   av-sr-command   Speech recognition: Apple's Casper recognizer
--                   is turned on from Speech Setup, a spoken "Computer,
--                   open the Trash" is played into the microphone seam,
--                   and the Finder opens the Trash window — the whole
--                   chain from the audioin seam through the DSP front end
--                   to the Speakable Item's action, in one golden.
--   av-sr-macro     The same recognizer against a My Speech Macros
--                   AppleScript rule: "Computer, what day is it?" is
--                   answered OUT LOUD, so recognition, the scripting
--                   action and text-to-speech all ride one utterance —
--                   asserted with both a sound and a screen golden.
--   av-floppy-mount The New Age FDC: a 1.44 MB MFM disk inserted into the
--                   840AV's SuperDrive mounts in the 7.1 Finder.
--   av-floppy-800k  The same for an 800K GCR disk, on the 660AV.
--   av-floppy-write-eject  New Folder on a writable disk reaches the medium,
--                   then Put Away ejects it.
--   av-floppy-format  A blank disk initialized from the Finder: Format A
--                   Track, the verify pass and a fresh HFS volume.
--   av-floppy-boot  Cold boot from the Mac OS 7.6 install floppy, no SCSI
--                   disk, to the Installer's welcome screen.
--
-- The boot rows ride a prepared 76 MB System 7.1 AV hard-disk image rather
-- than a CD.  It is the volume that exercises the family properly: a full
-- AV install (A:ROSE, PlainTalk speech, QuickTime) whose extension load is
-- what caught the Cuda idle-acknowledge race, and it boots BOTH models from
-- the same fixture over the ordinary 53C96 disk path.  The 245 MB AV
-- Install-Me-First CD stays a local bring-up asset and is never a CI
-- dependency.
--
-- Every row gates on have_media() and echoes "skip:" if its data is absent (the
-- landable-before-data pattern): the ROM-only rows need
-- roms/q840av-q660av-5bf10fd1.rom and the boot rows additionally need
-- systems/system_7_1_77mb_av.img.  Both are in gs-test-data as of revision
-- 2937e56; the gating stays in so a checkout with stale or partial data skips
-- rather than fails.
--
-- The two speech rows additionally need speech/sr-open-the-trash.wav and
-- speech/sr-what-day-is-it.wav, which landed in gs-test-data at revision
-- 9df0a79 (the revision tests/data-version now pins).  Those two WAVs are
-- synthesized rather than recorded and are NON-COMMERCIALLY licensed — see
-- speech/NOTICE in that repo before copying them anywhere.  The goldens
-- here were captured against them; regenerate the goldens if the media is
-- ever re-synthesized (the generator is deterministic, so it only changes
-- if its inputs or the contract do).

-- CI runs the suite as four directories so no one test sets the shard
-- floor: this one carries the device and HD-boot rows, and suite-av-sound,
-- suite-av-floppy and suite-av-floppy-boot each set ROW_SET and include
-- this script.  Rows are independent (each one boots its own machine), so
-- the split changes no assertion; perf rows keep their suite-av/ names.
-- ROW= picks any row from any of the four; ROW_SET=* runs them all here.
vars.ROW_SET = (vars.ROW_SET or "av-identity,av-ram-sizing,av-video,av-chime,av-dsp-boot,av-audio-in-device,av-dsp-determinism,q660av-nubus-adapter,av-hd-device,q840av-71-hd-desktop,q660av-71-hd-desktop,av-checkpoint,q840av-71-video-in,q660av-71-video-in")

local mac = dofile("../lib/mac.lua")

local av_rom = "../../data/roms/q840av-q660av-5bf10fd1.rom"
local av_hd = "../../data/systems/system_7_1_77mb_av.img"
-- Spoken-command media.  Generated, not recorded, and conditioned to the
-- PlainTalk microphone contract (levels and dynamics Apple's recognizer
-- accepts; see docs/internals/machines/av/singer.md on why raw capture matters).
local av_sr_trash = "../../data/speech/sr-open-the-trash.wav"
local av_sr_date = "../../data/speech/sr-what-day-is-it.wav"

-- ---- av-identity ------------------------------------------------------------
-- The ROM reads the CPU-ID register ($5FFFFFFC = $A55A2830, and must NOT be
-- writable) and then the four YMCA strap registers, whose assembled nibble
-- selects the ProductInfo.  A mismatch sends the ROM into `UnknownCPU: bra.s
-- UnknownCPU` — an infinite loop with no other symptom — so "the machine is
-- still executing ROM after POST" IS the identity assertion.
-- Past POST and running ROM code: the PC is in ROM, or gets there within a
-- few million instructions (RAM-resident boot code runs in between; a PC
-- stuck outside ROM never returns).
local function av_in_rom(label)
    local spent = 0
    while machine.cpu.pc < 0x40800000 do
        assert(spent < 10000000, F"av-identity: ${label} PC ${machine.cpu.pc:08x} outside ROM")
        machine.scheduler.run(100000)
        spent = spent + 100000
    end
end

local function row_av_identity()
    machine.boot{model = "q840av", ram = 16384, rom = av_rom}
    machine.scheduler.run(90000000)
    assert(machine.id == "q840av", "av-identity: machine.id != q840av")
    -- $A55A2830 for every AV machine, and the ROM tests write-protection.
    assert(machine.memory.peek.l(0x5FFFFFFC) == 0xA55A2830, F"av-identity: CPU-ID is ${machine.memory.peek.l(0x5FFFFFFC):08x}, want A55A2830")
    machine.memory.poke.l(0x5FFFFFFC, 0)
    assert(machine.memory.peek.l(0x5FFFFFFC) == 0xA55A2830, "av-identity: CPU-ID register is writable — GetCPUIDReg rejects the machine")
    -- Strap nibble $F (Cyclone40): bit 31 of each of CPUID0..3.
    assert(machine.memory.peek.l(0x50F30438) >= 0x80000000, "av-identity: 840AV strap 0 low")
    assert(machine.memory.peek.l(0x50F3043C) >= 0x80000000, "av-identity: 840AV strap 1 low")
    assert(machine.memory.peek.l(0x50F30440) >= 0x80000000, "av-identity: 840AV strap 2 low")
    assert(machine.memory.peek.l(0x50F30444) >= 0x80000000, "av-identity: 840AV strap 3 low")
    -- Past POST and running: not stuck in the UnknownCPU self-loop.
    av_in_rom("840AV")
    assert(machine.cpu.instr_count > 20000000, "av-identity: 840AV made no progress")

    machine.boot{model = "q660av", ram = 16384, rom = av_rom}
    machine.scheduler.run(90000000)
    assert(machine.id == "q660av", "av-identity: machine.id != q660av")
    -- Strap nibble $B (Tempest25) = %1011: strap 2 is the low one.
    assert(machine.memory.peek.l(0x50F30438) >= 0x80000000, "av-identity: 660AV strap 0 low")
    assert(machine.memory.peek.l(0x50F3043C) >= 0x80000000, "av-identity: 660AV strap 1 low")
    assert(machine.memory.peek.l(0x50F30440) < 0x80000000, "av-identity: 660AV strap 2 high — that is a Cyclone nibble")
    assert(machine.memory.peek.l(0x50F30444) >= 0x80000000, "av-identity: 660AV strap 3 low")
    av_in_rom("660AV")
    assert(machine.cpu.instr_count > 20000000, "av-identity: 660AV made no progress")
    -- A 660AV without the NuBus adapter has no MUNI: the ROM's TestForMUNI
    -- probe must bus-error rather than read a value, which is what clears
    -- MUNIExists.  The boot above already ran that probe — reaching here at
    -- all means the fault was taken and handled.
    mac.report_perf("suite-av/av-identity", machine.scheduler.instr_count)
end

-- ---- q660av-nubus-adapter ---------------------------------------------------
-- The 660AV's one NuBus slot and MUNI are on an optional adapter card in its
-- PDS connector: the `nubus_adapter` option.  The slot is $E, as the ROM's
-- own records for the machine declare it (q660av.c).  Without the adapter no
-- card can be seated; with it the ROM finds MUNI (its 25 MHz clock setting
-- lands in MUNI_Control) and the Slot Manager enumerates the card, whose
-- driver programs its frame buffer.
local function row_q660av_nubus_adapter()
    local card = "14=display_card_24ac,rom=substitute"
    assert(not gs.truthy(function() return machine.boot{model = "q660av", ram = 16384, rom = av_rom, slots = card} end),
           "q660av-nubus-adapter: a card was seated in slot $E without the adapter")
    machine.boot{model = "q660av", ram = 16384, rom = av_rom, slots = card,
                 config = "{\"options\":{\"nubus_adapter\":\"installed\"}}"}
    local c = machine.nubus.slot[14].card
    assert(c.name == "Macintosh Display Card 24AC (substitute ROM)", "q660av-nubus-adapter: slot E card != 24AC")
    assert(c.declrom.present, "q660av-nubus-adapter: slot E declaration ROM not present")
    machine.scheduler.run(300000000)
    av_in_rom("660AV + adapter")
    -- MUNI answered: the ROM's clock setting for the 25 MHz board.
    assert(machine.memory.peek.l(0x50F30008) == 0x14, F"q660av-nubus-adapter: MUNI_Control ${machine.memory.peek.l(0x50F30008):x}, want 14")
    assert(machine.debug.mac.globals.read("SInfoPtr") ~= 0, "q660av-nubus-adapter: Slot Manager built no sInfo list")
    -- The card's own driver set its mode: the frame buffer in slot $E's
    -- space, at the geometry and depth it chose.
    assert(c.framebuffer.base == 0xFE000000, F"q660av-nubus-adapter: framebuffer base ${c.framebuffer.base:08x}")
    assert(c.framebuffer.width == 640 and c.framebuffer.height == 480, "q660av-nubus-adapter: framebuffer is not 640x480")
    assert(c.framebuffer.depth == 8, F"q660av-nubus-adapter: framebuffer depth ${c.framebuffer.depth} (driver never set the mode)")
    mac.report_row("rom", "24ac", "nubus adapter slot E")
end

-- ---- av-ram-sizing ----------------------------------------------------------
-- YMCA's two-pass sizer (standard then "wide" mode, larger result per bank)
-- runs against the eight 16 MB-spaced banks, then merges the banks it can
-- decode largest first.  MemTop is what it concluded.  The 660AV totals are
-- its soldered 4 MB plus SIMMs: 12 MB (4+4+4), 28 MB (4+8+16) and 44 MB
-- (4+8+32) each have a bank smaller than 16 MB that the merge must place
-- after the larger ones -- RAM presented as one flat block sized them as 0,
-- 16 and 32 MB.
local function av_660_sized(kb, n)
    machine.boot{model = "q660av", ram = kb, rom = av_rom}
    machine.scheduler.run(n)
    assert(machine.debug.mac.globals.read("MemTop") == kb * 1024, F"av-ram-sizing: 660AV ${kb} KB sized as ${machine.debug.mac.globals.read(\"MemTop\"):08x}")
end

local function row_av_ram_sizing()
    machine.boot{model = "q840av", ram = 8192, rom = av_rom}
    machine.scheduler.run(120000000)
    assert(machine.debug.mac.globals.read("MemTop") == 0x800000, F"av-ram-sizing: 8 MB sized as ${machine.debug.mac.globals.read(\"MemTop\"):08x}")

    machine.boot{model = "q840av", ram = 16384, rom = av_rom}
    machine.scheduler.run(200000000)
    assert(machine.debug.mac.globals.read("MemTop") == 0x1000000, F"av-ram-sizing: 16 MB sized as ${machine.debug.mac.globals.read(\"MemTop\"):08x}")

    av_660_sized(12288, 150000000)
    av_660_sized(28672, 150000000)
    av_660_sized(45056, 150000000)
    av_660_sized(69632, 150000000)
    mac.report_perf("suite-av/av-ram-sizing", machine.scheduler.instr_count)
end

-- ---- av-video ---------------------------------------------------------------
-- CIVIC/Sebastian bring-up, ROM only.  The ROM's slot PrimaryInit drives the
-- sense lines, finds the Hi-Res monitor, programs the bit-serial timing
-- registers and paints the gray boot pattern.  ScrnBase landing inside the
-- CIVIC VRAM aperture is the proof that QuickDraw is drawing at the frame
-- buffer this family actually scans out.
local function row_av_video()
    machine.boot{model = "q840av", ram = 16384, rom = av_rom}
    -- The power-on blank is not all-zero (display sources fill VRAM so a
    -- cold boot scans out black, not white), so "checksum != 0" would pass on a
    -- screen nothing ever drew to.  Compare against the actual blank instead.
    local blank = machine.screen.checksum()
    machine.scheduler.run(400000000)
    assert(machine.screen.source.width == 640, F"av-video: width ${machine.screen.source.width}, want 640")
    assert(machine.screen.source.height == 480, F"av-video: height ${machine.screen.source.height}, want 480")
    local scrn = machine.debug.mac.globals.read("ScrnBase")
    assert(scrn >= 0x50100000, F"av-video: ScrnBase ${scrn:08x} below the CIVIC VRAM aperture")
    assert(scrn < 0x50300000, F"av-video: ScrnBase ${scrn:08x} above the CIVIC VRAM aperture")
    -- Something was actually painted, i.e. the screen moved off the power-on
    -- blank this very machine produced a moment ago.
    assert(machine.screen.checksum() ~= blank, "av-video: framebuffer never painted")
    mac.report_perf("suite-av/av-video", machine.scheduler.instr_count)
end

-- ---- av-hd-device -----------------------------------------------------------
-- The plug contract, no boot: what the guest sees on the bus.  block_size
-- comes from the image's own Driver Descriptor Map rather than a hard-coded
-- default, and the volume is writable — the boot rows below let the System
-- update the desktop database on it, as a real machine would.
local function row_av_hd_device()
    machine.boot{model = "q840av", ram = 16384, rom = av_rom}
    machine.scsi.bus.attach_hd(av_hd, 0)
    assert(machine.scsi.bus.device[0].type == "hd", "av-hd-device: SCSI 0 is not a hard disk")
    assert(not machine.scsi.bus.device[0].read_only, "av-hd-device: disk came up read-only")
    assert(machine.scsi.bus.device[0].present, "av-hd-device: no medium present")
    assert(machine.scsi.bus.device[0].block_size == 512, F"av-hd-device: block_size ${machine.scsi.bus.device[0].block_size}, want 512 (from the image's DDM)")
    -- No other MEDIUM on the bus: any boot below can only come from this disk.
    -- The CD bay itself is always there — a machine with a CD drive carries it
    -- from power-on, empty or not, because SCSI is not hot-plug and a drive the
    -- boot scan never saw is one the guest will never poll (system_create).
    assert(machine.scsi.bus.device[3].type == "cd", "av-hd-device: SCSI 3 is not the empty CD bay")
    assert(not machine.scsi.bus.device[3].present, "av-hd-device: a disc is in the CD bay")
end

-- golden-collision-ok: q840av-7.1-640x480x8-hd-finder.png q660av-7.1-640x480x8-hd-finder.png — both
-- models render the same volume's desktop at the same geometry, so the freshly
-- booted frames are identical by construction; nothing in a Finder desktop
-- names the machine.  What proves the two states differ is the About box each
-- row opens straight afterwards: the -hd-about goldens print "Quadra 840AV" vs
-- "Quadra 660AV" (with different case icons), which is the Gestalt machine name
-- the strap nibble and System Enabler 088 between them decide.

-- The PSC channel-0 pump (av.c) keeps a 10 us scheduler event alive only
-- while the channel is armed, and a pump left re-arming caps every sprint at
-- 10 us of guest time.  Each 7.1 boot below makes one odd-length SCSI read
-- (the 53C96 leaves the odd byte in its FIFO for the driver and the SCSI
-- Manager programs the channel one byte short to match); once the desktop is
-- idle the pump must have stopped.
local function pump_stopped()
    for _, e in ipairs(machine.scheduler.events) do
        if e.source == "machine.board" and e.event == "scsi_pump" then return false end
    end
    return true
end

local function check_pump_stopped(what)
    mac.wait_until(pump_stopped, 1000000, 50000000, F"${what}: the SCSI pump event still re-arming at the idle desktop")
end

-- ---- q840av-71-hd-desktop ---------------------------------------------------
-- The deliverable: System 7.1 + System Enabler 088 from the hard disk to the
-- Finder desktop on a Quadra 840AV.  The enabler is not optional — its `gbly`
-- gates on machine IDs 72 and 54, so a stock 7.1 volume will not boot this
-- machine at all.
--
-- Hardware truths BEFORE the golden (the empty-screen-trap defense): a blank
-- screen can match a blank golden, so the facts that prove a System is running
-- are asserted first and the pixels only confirm what it drew.
local function row_q840av_71_hd_desktop()
    machine.boot{model = "q840av", ram = 16384, rom = av_rom}
    machine.rtc.time = 3000000000
    machine.scsi.bus.attach_hd(av_hd, 0)
    mac.wait_desktop(1500000000)

    assert(machine.id == "q840av", "q840av-hd: machine.id != q840av")
    assert(machine.debug.mac.globals.read("BootDrive") ~= 0, "q840av-hd: BootDrive is 0 — nothing booted")
    assert(machine.debug.mac.globals.read("SysMap") ~= 0, "q840av-hd: SysMap unset — no System file opened")
    assert(machine.debug.mac.globals.read("ApplZone") ~= machine.debug.mac.globals.read("SysZone"), "q840av-hd: ApplZone == SysZone — no application heap, the Finder never launched")
    -- The tick interrupt has run for over 5 s of guest time (the desktop is
    -- up in under 600 ticks on both models).
    assert(machine.debug.mac.globals.read("Ticks") > 300, F"q840av-hd: only ${machine.debug.mac.globals.read(\"Ticks\")} ticks — System not running")

    mac.check("goldens/q840av-7.1-640x480x8-hd-finder.png")
    -- The two models render an identical desktop from the same volume, so the
    -- desktop frames collide by construction.  About This Macintosh is what
    -- separates them: it prints the Gestalt machine name, which is the whole
    -- point of this family — the YMCA strap nibble picks the ProductInfo, the
    -- enabler gates on the resulting machine ID, and only then does the System
    -- know which box it is running on.
    mac.about_box()
    mac.check_about("goldens/q840av-7.1-640x480x8-hd-about.png")
    check_pump_stopped("q840av-hd")
    mac.report_row("7.1", "civic", "hd-boot about")
    mac.report_perf("suite-av/q840av-71-hd-desktop", machine.scheduler.instr_count)
end

-- ---- av-checkpoint ----------------------------------------------------------
-- The AV family had no checkpoint round-trip anywhere in the tree.  Neither did
-- the IIfx, and the IIfx's was broken -- its save wrote asc -> adb -> floppy
-- while its init restored asc -> floppy -> adb, and nothing existed to catch a
-- positional stream going out of step.  This row is the AV's guard against the
-- same class of mistake: the family builds PSC, Cuda, CIVIC, Singer and the DSP
-- into its stream, none of which was ever save/restore tested.
--
-- Save a settled desktop, boot a DIFFERENT configuration so a restore that
-- quietly kept the old machine cannot pass, load, and re-match the pre-save
-- golden once the restored guest is quiescent again.
local function row_av_checkpoint()
    machine.boot{model = "q840av", ram = 16384, rom = av_rom}
    machine.rtc.time = 3000000000
    machine.scsi.bus.attach_hd(av_hd, 0)
    mac.wait_desktop(1500000000)
    mac.check("goldens/q840av-7.1-640x480x8-hd-finder.png")
    assert(checkpoint.save(F"${vars.WORK_DIR}/suite-av.gsc"), "av-checkpoint: save failed")
    machine.boot{model = "q840av", ram = 8192, rom = av_rom}
    assert(checkpoint.load(F"${vars.WORK_DIR}/suite-av.gsc"), "av-checkpoint: load failed")
    assert(machine.ram == 16384, "av-checkpoint: restored RAM size wrong")
    assert(machine.id == "q840av", "av-checkpoint: restored machine.id wrong")
    machine.scheduler.run(5000000)
    mac.wait_stable(400000000)
    mac.check("goldens/q840av-7.1-640x480x8-hd-finder.png")
    mac.report_perf("suite-av/av-checkpoint", machine.scheduler.instr_count)
end

-- ---- q660av-71-hd-desktop ---------------------------------------------------
-- The same volume on the sibling board: 25 MHz, strap nibble $B, and no MUNI.
local function row_q660av_71_hd_desktop()
    machine.boot{model = "q660av", ram = 16384, rom = av_rom}
    machine.rtc.time = 3000000000
    machine.scsi.bus.attach_hd(av_hd, 0)
    mac.wait_desktop(1500000000)

    assert(machine.id == "q660av", "q660av-hd: machine.id != q660av")
    assert(machine.debug.mac.globals.read("BootDrive") ~= 0, "q660av-hd: BootDrive is 0 — nothing booted")
    assert(machine.debug.mac.globals.read("SysMap") ~= 0, "q660av-hd: SysMap unset — no System file opened")
    assert(machine.debug.mac.globals.read("ApplZone") ~= machine.debug.mac.globals.read("SysZone"), "q660av-hd: ApplZone == SysZone — no application heap, the Finder never launched")
    -- The tick interrupt has run for over 5 s of guest time (the desktop is
    -- up in under 600 ticks on both models).
    assert(machine.debug.mac.globals.read("Ticks") > 300, F"q660av-hd: only ${machine.debug.mac.globals.read(\"Ticks\")} ticks — System not running")

    mac.check("goldens/q660av-7.1-640x480x8-hd-finder.png")
    -- The two models render an identical desktop from the same volume, so the
    -- desktop frames collide by construction.  About This Macintosh is what
    -- separates them: it prints the Gestalt machine name, which is the whole
    -- point of this family — the YMCA strap nibble picks the ProductInfo, the
    -- enabler gates on the resulting machine ID, and only then does the System
    -- know which box it is running on.
    mac.about_box()
    mac.check_about("goldens/q660av-7.1-640x480x8-hd-about.png")
    check_pump_stopped("q660av-hd")
    mac.report_row("7.1", "civic", "hd-boot about")
    mac.report_perf("suite-av/q660av-71-hd-desktop", machine.scheduler.instr_count)
end

-- ---- video-in rows ----------------------------------------------------------
-- The AV video digitizer end to end: the vdig opens over Cuda I2C, programs the
-- SAA7186 window/format, starts the CIVIC frame engine, and Video Monitor's
-- hardware playthrough shows the deterministic test pattern through the
-- Sebastian overlay.
--
-- Determinism note: once capture runs, the screen updates every field (the
-- pattern scrolls), so NO stability wait may follow the launch — the dance is
-- guest-tick-paced and the golden is a phase-exact instant, the same policy
-- as about_box().  The two models tick at different clocks, so their captured
-- frames differ and the goldens do not collide.
--
-- The Video Monitor alias sits at (536, 150) on the CI disk's desktop
-- (see the -hd-finder goldens).

local function row_video_in(model, golden)
    machine.boot{model = model, ram = 16384, rom = av_rom}
    machine.rtc.time = 3000000000
    machine.scsi.bus.attach_hd(av_hd, 0)
    -- A fixed head start, not wait_desktop(): the captured frame at the
    -- golden instant depends on the boot timeline it was captured on.
    machine.scheduler.run(600000000)
    mac.wait_stable(1500000000)

    -- Default state: nothing plugged in — the machine booted with the
    -- digitizer present but idle, and the DMSD reports no signal lock.
    assert(machine.cuda.i2c.digitizer.source == "none", F"video-in: default source is ${machine.cuda.i2c.digitizer.source}, want none")
    assert(not machine.cuda.i2c.digitizer.connected, "video-in: connected with no source")
    assert(machine.cuda.i2c.digitizer.fields == 0, F"video-in: ${machine.cuda.i2c.digitizer.fields} fields written before any capture")

    -- Plug in the deterministic pattern source, then launch Video Monitor.
    machine.cuda.i2c.digitizer.pattern()
    assert(machine.cuda.i2c.digitizer.connected, "video-in: pattern source not connected")
    machine.input.mouse.move(50, 50, "global")
    mac.run_ticks(30)
    mac.double_click(536, 150)
    mac.run_ticks(600)

    -- Hardware truths before pixels: the vdig started the capture engine.
    assert(machine.cuda.i2c.digitizer.fields > 0, "video-in: no fields captured — the vdig never started the VDC")
    assert((machine.memory.peek.l(0x50036018) & 1) == 0, "video-in: VDCClk still gated off")
    assert((machine.memory.peek.l(0x50036010) & 1) == 1, "video-in: VDC field interrupt not enabled")
    assert((machine.memory.peek.l(0x5003604C) & 1) == 0, "video-in: BusSize still 64-bit — video-in impossible")
    -- Sebastian: video-in enable + overlay bits both set (PCBR bit 4 + 7).
    assert((machine.memory.peek.b(0x50F30820) & 0x90) == 0x90, F"video-in: PCBR ${machine.memory.peek.b(0x50F30820):02x} — overlay not enabled")

    mac.check(golden)
    -- No report_row() here, deliberately.  The coverage matrix is keyed on the
    -- raster (machine x system x card x WxHxD), and these rows add none: the
    -- -hd-desktop rows above already claim 640x480x8 for both models.  Worse,
    -- report_row reads machine.screen.source.depth live, and while the video overlay
    -- is composited the scanout descriptor is a 32-bpp XRGB buffer — so a claim
    -- from here would register a phantom 640x480x32 cell for a guest whose
    -- graphics mode is 8 bpp.  What this row covers is a feature, not a raster.
    mac.report_perf(F"suite-av/${model}-71-video-in", machine.scheduler.instr_count)
end

-- ---- the floppy rows --------------------------------------------------------
-- The internal SuperDrive behind the New Age FDC (NEC µPD72070 in Apple mode,
-- core/peripherals/new_age.c): the ROM's .Sony driver (NewAge) probes the
-- drive at open, learns of the disk from the controller's /CSTIN poll, walks
-- its GCR-then-MFM media ladder, and moves whole tracks through PSC DMA
-- channel 3 with the set's terminal count ending each command.

local av_fd_144 = "../../data/apps/Norton-Utils-Disk-2.image"
local av_fd_800 = "../../data/systems/SSW-6.08-800K/SSW 6.0.8-800k Disk1of4"
local av_fd_boot = "../../data/systems/SSW-7.6-1.4M/Install 1.img"

-- The 7.1 desktop off the hard disk, as the HD rows reach it.
local function av_hd_desktop(model)
    machine.boot{model = model, ram = 16384, rom = av_rom}
    machine.rtc.time = 3000000000
    machine.scsi.bus.attach_hd(av_hd, 0)
    mac.wait_desktop(1500000000)
end

-- ---- av-floppy-mount ----------------------------------------------------------
-- A 1.44 MB MFM disk inserted into the 840AV's drive mounts in the Finder.  The
-- controller reports the drive at open (ST3 says SuperDrive), the insertion as
-- a /CSTIN change, the GCR probe finds no address mark and the MFM one walks
-- the headers to 18, and the volume is read a track per command.
local function row_av_floppy_mount()
    av_hd_desktop("q840av")
    assert(machine.floppy.type == "new_age", F"floppy controller type ${machine.floppy.type}, want new_age")
    assert(not machine.floppy.drive[0].present, "FD0 occupied before the insert")
    -- One internal bay: there is no drive 1 to put a disk in.
    assert(gs.try(function() return machine.floppy.drive[1].present end, "none") == "none", "FD1 exists on a one-drive AV")
    machine.floppy.drive[0].insert(av_fd_144)
    assert(machine.floppy.drive[0].present, "FD0 empty after insert")
    -- A budget first: the screen does not change while the drive spins up and
    -- the driver probes the medium, so a bare settle would return early.  It
    -- ends early once the mounted disk is on the screen.
    mac.run_until_match("goldens/q840av-7.1-floppy-mount.png", 600000000, 50000000)
    mac.wait_stable(900000000)
    assert(machine.cpu.mmu.peek(0xAF0, 2) == 0, F"system error ${machine.cpu.mmu.peek(0xAF0, 2)} mounting the floppy")
    mac.check("goldens/q840av-7.1-floppy-mount.png")
    mac.report_row("7.1", "civic", "fd-mount mfm1440k")
    mac.report_perf("suite-av/av-floppy-mount", machine.scheduler.instr_count)
end

-- ---- av-floppy-800k ---------------------------------------------------------
-- GCR on the sibling board: the driver's GCR probe reads the format byte ($22)
-- out of the first header and the 800K disk mounts.
local function row_av_floppy_800k()
    av_hd_desktop("q660av")
    machine.floppy.drive[0].insert(av_fd_800)
    mac.run_until_match("goldens/q660av-7.1-floppy-800k.png", 600000000, 50000000)
    mac.wait_stable(900000000)
    assert(machine.cpu.mmu.peek(0xAF0, 2) == 0, F"system error ${machine.cpu.mmu.peek(0xAF0, 2)} mounting the 800K disk")
    mac.check("goldens/q660av-7.1-floppy-800k.png")
    mac.report_row("7.1", "civic", "fd-mount gcr800k")
    mac.report_perf("suite-av/av-floppy-800k", machine.scheduler.instr_count)
end

-- ---- av-floppy-write-eject --------------------------------------------------
-- Writes, then the eject.  File > New Folder on a writable disk, and the bytes
-- must reach the medium (the instance's delta grows, which only Write Data
-- through DMA channel 3 can do); then Put Away, which parks the head, sends
-- Eject and leaves the drive empty.  The medium is inspected only after the
-- unmount: how much the Finder has written back before it is its business.
local function row_av_floppy_write_eject()
    av_hd_desktop("q840av")
    machine.floppy.drive[0].insert(av_fd_144, true)
    machine.scheduler.run(2400000000) -- ~60 s at 40 MIPS: the mount and window open
    mac.wait_stable(900000000)
    local inst = machine.floppy.drive[0].image.delta
    local delta = F"${inst}.delta"
    local before = files.path_size(delta)

    -- Activate the disk's window, then File > New Folder (cmd-N).
    mac.click(200, 100)
    machine.input.keyboard.down(0x37)
    machine.scheduler.run(2000000)
    machine.input.keyboard.press(0x2D)
    machine.scheduler.run(2000000)
    machine.input.keyboard.up(0x37)
    -- The screen holds still while the Finder writes the new folder to the
    -- disk (the menu title stays inverted until it is done), so a stability
    -- wait alone can stop mid-write: wait for the finished window.
    mac.reach("goldens/q840av-7.1-floppy-write.png", 0, 2000000000, 50000000)
    mac.wait_stable(600000000)
    assert(machine.cpu.mmu.peek(0xAF0, 2) == 0, F"system error ${machine.cpu.mmu.peek(0xAF0, 2)} writing to the floppy")
    mac.check("goldens/q840av-7.1-floppy-write.png")

    -- Select the disk icon and Put Away (cmd-Y).
    mac.click(600, 95)
    machine.input.keyboard.down(0x37)
    machine.scheduler.run(2000000)
    machine.input.keyboard.press(0x10)
    machine.scheduler.run(2000000)
    machine.input.keyboard.up(0x37)
    mac.wait_stable(900000000)
    assert(not machine.floppy.drive[0].present, "the disk is still in the drive after Put Away")
    assert(files.path_size(delta) > before, F"nothing reached the medium (delta still ${before} bytes)")
    mac.report_row("7.1", "civic", "fd-write fd-eject")
    mac.report_perf("suite-av/av-floppy-write-eject", machine.scheduler.instr_count)
end

-- ---- av-floppy-format -------------------------------------------------------
-- Format A Track end to end: a blank image goes in, the Finder offers to
-- initialize it, and the driver formats 160 tracks (each fed its C/H/R/N table
-- over DMA), verifies every sector and writes a fresh HFS volume — the
-- mounted, empty disk at the end is format and read agreeing with each other.
local function row_av_floppy_format()
    av_hd_desktop("q840av")
    local blank = F"${vars.WORK_DIR}/av-blank-1440.img"
    assert(files.create(blank, "floppy", "1440K"), "could not create a blank 1.44 MB image")
    machine.floppy.drive[0].insert(blank, true)
    mac.reach("goldens/q840av-7.1-floppy-initdialog.png", 900000000, 900000000, 20000000)
    -- "This is not a Macintosh disk" -> Initialize -> Erase -> name (Return).
    mac.check("goldens/q840av-7.1-floppy-initdialog.png")
    mac.click(410, 176)
    mac.settle(300000000)
    mac.click(410, 176)
    mac.settle(300000000)
    machine.input.keyboard.press(0x24)
    -- Not a bare settle: "Formatting disk..." sits unchanged on the screen
    -- for the whole format and verify, so a settle returns mid-format.
    -- Format, verify and the HFS write take about 3 G instructions here;
    -- the 6 G budget ends early once the formatted disk is on the screen.
    mac.run_until_match("goldens/q840av-7.1-floppy-format.png", 6000000000, 100000000)
    mac.wait_stable(900000000)
    assert(machine.cpu.mmu.peek(0xAF0, 2) == 0, F"system error ${machine.cpu.mmu.peek(0xAF0, 2)} formatting the floppy")
    assert(machine.floppy.drive[0].present, "the disk left the drive during the format")
    mac.check("goldens/q840av-7.1-floppy-format.png")
    mac.report_row("7.1", "civic", "fd-format")
    mac.report_perf("suite-av/av-floppy-format", machine.scheduler.instr_count)
end

-- ---- av-floppy-boot ---------------------------------------------------------
-- Cold boot from the floppy with no SCSI disk: the ROM's Start Manager learns
-- of the disk from the controller's first /CSTIN report after the driver
-- opens, reads the boot blocks, and the Mac OS 7.6 Installer comes up — every
-- byte of it through the New Age datapath.
local function row_av_floppy_boot()
    machine.boot{model = "q840av", ram = 16384, rom = av_rom}
    machine.rtc.time = 3000000000
    machine.floppy.drive[0].insert(av_fd_boot)
    assert(not machine.scsi.bus.device[0].present, "a SCSI disk is attached: this row must boot from the floppy")
    -- A budget, not a settle: a floppy boot has long quiet stretches.  It
    -- ends early once the Installer is on the screen.
    mac.run_until_match("goldens/q840av-7.6-floppy-boot.png", 8000000000, 250000000)
    assert(machine.cpu.mmu.peek(0xAF0, 2) == 0, F"system error ${machine.cpu.mmu.peek(0xAF0, 2)} booting from the floppy")
    mac.check("goldens/q840av-7.6-floppy-boot.png")
    mac.report_row("7.6", "civic", "fd-boot")
    mac.report_perf("suite-av/av-floppy-boot", machine.scheduler.instr_count)
end

-- ---- av-beep ----------------------------------------------------------------
-- SysBeep through the full RTM/DSP path.
-- Boot to the desktop, open the Sound cdev (Apple menu → Control Panels →
-- double-click Sound), raise the volume slider (the image ships with it at
-- 0, where alerts are menu-flash only; the release itself plays a feedback
-- alert through the DSP), then click "Simple Beep" with the capture
-- running: the Sound Manager posts a MsgFIFO command {count, rate $ED62 =
-- 22254→24000, gains} and streams the samples through the Blue FIFO, the
-- sdev's AppleSRC task rate-converts on the DSP (in-place DAU stores —
-- on the DSP3210), and the Singer frame engine plays
-- the result.  The kernel must SURVIVE playback: emr stays $8000 — a dead
-- kernel still reads state "running" (waiti with the timer free-running),
-- so emr is the aliveness check (docs/internals/machines/av/dsp.md).
local function row_av_beep()
    machine.boot{model = "q840av", ram = 16384, rom = av_rom}
    machine.rtc.time = 3000000000
    machine.scsi.bus.attach_hd(av_hd, 0)
    -- A fixed head start, not wait_desktop(): the sound capture is
    -- sample-exact, so the boot timeline it was captured on is fixed.
    machine.scheduler.run(600000000)
    mac.wait_stable(1500000000)

    -- Apple menu → Control Panels (menus are press-drag-release; park the
    -- mouse first — the first warp after boot is swallowed).
    machine.input.mouse.move(50, 50, "global")
    mac.run_ticks(30)
    machine.input.mouse.move(14, 8, "global")
    mac.run_ticks(20)
    machine.input.mouse.click(true)
    mac.run_ticks(40)
    machine.input.mouse.move(70, 150, "global")
    mac.run_ticks(30)
    machine.input.mouse.click(false)
    mac.run_ticks(400)
    mac.double_click(104, 131) -- the Sound cdev icon
    mac.run_ticks(600) -- panel open — "Built-in" visible

    -- Raise the volume slider: press on the track, drag up in two steps,
    -- release (plays the feedback alert).
    machine.input.mouse.move(173, 205, "global")
    mac.run_ticks(20)
    machine.input.mouse.click(true)
    mac.run_ticks(15)
    machine.input.mouse.move(173, 165, "global")
    mac.run_ticks(15)
    machine.input.mouse.move(173, 128, "global")
    mac.run_ticks(15)
    machine.input.mouse.click(false)
    mac.run_ticks(300)
    assert(machine.dsp.emr == 0x8000, F"av-beep: emr=${machine.dsp.emr:04x} after the slider alert — kernel died")
    assert(machine.board.psc.sound.overruns == 0, F"av-beep: ${machine.board.psc.sound.overruns} frame overruns after the slider alert")

    machine.board.psc.sound.capture.start()
    mac.click(280, 163) -- "Simple Beep" in the alert-sound list
    mac.run_ticks(400)
    assert(machine.dsp.state == "running", F"av-beep: DSP ${machine.dsp.state} after playback")
    assert(machine.dsp.emr == 0x8000, F"av-beep: emr=${machine.dsp.emr:04x} after playback — kernel died")
    assert(machine.board.psc.sound.overruns == 0, F"av-beep: ${machine.board.psc.sound.overruns} frame overruns after playback")
    mac.check_sound("goldens/av-beep.wav", 7200)
    mac.report_perf("suite-av/av-beep", machine.scheduler.instr_count)
end

-- ---- av-tts -----------------------------------------------------------------
-- Text-to-speech.  TTS synthesis is pure 68040 — what this row proves is the
-- Speech Manager → Sound Manager → sdev/DSP output path end to end: boot to the
-- desktop, raise the volume (Sound cdev, as in av-beep), close the panel
-- windows, launch the AV-bundled TeachText 7.2 from the volume root, type
-- "hello", and File → Speak All (Cmd-H).  Before the DSP worked this alerted
-- "An error occurred when TeachText tried to speak"; now it speaks ~0.5 s of
-- synthesized audio, captured sample-exact.  Kernel aliveness = emr stays
-- $8000.
local function row_av_tts()
    machine.boot{model = "q840av", ram = 16384, rom = av_rom}
    machine.rtc.time = 3000000000
    machine.scsi.bus.attach_hd(av_hd, 0)
    -- A fixed head start, not wait_desktop(): the sound capture is
    -- sample-exact, so the boot timeline it was captured on is fixed.
    machine.scheduler.run(600000000)
    mac.wait_stable(1500000000)

    -- Volume up via the Sound cdev (ships at 0 — silent otherwise).
    machine.input.mouse.move(50, 50, "global")
    mac.run_ticks(30)
    machine.input.mouse.move(14, 8, "global")
    mac.run_ticks(20)
    machine.input.mouse.click(true)
    mac.run_ticks(40)
    machine.input.mouse.move(70, 150, "global")
    mac.run_ticks(30)
    machine.input.mouse.click(false)
    mac.run_ticks(400)
    mac.double_click(104, 131) -- the Sound cdev icon
    mac.run_ticks(600)
    machine.input.mouse.move(173, 205, "global")
    mac.run_ticks(20)
    machine.input.mouse.click(true)
    mac.run_ticks(15)
    machine.input.mouse.move(173, 165, "global")
    mac.run_ticks(15)
    machine.input.mouse.move(173, 128, "global")
    mac.run_ticks(15)
    machine.input.mouse.click(false)
    mac.run_ticks(300)
    assert(machine.dsp.emr == 0x8000, F"av-tts: emr=${machine.dsp.emr:04x} after the slider alert — kernel died")

    -- Close the Sound panel and the Control Panels window, then launch
    -- TeachText from the volume root.
    mac.click(115, 51)
    mac.run_ticks(100)
    mac.click(28, 33)
    mac.run_ticks(100)
    mac.double_click(600, 52) -- Macintosh HD
    mac.run_ticks(400)
    mac.double_click(294, 95) -- TeachText
    mac.run_ticks(800)

    -- Type "hello" (Speak All is grayed on an empty document), then Cmd-H.
    machine.input.keyboard.press(0x04)
    mac.run_ticks(5)
    machine.input.keyboard.press(0x0E)
    mac.run_ticks(5)
    machine.input.keyboard.press(0x25)
    mac.run_ticks(5)
    machine.input.keyboard.press(0x25)
    mac.run_ticks(5)
    machine.input.keyboard.press(0x1F)
    mac.run_ticks(30)
    machine.board.psc.sound.capture.start()
    machine.input.keyboard.down(0x37)
    machine.input.keyboard.press(0x04)
    machine.input.keyboard.up(0x37)
    mac.run_ticks(200)
    assert(machine.dsp.state == "running", F"av-tts: DSP ${machine.dsp.state} after speech")
    assert(machine.dsp.emr == 0x8000, F"av-tts: emr=${machine.dsp.emr:04x} after speech — kernel died")
    assert(machine.board.psc.sound.overruns == 0, F"av-tts: ${machine.board.psc.sound.overruns} frame overruns")
    mac.check_sound("goldens/av-tts.wav", 76320)
    mac.report_perf("suite-av/av-tts", machine.scheduler.instr_count)
end

-- ---- av-sound-in ------------------------------------------------------------
-- The guest RECORDS.  av-audio-in-device proves the input engine by programming
-- the PSC directly from the ROM; this row proves the whole guest path —
-- .AppleSoundInput → Sound Manager SndRecord → the Sound cdev's "Add…"
-- recording dialog — with the emulator's deterministic tone source (600 Hz
-- sawtooth) plugged in as the microphone.  Record for ~3 s, Stop, then Play
-- with the capture running: what comes back out through the sdev/DSP output
-- path is the recorded tone (the Sound Manager's record AGC drives it to full
-- scale), sample-exact against the golden.  Cancel at the end so the sound is
-- never added to the System file.
local function row_av_sound_in()
    machine.boot{model = "q840av", ram = 16384, rom = av_rom}
    machine.rtc.time = 3000000000
    machine.scsi.bus.attach_hd(av_hd, 0)
    machine.board.psc.sound.audioin.source = "tone"
    assert(machine.board.psc.sound.audioin.connected, "av-sound-in: tone source not connected")
    -- A fixed head start, not wait_desktop(): the sound capture is
    -- sample-exact, so the boot timeline it was captured on is fixed.
    machine.scheduler.run(600000000)
    mac.wait_stable(1500000000)

    -- Volume up via the Sound cdev (ships at 0 — playback silent otherwise).
    machine.input.mouse.move(50, 50, "global")
    mac.run_ticks(30)
    machine.input.mouse.move(14, 8, "global")
    mac.run_ticks(20)
    machine.input.mouse.click(true)
    mac.run_ticks(40)
    machine.input.mouse.move(70, 150, "global")
    mac.run_ticks(30)
    machine.input.mouse.click(false)
    mac.run_ticks(400)
    mac.double_click(104, 131) -- the Sound cdev icon
    mac.run_ticks(600)
    machine.input.mouse.move(173, 205, "global")
    mac.run_ticks(20)
    machine.input.mouse.click(true)
    mac.run_ticks(15)
    machine.input.mouse.move(173, 165, "global")
    mac.run_ticks(15)
    machine.input.mouse.move(173, 128, "global")
    mac.run_ticks(15)
    machine.input.mouse.click(false)
    mac.run_ticks(300)

    -- "Add…" opens the standard SndRecord dialog (Record/Stop/Pause/Play).
    mac.click(261, 240)
    mac.run_ticks(600)
    local samples_before = machine.board.psc.sound.audioin.samples
    mac.click(138, 152) -- Record
    mac.run_ticks(400)
    assert(machine.board.psc.sound.in_enabled, "av-sound-in: input DMA not running while recording")
    assert(machine.board.psc.sound.audioin.samples > samples_before, "av-sound-in: no samples pulled from the source while recording")
    assert(machine.dsp.emr == 0x8000, F"av-sound-in: emr=${machine.dsp.emr:04x} while recording — kernel died")
    mac.click(174, 152) -- Stop
    mac.run_ticks(200)

    -- Play the recording back out through the DSP path.
    machine.board.psc.sound.capture.start()
    mac.click(248, 152) -- Play
    mac.run_ticks(400)
    assert(machine.dsp.emr == 0x8000, F"av-sound-in: emr=${machine.dsp.emr:04x} after playback — kernel died")
    assert(machine.board.psc.sound.overruns == 0, F"av-sound-in: ${machine.board.psc.sound.overruns} frame overruns")
    mac.check_sound("goldens/av-sound-in.wav", 160320)
    mac.click(377, 169) -- Cancel — never Save
    mac.run_ticks(100)
    mac.report_perf("suite-av/av-sound-in", machine.scheduler.instr_count)
end

-- ---- the speech-recognition rows --------------------------------------------
-- Apple's Casper recognizer, end to end.  Shared bring-up — boot, open Speech
-- Setup from its desktop alias, turn Recognition on, idle out the ~10-15 s
-- startup blackout, close the panel and park the mouse.  The windoid ends up
-- bottom-left reading "Computer / Starting up… / Ready.", which IS the
-- listening state (the Attention Key is a toggle, not push-to-talk).
--
-- Nothing may be loaded into machine.board.psc.sound.audioin before this: a loaded WAV
-- plays once on its own during the blackout, which would recognize early
-- and change the state the row asserts on.
local function sr_bring_up()
    machine.boot{model = "q840av", ram = 16384, rom = av_rom}
    machine.rtc.time = 3000000000
    machine.scsi.bus.attach_hd(av_hd, 0)
    machine.board.psc.sound.audioin.source = "none"
    -- A fixed head start, not wait_desktop(): the sound capture is
    -- sample-exact, so the boot timeline it was captured on is fixed.
    machine.scheduler.run(600000000)
    mac.wait_stable(1500000000)

    machine.input.mouse.move(50, 50, "global")
    mac.run_ticks(30)
    -- The fixed-tick clicks: which take the recognizer lands depends on this
    -- exact timeline (row_av_sr_macro).
    mac.double_click_fixed(536, 306) -- the Speech Setup alias
    mac.run_ticks(600)
    mac.click_fixed(176, 107) -- Recognition: On
    mac.run_ticks(1800) -- the recognizer's startup blackout
    mac.click_fixed(114, 51) -- close the Speech Setup panel
    mac.run_ticks(200)
    machine.input.mouse.move(320, 400, "global")
    mac.run_ticks(1200)

    assert(machine.dsp.state == "running", F"sr: DSP ${machine.dsp.state} after the recognizer started")
    assert(machine.dsp.emr == 0x8000, F"sr: emr=${machine.dsp.emr:04x} — kernel died bringing the recognizer up")
    assert(machine.board.psc.sound.in_enabled, "sr: input DMA not running — the recognizer is not listening")
end

-- Play one utterance and let the endpointer close it (400 ms of silence)
-- before the host's language-model search and the feedback draw.
local function sr_say(path)
    machine.board.psc.sound.audioin.load(path)
    machine.board.psc.sound.audioin.rewind()
    mac.run_ticks(320) -- long enough to play the whole ~3.5 s utterance
    mac.run_ticks(200) -- endpointer close + the host search + the feedback draw
end

-- ---- av-sr-command ----------------------------------------------------------
-- A Speakable Item spoken as a command: "Computer, open the Trash".  The
-- feedback windoid prints the recognized text and the Finder opens the
-- Trash window — so the golden covers the whole chain at once, from the
-- machine.board.psc.sound.audioin seam through the Singer, the DSP front end, the host
-- language-model search and the alias action.
--
-- Two takes: per-take recognition is roughly one in two even with a
-- well-conditioned asset, which is what 1993 speaker-independent
-- recognition does.  The run is deterministic, so the golden pins whatever
-- the two takes produce.
local function row_av_sr_command()
    sr_bring_up()
    -- Two utterances, and both are required: Casper's AGC settles on the first
    -- and recognises the second.  Deterministic, not a hedge against a flaky
    -- recognizer -- with one sr_say this row fails every time, with two it
    -- passes every time at exactly 1506469288 instructions.
    sr_say(av_sr_trash)
    sr_say(av_sr_trash)

    assert(machine.dsp.emr == 0x8000, F"av-sr-command: emr=${machine.dsp.emr:04x} after the utterance — kernel died")
    assert(machine.board.psc.sound.overruns == 0, F"av-sr-command: ${machine.board.psc.sound.overruns} frame overruns")
    mac.check("goldens/av-sr-command.png")
    mac.report_perf("suite-av/av-sr-command", machine.scheduler.instr_count)
end

-- ---- av-sr-macro ------------------------------------------------------------
-- The other half of the recognizer's world: a My Speech Macros rule rather
-- than a Speakable Item alias.  "Computer, what day is it?" matches an
-- AppleScript rule whose action ACKNOWLEDGES OUT LOUD, so this one
-- utterance exercises recognition, the scripting action and text-to-speech
-- in a single pass — the spoken answer is captured and held to a sound
-- golden, and the windoid caption to a screen golden.
local function row_av_sr_macro()
    sr_bring_up()
    -- A warm-up take, then the captured one.  Which take the recognizer lands
    -- is a property of the boot's exact timing, so this has moved four times:
    -- the row needed a warm-up take (a miss, "Pardon me?", settling the AGC
    -- and the endpointer's cepstral mean) under the old scheduler timing, not
    -- under honest guest ticks -- where a warm-up that recognized spoke the
    -- answer before the capture opened (capture peak 0) -- needed it again
    -- once the machine's PRAM skipped the startup-drive wait, and stopped
    -- needing it when the floppy driver began finding a drive at boot (the
    -- warm-up then recognized and the captured second take was the miss), and
    -- needed it once more when uncached RAM reads began costing DRAM time (one
    -- take alone was a miss).  The windoid's "Pardon me?" is the warm-up's.
    -- The run is deterministic, so the golden pins whatever the take produces.
    -- NOTE the peak assert alone cannot tell the answer from a spoken "Pardon
    -- me?" -- the windoid golden is what does.
    --
    -- The capture records the machine's OUTPUT, which is silent for as long
    -- as an utterance is being fed IN.  So open it only from the point the
    -- utterance has finished playing: the answer lands after the
    -- endpointer's 400 ms close, the host's language-model search and the
    -- macro's AppleScript action.
    -- The microphone's gain is 55 percent: of this asset the recognizer takes
    -- levels from about -6 to -3 dB, and answers "Pardon me?" to others.
    machine.board.psc.sound.audioin.gain = 55
    sr_say(av_sr_date) -- warm-up take
    machine.board.psc.sound.audioin.load(av_sr_date)
    machine.board.psc.sound.audioin.rewind()
    mac.run_ticks(180)
    machine.board.psc.sound.capture.start()
    mac.run_ticks(700)

    assert(machine.dsp.emr == 0x8000, F"av-sr-macro: emr=${machine.dsp.emr:04x} after the utterance — kernel died")
    assert(machine.board.psc.sound.overruns == 0, F"av-sr-macro: ${machine.board.psc.sound.overruns} frame overruns")
    -- The golden alone would still pass if a regen ever captured silence,
    -- so assert the answer was actually SPOKEN before comparing it.
    assert(machine.board.psc.sound.capture.peak > 2000, F"av-sr-macro: capture peak ${machine.board.psc.sound.capture.peak} — nothing was spoken back")
    mac.check_sound("goldens/av-sr-macro.wav", 279360)
    mac.check("goldens/av-sr-macro.png")
    mac.report_perf("suite-av/av-sr-macro", machine.scheduler.instr_count)
end

-- ---- av-dsp-boot ------------------------------------------------------------
-- The DSP3210 comes alive: during the Enabler's RTM init the DSP is released
-- (dspOverRun $01 clear-write), Apple's kernel boots out of the ROM's '3210'
-- segments, and all three handshake stages pass — the stage-1 cell, then
-- data+$198 bits 0 AND 1.  The GPB calibration then measures the frame period
-- off the live EXT1 pin, the standard sound team installs, and the DSP stays
-- signed in — idling until a sound client enables frame ticks.  Hardware truths
-- only — no golden.
local function row_av_dsp_boot()
    machine.boot{model = "q840av", ram = 16384, rom = av_rom}
    machine.rtc.time = 3000000000
    machine.scsi.bus.attach_hd(av_hd, 0)
    -- The RTM init runs ~150M instructions into boot; sample the window.
    machine.scheduler.run(180000000)
    local saw_live = 0
    local saw_alive = 0
    local i = 0
    while i < 40 do
        machine.scheduler.run(4000000)
        if machine.dsp.state == "running" or machine.dsp.state == "idle" then
            saw_live = 1
            if machine.dsp.evtp ~= 0 then
                -- kernel data area = evtp + $200; the alive flags at +$198
                if (machine.memory.peek.l(machine.dsp.evtp + 0x398) & 3) == 3 then
                    saw_alive = 1
                end
            end
        end
        i = i + 1
    end
    assert(saw_live == 1, "av-dsp-boot: the DSP never left reset — StartProcessorRoutine did not release it")
    assert(saw_alive == 1, "av-dsp-boot: kernel-alive bits 0+1 of data+$198 never both set")
    assert(machine.dsp.instr_count > 100000, F"av-dsp-boot: only ${machine.dsp.instr_count} DSP instructions — the kernel never reached its service loop")
    assert(machine.board.psc.sound.overruns == 0, F"av-dsp-boot: ${machine.board.psc.sound.overruns} frame overruns during a healthy boot")
    -- With the GPB calibration measuring a real frame period (live EXT1 pin
    -- model) the RTM's sound install now SUCCEEDS: the sound team stays
    -- signed in and the kernel parks in its idle loop awaiting frame ticks
    -- (emr=$8000) instead of being shut down after a failed probe.
    assert(machine.dsp.state ~= "reset", F"av-dsp-boot: DSP parked ('${machine.dsp.state}') — the RTM sound install failed and shut it down")
    assert(machine.dsp.state ~= "crashed", "av-dsp-boot: DSP crashed after the install")
    assert(machine.dsp.emr == 0x8000, F"av-dsp-boot: emr=${machine.dsp.emr:04x} at rest, want $8000 (idle loop awaiting frame ticks)")
    mac.report_perf("suite-av/av-dsp-boot", machine.scheduler.instr_count)
end

-- ---- av-dsp-determinism -----------------------------------------------------
-- Two identical boots through DSP start + steady frames must be
-- byte-deterministic.  The probe compares live-state fingerprints (screen
-- checksum, DSP instruction count/pc, sound frame count) at an identical
-- instruction budget across two fresh boots — a divergence in any burst
-- budget, interrupt ordering or frame cadence shows up here.
local function dsp_fingerprint()
    return (F"${machine.screen.checksum()}/${machine.dsp.instr_count}/${machine.dsp.pc:08x}/${machine.dsp.state}/${machine.board.psc.sound.frames}")
end

local function row_av_dsp_determinism()
    machine.boot{model = "q840av", ram = 16384, rom = av_rom}
    machine.rtc.time = 3000000000
    machine.scsi.bus.attach_hd(av_hd, 0)
    machine.scheduler.run(400000000)
    local fp1 = dsp_fingerprint()
    machine.boot{model = "q840av", ram = 16384, rom = av_rom}
    machine.rtc.time = 3000000000
    machine.scsi.bus.attach_hd(av_hd, 0)
    machine.scheduler.run(400000000)
    local fp2 = dsp_fingerprint()
    assert(fp1 == fp2, F"av-dsp-determinism: ${fp1} != ${fp2}")
    assert(machine.dsp.instr_count > 100000, "av-dsp-determinism: the DSP did not run inside the window")
    mac.report_perf("suite-av/av-dsp-determinism", machine.scheduler.instr_count)
end

-- ---- av-chime ---------------------------------------------------------------
-- The power-on chime through the Singer output engine: CycloneBeep plays
-- ROM PCM via sndOutBase + pSndOutEn with NO DSP involvement — the first
-- audible milestone.  Captured from power-on at the guest rate (24 kHz
-- stereo), sample-exact against the golden.
local function row_av_chime()
    machine.boot{model = "q840av", ram = 16384, rom = av_rom}
    machine.board.psc.sound.capture.start()
    -- The chime plays out-enabled frames ~10-67 (~0.6 s); run well past it.
    machine.scheduler.run(200000000)
    assert(machine.board.psc.sound.frames > 100, "av-chime: sound frame engine not ticking")
    -- machine.board.psc — on the AV machines the PSC is both the VIA2 replacement
    -- and the L3-L6 level controller, so one node carries two register
    -- families: the generic four describe the VIA2 window, `levels` the
    -- L-file where an AV storm is actually diagnosed.
    assert(machine.board.psc.chip == "PSC", "av-chime: machine.board.psc missing")
    assert(#machine.board.psc.levels == 4, "av-chime: PSC level map is not L3..L6")
    assert(machine.board.psc.levels[1].ipl == 3, "av-chime: PSC level map does not start at IPL 3")
    assert(#machine.board.psc.level_ier == 4, "av-chime: PSC has four level IERs")
    -- 53,760 frames (2.24 s): 28 passes of the 1920-frame double buffer,
    -- CycloneBeep's loop count, whatever the CPU timing: a long read of
    -- sndPhase is one read, not lanes with time passing between them (a
    -- carry between lanes would read as offset 0, count as a pass, end the
    -- chime early and chain the next buffer twice); this golden is
    -- the ROM's chime PCM ($408C5D24) end to end at one gain, checked against
    -- the ROM bytes.
    mac.check_sound("goldens/av-chime.wav", 53760)
    mac.report_perf("suite-av/av-chime", machine.scheduler.instr_count)
end

-- ---- av-audio-in-device -----------------------------------------------------
-- The plug contract for the emulator's first microphone: the
-- machine.board.psc.sound.audioin object surface, the singerStat mic-present straps, and
-- the input datapath itself — the PSC input engine is programmed directly
-- (sndInBase/sndSize/pSndInEn), and the deterministic tone source must
-- land samples in the guest double buffer.  ROM only — no guest driver.
local function row_av_audio_in_device()
    machine.boot{model = "q840av", ram = 16384, rom = av_rom}
    machine.scheduler.run(5000000)
    -- Surface defaults: no mic, unity gain.
    assert(machine.board.psc.sound.audioin.source == "none", F"audioin: default source '${machine.board.psc.sound.audioin.source}', want none")
    assert(machine.board.psc.sound.audioin.connected == false, "audioin: 'none' reports connected")
    assert(machine.board.psc.sound.audioin.gain == 100, F"audioin: default gain ${machine.board.psc.sound.audioin.gain}, want 100")
    -- singerStat presents the mic straps (BI1/BI3 for the input-source
    -- enumeration, BI4 for the output port — docs/internals/machines/av/singer.md).
    assert((machine.memory.peek.l(0x50F31208) & 0xD) == 0xD, F"audioin: singerStat ${machine.memory.peek.l(0x50F31208):08x} lacks the mic straps")
    -- Tone source: connected, deterministic.
    machine.board.psc.sound.audioin.source = "tone"
    assert(machine.board.psc.sound.audioin.connected, "audioin: tone source not connected")
    -- Drive the input engine the way the Singer driver would: input
    -- double buffer at $10000, 240-frame halves, pSndInEn on.
    machine.memory.poke.l(0x50F31210, 0x10000)
    machine.memory.poke.w(0x50F31218, 240)
    machine.memory.poke.w(0x50F31200, 0x0080)
    local pulled0 = machine.board.psc.sound.audioin.samples
    machine.scheduler.run(3000000)
    assert(machine.board.psc.sound.audioin.samples > pulled0, "audioin: the frame engine pulled nothing from the source")
    -- The sawtooth lands in guest RAM: some words of both halves nonzero.
    local nz = 0
    local j = 0
    while j < 8 do
        if machine.memory.peek.l(0x10000 + j * 244) ~= 0 then nz = nz + 1 end
        j = j + 1
    end
    assert(nz > 4, F"audioin: only ${nz}/8 probed words nonzero — tone not reaching the double buffer")
    mac.report_perf("suite-av/av-audio-in-device", machine.scheduler.instr_count)
end

-- --- row calls ---------------------------------------------------------------

if mac.row_on("av-identity") then
    if mac.have_media(av_rom) then
        mac.row("av-identity", row_av_identity)
    else
        echo(F"skip: av-identity — ${av_rom} not fetched")
    end
end
if mac.row_on("q660av-nubus-adapter") then
    if mac.have_media(av_rom) then
        mac.row("q660av-nubus-adapter", row_q660av_nubus_adapter)
    else
        echo(F"skip: q660av-nubus-adapter — ${av_rom} not fetched")
    end
end
if mac.row_on("av-ram-sizing") then
    if mac.have_media(av_rom) then
        mac.row("av-ram-sizing", row_av_ram_sizing)
    else
        echo(F"skip: av-ram-sizing — ${av_rom} not fetched")
    end
end
if mac.row_on("av-video") then
    if mac.have_media(av_rom) then
        mac.row("av-video", row_av_video)
    else
        echo(F"skip: av-video — ${av_rom} not fetched")
    end
end
if mac.row_on("av-chime") then
    if mac.have_media(av_rom) then
        mac.row("av-chime", row_av_chime)
    else
        echo(F"skip: av-chime — ${av_rom} not fetched")
    end
end
if mac.row_on("av-dsp-boot") then
    if mac.have_media(av_rom) and mac.have_media(av_hd) then
        mac.row("av-dsp-boot", row_av_dsp_boot)
    else
        echo(F"skip: av-dsp-boot — ${av_hd} not fetched")
    end
end
if mac.row_on("av-audio-in-device") then
    if mac.have_media(av_rom) then
        mac.row("av-audio-in-device", row_av_audio_in_device)
    else
        echo(F"skip: av-audio-in-device — ${av_rom} not fetched")
    end
end
if mac.row_on("av-dsp-determinism") then
    if mac.have_media(av_rom) and mac.have_media(av_hd) then
        mac.row("av-dsp-determinism", row_av_dsp_determinism)
    else
        echo(F"skip: av-dsp-determinism — ${av_hd} not fetched")
    end
end

-- The boot rows additionally need the AV boot disk.
if mac.row_on("av-hd-device") then
    if mac.have_media(av_rom) and mac.have_media(av_hd) then
        mac.row("av-hd-device", row_av_hd_device)
    else
        echo(F"skip: av-hd-device — ${av_hd} not fetched")
    end
end
if mac.row_on("q840av-71-hd-desktop") then
    if mac.have_media(av_rom) and mac.have_media(av_hd) then
        mac.row("q840av-71-hd-desktop", row_q840av_71_hd_desktop)
    else
        echo(F"skip: q840av-71-hd-desktop — ${av_hd} not fetched")
    end
end
if mac.row_on("q660av-71-hd-desktop") then
    if mac.have_media(av_rom) and mac.have_media(av_hd) then
        mac.row("q660av-71-hd-desktop", row_q660av_71_hd_desktop)
    else
        echo(F"skip: q660av-71-hd-desktop — ${av_hd} not fetched")
    end
end
if mac.row_on("av-checkpoint") then
    if mac.have_media(av_rom) and mac.have_media(av_hd) then
        mac.row("av-checkpoint", row_av_checkpoint)
    else
        echo(F"skip: av-checkpoint — ${av_hd} not fetched")
    end
end
if mac.row_on("q840av-71-video-in") then
    if mac.have_media(av_rom) and mac.have_media(av_hd) then
        mac.row("q840av-71-video-in", function() return row_video_in("q840av", "goldens/q840av-7.1-640x480x8-video-monitor.png") end)
    else
        echo(F"skip: q840av-71-video-in — ${av_hd} not fetched")
    end
end
if mac.row_on("q660av-71-video-in") then
    if mac.have_media(av_rom) and mac.have_media(av_hd) then
        mac.row("q660av-71-video-in", function() return row_video_in("q660av", "goldens/q660av-7.1-640x480x8-video-monitor.png") end)
    else
        echo(F"skip: q660av-71-video-in — ${av_hd} not fetched")
    end
end
if mac.row_on("av-beep") then
    if mac.have_media(av_rom) and mac.have_media(av_hd) then
        mac.row("av-beep", row_av_beep)
    else
        echo(F"skip: av-beep — ${av_hd} not fetched")
    end
end
if mac.row_on("av-tts") then
    if mac.have_media(av_rom) and mac.have_media(av_hd) then
        mac.row("av-tts", row_av_tts)
    else
        echo(F"skip: av-tts — ${av_hd} not fetched")
    end
end
if mac.row_on("av-sound-in") then
    if mac.have_media(av_rom) and mac.have_media(av_hd) then
        mac.row("av-sound-in", row_av_sound_in)
    else
        echo(F"skip: av-sound-in — ${av_hd} not fetched")
    end
end
if mac.row_on("av-sr-command") then
    if mac.have_media(av_rom) and mac.have_media(av_hd) and mac.have_media(av_sr_trash) then
        mac.row("av-sr-command", row_av_sr_command)
    else
        echo(F"skip: av-sr-command — ${av_hd} or ${av_sr_trash} not fetched")
    end
end
if mac.row_on("av-sr-macro") then
    if mac.have_media(av_rom) and mac.have_media(av_hd) and mac.have_media(av_sr_date) then
        mac.row("av-sr-macro", row_av_sr_macro)
    else
        echo(F"skip: av-sr-macro — ${av_hd} or ${av_sr_date} not fetched")
    end
end
if mac.row_on("av-floppy-mount") then
    if mac.have_media(av_rom) and mac.have_media(av_hd) and mac.have_media(av_fd_144) then
        mac.row("av-floppy-mount", row_av_floppy_mount)
    else
        echo(F"skip: av-floppy-mount — ${av_hd} or ${av_fd_144} not fetched")
    end
end
if mac.row_on("av-floppy-800k") then
    if mac.have_media(av_rom) and mac.have_media(av_hd) and mac.have_media(av_fd_800) then
        mac.row("av-floppy-800k", row_av_floppy_800k)
    else
        echo(F"skip: av-floppy-800k — ${av_hd} or ${av_fd_800} not fetched")
    end
end
if mac.row_on("av-floppy-write-eject") then
    if mac.have_media(av_rom) and mac.have_media(av_hd) and mac.have_media(av_fd_144) then
        mac.row("av-floppy-write-eject", row_av_floppy_write_eject)
    else
        echo(F"skip: av-floppy-write-eject — ${av_hd} or ${av_fd_144} not fetched")
    end
end
if mac.row_on("av-floppy-format") then
    if mac.have_media(av_rom) and mac.have_media(av_hd) then
        mac.row("av-floppy-format", row_av_floppy_format)
    else
        echo(F"skip: av-floppy-format — ${av_hd} not fetched")
    end
end
if mac.row_on("av-floppy-boot") then
    if mac.have_media(av_rom) and mac.have_media(av_fd_boot) then
        mac.row("av-floppy-boot", row_av_floppy_boot)
    else
        echo(F"skip: av-floppy-boot — ${av_fd_boot} not fetched")
    end
end

mac.suite_done()
quit()
