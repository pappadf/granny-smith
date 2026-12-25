-- Hardware-behaviour equalities for the paths draw.lua's host-setup rows
-- do not reach: the on-chip setup engine (strips, TMU broadcast, the
-- previous-value rule), the LFB write decode, the pipeline LFB buffer
-- select, fog, chroma-range modes and the Y-origin subtraction value.
-- Included by draw.lua; every expectation is the specification's
-- (cited per row), not a picture.

local function f32(x) return string.unpack("<I4", string.pack("<f", x)) end
-- A clean pipeline: colour writes only, no texture, fog, blend or LFB mode.
local function clean()
    vreg_wr(0x110, 0x200); vreg_wr(0x104, 0); vreg_wr(0x10C, 0)
    vreg_wr(0x108, 0);     vreg_wr(0x114, 0); vreg_wr(0x120, 3)
end
-- One setup-engine vertex (x, y, packed ARGB) followed by `cmd`
-- (sBeginTri $2A4 or sDrawTri $2A0).
local function vtx(x, y, argb, cmd)
    vreg_wr(0x264, f32(x)); vreg_wr(0x268, f32(y)); vreg_wr(0x26C, argb); vreg_wr(cmd, 0)
end

-- --- Strips: every triangle is drawn (V2 §5.69 p.76). ----------------------
-- The ping-pong sign inversion keeps CULLING consistent along a strip; it
-- is not the triangle's orientation.  A four-vertex strip over a 16x16
-- square, no culling: both triangles, 120 + 136 = 256 pixels.
clean(); vreg_wr(0x260, 0x00000001)
local p0 = stat(0x15C)
vtx(100, 100, 0xFFFFFFFF, 0x2A4); vtx(100, 116, 0xFFFFFFFF, 0x2A0); vtx(116, 100, 0xFFFFFFFF, 0x2A0)
vtx(116, 116, 0xFFFFFFFF, 0x2A0); idle3()
assert(stat(0x15C) == p0 + 256, "strip: the second (ping-ponged) triangle is drawn too")

-- --- Glide's point primitive lights exactly one pixel. ---------------------
-- The shipped library draws grDrawPoint(x, y) as a half-pixel triangle
-- anchored at the pixel centre: (fx+1, fy+1), (fx+1, fy+0.5),
-- (fx+0.5, fy+0.5).  It contains a sample point only under centre
-- sampling — exactly pixel (fx, fy).
clean(); vreg_wr(0x260, 0x00000001)
local pi0 = stat(0x14C)
vtx(11, 11, 0xFFFFFFFF, 0x2A4); vtx(11, 10.5, 0xFFFFFFFF, 0x2A0); vtx(10.5, 10.5, 0xFFFFFFFF, 0x2A0)
idle3()
assert(stat(0x14C) == pi0 + 1, "grDrawPoint: exactly one pixel enters the pipeline")
assert(px(10, 10) == 0xFFFF, "grDrawPoint: ...and it is the pixel whose centre the point names")

-- --- Parameters left out of sSetupMode keep their previous value. ----------
-- V2 §5.69: "otherwise the value is not passed down to the triangle, and
-- the previous value will be used".
clean(); vreg_wr(0x260, 0x00000001)
vtx(300, 100, 0xFFFF0000, 0x2A4); vtx(300, 116, 0xFFFF0000, 0x2A0); vtx(316, 100, 0xFFFF0000, 0x2A0)
vreg_wr(0x260, 0x00000000)
vtx(300, 200, 0xFFFF0000, 0x2A4); vtx(300, 216, 0xFFFF0000, 0x2A0); vtx(316, 200, 0xFFFF0000, 0x2A0)
idle3()
assert(px(302, 102) == 0xF800, "setup: RGB computed when its bit is set")
assert(px(302, 202) == 0xF800, "setup: RGB left out uses the previous triangle's value")

