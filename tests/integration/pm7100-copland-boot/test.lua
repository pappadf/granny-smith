-- Integration test: Power Macintosh 7100 — boot Copland D11E4 (Caps Lock).
--
-- Also settles which input Copland's boot blocks read the Caps Lock latch from.
--
-- HOW THE LATCH ACTUALLY REACHES COPLAND, measured here rather than assumed.
-- Copland's installer rewrites the volume's HFS boot blocks: `bbEntry` moves on
-- by 16 bytes and a Pascal string "Mac OS Loader" is spliced into the header.
-- The added 68k code checks the ROM version at ROMBase+8 (>= $077D — our PDM ROM
-- is exactly $077D), a byte at ROMBase+$12, a flag byte, and then:
--
--     btst  #1,($017B).w        ; KeyMap bit for key 0x39 = Caps Lock
--     beq.s ordinary_boot
--     ...
--     move.l #'nkld',-(a7)      ; the NuKernel loader
--     _GetResource
--     jmp    (a0)
--
-- So the gate is KeyMap, not ADB Register 2 — this ROM issues zero Talk R2
-- commands across an entire boot.  That settles the open question, and it
-- is why the fix that makes this work lives in adb_reset/flush_device: a
-- mechanically locking Caps Lock has to be re-reported on Register 0 after the
-- ROM's ADB init clears the keyboard, or KeyMap never learns about it.

local mac = dofile("../lib/mac.lua")

-- The published copy of the volume `pm7100-copland-install-os8` builds —
-- gs-test-data `systems/system_7_5_copland_d11e4_230mb.img.7z`, extracted at
-- fetch time — so CI can run this test without the local/ working tree.
local img = "../../data/systems/system_7_5_copland_d11e4_230mb.img"
local plain_75 = "../../data/systems/system_7_5_0_77mb_mode32_24ac.img"

-- One boot recipe; the only thing that varies is the volume and whether Caps
-- Lock is latched before the machine is let go.  Anything else differing
-- between the runs would make the comparison worthless.
local function boot_image(image, latch, monitor)
    -- Seed the RTC AFTER the volume's install dates (~0xE0100000, the
    -- install-os8 base). Copland's FileManager rejects a boot-volume catalog
    -- whose entries are newer than "now" — the ValidCatalogEntry check behind
    -- the app-launch hang — so a pre-install clock freezes the boot at
    -- kVolumeMount and the Finder never comes up. A real machine always boots
    -- with its clock later than its files; 0xE0800000 models that, and now
    -- that rtc.time survives machine.boot on the PDM it is the deterministic
    -- simulated-time seed for the whole run.
    machine.boot{model = "pm7100", ram = 24576, rom = vars.ROM, monitor = monitor}
    machine.board.amic.rtc.time = 0xE0800000
    machine.board.amic.scsi[0].bus.attach_hd(image, 0)
    if latch then
        machine.input.keyboard.down("capslock")
    end
    -- suite-pdm's boot_pdm_75() recipe: chip init and bus scan (no spin-up
    -- wait: the machine's PRAM disables it), then boot blocks onward.
    machine.scheduler.run(360000000)
    machine.scheduler.run(1200000000)
end

-- THE CONTROL, and it is not optional: without it "Copland did not boot" and
-- "the image is broken" look identical.  No latch, so the same volume must
-- still start System 7.5 and reach the Finder.
local function row_control_75()
    boot_image(img, false)
    mac.wait_stable(900000000)
    assert(machine.cpu.mmu.peek(0xAF0, 2) == 0, F"system error ${machine.cpu.mmu.peek(0xAF0, 2)} during the 7.5 control boot")
    mac.check_ex("control-75-desktop.png", 0, 440, 20, 640)
end

-- THE MECHANISM.  Assert the emulator fix at the exact place the boot blocks
-- read: KeyMap's bit for key 0x39.  Measured, KeyMap holds the latch from
-- ~230 M (after the ADB init that would have thrown it away) until the boot
-- acts on it at ~330 M -- the machine no longer waits for drives in between --
-- so 280 M is between the two.
local function row_keymap_latch()
    machine.boot{model = "pm7100", ram = 24576, rom = vars.ROM}
    machine.board.amic.rtc.time = 0xE0800000 -- post-install seed, as in boot_image
    machine.board.amic.scsi[0].bus.attach_hd(img, 0)
    machine.input.keyboard.down("capslock")
    machine.scheduler.run(280000000)
    local km = machine.cpu.mmu.peek(0x17B, 1)
    echo(F"KeyMap[$017B] = ${km:02x}")
    assert((km & 0x02) ~= 0, "the latched Caps Lock never reached KeyMap — the ADB init discarded it")
end

