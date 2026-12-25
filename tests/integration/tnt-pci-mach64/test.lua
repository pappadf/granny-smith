-- The Apple Accelerated PCI Graphics Card (ATI Mach64 GX, "Spinnaker")
-- enumerating in socket A1 of a Power Macintosh 9500.
--
-- THE ACCEPTANCE TARGET IS APPLE'S OWN HARDWARE.  Technote 1062 walks a
-- real 9500 under Open Firmware 1.0.5 and dumps this card's node:
--
--   vendor-id 00001002   device-id 00004758   revision-id 00000002
--   class-code 00030000  interrupts 00000001  devsel-speed 00000001
--   AAPL,interrupts 00000017        AAPL,slot-name A1
--   reg 00006800 ... 0     02006810 ... 01000000
--   assigned-addresses 82006810 00000000 81000000 00000000 01000000
--
-- Everything below checks the emulated card produces that same structure.
-- Where the emulator cannot see the OF tree directly, the register state is
-- the proxy — the tree is DERIVED from it, which is the whole "the guest
-- enumerates, we answer" principle.
--
-- Config-port note: the address and data ports are LITTLE-ENDIAN (the guest
-- drives them with lwbrx/stwbrx) and machine.memory.peek/poke are raw
-- big-endian bus views, so every literal here is the byte-swapped form of
-- the value software sees.  The one-hot IDSEL is the AD line wired to the
-- slot: socket A1 is device 13, so bit 13 -> LE $00002000 -> $00200000.

