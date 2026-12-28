-- The beige G3's on-board ATI Rage Pro (`grackle.display`, "slot" F1) is
-- ticked by the machine's VBL, as the slot cards are, and its register-
-- visible beam is framed by that VBL (docs/internals/core/peripherals/pci.md
-- §3.2.2): when the VBL latches CRTC_VBLANK_INT, the current line is the
-- first line of the vertical blank.  A device no VBL ticks never latches.
-- The steps are 200 instructions, under a scan line (a frame is about
-- 22,000 of them).
--
-- Grackle's config ports and the Rage Pro's registers are little-endian
-- and peek/poke are raw big-endian views, so every word is byte-swapped.

local function swap32(v)
    return ((v & 0xFF) << 24) | ((v & 0xFF00) << 8) | ((v >> 8) & 0xFF00) | ((v >> 24) & 0xFF)
end

local rp = machine.board.grackle.display
assert(rp.name == "ATI 3D Rage Pro", "the on-board display is the Rage Pro")

-- Open Firmware sizes and assigns the Rage Pro's BARs and programs its CRTC.
machine.scheduler.run(1400000000)

-- BAR2 (device 18, register $18): the register aperture, block 0 at +$400.
machine.memory.poke.l(0xFEC00000, swap32(0x80000000 | (18 << 11) | 0x18))
local bar2 = swap32(machine.memory.peek.l(0xFEE00000)) & 0xFFFFF000
machine.memory.poke.l(0xFEC00000, 0)
assert(bar2 ~= 0, "Open Firmware must assign the Rage Pro's BAR2")
local CRTC_INT_CNTL = bar2 + 0x400 + 6 * 4

local DW_CRTC_V_TOTAL_DISP, DW_CRTC_VLINE_CRNT_VLINE, DW_CRTC_INT_CNTL = 2, 4, 6
local VBLANK, VBLANK_INT_EN, VBLANK_INT = 0x01, 0x02, 0x04
local vtd = rp.regs.read(DW_CRTC_V_TOTAL_DISP)
local vtotal = (vtd & 0x7FF) + 1
local vdisp = ((vtd >> 16) & 0x7FF) + 1
assert(vdisp > 1 and vdisp < vtotal, string.format("the CRTC is programmed (V_TOTAL_DISP $%08X)", vtd))

-- Each VBL in turn: arm the latch (acknowledging the last), step until it
-- sets, and read the beam there.
for frame = 1, 4 do
    machine.memory.poke.l(CRTC_INT_CNTL, swap32(VBLANK_INT_EN | VBLANK_INT))
    local steps = 0
    while (rp.regs.read(DW_CRTC_INT_CNTL) & VBLANK_INT) == 0 do
        steps = steps + 1
        assert(steps < 60000, "the Rage Pro's VBL never latched: no VBL ticks it")
        machine.scheduler.run(200)
    end
    local cntl = rp.regs.read(DW_CRTC_INT_CNTL)
    local line = (rp.regs.read(DW_CRTC_VLINE_CRNT_VLINE) >> 16) & 0x7FF
    echo(string.format("g3-ragepro-beam: VBL %d after %d steps: line %d (blank %d..%d)", frame, steps, line, vdisp,
        vtotal - 1))
    assert((cntl & VBLANK) ~= 0, "at the VBL the beam is in the vertical blank")
    assert(line >= vdisp and line <= vdisp + 2,
        string.format("at the VBL the beam reads the blank's first line %d, not %d", vdisp, line))
end
machine.memory.poke.l(CRTC_INT_CNTL, swap32(VBLANK_INT))

echo("g3-ragepro-beam: the Rage Pro's beam is framed by its VBL")
quit()
