-- Integration test: IIcx + Macintosh Display Card 24AC NuBus display card
--
-- The card is a framebuffer + CLUT + VBL display card plus a hardware
-- QuickDraw fill/raster accelerator.  This test exercises both halves on the
-- IIcx with the genuine display-card-24ac-d8daab87.vrom, plus the
-- object-model surface and the 8-bpp colour desktop.
--
-- Slot-space layout (slot $9 -> base 0xF9000000), from the card's hardware
-- behaviour + the vrom-driver RE:
--   0xF9000000          passive framebuffer VRAM (flat aperture)
--   0xF93FE000          engine operand aperture (latched 32-bit operand)
--   0xF9400000..0xF97FFFFF  engine active-bank alias (transforming writes)
--   0xF97FE000          operand-commit window (active alias of the aperture)
--   0xF9D00402 / 0xF9D40402 / 0xF9D40403  STATUS / CONFIG / CONTROL
--   0xF9D80001          MODE (bits 7-5 = pixel-depth code) — set by the driver
--   0xF9FE0000          declaration ROM (128 KB, byte-lane-3 expanded)

-- =====================================================================
-- Part A — acceleration engine register/aperture decode (no OS boot).
--
-- The debug memory.poke/peek path dispatches to device callbacks, so we
-- can drive the engine exactly as the cdev would and check the
-- resulting VRAM against hand-computed values.  Every access names the
-- "physical" space: card registers are bus addresses, and once the ROM
-- has its MMU on, a logical $F9xxxxxx goes through its tables (in 24-bit
-- mode they fold it elsewhere; no TT register maps slot space).  A fresh machine.boot
-- leaves the card at its 8 bpp power-on default.
-- =====================================================================
machine.boot{model = "iicx", ram = 8192, video_card = "display_card_24ac", rom = vars.ROM}
assert(machine.id == "iicx", "machine.id != iicx")

-- Card present + engine status: STATUS[2:0] = depth code 2 (8 bpp power-on
-- default — vrom RE depth ladder), STATUS[3] = class bit (large-VRAM) → low
-- nibble 0x0A.  CONFIG[0] = geometry variant.
assert((machine.memory.peek.b(0xF9D00402, "physical") & 0x0F) == 0x0A, "STATUS low nibble != 0x0A (card absent / wrong depth)")
assert(machine.memory.peek.b(0xF9D40402, "physical") == 0x01, "CONFIG (geometry variant) != 0x01")