-- --- S0/T0 go to every TMU (V2 §5.73-5.74; packet 3, §11.3.6). -------------
-- TMU1 holds a 2x2 texture (LOD 7) whose texel (1,0) is red and (0,0)
-- black; TMU0 passes its chain input through.  The setup sends S0/T0
-- only: TMU1 must sample at S0 = 192 (texel 1 of LOD 7), not at zero.
clean()
vreg_wr(0x304 | 0x1000, 0x0000071C)            -- TMU1 tLOD: LOD 7 pinned, square
vreg_wr(0x300 | 0x1000, 0x00041A00)            -- TMU1: 5-6-5, c_local out
vreg_wr(0x30C | 0x1000, 0x00000000)
machine.memory.poke.l(BAR + 0xAE0000, swap32(0xF8000000))  -- TMU1 LOD 7 row 0: texel 0 black, 1 red
vreg_wr(0x304 | 0x800, 0x0000071C)
vreg_wr(0x300 | 0x800, 0x00000A00)             -- TMU0: c_other through (m = 0, factor 256)
vreg_wr(0x104, 0x08000001)                     -- texture on; c_other = texture
vreg_wr(0x260, 0x00000020)                     -- sSetupMode: S0/T0 only
local function stvtx(x, y, cmd)
    vreg_wr(0x264, f32(x)); vreg_wr(0x268, f32(y)); vreg_wr(0x28C, f32(192.0)); vreg_wr(0x290, f32(64.0)); vreg_wr(cmd, 0)
end
stvtx(400, 300, 0x2A4); stvtx(400, 316, 0x2A0); stvtx(416, 300, 0x2A0); idle3()
assert(px(402, 302) == 0xF800, "setup: TMU1 samples at the broadcast S0/T0")
vreg_wr(0x300 | 0x1000, 0x00000000); vreg_wr(0x300 | 0x800, 0x00000000); vreg_wr(0x104, 0)

-- --- Sub-pixel correction keeps all 32 bits of startZ (V2 §5.5). -----------
clean(); vreg_wr(0x104, 0x04000000)
vreg_wr(0x008, 0x328); vreg_wr(0x00C, 0x324); vreg_wr(0x010, 0x328); vreg_wr(0x014, 0x424)
vreg_wr(0x018, 0x428); vreg_wr(0x01C, 0x324); vreg_wr(0x02C, 0x0FFFF000)
vreg_wr(0x04C, 0); vreg_wr(0x06C, 0); vreg_wr(0x080, 0x80000000); idle3()
assert(vreg_rd(0x02C) == 0x0FFFF000, "sub-pixel correction: startZ (20.12) is not truncated to 24 bits")
vreg_wr(0x104, 0)

-- --- The LFB write decode (V2 §5.21 pp.53-56). -----------------------------
clean(); vreg_wr(0x114, 4 | (1 << 9))         -- format 4 (x888), lanes ABGR
machine.memory.poke.l(LFB + (300 << 12) + (10 << 2), swap32(0x00112233)); vreg_wr(0x114, 0)
assert(px(10, 300) == 0x3102, "LFB: format 4 honours the lane order (x-B-G-R)")
vreg_wr(0x114, 2 | (2 << 9))                   -- format 2 (1555), lanes RGBA
machine.memory.poke.w(LFB + (301 << 11) + (10 << 1), swap16(0xF800)); vreg_wr(0x114, 0)
assert(px(10, 301) == 0xF800, "LFB: 1-5-5-5 with lanes 2/3 is R 15:11, G 10:6, B 5:1, A 0")
vreg_wr(0x114, 5 | (1 << 11))                  -- format 5 (8888) with the word swap bit set
machine.memory.poke.l(LFB + (302 << 12) + (10 << 2), swap32(0x00FF0000)); vreg_wr(0x114, 0)
assert(px(10, 302) == 0xF800, "LFB: formats 4/5 are never word-swapped")

-- --- Pipeline LFB writes go to lfbMode's write buffer (V2 §5.21 p.51). -----
clean(); vreg_wr(0x114, (1 << 4) | (1 << 8))  -- write the BACK buffer, through the pipeline
machine.memory.poke.w(LFB + (310 << 11) + (10 << 1), swap16(0xFFFF)); idle3()
vreg_wr(0x114, 0); local front = px(10, 310)
vreg_wr(0x114, 1 << 6); local back = px(10, 310); vreg_wr(0x114, 0)
assert(back == 0xFFFF and front == 0x0000, "LFB: a pipelined write lands in lfbMode's buffer, not fbzMode's")