-- THE DIVERT.  With the latch, the machine must leave the 68k world entirely.
-- Asserted structurally rather than by a golden: the loader repaints the
-- framebuffer in a mode we do not model yet, so the frame is not yet
-- meaningful, but low memory ceasing to translate is unambiguous — in the
-- control boot ($017B) reads fine, and here nothing at 68k addresses does.
local function row_capslock_diverts()
    boot_image(img, true)
    gs.try(function() return machine.screen.save(F"${mac.RESULTS_DIR}/capslock-diverted.png") end, nil)
    echo(F"diverted: pc=${machine.cpu.pc:08x} msr=${machine.cpu.msr:08x}")
    assert(not gs.ok(function() return machine.cpu.mmu.peek(0x17B, 1) end), "still in the 68k address space — the Caps Lock latch did not divert the boot")
end

-- REGRESSION.  A latched Caps Lock must not disturb an ordinary boot of a
-- volume that has no Copland on it: the re-report is a real key-down, and a
-- System that acts on it would be a regression for every other suite.
local function row_plain_75_with_latch()
    boot_image(plain_75, true)
    mac.wait_stable(900000000)
    assert(machine.cpu.mmu.peek(0xAF0, 2) == 0, F"system error ${machine.cpu.mmu.peek(0xAF0, 2)} booting plain 7.5 with Caps Lock latched")
    local km = machine.cpu.mmu.peek(0x17B, 1)
    assert((km & 0x02) ~= 0, "Caps Lock is not latched in KeyMap on the plain 7.5 boot")
    mac.check_ex("plain-75-capslock.png", 0, 440, 20, 640)
end

-- MILESTONE 3-4, now enforced: the verbose boot console over the Mac OS logo.
-- The microkernel is up by here — the console's own words are "Microkernel
-- initialization starting...complete." — and the golden is the frame
-- wait_stable settles on once the servers start reporting in: "ProcessServer:
-- Launching System Process", "TrueTypeServer: TrueType is Listening" and "Type
-- 1 Scaler (OFA 2): Type 1 is Listening".  That third line joined the golden
-- when the CD bay went on the bus from power-on: the bay's SCSI traffic moves
-- the timeline enough that the console holds still one line later than it used
-- to.  (The same shift is what exposed the Cuda sync/autopoll defect fixed in
-- cuda.c — a boot that once stalled right at the microkernel line now runs
-- through to the Finder.)
local function row_copland_logo()
    boot_image(img, true)
    mac.wait_stable(900000000)
    -- The console's "Getting to know the System libraries ... done =>
    -- N.NNN" line prints a LIVE elapsed-time measurement — a guest-side
    -- stopwatch, not pinned by the RTC seed.  Any timing-adjacent change
    -- moves the milliseconds (the TNT work shifted it 1.885 -> 1.884),
    -- so exclude the number field (the menu-clock precedent).
    mac.check_ex("copland-logo.png", 48, 310, 64, 372)
    mac.report_perf("pm7100-copland-boot/copland-logo", machine.scheduler.instr_count)
end

-- MILESTONE 5, the finish line: the Copland Finder desktop — menu bar, volume
-- icon, Trash, arrow cursor.  Copland relocates the framebuffer to physical
-- $100000 by clearing HMC config bit 33, so this golden is also the regression
-- test for the moved scan base (ariel.c). The Finder is idle by ~8.5 G
-- instructions; wait_stable settles the frame.
local function row_copland_desktop()
    boot_image(img, true)
    mac.reach("copland-desktop.png", 7000000000, 900000000, 100000000)
    mac.check("copland-desktop.png")
    mac.report_perf("pm7100-copland-boot/copland-desktop", machine.scheduler.instr_count)
end

-- The same boot on a 15" colour Portrait (640x870, sense code $5): the PDM
-- ROM's built-in video drives the tall raster in colour and Copland's
-- Finder fills it.  (A NuBus card as the only screen does not get Copland
-- this far, so the built-in port is the way to a colour portrait.)
local function row_copland_portrait_color()
    boot_image(img, true, "portrait_color")
    mac.reach("copland-portrait-color.png", 2500000000, 900000000, 100000000)
    assert(machine.screen.source.width == 640 and machine.screen.source.height == 870,
           F"colour Portrait: 640x870 (got ${machine.screen.source.width}x${machine.screen.source.height})")
    mac.check("copland-portrait-color.png")
end

if mac.have_media(img) then
    mac.row("control-75", row_control_75)
    mac.row("keymap-latch", row_keymap_latch)
    mac.row("capslock-diverts", row_capslock_diverts)
    mac.row("plain-75-latch", row_plain_75_with_latch)
    mac.row("copland-logo", row_copland_logo)
    mac.row("copland-desktop", row_copland_desktop)
    mac.row("copland-portrait-color", row_copland_portrait_color)
    mac.suite_done()
else
    mac.skip_test("pm7100-copland-boot (Copland media not present)")
end

quit()