-- --- Fill: load a 4-byte pattern operand, commit, then run-length fill ---
-- CONTROL=$01 (fill); operand=$AABBCCDD; commit ($4 written twice through
-- the aperture's +0x400000 alias); then write the run length (16) through
-- the active bank at dest 0 → 16 bytes filled with the operand pattern.
machine.memory.poke.b(0xF9D40403, 0x01, "physical")
machine.memory.poke.l(0xF93FE000, 0xAABBCCDD, "physical")
machine.memory.poke.l(0xF97FE000, 0x04, "physical")
machine.memory.poke.l(0xF97FE000, 0x04, "physical")
assert(machine.memory.peek.l(0xF93FE000, "physical") == 0xAABBCCDD, "operand aperture read-back mismatch")
machine.memory.poke.l(0xF9400000, 0x10, "physical")
assert(machine.memory.peek.l(0xF9000000, "physical") == 0xAABBCCDD, "fill: word 0 not operand pattern")
assert(machine.memory.peek.l(0xF900000C, "physical") == 0xAABBCCDD, "fill: word 3 not operand pattern")
assert(machine.memory.peek.l(0xF9000010, "physical") == 0x00000000, "fill: overran the 16-byte run")

-- --- Solid fill at a non-zero destination (operand = colour ×4) ---
machine.memory.poke.l(0xF93FE000, 0xCCCCCCCC, "physical")
machine.memory.poke.l(0xF97FE000, 0x04, "physical")
machine.memory.poke.l(0xF9401000, 0x08, "physical")
assert(machine.memory.peek.l(0xF9001000, "physical") == 0xCCCCCCCC, "solid fill: word 0")
assert(machine.memory.peek.l(0xF9001004, "physical") == 0xCCCCCCCC, "solid fill: word 1")
assert(machine.memory.peek.l(0xF9001008, "physical") == 0x00000000, "solid fill: overran the 8-byte run")

-- --- Block copy (CONTROL=$7F): VRAM→VRAM via the two-write handshake ---
-- The driver (ScrollRect / CopyBits) latches a SOURCE with a no-flag write to
-- the active alias, then triggers the copy with a bit-30-flagged write to the
-- DEST.  (NOT "the written longword is the source pixels" — that older model
-- stored the command words as pixels and tore scrolled windows.)  Seed source
-- pixels at 0x200, copy 8 bytes to 0x4000.
machine.memory.poke.l(0xF9000200, 0x11223344, "physical")
machine.memory.poke.l(0xF9000204, 0x55667788, "physical")
machine.memory.poke.b(0xF9D40403, 0x7F, "physical")
machine.memory.poke.l(0xF9400200, 0x00000008, "physical")
machine.memory.poke.l(0xF9404000, 0x40000008, "physical")
assert(machine.memory.peek.l(0xF9004000, "physical") == 0x11223344, "block copy: long 0")
assert(machine.memory.peek.l(0xF9004004, "physical") == 0x55667788, "block copy: long 1")
assert(machine.memory.peek.l(0xF9004008, "physical") == 0x00000000, "block copy: overran the 8-byte run")
-- A no-flag write only latches — it must NOT store its value as pixels.
assert(machine.memory.peek.l(0xF9000200, "physical") == 0x11223344, "source-latch write must not corrupt VRAM")
-- Reading the active-bank alias returns the underlying passive VRAM.
assert(machine.memory.peek.l(0xF9404000, "physical") == 0x11223344, "active-bank alias read != passive VRAM")

-- --- Backward copy (bit 31): the latch and each execute name the LAST
-- longword of the run, and the source pointer steps down (errata E11).  The
-- driver splits a copy across an 8 KB bank boundary into two executes from
-- one latch: 16 bytes from 0x300 to 0x6000, as 8 + 8.
for i = 0, 3 do machine.memory.poke.l(0xF9000300 + 4 * i, 0xA0A0A0A0 + i, "physical") end
machine.memory.poke.l(0xF9400300 + 12, 0x00000010, "physical")   -- latch: src's last longword
machine.memory.poke.l(0xF9406000 + 12, 0xC0000008, "physical")   -- execute: the upper 8 bytes
machine.memory.poke.l(0xF9406000 + 4, 0xC0000008, "physical")    -- execute: the lower 8, source stepped down
for i = 0, 3 do
    assert(machine.memory.peek.l(0xF9006000 + 4 * i, "physical") == 0xA0A0A0A0 + i, F"backward copy: long ${i}")
end
assert(machine.memory.peek.l(0xF9005FFC, "physical") == 0, "backward copy: wrote below the run")
assert(machine.memory.peek.l(0xF9006010, "physical") == 0, "backward copy: wrote above the run")

-- --- 1152x870 at 32 bpp: the raster ($3D2C00 bytes) runs above $380000, and
-- an engine fill there is a fill, not an aperture command. ---
machine.boot{model = "iicx", ram = 8192, video_card = "display_card_24ac", video_mode = "rgb_1152x870_32bpp", rom = vars.ROM}
assert(machine.screen.source.width == 1152 and machine.screen.source.depth == 32, "1152x870x32 power-on geometry")
machine.memory.poke.b(0xF9D40403, 0x01, "physical")
machine.memory.poke.l(0xF93FE000, 0x00123456, "physical")
machine.memory.poke.l(0xF97FE000, 0x04, "physical")
machine.memory.poke.l(0xF97A0000, 0x40000008, "physical")
assert(machine.memory.peek.l(0xF93A0000, "physical") == 0x00123456, "fill above $380000 in the 32 bpp raster did not land")
assert(machine.memory.peek.l(0xF93A0004, "physical") == 0x00123456, "fill above $380000: word 1")
machine.boot{model = "iicx", ram = 8192, video_card = "display_card_24ac", rom = vars.ROM} -- Part C's power-on default

-- =====================================================================
-- Part C — engine-vs-fallback oracle + object model.
--
-- The accelerator's result must equal what the driver's own software
-- fallback (plain CPU framebuffer writes) would produce.  We drive the
-- SAME pattern fill two ways and assert the bytes are identical:
--   * region E — the engine fills it (engine.enabled = true), and
--   * region F — with the engine force-disabled (engine.enabled = false,
--     the object-model gate), the active-bank alias degrades to
--     plain VRAM, so writing the operand longwords there IS the CPU path.
-- Both regions are 4-byte aligned and share the operand, so a correct
-- engine fill is byte-identical to the CPU fill.
-- =====================================================================
-- Engine ON, fill mode; operand $A1B2C3D4; commit (×2); fill 16 bytes at
-- dest 0x3000 (region E) through the active-bank alias.
machine.nubus.slot[9].card.engine.enabled = true
machine.memory.poke.b(0xF9D40403, 0x01, "physical")
machine.memory.poke.l(0xF93FE000, 0xA1B2C3D4, "physical")
machine.memory.poke.l(0xF97FE000, 0x04, "physical")
machine.memory.poke.l(0xF97FE000, 0x04, "physical")
machine.memory.poke.l(0xF9403000, 0x10, "physical")

-- Force the software fallback: with the engine off, the active bank is plain
-- VRAM — write the same operand longwords directly (the CPU path, region F).
machine.nubus.slot[9].card.engine.enabled = false
machine.memory.poke.l(0xF9403040, 0xA1B2C3D4, "physical")
machine.memory.poke.l(0xF9403044, 0xA1B2C3D4, "physical")
machine.memory.poke.l(0xF9403048, 0xA1B2C3D4, "physical")
machine.memory.poke.l(0xF940304C, 0xA1B2C3D4, "physical")
machine.nubus.slot[9].card.engine.enabled = true

-- Engine fill (region E) must equal the CPU fill (region F), byte for byte.
assert(machine.memory.peek.l(0xF9003000, "physical") == machine.memory.peek.l(0xF9003040, "physical"), "oracle: engine fill != CPU fallback (long 0)")
assert(machine.memory.peek.l(0xF9003004, "physical") == machine.memory.peek.l(0xF9003044, "physical"), "oracle: engine fill != CPU fallback (long 1)")
assert(machine.memory.peek.l(0xF900300C, "physical") == machine.memory.peek.l(0xF900304C, "physical"), "oracle: engine fill != CPU fallback (long 3)")
assert(machine.memory.peek.l(0xF9003000, "physical") == 0xA1B2C3D4, "oracle: engine fill pattern wrong")

-- Pattern rows at 16 and 32 bpp (E5-10): the cdev writes CONTROL $03 / $07
-- (the row's length in longs minus one) and selects a 16- or 32-byte row
-- (8 pixels).  The phase is the run's: the driver stages the row rotated to
-- the run's first long, and a run split in two executes continues where
-- the first part stopped.  So a run that starts off a multiple of the row
-- length still lays the row from its first byte.
for _, row in ipairs({{control = 0x07, len = 32, dest = 0x3104}, {control = 0x03, len = 16, dest = 0x3204}}) do
    machine.memory.poke.b(0xF9D40403, row.control, "physical")
    for i = 0, row.len - 4, 4 do
        machine.memory.poke.l(0xF93FE000 + i, 0x10203040 + i * 0x01010101, "physical")
    end
    machine.memory.poke.l(0xF97FE000, row.len, "physical") -- the row select
    machine.memory.poke.l(0xF9400000 + row.dest, 0x40000000 | 12, "physical") -- the run, in two executes
    machine.memory.poke.l(0xF9400000 + row.dest + 12, 0x40000000 | (row.len + 4), "physical")
    for i = 0, row.len - 4, 4 do
        local want = 0x10203040 + i * 0x01010101
        assert(machine.memory.peek.l(0xF9000000 + row.dest + i, "physical") == want,
            F"${row.len}-byte row: long ${i // 4} of the run is not the row's")
    end
    -- ...and the run's last long is the row's first again
    assert(machine.memory.peek.l(0xF9000000 + row.dest + row.len, "physical") == 0x10203040,
        F"${row.len}-byte row: the run does not wrap to the row's start")
end
machine.memory.poke.b(0xF9D40403, 0x01, "physical")

-- Object-model surface: the populated slot projects a card
-- node with framebuffer / declrom / clut / mode / engine children.
assert(machine.nubus.slot[9].number == 0x9, "object model: slot[9].number")
assert(machine.nubus.slot[9].card.name == "Macintosh Display Card 24AC", "object model: card.name")
assert(machine.nubus.slot[9].card.framebuffer.base == 0xF9000000, "object model: framebuffer.base")
assert(machine.nubus.slot[9].card.framebuffer.depth == 8, "object model: framebuffer.depth (8bpp power-on)")
assert(machine.nubus.slot[9].card.declrom.size == 0x20000, "object model: declrom.size (128 KB)")
assert(machine.nubus.slot[9].card.declrom.present == true, "object model: declrom.present")
assert(machine.nubus.slot[9].card.clut.len == 256, "object model: clut.len")
assert(machine.nubus.slot[9].card.engine.enabled == true, "object model: engine.enabled")
-- screen.source is a reference edge to the active card's framebuffer node.
assert(machine.screen.source.depth == 8, "object model: screen.source → framebuffer")

-- =====================================================================
-- Part B — full boot to an 8-bpp COLOUR Finder desktop.  Cold-boot
-- System 7.0.1 on the IIcx with the display_card_24ac card; the vrom's PrimaryInit
-- senses the 640×480 multisync monitor (sRsrc id $6B = primary sense 6 +
-- extended-sense $03), passes its board self-test (so the DRVR Open
-- succeeds), and the OS builds a real GDevice.
--
-- The depth is selected the production way — `machine.nubus.video_mode =
-- "rgb_640x480_8bpp"` before boot.  The card's init resolves that against its
-- monitor catalog, reports the 640×480 monitor on the sense lines, and seeds a
-- COMPLETE valid PRAM (the 'NuMc' signature + PRAMInitTbl boot-device defaults
-- + the slot sPRAMRec with savedMode $82) — the same mechanism the new-machine
-- dialog uses to set a graphics mode (and, for a SCSI config, boot the HD) in
-- one shot.  The driver then writes MODE depth bits $40 (= 8 bpp) and loads a
-- 256-entry CLUT; the Finder paints its menu bar, the boot floppy ("Disk Tool")
-- and the Trash in colour; we match that frame pixel-exact.
--
-- Boot budget: 121.5M, straight to the stable Finder window (the machine's
-- PRAM skips the boot-drive discovery wait that a $017A Cmd-Shift-Power poke
-- used to short-circuit here).
-- =====================================================================
machine.boot{model = "iicx", ram = 8192, video_card = "display_card_24ac", video_mode = "rgb_640x480_8bpp", rom = vars.ROM}
machine.floppy.drive[0].insert("../../data/systems/System_7_0_1.image")
machine.scheduler.run(121500000)
assert(machine.screen.source.width == 640, "boot: screen width != 640")
assert(machine.screen.source.height == 480, "boot: screen height != 480")
-- The OS selected 8 bpp: MODE depth bits 7-5 == 0x40 (vrom RE depth ladder).
assert((machine.memory.peek.b(0xF9D80001, "physical") & 0xE0) == 0x40, "boot: MODE depth latch != 8 bpp")
assert(machine.rtc.pram.peek(0x48) == 0x82, "boot: savedMode (8bpp) rewritten by ROM")
-- The colour desktop is the card's framebuffer at 8 bpp.
assert(machine.nubus.slot[9].card.framebuffer.depth == 8, "boot: framebuffer not 8 bpp")
machine.screen.match("finder-640x480-8bpp.png")

quit()