-- --- Table fog is monotonic in W (V2 p.42/p.48 diagrams). ------------------
-- Fog table alphas 4i+2 (deltas 0), white fog over black, five flat
-- triangles at decreasing 1/W: the fog must not decrease as W grows.
clean(); vreg_wr(0x12C, 0x00FFFFFF)
for n = 0, 31 do vreg_wr(0x160 + 4 * n, (((2 * n + 1) * 4 + 2) << 24) | (((2 * n) * 4 + 2) << 8)) end
vreg_wr(0x108, 1)
local function wtri(x, oow)
    vreg_wr(0x008, x * 16); vreg_wr(0x00C, 400 * 16); vreg_wr(0x010, x * 16); vreg_wr(0x014, 416 * 16)
    vreg_wr(0x018, (x + 16) * 16); vreg_wr(0x01C, 400 * 16)
    for _, r in ipairs({0x020, 0x024, 0x028, 0x040, 0x044, 0x048, 0x060, 0x064, 0x068, 0x05C, 0x07C}) do
        vreg_wr(r, 0)
    end
    vreg_wr(0x03C, math.floor(oow * 1073741824)); vreg_wr(0x080, 0x80000000); idle3()
    return (px(x + 2, 402) >> 5) & 0x3F
end
local prev = -1
for i, oow in ipairs({0.95, 0.80, 0.65, 0.55, 0.45}) do
    local g = wtri(100 + 20 * i, oow)
    assert(g >= prev, F"fog: monotonic in W (step ${i}: green ${g} after ${prev})")
    prev = g
end
vreg_wr(0x108, 0)

-- --- Chroma-range modes (V2 §5.29 p.60). -----------------------------------
-- Glide's TMU clock calibration programs key = range = the colour, with
-- every channel EXCLUSIVE and union: an exclusive channel prohibits only
-- colours outside [v, v], so the colour itself passes.
clean(); vreg_wr(0x110, 0x202)                -- chroma test on, colour writes
vreg_wr(0x134, 0x0055AA55); vreg_wr(0x138, 0x1F55AA55)
tri1_vertices()
vreg_wr(0x020, 0x00055000); vreg_wr(0x024, 0x000AA000); vreg_wr(0x028, 0x00055000)
for _, r in ipairs({0x040, 0x044, 0x048, 0x060, 0x064, 0x068}) do vreg_wr(r, 0) end
local cf0, po0 = stat(0x150), stat(0x15C)
vreg_wr(0x080, 0x80000000); idle3()
assert(stat(0x150) == cf0, "chroma range: exclusive channels in union pass the key colour")
assert(stat(0x15C) == po0 + 120, "chroma range: ...and every pixel was written")
vreg_wr(0x138, 0x1055AA55)                     -- inclusive, intersection: the key colour is blocked
vreg_wr(0x080, 0x80000000); idle3()
assert(stat(0x150) == cf0 + 120, "chroma range: inclusive channels in intersection block it")
vreg_wr(0x138, 0); vreg_wr(0x134, 0)

-- --- The Y-origin flip subtracts fbiInit3[31:22] (V2 §5.55 p.70). ----------
clean()
local fbi3 = vreg_rd(0x21C)
vreg_wr(0x21C, (fbi3 & 0x003FFFFF) | (300 << 22))
vreg_wr(0x118, (10 << 16) | 20); vreg_wr(0x11C, (5 << 16) | 7)
vreg_wr(0x148, 0x00FF0000)
vreg_wr(0x110, 0x00020201)                     -- clip on, colour writes, bottom origin
vreg_wr(0x124, 0); idle3()
assert(px(10, 295) == 0xF800 and px(10, 294) == 0xF800, "Y origin: rows 5, 6 land on 300 - y")
assert(px(10, 296) == 0x0000, "Y origin: ...and no further")
vreg_wr(0x21C, fbi3)
clean()