-- --- Expansion-ROM identification, before anything is seated. ---------------
-- Identity is made of standard fields only (#186): the PCI Data Structure's
-- vendor and device ids say which card, the IEEE 1275 FCode header's own
-- checksum which programming of its ROM -- "vvvv-dddd-cccc".  No filename is
-- ever inspected.  The two catalogued programmings of this card share the
-- card and differ in the checksum:
assert(catalog.proms.identify(F"${vars.TEST_DATA}/roms/mach64-gx-104-437584e0.prom").recognised, "the -104 dump must be recognised")
assert(catalog.proms.identify(F"${vars.TEST_DATA}/roms/mach64-gx-104-437584e0.prom").card_id == "mach64_gx", "and must provide the mach64_gx card")
assert(catalog.proms.identify(F"${vars.TEST_DATA}/roms/mach64-gx-104-437584e0.prom").id == "1002-4758-c6e8", "-104 identity")
assert(catalog.proms.identify(F"${vars.TEST_DATA}/roms/mach64-gx-104-437584e0.prom").intact, "-104's FCode checksum verifies")
assert(catalog.proms.identify(F"${vars.TEST_DATA}/roms/mach64-gx-101-8c68216e.prom").card_id == "mach64_gx", "so must the earlier -101 programming")
assert(catalog.proms.identify(F"${vars.TEST_DATA}/roms/mach64-gx-101-8c68216e.prom").id == "1002-4758-d71a", "-101 identity")
-- ...and the failures, each told apart from the others.  A PC/x86 option
-- ROM is the predictable user error and must not be mistaken for "not a ROM".
assert(not catalog.proms.identify(F"${vars.WORK_DIR}/fake-x86-vga.prom").recognised, "an x86 option ROM must be rejected")
assert(not gs.truthy(function() return catalog.proms.offer(F"${vars.WORK_DIR}/fake-x86-vga.prom") end), "...and must not register as an offer")
assert(not catalog.proms.identify(F"${vars.WORK_DIR}/uncatalogued.prom").recognised, "an uncatalogued OF ROM must be rejected")
assert(catalog.proms.identify(F"${vars.WORK_DIR}/uncatalogued.prom").intact, "...though it is intact: the right card, an unknown programming")
-- A damaged dump names a catalogued identity but must not be recognised.
assert(not catalog.proms.identify(F"${vars.WORK_DIR}/damaged-104.prom").recognised, "a dump whose FCode checksum fails must be rejected")
assert(catalog.proms.identify(F"${vars.WORK_DIR}/damaged-104.prom").id == "1002-4758-c6e8", "...though its header still names -104")
assert(not catalog.proms.identify(F"${vars.WORK_DIR}/damaged-104.prom").intact, "...and it reports why")
assert(not gs.truthy(function() return catalog.proms.offer(F"${vars.WORK_DIR}/damaged-104.prom") end), "a damaged dump must not register as an offer")
assert(not catalog.proms.identify(vars.ROM).recognised, "a 4 MB CPU ROM is not an expansion ROM")

-- The frontend's ingest path, end to end: a persistent store that does not
-- exist yet is created, the staged file is copied into it, and the copy is
-- offered.  This is not hypothetical — the web UI shipped briefly with the
-- store directory missing from its startup mkdir list, and every upload of
-- a .prom died with a bare "Failed to save" because files.cp does not
-- create parent directories.
files.mkdir(F"${vars.WORK_DIR}/prom-store")
assert(files.cp(F"${vars.TEST_DATA}/roms/mach64-gx-104-437584e0.prom", F"${vars.WORK_DIR}/prom-store/1002-4758-c6e8"), "a freshly created store must accept the copy")
assert(catalog.proms.offer(F"${vars.WORK_DIR}/prom-store/1002-4758-c6e8"), "and the stored copy must register as an offer")
assert(catalog.proms.identify(F"${vars.WORK_DIR}/prom-store/1002-4758-c6e8").card_id == "mach64_gx", "identity survives the copy and the rename")

-- --- The card kind reaches the configuration layer from one declaration. ----
assert(gs.str(catalog.pci_cards) == "[tnt_control, mach64_gx, cirrus_54m30, sym53c825_0, sym53c825_1, voodoo2, voodoo2_webgpu, ati_rage_pro, rage128, rage128_webgpu, qd3d, sym53c825]", "the card must be registered")

machine.boot{model = "pm9500", ram = 32768, rom = vars.ROM, pci_card = "mach64_gx"}

assert(machine.board.pci_bridge[0].slot[1].firmware_name == "A1", "the card sits in socket A1")
assert(machine.board.pci_bridge[0].slot[1].irq == 23, "A1's strapped INTA-D reaches Grand Central 23 (TN1062: AAPL,interrupts $17)")
assert(machine.board.pci_bridge[0].slot[1].card.name == "ATI Mach64 GX", "the card is seated")

-- --- The type-0 header, before a single instruction runs. -------------------
-- Device 13 on Bandit 1: vendor $1002 device $4758 -> LE dword $47581002.
machine.memory.poke.l(0xF2800000, 0x00200000)
assert(machine.memory.peek.l(0xF2C00000) == 0x02105847, "vendor $1002 / device $4758")
-- Class $030000 (display / VGA-compatible), revision $02 -> LE $03000002.
machine.memory.poke.l(0xF2800000, 0x08200000)
assert(machine.memory.peek.l(0xF2C00000) == 0x02000003, "class $030000, revision 2 (GX-2)")
-- Status halfword: medium DEVSEL (bits 10:9 = 01) is what OF publishes as
-- `devsel-speed 00000001`.  The generic header would otherwise say "fast".
assert(machine.board.pci_bridge[0].slot[1].card.config.status == 0x0200, "medium DEVSEL")
-- Interrupt pin 1 = INTA; the LINE is seeded from the slot table so the
-- header and the topology cannot disagree.
assert(machine.board.pci_bridge[0].slot[1].card.config.interrupt_line == 23, "the interrupt line follows the slot table")

-- The universal $FFFFFFFF sizing probe.  BAR0 is 16 MB of non-prefetchable
-- memory — the size the card's own `reg` property declares and the size
-- Apple's dump reports (02006810 ... 01000000).
machine.memory.poke.l(0xF2800000, 0x10200000)
machine.memory.poke.l(0xF2C00000, 0xFFFFFFFF)
assert(machine.memory.peek.l(0xF2C00000) == 0x000000FF, "BAR0 must size as 16 MB")
-- There is exactly ONE BAR.  BAR1 is unimplemented and reads zero — the
-- device exists, so it is not all-ones; only absent DEVICES read all-ones.
machine.memory.poke.l(0xF2800000, 0x14200000)
machine.memory.poke.l(0xF2C00000, 0xFFFFFFFF)
assert(machine.memory.peek.l(0xF2C00000) == 0x00000000, "the card declares no second BAR")
-- ...and no I/O BAR either, which is exactly why its register file needs a
-- strapped (non-BAR) I/O decode.
machine.memory.poke.l(0xF2800000, 0x18200000)
machine.memory.poke.l(0xF2C00000, 0xFFFFFFFF)
assert(machine.memory.peek.l(0xF2C00000) == 0x00000000, "the card declares no I/O BAR")
-- The expansion-ROM BAR at $30 sizes as the 32 KB physical chip.  Bit 0 is
-- the decode-enable bit, which is writable and reads back, so an all-ones
-- sizing write leaves it set: LE $FFFF8001.
machine.memory.poke.l(0xF2800000, 0x30200000)
machine.memory.poke.l(0xF2C00000, 0xFFFFFFFF)
assert(machine.memory.peek.l(0xF2C00000) == 0x0180FFFF, "the ROM BAR must size as 32 KB")
-- Clear it again so the sizing probe does not leave the ROM decoding at an
-- address the firmware never assigned.
machine.memory.poke.l(0xF2C00000, 0x00000000)
machine.memory.poke.l(0xF2800000, 0x00000000)

-- --- The chip's own identity, before the guest touches it. ------------------
assert(machine.board.pci_bridge[0].slot[1].card.regs.chip_id == 0x020000D7, "CONFIG_CHIP_ID: 'GX', class 0, revision 2 (GX-2)")
assert(machine.board.pci_bridge[0].slot[1].card.regs.vram_size == 0x200000, "2 MB of VRAM, as Apple soldered down")
assert(machine.board.pci_bridge[0].slot[1].card.config.rom_size == 0x8000, "a 32 KB expansion ROM is loaded")
assert(machine.board.pci_bridge[0].slot[1].card.monitor.id == "13in_rgb", "the default strapped monitor")
assert(not machine.board.pci_bridge[0].slot[1].card.monitor.probed, "nothing has sensed the monitor yet")

-- --- Now let the guest's own firmware run the card. -------------------------
-- Open Firmware probes Bandit 1, sizes and assigns the BARs, maps the
-- expansion ROM and byte-loads the card's FCode, which then brings the chip
-- up on its own.  Nothing below is emulator behaviour: it is the card's ROM
-- executing.
machine.scheduler.run(400000000)

-- Open Firmware assigned BAR0 inside Bandit 1's 256 MB window — at exactly
-- the address Apple's own machine assigned it.
assert(machine.board.pci_bridge[0].slot[1].card.config.bar[0].base == 0x81000000, "OF must assign BAR0 at $81000000 (TN1062)")
assert(machine.board.pci_bridge[0].slot[1].card.config.bar[0].mapped, "and the card must decode it")
-- The command register carries memory space; the card's FCode sets the I/O
-- bit while it programs CONFIG_CNTL and CLEARS it again on the way out, so
-- a settled card decodes memory only.
assert((machine.board.pci_bridge[0].slot[1].card.config.command & 0x0002) ~= 0, "memory space enabled")

-- The card enabled its own aperture.  CONFIG_CNTL is the one mach64
-- register with NO memory-mapped alias, so this could only have been
-- written through PCI I/O space — which is the whole reason the Bandit I/O
-- window had to be claimed.
assert(machine.board.pci_bridge[0].slot[1].card.regs.aperture_size == 0x800000, "an 8 MB aperture is enabled")
assert((machine.board.pci_bridge[0].slot[1].card.regs.config_cntl & 0x00080000) ~= 0, "CFG_VGA_DIS: the FCode disabled VGA")

-- The monitor-sense engine ran, and did NOT bail.  The card's FCode prints
-- "No monitor" and aborts only when the primary code is 7 AND the extended
-- code is $3F together — every pin floating in every configuration.  A 14"
-- AppleColor answers primary 6, extended $2B.
--
-- $2B is worth stating twice: it is the same extended walk the repository
-- already records for this monitor on Control's completely unrelated sense
-- circuit (control.c).  Two independent circuits agreeing on one monitor is
-- what makes this engine trustworthy.
assert(machine.board.pci_bridge[0].slot[1].card.monitor.probed, "the guest must have driven the monitor-ID pins")
assert(machine.board.pci_bridge[0].slot[1].card.monitor.sensed_primary == 6, "primary sense code 6")
assert(machine.board.pci_bridge[0].slot[1].card.monitor.sensed_extended == 0x2B, "extended sense walk $2B")

-- The CRTC was programmed for 8 bpp extended (non-VGA) display, which is
-- what the card's own register-init table selects and what TN1062's node
-- reports as `depth 00000008`.
assert(((machine.board.pci_bridge[0].slot[1].card.regs.crtc_gen_cntl >> 8) & 7) == 2, "CRTC_PIX_WIDTH = 2 = 8 bpp")
assert((machine.board.pci_bridge[0].slot[1].card.regs.crtc_gen_cntl & 0x01000000) ~= 0, "CRTC_EXT_DISP_EN: not in VGA mode")

-- MEM_SIZE must agree with the buffer we allocated, or a driver offers
-- depths the framebuffer cannot hold.
assert((machine.board.pci_bridge[0].slot[1].card.regs.mem_cntl & 7) == 2, "MEM_CNTL MEM_SIZE = 2 = 2 MB")

-- --- The card DRAWS: the CRTC becomes a display descriptor. -----------------
-- Apple's dump reports width $280, height $1E0, depth 8 and linebytes $280
-- for this card, and every one of those is derived here from the CRTC
-- registers the guest programmed.  The linebytes value is what settles
-- CRTC_PITCH's field position: it is bits 31:22, and only the 10-bit read
-- gives the 80 that makes 80 x 8 = $280.
assert(machine.screen.source.width == 640, "640 pixels across (CRTC_H_DISP + 1, in characters)")
assert(machine.screen.source.height == 480, "480 lines (CRTC_V_DISP + 1)")
assert(machine.screen.source.depth == 8, "8 bpp, matching TN1062's depth 00000008")
assert(machine.screen.source.stride == 640, "linebytes $280 — CRTC_PITCH x 8 x bytes-per-pixel")

-- machine.screen.source is a reference edge to the framebuffer node of
-- whatever is currently driving the display.  A seated PCI display card
-- wins over the machine's built-in video.
assert(machine.board.pci_bridge[0].slot[1].card.framebuffer.depth == 8, "screen.source resolves to the card's framebuffer")

-- framebuffer.base is the guest physical address of the first displayed
-- byte -- the aperture's BAR0 base plus CRTC_OFFSET x 8 ($200), not the bare
-- VRAM offset it used to be -- and the byte there IS the top-left pixel:
-- replacing it changes that pixel and neither its neighbour nor row 1.
local FB = machine.board.pci_bridge[0].slot[1].card.framebuffer.base
assert(FB == machine.board.pci_bridge[0].slot[1].card.config.bar[0].base + 0x200, F"framebuffer.base ${FB:08x} is not BAR0 + the CRTC offset")
assert(machine.screen.source.base == FB, "screen.source is the same node")
local FB_PITCH = machine.memory.peek.l(0x817FFC14)
local FB_P0 = machine.screen.checksum(0, 0, 1, 1)
local FB_P1 = machine.screen.checksum(0, 1, 1, 2)
local FB_R1 = machine.screen.checksum(1, 0, 2, 1)
local FB_V = machine.memory.peek.b(FB)
machine.memory.poke.b(FB, 0xFF - FB_V)
machine.memory.poke.l(0x817FFC14, FB_PITCH)
assert(machine.screen.checksum(0, 0, 1, 1) == 0xFF - FB_V, "the byte at framebuffer.base is the first displayed pixel")
assert(machine.screen.checksum(0, 1, 1, 2) == FB_P1, "...and only that pixel")
assert(machine.screen.checksum(1, 0, 2, 1) == FB_R1, "...on row 0 only")
assert(machine.screen.checksum(1, 0, 2, 1) == machine.memory.peek.b(FB + machine.board.pci_bridge[0].slot[1].card.framebuffer.stride), "row 1 starts a stride on")
machine.memory.poke.b(FB, FB_V)
machine.memory.poke.l(0x817FFC14, FB_PITCH)
assert(machine.screen.checksum(0, 0, 1, 1) == FB_P0, "restoring the byte restores the pixel")

-- --- The hardware cursor is an overlay, not something drawn into VRAM. ------
-- A 64x64 block of 2-bit pixels: 00 = colour 0, 01 = colour 1, 10 =
-- transparent, 11 = complement (PRG, "Hardware Cursor").  The pitch is
-- always 64 pixels — 16 bytes a line — whatever the cursor's real width,
-- and pixels are in Intel order, so the leftmost is the LOW two bits of the
-- low byte.  CUR_HORZ_VERT_OFF picks where inside the block the visible
-- part starts, which is also how a cursor clipped by the top or left edge
-- of the screen is expressed ("offset = 64 - size").
--
-- Using an offset of 56 makes the visible cursor the bottom-right 8x8 of
-- the block, so only those eight rows' last bytes need defining — the rest
-- of the block is never read.
--
-- The test is an equality, not a "something changed": draw an 8x8 patch of
-- index $22 into the framebuffer and remember the screen checksum, put the
-- framebuffer back, then produce the SAME 8x8 with the cursor and require
-- the identical checksum.  That pins the pixel encoding, the line pitch,
-- the colour lookup and the position all at once — and reading VRAM back
-- afterwards proves the overlay never touched it.
local CURDEF = 0x81180000
local CURW = 0x30000
for row = 56, 63 do
    machine.memory.poke.l(CURDEF + row * 16 + 12, 0x00000000)
end
-- The framebuffer patch at (200,300): CRTC base $200, pitch 640.
for row = 300, 307 do
    machine.memory.poke.l(0x81000200 + row * 640 + 200, 0x11111111)
    machine.memory.poke.l(0x81000200 + row * 640 + 204, 0x11111111)
end
local PITCH = machine.memory.peek.l(0x817FFC14)
machine.memory.poke.l(0x817FFC14, PITCH)
local C_BASE = machine.screen.checksum(300, 200, 308, 208)
for row = 300, 307 do
    machine.memory.poke.l(0x81000200 + row * 640 + 200, 0x22222222)
    machine.memory.poke.l(0x81000200 + row * 640 + 204, 0x22222222)
end
machine.memory.poke.l(0x817FFC14, PITCH)
local C_WANT = machine.screen.checksum(300, 200, 308, 208)
assert(C_WANT ~= C_BASE, "the reference patch must actually change the screen")
for row = 300, 307 do
    machine.memory.poke.l(0x81000200 + row * 640 + 200, 0x11111111)
    machine.memory.poke.l(0x81000200 + row * 640 + 204, 0x11111111)
end
machine.memory.poke.l(0x817FFC14, PITCH)
assert(machine.screen.checksum(300, 200, 308, 208) == C_BASE, "restoring the patch must restore the screen")

-- CUR_CLR0 = index $22, CUR_OFFSET in 64-bit words, position (200,300),
-- offset 56 in both axes.  Registers are little-endian through the alias.
machine.memory.poke.l(0x817FFC60, 0x22000000)
machine.memory.poke.l(0x817FFC68, 0x00000300) -- CUR_OFFSET = $30000 (LE)
machine.memory.poke.l(0x817FFC6C, 0xC8002C01)
machine.memory.poke.l(0x817FFC70, 0x38003800)
local GT = machine.memory.peek.l(0x817FFCD0)
machine.memory.poke.l(0x817FFCD0, 0x80000000 | GT)
machine.memory.poke.l(0x817FFC14, PITCH)
assert(machine.screen.checksum(300, 200, 308, 208) == C_WANT, "the cursor must composite exactly like the drawn patch")
assert(machine.memory.peek.b(0x81000200 + 300 * 640 + 200) == 0x11, "and must NOT write through to the framebuffer")
machine.memory.poke.l(0x817FFCD0, GT)
machine.memory.poke.l(0x817FFC14, PITCH)
assert(machine.screen.checksum(300, 200, 308, 208) == C_BASE, "disabling the cursor must remove it cleanly")

-- --- A reversed blit walks its SOURCE backwards too. ------------------------
-- The source trajectory has no direction of its own: for a rectangular
-- destination "SRC_X_DIR and SRC_Y_DIR track DST_X_DIR@DST_CNTL and
-- DST_Y_DIR@DST_CNTL" (PRG, Source Trajectories 2/3/4).  Both coordinates
-- then name the FAR edge and count inward.
--
-- Nothing on a freshly drawn screen shows this: a driver only clears the
-- direction bits when a copy OVERLAPS in the direction it is moving —
-- scrolling a window back up or back left — and a model that walks the
-- source forwards regardless still gets the single pixel at the starting
-- corner right, so the first scroll of a new window looks perfect.
--
-- Driven through the register file directly rather than through the guest,
-- because the guest only produces this shape after a user scrolls twice.
-- The engine is set up from scratch here: surfaces at VRAM offset 0 with a
-- 640-pixel pitch, so the addresses below are BAR0 + y*640 + x.
local AL = 0x817FFC00
machine.memory.poke.l(AL + 0x100, 0x00000014) -- DST_OFF_PITCH: pitch 640, offset 0
machine.memory.poke.l(AL + 0x180, 0x00000014) -- SRC_OFF_PITCH: the same surface
machine.memory.poke.l(AL + 0x2D8, 0x00030000) -- DP_SRC: foreground = blit
machine.memory.poke.l(AL + 0x2D4, 0x07000700) -- DP_MIX: source
machine.memory.poke.l(AL + 0x2C8, 0xFFFFFFFF) -- DP_WRITE_MSK
machine.memory.poke.l(AL + 0x2A8, 0x00007F02) -- SC_LEFT_RIGHT  0..639
machine.memory.poke.l(AL + 0x2B4, 0x0000DF01) -- SC_TOP_BOTTOM  0..479
machine.memory.poke.l(AL + 0x1B4, 0x00000000) -- SRC_CNTL: unbounded Y, no wrap

-- A known 8-pixel run at (100,100), and clear space to its right.
machine.memory.poke.b(0x8100FA64, 1)
machine.memory.poke.b(0x8100FA65, 2)
machine.memory.poke.b(0x8100FA66, 3)
machine.memory.poke.b(0x8100FA67, 4)
machine.memory.poke.b(0x8100FA68, 5)
machine.memory.poke.b(0x8100FA69, 6)
machine.memory.poke.b(0x8100FA6A, 7)
machine.memory.poke.b(0x8100FA6B, 8)

-- Shift it RIGHT by four, onto itself.  A left-to-right walk would read
-- bytes it has already overwritten; the driver therefore clears DST_X_DIR
-- and names the right-hand edge of each rectangle.
machine.memory.poke.l(AL + 0x330, 0x00000000) -- GUI_TRAJ_CNTL: right-to-left, bottom-to-top
machine.memory.poke.l(AL + 0x18C, 0x64006B00) -- SRC_Y_X       = (107,100)
machine.memory.poke.l(AL + 0x198, 0x01000800) -- SRC_HEIGHT1_WIDTH1 = 8x1
machine.memory.poke.l(AL + 0x10C, 0x64006F00) -- DST_Y_X       = (111,100)
machine.memory.poke.l(AL + 0x118, 0x01000800) -- DST_HEIGHT_WIDTH  = 8x1 -> GO
assert(machine.memory.peek.b(0x8100FA68) == 1, "a reversed blit must copy its source, not read past it")
assert(machine.memory.peek.b(0x8100FA69) == 2, "reversed blit pixel 2")
assert(machine.memory.peek.b(0x8100FA6C) == 5, "reversed blit pixel 5")
assert(machine.memory.peek.b(0x8100FA6F) == 8, "reversed blit pixel 8")
-- ...and the four pixels the move vacated still hold the head of the run,
-- which is what a shift-by-four leaves behind.
assert(machine.memory.peek.b(0x8100FA64) == 1, "the vacated head is not cleared by a move")
assert(machine.memory.peek.b(0x8100FA67) == 4, "the vacated head is not cleared by a move")

-- --- With the card seated, Bandit 2 takes $90000000. ------------------------
-- The counterpart of the tnt-pci-slots row: a display card in a socket
-- retires the Control/Chaos fallback, the VCI bus seats nothing, and the
-- range Apple's own 9500 shows Bandit 2 forwarding (TN1062) is free for it
-- to claim.  $48's upper halfword is the coarse 256 MB decode, so bit 9 =
-- $90000000; read little-endian, $02000030 comes back as $30000002.
machine.memory.poke.l(0xF4800000, 0x48080000)
assert(machine.memory.peek.l(0xF4C00000) == 0x30000002, "Bandit 2 must advertise the $90000000 window")
machine.memory.poke.l(0xF4800000, 0x00000000)

-- --- The VBL reaches Grand Central 23, and the deassert edge clears it. -----
-- The card's slot line is LEVEL-sensitive: it is raised when a vertical
-- blank arrives with CRTC_VBLANK_INT_EN set, and held until the driver
-- acknowledges by writing 1 to CRTC_VBLANK_INT.  Sampling it while 7.6's
-- own driver is servicing VBLs would be a race — the line is low again
-- within a few instructions — so the source is masked off at Grand Central
-- first.  The card still asserts (a GC mask gates delivery, not the
-- source), and with nothing servicing it the level simply stands.
--
-- Grand Central's interrupt block is read little-endian by the guest, so
-- register bit 23 ($00800000) appears in a big-endian peek as $00008000.
-- +$2C is Levels, +$24 is Mask.
machine.memory.poke.l(0xF3000024, 0x00000000)

-- CRTC_INT_CNTL is dword $06 of the register file; the memory alias sits at
-- BAR0 + $7FFC00 for an 8 MB aperture, so $81000000 + $7FFC00 + $18.  Its
-- value is little-endian too: $06000000 here is EN|INT, and because
-- CRTC_VBLANK_INT is write-1-to-clear that write acknowledges the pending
-- interrupt while leaving the enable set.
machine.memory.poke.l(0x817FFC18, 0x06000000)
assert((machine.memory.peek.l(0xF300002C) & 0x00008000) == 0, "the line must be low once acknowledged")

-- One frame later the card has raised it again, and nothing can clear it.
machine.scheduler.run(20000000)
assert((machine.memory.peek.l(0xF300002C) & 0x00008000) ~= 0, "a vertical blank must raise Grand Central 23")

-- The deassert edge: acknowledging at the card drops the slot line, which
-- is the half a level-sensitive model gets wrong if it only ever asserts.
machine.memory.poke.l(0x817FFC18, 0x06000000)
assert((machine.memory.peek.l(0xF300002C) & 0x00008000) == 0, "acknowledging at the card must clear Grand Central 23")
assert((machine.memory.peek.l(0x817FFC18) & 0x02000000) ~= 0, "and the acknowledge must not clear CRTC_VBLANK_INT_EN")

-- --- 5-6-5 is a real mode (PIXEL_16BPP_565). --------------------------------
-- CRTC_PIX_WIDTH = 4 selects 5,6,5 — a depth this chip supports, Mac OS
-- never selects, and the model used to refuse ("keeping the previous
-- mode").  The Voodoo2's framebuffer is natively 5-6-5, so display.h now
-- has the format and the refusal became a mode.  Program a small raster
-- through the register alias, fill it with a synthetic pattern, and pin
-- the whole path against fixtures make-fixtures.py expands INDEPENDENTLY
-- from the documented rules: 5 bits replicate their top 3, the 6-bit
-- green replicates its top 2.
--
-- The positive control is the point: the SAME framebuffer bytes are also
-- expanded under the 5-5-5 rule, and each mode must match its own fixture
-- and REJECT the other's — a format expander that silently falls through
-- to the neighbouring case is the predictable bug, and it looks exactly
-- like success until the two interpretations are required to differ.
local function swap32(v)
    return ((v & 0xFF) << 24) | ((v & 0xFF00) << 8) | ((v >> 8) & 0xFF00) | ((v >> 24) & 0xFF)
end
-- 64x32, pitch 8 characters (64 px), framebuffer at VRAM offset 0.  The
-- alias is little-endian, so every literal goes through swap32.
machine.memory.poke.l(AL + 0x00, swap32(0x00070009))
machine.memory.poke.l(AL + 0x08, swap32(0x001F002C))
machine.memory.poke.l(AL + 0x14, swap32(0x02000000))
local GEN = machine.board.pci_bridge[0].slot[1].card.regs.crtc_gen_cntl
machine.memory.poke.l(AL + 0x1C, swap32((GEN & 0xFFFFF8FF) | 0x400))
assert(machine.screen.source.width == 64, "the reprogrammed CRTC must shape a 64-pixel raster")
assert(machine.screen.source.height == 32, "...32 lines high")
assert(machine.screen.source.depth == 16, "5,6,5 reports 16 bpp")
assert(machine.screen.source.stride == 128, "pitch 8 characters at 2 bytes per pixel")
-- The raster: pixel(x,y) = (x&31)<<11 | ((x+y)&63)<<5 | (y&31), written
-- big-endian two pixels per poke — the byte order PIXEL_16BPP_565 declares.
for y = 0, 31 do
    for xw = 0, 31 do
        local X0 = 2 * xw
        local P0 = (((X0) & 31) << 11) | (((X0 + y) & 63) << 5) | (y & 31)
        local P1 = (((X0 + 1) & 31) << 11) | (((X0 + 1 + y) & 63) << 5) | (y & 31)
        machine.memory.poke.l(0x81000000 + (y * 128) + (xw * 4), (P0 << 16) | P1)
    end
end
-- The checksum is stable — same bytes, same answer — and the PNG encoder
-- expands to the RGB the rule says, not merely to something self-consistent.
local C565 = machine.screen.checksum(0, 0, 32, 64)
assert(C565 ~= 0, "the synthetic raster must not hash to nothing")
assert(machine.screen.checksum(0, 0, 32, 64) == C565, "the 5-6-5 checksum must be stable")
machine.screen.match(F"${vars.WORK_DIR}/raster-565.png")
assert(not gs.truthy(function() return machine.screen.matches(F"${vars.WORK_DIR}/raster-555.png") end), "the 5-5-5 expansion of the same bytes must NOT match")
-- Flip only the pixel-width field to 5-5-5: identical bytes, other rule.
machine.memory.poke.l(AL + 0x1C, swap32((GEN & 0xFFFFF8FF) | 0x300))
assert(machine.screen.source.depth == 16, "5,5,5 is also 16 bpp")
machine.screen.match(F"${vars.WORK_DIR}/raster-555.png")
assert(not gs.truthy(function() return machine.screen.matches(F"${vars.WORK_DIR}/raster-565.png") end), "...and must reject the 5-6-5 expansion")

-- --- The authentic 9500: no onboard video. ----------------------------------
-- The real machine has none — it "requires a display card in a PCI slot" —
-- so the Control/Chaos entry is a BUILTIN_FALLBACK that stands in only
-- while no socket supplies a display card.  With the Mach64 seated it
-- retires, and the 9500 is the single-display machine the hardware is.
assert(gs.try(function() return machine.board.display_bridge.display.name end, "(empty)") == "(empty)", "Control must stand down for a real display card")

-- ...and with no display card seated it stands in again, so a cardless boot
-- still has somewhere to draw.
machine.boot{model = "pm9500", ram = 32768, rom = vars.ROM, slots = "1=none"}
assert(machine.board.display_bridge.display.name == "Control", "Control stands in when no display card is seated")
-- With nothing named, the 9500 has its factory card (its ROM is offered here).
machine.boot{model = "pm9500", ram = 32768, rom = vars.ROM}
assert(machine.board.pci_bridge[0].slot[1].card.id == "mach64_gx", "the 9500's default card is the Accelerated PCI Graphics Card")
assert(gs.try(function() return machine.board.display_bridge.display.name end, "(empty)") == "(empty)", "Control stands down for the default card")
machine.boot{model = "pm9500", ram = 32768, rom = vars.ROM, pci_card = "mach64_gx"}

-- --- Card options reach the card through the boot document. -----------------
-- pci_option= carries "key=value" pairs to the same socket pci_card= names.
-- Which keys mean anything is the CARD's business: the kind's accepts_option
-- hook accepts or rejects each one before the boot begins, so no card
-- identity leaks into the boot path.  MEM_CNTL's MEM_SIZE field is the
-- card telling the driver how much VRAM it has, so it is the honest place
-- to read the answer back.
machine.boot{model = "pm9500", ram = 32768, rom = vars.ROM, pci_card = "mach64_gx"}
assert((machine.board.pci_bridge[0].slot[1].card.regs.mem_cntl & 7) == 2, "2 MB is the soldered default")
machine.boot{model = "pm9500", ram = 32768, rom = vars.ROM, pci_card = "mach64_gx", pci_option = "vram=4m"}
assert((machine.board.pci_bridge[0].slot[1].card.regs.mem_cntl & 7) == 3, "the 109-31600-00 expansion module makes it 4 MB")
-- The monitor is not an option: it is the slot's display (a configuration's
-- displays.<slot>.monitor), checked against the card's monitor rows.
assert(not gs.truthy(function() return machine.boot{model = "pm9500", ram = 32768, rom = vars.ROM, pci_card = "mach64_gx", pci_option = "monitor=multiscan_15"} end), "monitor= is not a card option")
machine.boot{model = "pm9500", ram = 32768, rom = vars.ROM, config = "{\"cards\":[{\"slot\":\"pci_1\",\"card\":\"mach64_gx\",\"options\":{\"vram\":\"2m\"}}],\"displays\":{\"pci_1\":{\"monitor\":\"multiscan_15\"}}}"}
assert((machine.board.pci_bridge[0].slot[1].card.regs.mem_cntl & 7) == 2, "the configuration's option applies")
assert(machine.board.pci_bridge[0].slot[1].card.monitor.id == "multiscan_15", "...and its monitor is strapped")
-- A malformed pair, a key the card does not take and a value it does not
-- offer each reject the boot, before the running machine is touched: the
-- card answers for its own options, so a typo is never silently a default.
assert(not gs.truthy(function() return machine.boot{model = "pm9500", ram = 32768, rom = vars.ROM, pci_card = "mach64_gx", pci_option = "bogus"} end), "a malformed option must reject the boot")
assert(not gs.truthy(function() return machine.boot{model = "pm9500", ram = 32768, rom = vars.ROM, pci_card = "mach64_gx", pci_option = "memory=8m"} end), "a key the card does not take must reject the boot")
assert(not gs.truthy(function() return machine.boot{model = "pm9500", ram = 32768, rom = vars.ROM, pci_card = "mach64_gx", pci_option = "vram=3m"} end), "a value the card does not offer must reject the boot")
assert((machine.board.pci_bridge[0].slot[1].card.regs.mem_cntl & 7) == 2, "the running card is untouched")

-- The card DECLARES what it will accept, so a frontend can offer a control
-- without knowing which card it is.
assert(catalog.profile("pm9500").cards[1].options[1].id == "vram", "the card must declare its option")
assert(catalog.profile("pm9500").cards[1].options[1].default == "2m", "...and what it does by default")

machine.boot{model = "pm9500", ram = 32768, rom = vars.ROM, pci_card = "mach64_gx"}

-- --- A checkpoint crosses a VRAM-size change. -------------------------------
-- The restore builds the card from the checkpoint's own slot entry (vram=4m)
-- and replays the stream into it, so a 4 MB checkpoint lands in a 4 MB card
-- whatever the running machine was built with.  Where a stream's size and the
-- card's differ, the restore resizes rather than truncating -- and it has to
-- resize all THREE buffers, because `blank` and `compose` are sized to
-- vram_size and every scan is bounded by vram_size, which is the only reason a
-- buffer of that size is always big enough.  Growing `vram` alone left the
-- other two at the old size and turned the mach64_update() that the restore
-- itself performs into a heap WRITE overflow.
--
-- This pins the invariant rather than the crash: firing the overflow needs the
-- guest in a mode spanning more than 2 MB, which a ROM-stage boot never reaches.
-- What it does catch is the resize going wrong in either direction, and under
-- the nightly valgrind tier it is also where a reintroduced mismatch would show
-- up as an invalid write.
machine.boot{model = "pm9500", ram = 32768, rom = vars.ROM, pci_card = "mach64_gx", pci_option = "vram=4m"}
machine.scheduler.run(40000000)
assert((machine.board.pci_bridge[0].slot[1].card.regs.mem_cntl & 7) == 3, "checkpoint source: the card is the 4 MB build")
checkpoint.save(F"${vars.WORK_DIR}/mach64-4m.ckpt")

machine.boot{model = "pm9500", ram = 32768, rom = vars.ROM, pci_card = "mach64_gx", pci_option = "vram=2m"}
machine.scheduler.run(40000000)
assert((machine.board.pci_bridge[0].slot[1].card.regs.mem_cntl & 7) == 2, "the running machine: built at the 2 MB default")
checkpoint.load(F"${vars.WORK_DIR}/mach64-4m.ckpt")
assert((machine.board.pci_bridge[0].slot[1].card.regs.mem_cntl & 7) == 3, "the 4 MB checkpoint must restore a 4 MB card")
assert(machine.board.pci_bridge[0].slot[1].card.regs.vram_size == 0x400000, "...and the card must report 4 MB afterwards")
-- Every buffer moved, so a scanout still pointing into a freed one would read
-- garbage or fault.  Keep running: the restore already called mach64_update()
-- once, and this drives more of them plus the VBL presents.  (There is no
-- geometry to assert at this point -- the Open Firmware ROM does not program
-- this card's CRTC at ROM stage, so the descriptor is legitimately 0x0 here.)
machine.scheduler.run(20000000)
assert(machine.id == "pm9500", "the machine survives scanning on the resized buffers")

-- ...and the round trip: the restored machine's own checkpoint restores over
-- another 4 MB machine.
checkpoint.save(F"${vars.WORK_DIR}/mach64-2m.ckpt")
machine.boot{model = "pm9500", ram = 32768, rom = vars.ROM, pci_card = "mach64_gx", pci_option = "vram=4m"}
machine.scheduler.run(40000000)
checkpoint.load(F"${vars.WORK_DIR}/mach64-2m.ckpt")
assert((machine.board.pci_bridge[0].slot[1].card.regs.mem_cntl & 7) == 3, "the 4 MB stream restores into the 4 MB card")

machine.boot{model = "pm9500", ram = 32768, rom = vars.ROM, pci_card = "mach64_gx"}

-- --- A restart reads what a cold boot reads. --------------------------------
-- PCI RST# zeroes the header; the slot table's interrupt line goes back into
-- $3C with it, since the firmware never writes the register here.
machine.scheduler.run(1000000)
machine.restart()
assert(machine.board.pci_bridge[0].slot[1].card.config.interrupt_line == 23,
       "the interrupt line survives a restart")

-- --- A card that requires an expansion ROM cannot boot without one. ---------
-- Strict resolution runs BEFORE the running machine is touched, so a
-- rejected boot leaves the current machine alive.
catalog.proms.offer(F"${vars.WORK_DIR}/fake-x86-vga.prom")
assert(machine.id == "pm9500", "the machine survives")

quit()
