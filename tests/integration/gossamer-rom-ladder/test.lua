-- Gossamer ROM boot ladder (beige Power Macintosh G3).
--
-- Every assertion is a hardware truth read from the live machine after a
-- clean bounded run — no PC logpoints or breakpoints (the PDM precedent:
-- the debugger suppresses branch folding and skews any guest-timed
-- measurement).
--
-- Boot shape: the 750 comes out of reset at $FFF00100 into the ROM's boot
-- program, which programs Grackle (PICR1/PICR2, the L2CR handshake), finds
-- Heathrow at PCI device $10 and assigns its BAR, decodes the board
-- register, sizes RAM from the SPD EEPROMs over Cuda I2C and writes the
-- Grackle bank registers, plays the boot beep, and enters Open Firmware
-- 2.4.  Open Firmware probes the machine, builds its device tree, and hands
-- the NanoKernel its info records; the 68k emulator then runs the Start
-- Manager, which parks looking for boot media (no disk here).

local mac = dofile("../lib/mac.lua")

-- One pass up to the handoff, shared by both ROMs.  `compat` is the root
-- compatible string the ROM's own Open Firmware version builds, and
-- `fcr` the Feature Control Register value its boot program leaves.
local function ladder(label, compat, fcr)
    -- --- G1: reset vector, Grackle programmed, L2CR handshake ---------------
    assert(machine.cpu.pc == 0xFFF00100, F"G1 ${label}: reset vector != $FFF00100")
    assert(machine.cpu.pvr == 0x00080202, F"G1 ${label}: PVR is not the 750's")

    -- 700M instructions: the boot program, the boot beep, Open Firmware's
    -- probe and device tree, the NanoKernel's init, and the 68k Start
    -- Manager through its media hunt.
    machine.scheduler.run(1400000000)

    -- The boot program ORs $00040E0C into PICR1 (the PICR1/PICR2 writes at
    -- the top of the boot program) and fills L2CR from its by-PID table:
    -- PID 1 (the desktop) is $A9100000, written only after the L2
    -- invalidate's L2IP handshake completes.
    assert((machine.board.grackle.picr1 & 0x00040E0C) == 0x00040E0C, F"G1 ${label}: PICR1 bits the boot program sets are missing")
    assert(machine.cpu.l2cr == 0xA9100000, F"G1 ${label}: L2CR != the PID-1 table value $A9100000 (handshake never completed)")

    -- --- G2: Heathrow found and configured ----------------------------------
    -- Its FCR is only reachable once the ROM has assigned BAR0 and enabled
    -- memory decode through Grackle's configuration space.
    -- (Bit 0, `in_use_led` in Open Firmware's FCR bit-names list, is Mac
    -- OS's to set later in the boot, so it is left out.)
    assert((machine.board.grackle.heathrow.fcr & 0xFFFFFFFE) == fcr, F"G2 ${label}: Heathrow FCR != the boot program's value")
    assert(machine.board.grackle.heathrow.clear_mode == 1, F"G2 ${label}: Heathrow never switched to the NanoKernel acknowledge mode")

    -- --- G3: the board register ---------------------------------------------
    -- Desktop, PID 1, bus code 6 (66.82 MHz), SWIM3 floppy, burst ROM.
    assert(machine.memory.peek.w(0xFF000004) == 0xBF3D, F"G3 ${label}: board register != $BF3D")

    -- --- G4: RAM sized from SPD over Cuda I2C ---------------------------------
    -- One 64 MB DIMM in slot 0: its SPD says 12 rows, 9 columns, 4 banks, one
    -- side, and the boot program turns that into bank 0 = 64 MB with MEMGO.
    assert(machine.board.grackle.bank_enable == 0x01, F"G4 ${label}: Grackle bank enables != bank 0 only")
    assert((machine.board.grackle.mccr1 & 0x00080000) ~= 0, F"G4 ${label}: MCCR1 MEMGO never set")
    assert(machine.board.grackle.ram_decoded == 0x04000000, F"G4 ${label}: Grackle decodes ${machine.board.grackle.ram_decoded:x} bytes, not 64 MB")

    -- --- G5: Open Firmware ran and wrote its NVRAM configuration --------------
    assert(machine.board.grackle.heathrow.nvram.peek(0x1800) == 0x12, F"G5 ${label}: Open Firmware's configuration header missing at NVRAM $1800")

    -- --- G6: the device tree identifies the machine ---------------------------
    -- Read back from Open Firmware's live workspace in low RAM; the whole
    -- tree is compared against a real machine's dump in gossamer-device-tree.
    assert(#machine.debug.find.str(compat, 0x0, 0x400000) > 0, F"G6 ${label}: root compatible ${compat} missing from the OF tree")
    assert(#machine.debug.find.str("timebase-frequency", 0x0, 0x400000) > 0, F"G6 ${label}: cpu node has no timebase-frequency")

    -- --- G7: the NanoKernel and the 68k emulator on a 750 ---------------------
    -- The kernel's MMU layout for 64 MB (HTAB at $03FC0000, HTABMASK 3), and
    -- the 68k Start Manager's low memory: ROMBase, the kernel-carved MemTop,
    -- the ProductInfo kind byte the ROM tests for this family ($7F), VIA1 at
    -- Heathrow +$16000, and the timer calibration.  MemTop is that of a store
    -- valid at power-on (a new board carries a formatted one); the first boot
    -- after Open Firmware formats a blank store ends $80000 higher.
    assert(machine.cpu.sdr1 == 0x03FC0003, F"G7 ${label}: SDR1 not at the 64 MB layout")
    assert(machine.debug.mac.globals.read("ROMBase") == 0xFFC00000, F"G7 ${label}: 68k low memory not initialized (ROMBase)")
    assert(machine.debug.mac.globals.read("MemTop") == 0x03F2E000, F"G7 ${label}: MemTop not at the 64 MB layout")
    assert(machine.memory.peek.b(0xCB3) == 0x7F, F"G7 ${label}: BoxFlag != $7F")
    assert(machine.memory.peek.l(0x1D4) == 0xF3016000, F"G7 ${label}: VIA1 base in low memory != Heathrow +$16000")
    assert(machine.memory.peek.w(0xD00) ~= 0, F"G7 ${label}: TimeDBRA calibration missing")
end

-- ============================================================================
-- Rev C — the primary fixture, G1-G8, G10 and G11
-- ============================================================================
machine.boot{model = "pmg3dt", ram = 65536, rom = vars.ROM}
-- Record the whole boot's audio: G10 matches the boot beep against a golden.
machine.board.grackle.heathrow.sound.capture.start()
ladder("Rev C", "AAPL,PowerMac G3", 0x01BEFFFA)

-- --- G10: the boot beep through Screamer + DBDMA channel 8 --------------------
-- The boot program (ROM $FFF0465C) copies the `beep 0` resource out of ROM
-- into low RAM, writing a silent frame after every sample frame — the
-- stored beep is half-rate, and zero-stuffing it plays it at the 44.1 kHz
-- the program then sets in the Screamer control register — and runs a
-- thirteen-descriptor program (twelve OUTPUT_MORE $8000 + OUTPUT_LAST
-- $2B60, 404,320 bytes) through channel 8, polling it to its STOP.  The
-- capture matches a golden WAV sample-exactly (REGEN=1 regenerates).
mac.check_sound("boot-beep.wav", 101080)
assert(machine.board.grackle.heathrow.sound.peak >= 2000, F"G10: beep rendered silent (peak ${machine.board.grackle.heathrow.sound.peak})")
assert(machine.board.grackle.heathrow.sound.sample_rate == 44100, "G10: sound rate != the beep's 44100")
assert(machine.board.grackle.heathrow.sound.out_enabled == false, "G10: channel 8 still draining after the beep")
-- The channel parks ON the STOP descriptor (the 14th, RAM $E0) with RUN set
-- and ACTIVE clear.  (Raw bus peeks of the little-endian registers.)
assert(machine.memory.peek.l(0xF3008804) == 0x00800000, "G10: ch8 not parked RUN|!ACTIVE after the beep")
assert(machine.memory.peek.l(0xF300880C) == 0xE0000000, "G10: ch8 cmdptr not on the beep program's STOP ($E0)")

-- --- G8: the tick chain and the Cuda clock ------------------------------------
-- VIA1 T1 -> Heathrow source 18 -> 750 external interrupt -> NanoKernel
-- acknowledge -> the emulated 68k's level-1 handler incrementing Ticks.  The
-- band allows service jitter, not clock error: expected ticks = cycles x
-- 60.15 / 267.28 MHz.  Time is Cuda's one-second RTC packet arriving.
assert(machine.debug.mac.globals.read("Ticks") ~= 0, "G8: 68k tick handler not running (Ticks)")
local k0 = machine.debug.mac.globals.read("Ticks")
local t0 = machine.debug.mac.globals.read("Time")
local c0 = machine.scheduler.cycles
machine.scheduler.run(800000000)
local dticks = machine.debug.mac.globals.read("Ticks") - k0
local dtime = machine.debug.mac.globals.read("Time") - t0
local dcyc = machine.scheduler.cycles - c0
local expect = dcyc * 6015 // 100 // 267280000
assert(dticks >= expect - 10, F"G8: tick rate low (${dticks} vs ~${expect})")
assert(dticks <= expect + 10, F"G8: tick rate high (${dticks} vs ~${expect})")
assert(dtime >= 2 and dtime <= 4, F"G8: Time advanced ${dtime} s over ~3 s of machine time")
local revc_pc = machine.cpu.pc

-- --- G11: the ROM's ATI ndrv drives the Rage Pro to the gray desktop ---------
-- Open Firmware's ATI FCode (in the Mac ROM, for device $4750) sizes the
-- SGRAM, senses the 14" RGB monitor through GP_IO and sets 640 x 480 x 8;
-- the 68k Start Manager's _DisplayDispatch then loads the ROM's own
-- `ATY,RAGEIII` ndrv for the node, which programs the CRTC, the palette
-- and the hardware cursor, and QuickDraw paints the desktop through the
-- chip's big-endian aperture (BAR0 + 8 MB, assigned at $81000000 here) at
-- its $480 start offset.
assert(machine.debug.mac.globals.read("ScrnBase") == 0x81800480, "G11: ScrnBase not in the Rage Pro's big-endian aperture")
mac.check("gray-desktop.png")

-- --- G12: the multiple-scan displays sense as Apple's codes -----------------
-- The built-in port takes the 15", 17" and 20" multiple-scan displays; the
-- FCode's extended walk must assemble each into Apple's MSB1/2/3 code
-- ($03/$0B/$23).  Any other code is an unknown display, which leaves the
-- ATI driver offering 640 x 480 alone.
local function multiscan(monitor, ext)
    machine.boot{model = "pmg3dt", ram = 65536, rom = vars.ROM, config = F"{\"displays\":{\"builtin\":{\"monitor\":\"${monitor}\"}}}"}
    machine.scheduler.run(1400000000)
    assert(machine.board.grackle.display.monitor.sensed_primary == 6, F"G12 ${monitor}: primary sense != 6")
    assert(machine.board.grackle.display.monitor.sensed_extended == ext, F"G12 ${monitor}: extended sense != ${ext:02x}")
end
multiscan("multiscan_15", 0x03)
multiscan("multiscan_17", 0x0B)
multiscan("multiscan_20", 0x23)

-- --- G13: an unplugged port senses nothing attached --------------------------
-- A configuration document that plugs no monitor into the built-in port (the
-- monitor on a PCI display card instead) straps the Rage Pro's "none" row --
-- every sense pin floating high, which its FCode reads as no cable -- not the
-- 14" every other code falls back to; else Mac OS keeps the built-in video as
-- its main screen, menu bar and all, on a monitor nobody sees.
machine.boot{model = "pmg3dt", ram = 65536, rom = vars.ROM, config = "{\"displays\":{\"builtin\":{\"monitor\":\"none\"}}}"}
assert(machine.board.grackle.display.monitor.id == "none", F"G13: the unplugged built-in port straps ${machine.board.grackle.display.monitor.id}")

-- ============================================================================
-- Rev A — Open Firmware 2.0f1, the same board program: G1-G7
-- ============================================================================
-- The two ROMs share the boot program byte for byte; the Open Firmware
-- above it differs (2.0f1 names the machine AAPL,Gossamer, and its boot
-- program leaves the FCR's upper bits set).
-- The programmer's interrupt switch (Rev C, the machine just built): source
-- 20 held while the switch is down, and let go with it.
local hr = machine.board.grackle.heathrow
machine.interrupt_switch()
assert((hr.source_levels >> 20) & 1 == 1, "interrupt switch: Heathrow source 20 not asserted")
machine.interrupt_switch(false)
assert((hr.source_levels >> 20) & 1 == 0, "interrupt switch: source 20 still up after the release")

vars.ROM = F"${vars.TEST_DATA}/roms/pmg3dt-pmg3mt-reva-79d68d63.rom"
machine.boot{model = "pmg3dt", ram = 65536, rom = vars.ROM}
ladder("Rev A", "AAPL,Gossamer", 0x61BEFFFA)

echo(F"gossamer-rom-ladder: G1-G8, G10-G12 reached (Rev C pc=${revc_pc:08x} ticks=${dticks}/${expect} time+${dtime}; Rev A through G7)")
quit()
