# ATI Rage 128 GL

The ATI Rage 128 GL as a retail Macintosh PCI display card — the Rage
Orion, Xclaim VR 128 and Nexus 128 — modelled in
[`src/core/peripherals/pci/cards/rage128.c`](../../../../../../src/core/peripherals/pci/cards/rage128.c)
(the card),
[`rage128_2d.c`](../../../../../../src/core/peripherals/pci/cards/rage128_2d.c)
(its 2D draw engine),
[`rage128_cce.c`](../../../../../../src/core/peripherals/pci/cards/rage128_cce.c)
(its Concurrent Command Engine) and
[`rage128_raster.c`](../../../../../../src/core/peripherals/pci/cards/rage128_raster.c)
(its 3D engine) and
[`rage128_gpu.c`](../../../../../../src/core/peripherals/pci/cards/rage128_gpu.c)
(the WebGPU takeover, §3), sharing
[`rage128_priv.h`](../../../../../../src/core/peripherals/pci/cards/rage128_priv.h).
The chip's hardware reference is
[`rage-128.md`](../../../../../reference/hardware/pci/cards/rage-128.md);
this page covers the emulator's model, what drove each choice, and what is
not modelled yet. Like the Mach64 GX, the card is driven by its **own**
firmware: Open Firmware runs the FCode in its expansion ROM to build the
node, and Mac OS loads the `.Display_Rage128` ndrv that ROM publishes. The
model answers registers and nothing else.

| | |
|---|---|
| **Card kind** | `rage128` (`card_class = "display"`, `requires_prom`); `rage128_webgpu`, the same card with WebGPU as its default rasteriser (`variant_of = "rage128"`) |
| **PCI ID** | `1002:5245` ("RE", Rage 128 GL PCI), class `$030000`, revision `$00` (the first silicon; the production A22 value is unknown and every guest read of it is logged) |
| **ROM** | the Xclaim VR 128's `113-57406-108` (FCode 1.69, node `ATY,Rage128v`; catalogue default) or the Nexus 128's `113-57502-103` (`ATY,Rage128n`); identities in [`expansion-rom.md`](../../../../../reference/hardware/pci/expansion-rom.md) |
| **BARs** | BAR0 64 MB prefetchable memory, BAR1 256 B I/O, BAR2 16 KB memory, ROM 128 KB |
| **Memory** | 16 MB (Rage Orion, Xclaim VR 128); `memory=32m` for the Nexus 128 |
| **Monitor** | the kind's monitor rows, picked as the configuration's `displays.<slot>.monitor`: `vga` (default: a VGA monitor answering DDC), `vga_noddc` (a VGA monitor without DDC), `13in_rgb`, `21in_rgb`, or `none` (no cable: every pad floats high) |
| **Rendering** | `raster=sw` (default, exact) or `raster=webgpu` (the host GPU, in a browser that has one); `gpu=auto` (default) or `gpu=always`, unadvertised |

## 1. Responsibilities & design

**Status.** Milestones 4b–4f of the Rage 128 work: the PCI face, the
four apertures and their byte-order swappers, the register file and its
config mirror, the PLL file, monitor sense and DDC, the palette, the CRTC
turned into a display descriptor at 8, 15/16 and 32 bpp, the hardware
cursor, and the VBLANK interrupt — enough for the card's ndrv to run
System 7.6 at every depth it offers — then the 2D draw engine, the
Concurrent Command Engine that feeds it packets, and the 3D engine the
CCE's vertex packets drive. Every engine runs to completion when started,
so `GUI_STAT`, `PM4_STAT`, `PC_GUI_CTLSTAT` and `PC_NGUI_CTLSTAT` report
idle.

**Driven by the FCode's needs.** The model was written against a decode of
the Xclaim FCode's probe and `open`, and three facts from that decode shaped
it:

- **Probe goes through the I/O BAR.** Before Open Firmware maps BAR0 and
  BAR2, the FCode maps BAR1 and reaches the *whole* register file through
  `MM_INDEX`/`MM_DATA` at I/O `$0`/`$4` — the clocks, the memory controller,
  sense, DDC and the mode set all happen there. The card's `reg` property
  does not list BAR1, but Open Firmware 1.0.5 and 2.4 both size and assign
  it, so it is a real BAR (not a strapped decode, as the Mach64's I/O was).
- **The sense path is chosen by a VSYNC loopback.** The FCode drives
  `CRTC_V_SYNC_STRT_WID` bit 23 (vertical-sync polarity) and watches
  `GPIO_MONID` pad 3 follow it. A VGA cable does not loop it back, so the
  FCode reads DDC and falls back to sense code `$717` (VGA, 640 × 480 at
  60 Hz); an Apple cable does, and only then are the three Apple sense
  lines read. The slot's monitor picks the cable: sense code 7 is a VGA
  cable, any other an Apple one.
- **`get-msecs` must advance.** The probe calibrates a busy loop and then
  waits about a second for DDC plus 32 ms steps for each clock; on the G3
  that is long enough that keystrokes typed during it are lost (the test
  waits for the probe's end, below).

## 2. Key types & files

- `rage128_t` — the card: the 2048-dword register file (`reg[]`,
  little-endian values as the chip holds them), the 64-entry PLL file, the
  AGP command and power-state latches, VRAM, the palette and its two
  auto-incrementing indices, the monitor, the EDID block and the DDC slave,
  and the scanout state.
- the monitor — one of the kind's rows (`r128_monitors`, `nubus_monitor_t`):
  a cable, whether it loops VSYNC back (Apple sense), whether an EDID
  EEPROM answers on it, and its sense straps in the Mach64 card's
  three-step extended model.
- `r128_ddc_t` — the bit-banged I²C slave.
- `r128_cce_t` — the CCE: the microcode RAM and its two address counters,
  and two packet streams being gathered (`main` for the ring and the PIO
  FIFO, `ind` for the indirect buffer, which a ring packet can call
  mid-stream).
- `scripts/rage128/rage128-regs.py` — the register name ↔ offset table the
  constants here are checked against.

## 3. Behaviour/algorithms

**Apertures.** One register file, four ways in:

| Face | Bytes | Order |
|---|---|---|
| BAR2 + 0 | register aperture 0, `$0000`–`$1FFF` | little-endian |
| BAR2 + 8 KB | register aperture 1 | little-endian, or host order with `CONFIG_CNTL.APER_REG_ENDIAN` |
| BAR1 | `$00`–`$FF` (the non-GUI block, incl. `MM_INDEX`/`MM_DATA`) | little-endian |
| `MM_INDEX`/`MM_DATA` | anything; `MM_INDEX` bit 31 (`MM_APER`) selects VRAM | little-endian |

The manual names one swap bit for "the register apertures" without saying
which; it is applied to aperture 1 only, the copy the manual says exists for
the Power Macintosh, so a little-endian driver on aperture 0 is never
disturbed. Byte and halfword accesses reach the lanes they address ("add 1,
2 or 3 to the address", RRG Table 2-2), carried into the register write as a
lane mask so side-effect registers know which lanes moved.

BAR0 is two 32 MB linear apertures over the same VRAM. Each has its own
swapper (`APER_0_ENDIAN`, `APER_1_ENDIAN`): 16 bpp swapping XORs a CPU byte
address with 1, 32 bpp swapping with 3, so a big-endian host's pixel store
lands as the little-endian pixel the CRTC scans. Beyond the memory size the
aperture is empty (reads `$FF`, writes dropped). The `CONFIG_APER_*` and
`CONFIG_REG_*` registers are computed from the assigned BARs: the low bit of
the aperture-1 and register-aperture-1 base fields is hardwired to one, so
the second copies sit at BAR0 + 32 MB and BAR2 + 8 KB.

**Configuration space.** The generic header plus: `AD_STEPPING` hardwired in
the command register, `MIN_GNT` 8, `INTERRUPT_LINE` resetting to `$FF`, and
the capability list at `$50` (AGP 1.0, then power management at `$5C`,
which terminates it). Registers `$F00`–`$FFF` are a read-only mirror of the
whole of it.

**PLL.** `CLOCK_CNTL_INDEX` bits 5:0 select a PLL register and bit 7
(`PLL_WR_EN`) gates writes; `CLOCK_CNTL_DATA`'s lanes reach the register's
bytes. The PPLL atomic-update bit 15 of `PPLL_REF_DIV` and `PPLL_DIV_0..3`
clears at once — the FCode polls it, for up to half a second, after every
divider write. No clock is derived from the dividers yet; the raster runs at
the host frame rate.

**Monitor sense and DDC.** `GPIO_MONID` is four open-drain pads against a
pull-up: a pad reads low when the card drives it (`EN=1, A=0`), when the
monitor's ties pull it, or (pad 1, SDA) when the DDC slave holds it. Pads
0/2/1 are Apple's SENSE0/1/2 (crosswise, because pads 2 and 1 are also DDC
SCL and SDA); pad 3 is the VSYNC loopback. The DDC slave is level-driven: it
detects START/STOP from SDA moving while SCL is high, samples on SCL's rising
edge, changes SDA only while SCL is low, and serves a synthesised EDID 1.3
for a 640 × 480 VGA monitor at `$A0`/`$A1`. `DAC_CNTL.DAC_CMP_OUTPUT`
reports a load whenever a monitor is attached and the comparators are
enabled.

**Scanout.** `CRTC_H_TOTAL_DISP` bits 23:16 + 1 characters wide,
`CRTC_V_TOTAL_DISP` bits 26:16 + 1 lines, `CRTC_PITCH` × 8 pixels per line,
`CRTC_OFFSET` in **bytes** (the manual says 64-bit words; the FCode writes
`$8000` and publishes BAR0 + `$8000` as its frame buffer). The raster is on
when `CRTC_EN`, `CRTC_EXT_DISP_EN`, display requests enabled and
`CRTC_EXT_CNTL.CRTC_DISPLAY_DIS` clear. 8 bpp scans VRAM in place through the
palette (`DAC_MASK` is not applied: the RRG gives it effect only in VGA
emulation modes, `CRTC_EXT_DISP_EN` = 0, and the model scans out only
extended modes; palette reads in 6-bit mode return the entry shifted down
two bits, as writes shift it up); 15, 16 and 32 bpp are byte-swapped into a
compose buffer each frame, since the display layer takes big-endian pixels.

**The palette at 15, 16 and 32 bpp.** Each channel still goes through the
palette on its way to the DAC: there it is the gamma table (SDK §1, "palette
DAC with gamma correction"; XFree86's r128 driver loads it as a ramp at 15
and 16 bpp). A channel of *n* bits indexes entry value << (8 − *n*). The card
publishes it as `display_t.dac_lut`, which the renderer and captures both
apply, as for Control's RaDACal. Mac OS's `SetGamma` lands here — Quake III's
overbright doubling — and so does the ramp ATI's ndrv loads at boot (a power
of about 0.70, identical on System 7.6 and Mac OS 9.2.1), so captures in the
direct depths carry that pre-correction, as the bus does. The ramp is Apple's
"Mac Std Gamma" to within one step
([monitor-gamma.md](../../../../../reference/hardware/monitor-gamma.md) §2), so
the card shows a monitor as the other display devices do: the response is the
connected monitor's, from the catalogue ([display.md](../../display.md) §3.4).

**Hardware cursor.** A 64 × 64 map at `CUR_OFFSET`, each line eight bytes
of AND bits then eight of XOR bits, leftmost pixel in bit 7 (SDK §4.4):
AND/XOR `00` colour 0, `01` colour 1, `10` transparent, `11` the complement
of the pixel beneath. `CUR_HORZ_VERT_OFF` says where in the map the visible
part starts; `CUR_HORZ_VERT_POSN` (vertical in 10:0, horizontal in 26:16)
places it. The colours are always 24-bit RGB; at 8 bpp the composite takes
the nearest palette entry. The cursor is an overlay into `compose`, never
written to VRAM; with it on, even 8 bpp is presented through `compose`.

The card's ndrv keeps the System's arrow in this cursor. It moves only on
real pointing-device motion: Mac OS feeds `DrawHardwareCursor` from the
Cursor Device Manager, so the harness's low-memory mouse placement
(`machine.input.mouse.move … "global"`, which writes `MTemp`/`RawMouse`/
`Mouse`) moves hit-testing but not the arrow on screen. `"hw"` mode is real
ADB motion and moves both.

**The 2D draw engine** (`rage128_2d.c`). Register-programmed, and run to
completion when initiated, so `GUI_STAT` always reads idle with the FIFO
empty. `DP_GUI_MASTER_CNTL` loads the data path (destination, brush and
source datatypes, byte pixel order, ROP3, source) into `DP_DATATYPE` and
`DP_MIX`, re-defaults the source and destination surfaces and scissors from
`DEFAULT_OFFSET`/`DEFAULT_PITCH`/`DEFAULT_SC_BOTTOM_RIGHT` unless its
leave-alone bits say otherwise, clears the colour-compare functions or opens
the write mask on request, and sets `DP_CNTL`'s directions (RRG §7.5). The
combined registers (`DST_Y_X`, `SRC_Y_X`, `DST_PITCH_OFFSET`,
`SC_TOP_LEFT`, …) write their halves.

An operation runs when its last dimension arrives: `DST_HEIGHT`, or any
combined register carrying the height (`DST_HEIGHT_WIDTH`,
`DST_WIDTH_HEIGHT`, `DST_HEIGHT_WIDTH_8`, `DST_HEIGHT_WIDTH_BW`,
`DST_HEIGHT_Y`) or the width (`DST_WIDTH_X`, `DST_WIDTH_X_INCY`); a line
runs on `DST_BRES_LNTH`. The reference names only `DST_WIDTH_BW` an
initiator; the rest follow the ATI lineage the Mach64 model pins, and every
operation is logged at video level 3 so a driver that initiates some other
way shows up.

Per pixel: the source (VRAM rectangle, or host data streamed through
`HOST_DATA0..7`/`HOST_DATA_LAST`; colour, or mono expanded to
`DP_SRC_FRGD/BKGD_CLR` with an optional leave-alone background), the brush
(solid, 8×8/8×1/1×8/32×1/32×32 mono, 8×8/8×1/1×8 colour), the full ROP3,
the colour compare, the write mask, the scissors (inclusive). The register
reference and SDK Table 4-2 disagree on the sense of the destination
compare codes; the reference ("4 = draw when equal, 5 = draw when not
equal" for both) is followed. Overlapping blits follow `DP_CNTL`'s
directions with the coordinates of the first pixel walked, as drivers
supply them. Lines are Bresenham on the `DST_BRES_*` terms, with
`BRES_SIGN` deciding a zero error term and `DST_LAST_PEL` the end pixel.
Scaled blits, trapezoids and the 24 bpp quirks are not modelled.

**The Concurrent Command Engine** (`rage128_cce.c`). On silicon a
microcoded processor turning command packets into register writes; here
the packets are executed natively, with the effect SDK appendix F gives
them, and the microcode the guest uploads (256 `DATAH`/`DATAL` pairs from
`PM4_MICROCODE_ADDR`) is only stored and identified: its CRC-32 against
ATI's published image (`regs.microcode` reads `known`, `unknown` or
`none`). Packets: type 0 writes `COUNT+1` registers from `BASE_INDEX`
(or one register, `ONE_REG_WR`), type 1 two registers, type 2 is a
one-dword filler, type 3 an operation. The 2D operations become exactly the
register writes a PIO driver would make into the 2D engine —
`DP_GUI_MASTER_CNTL` and the SETTINGS block (pitch/offsets, scissors, the
brush packet, `BRUSH_Y_X`), then a trajectory and an initiator — for
`PAINT`, `PAINT_MULTI`, `BITBLT_MULTI` (the walk directions chosen so an
overlapping copy is safe), `TRANS_BITBLT`, `POLYLINE` (each segment leaves
its end pixel to the next; the last draws it only with `DST_LAST_PEL`),
`POLYSCANLINES`/`PLY_NEXTSCAN` (span ends exclusive), `HOSTDATA_BLT`,
`NEXTCHAR` and `SET_SCISSORS`, plus opcode `$92`, which the SDK's table
omits: ATI's Mac OS 9 driver sends it for ScrollRect-style single blits,
and its body, as captured from that driver, is `BITBLT_MULTI`'s (ATI's
later Radeon documentation numbers it BITBLT). The 3D packets hand vertices to the 3D
engine: `3D_RNDR_GEN_PRIM` carries them inline; `3D_RNDR_GEN_INDX_PRIM`
names a vertex list in AGP space (`VLOFF`, an offset in the AGP window)
that the vertex walker reads in order or by 16-bit indices, and
`NEXT_VERTEX_BUNDLE` adds indices to the last one. A walk that names most
of its span of the list (Quake III's index lists, each vertex named
several times) fetches the span in one read, one GART lookup a page, and
decodes each vertex once; a sparse one fetches vertex by vertex, still
one lookup a page. Either way the fetch fails whole or not at all. `SMALL_TEXT`, the scaler
packets and `LOAD_PALETTE` are skipped by their count, logged once each.

Packets arrive three ways, chosen by `PM4_BUFFER_CNTL`'s mode: through
`PM4_FIFO_DATA_EVEN/ODD` in the PIO modes; from a ring of
2^(n+1) dwords at `PM4_BUFFER_OFFSET` in the bus-master modes, fetched from
`PM4_BUFFER_DL_RPTR` up to `PM4_BUFFER_DL_WPTR` once the microengine is
free-running, with the new read pointer written back to
`PM4_BUFFER_DL_RPTR_ADDR` (not with `NOUPDATE`); and from the indirect
buffer, `PM4_IW_INDSIZE` dwords at `PM4_IW_INDOFF` — an offset in the AGP
window, bit 25 or not (the Mac driver writes `$00070000`-style offsets) —
run when `INDSIZE` is written — by PIO or by a type-0 packet in the ring. The ring and the
indirect buffer are card addresses: below 32 MB the frame buffer, above it
the "AGP" window, which on this PCI card reaches host memory through the
**PCI GART** (`PCI_GART_PAGE`: a table of 8192 little-endian page addresses,
4 KB pages; bit 0 disables it) or, with the GART disabled, linearly from
`AGP_BASE`. Every host access is `pci_dma_read/write`, so it needs both the
PCI command register's `BUS_MASTER_EN` and `BUS_CNTL.BUS_MASTER_DIS`
clear. The fetch runs to completion inside the `WPTR` write: a driver
reading `RPTR` straight after finds the ring drained, and `PM4_STAT`
reports the mode's FIFO share free and nothing busy. `SOFT_RESET_GUI`
drops a packet half gathered and a host-data operation half fed.

**The 3D engine** (`rage128_raster.c`). The CCE decodes each vertex
(`VC_FORMAT`: X, Y, Z and the optional RHW, diffuse and specular colours
as floats or packed ARGB, fog, two texture-coordinate sets, RHW2) and
hands the batch over with its primitive type (`VC_CNTL`: points,
independent lines, polyline, triangle list, fan, strip). A snapshot of the
state is taken per batch. The 3D context copies alias 2D state, as the
reference says and `rage128_2d.c` implements: `DST_PITCH_OFFSET_C` is the
render target, `SC_*_C` the scissors, `PLANE_3D_MASK_C` the write mask, and
`DP_GUI_MASTER_CNTL_C` the data path whose destination datatype is the
colour buffer's format (565, 1555, 4444, 8888, 332, 8-bit). A
`DP_GUI_MASTER_CNTL` write without `GMC_3D_FCN_EN` turns the engine off.
`SCALE_3D_CNTL` and `MISC_3D_STATE_CNTL_REG` share their blend, alpha-test
and fog-table fields, and a write to either updates both.

Per pixel (an order equivalent for the result to the SDK's): texel fetch (both units: wrap,
mirror, clamp or border per axis; nearest, bilinear, mip-nearest,
mip-linear, trilinear; `PRIM_TEX_0` is the *smallest* map, as the CCE
supplement and Mesa's uploads say and the SDK's chapter 6 does not), the
two combine stages, texture lighting, colour key (`CLR_CMP_FCN_3D`, the
SDK's sense: 0 always draws, 1 never, 2 draws texels equal to the key, 3
texels that differ), alpha mask, specular, fog (vertex fog from the
specular alpha, or the 256-entry table indexed by Z), alpha
test, stencil (24-bit Z only; `ZFAIL` is "stencil passes, Z fails", the
SDK and Mesa over the supplement), Z, blend (`ALPHA_COMB_FCN` with the
thirteen factors), dither or round, the ROP3 and brush (Mesa's polygon
stipple is a 32 × 32 mono brush), the write mask.

The conventions the manuals leave open are chosen and stated in the file
header: vertices snap to the sub-pixel grid after `WINDOW_XY_OFFSET`;
pixel centres at (x + ½, y + ½) with a top-left fill rule; S/T
perspective-correct, colours, fog and Z affine; Z = z·(2^N − 1),
truncated; the mip level from the pixel's neighbours less
`LOD_BIAS`/128; texel centres at (i + ½)/size; 8-bit products rounded;
a 4 × 4 ordered dither; DDA lines with the end pixel left off. Tiled
surfaces are addressed linearly — consistent between the engines, not
with a tiled view through an aperture (logged once). A colour or Z buffer
in AGP space (offset bit 25, tested before the VRAM wrap) drops the
primitive with a one-time console line; the palettised and YUV texture
formats read as grey. Flat shading takes the first vertex of each
triangle in the primitive's own order (strip triangle *i*: v[i]; fan:
v[0]; the SDK appendix F strip and fan tables), or the third with `FLAT_SHADE_VERTEX` set,
whatever order the winding needs. A line is walked only across the
scissor box, so a guest line of any length costs at most the pixels it
can show.

**Page flips.** A `CRTC_OFFSET` write while the CRTC runs is a flip: the
display keeps scanning the old base until the next vertical blank, and
`CRTC_GUI_TRIG_OFFSET` (bit 30 of `CRTC_OFFSET` and `CRTC_OFFSET_CNTL`)
reads 1 until then; `CRTC_OFFSET_LOCK` holds it longer, and
`CRTC_OFFSET_FLIP_CNTL` (take it on the next line) applies it at once, the
model having no lines. With the CRTC off — a mode set — the offset applies
immediately.

**What Mac OS 9.2.1 does with it.** On a beige G3 with nothing on the
built-in port (`monitor="none"`), 9.2.1's ATI extensions drive the card
as follows. ATI Graphics Accelerator uploads ATI's own CCE microcode (not
the Linux image; CRC `$39A9C0F9`), runs PM4 mode 7 — packets by PIO, with
bus-mastered indirect buffers through the PCI GART — and accelerates
QuickDraw with `PAINT`, `PAINT_MULTI`, `HOSTDATA_BLT` (icons as colour host
data), `$92` blits and pattern ROPs, about 9,000 packets to the Setup
Assistant. It fences each indirect buffer with a `GUI_SCRATCH_REG0` write it
reads back. Apple's OpenGL then lists ATI's renderer (`0x21000`,
`AGL_ACCELERATED`, 16 MB of video and texture memory) next to the software
one.

**The WebGPU takeover** (`rage128_gpu.c`, `rage128_gpu_protocol.h`, over
the transport both GPU-backed cards share, `gpu_link.c`; the browser's side is `app/web2/src/gpu/rage128Gpu.worker.ts` and
`rage128.wgsl.ts`). In the browser the host's GPU can draw the 3D engine's
triangles — the Voodoo2's takeover ([`voodoo2.md`](voodoo2.md), "The WebGPU
takeover") carried over to a card whose 3D, 2D, CCE, CPU and scanout all
share one VRAM. The choice is the card's **Rendering** option (`raster=`),
offered only where the page found a WebGPU device; `rage128_webgpu` is the
same card with WebGPU as its default, registered everywhere so a boot
document or checkpoint may name it, never listed as a card of its own. It
uses the `rage128` ROM (`pci_card_rom_id`). Natively, or where no GPU
worker attaches, the card keeps the software rasteriser and
`regs.raster` says `sw`.

- **What the GPU does.** While *engaged*, the walker's own code still
  snaps, culls and flat-shades every triangle; the surviving ones, with
  their attributes evaluated at the vertices, become vertex-buffer entries
  under a pipeline key (blend, Z test and write, colour write mask) and a
  512-byte uniform block of the batch's registers. The colour and Z
  buffers they target become GPU **surfaces** (an `rgba8` texture holding
  the colour datatype's channels widened as `dst_unpack` widens them, and
  a `depth16unorm` one holding the 16-bit Z codes exactly). Textures are
  `rg32uint` atlases — each mip level below the last at its own width —
  holding every texel twice: converted by the walker's own conversion
  (`r128_3d_texel_argb`) and raw, for the colour key. The fragment shader
  is `shade()` stage for stage in integer arithmetic: texel fetch (wrap, mirror, clamp,
  border; nearest, bilinear, the mip modes, trilinear, the LOD from the
  pixel's neighbours by fine derivatives), both combine stages, texture
  lighting, the colour key, specular, fog (vertex or table), the alpha
  test, the Z code, dither and pack. The GPU contributes coverage
  (pixel centres at (x + ½, y + ½) on both sides, vertices on the
  walker's 1/16 grid), interpolation, the Z compare and the blend. The shader
  is written for software adapters too: SwiftShader inlines every call,
  so each costly function has one call site inside a loop over what the C
  walks several times (taps, levels, units, channels). Written the
  straightforward way it took 52 s to compile on first draw; this way,
  0.2 s.
- **What stays with the walker.** Points, lines and faces drawn as either;
  a ROP3 other than `SRCCOPY`; a patterned brush (polygon stipple);
  stencil; Z buffers other than 16-bit; the wrapping blend functions; a
  write mask that is not whole channels; the 8-bit colour buffers. Such a
  batch runs on the walker against VRAM, fenced like any other access, and
  counts in `regs.gpu_stats` by reason.
- **VRAM stays the card's memory.** A surface row is current in VRAM, or
  newer on the GPU, or newer in VRAM. Every access that is not the GPU's
  passes `r128_vram_access` (`rage128_priv.h`): the apertures and
  `MM_DATA`, the 2D engine, the CCE's fetches, the cursor, the scanout and
  the walker. A GPU-newer row is read back (in 64-row bands, one roundtrip
  each) before anyone sees it; a write marks its rows VRAM-newer, uploaded
  before the next GPU use, and bumps a per-4 KB page generation the
  texture cache checks (AGP-resident textures are content-hashed once a
  frame instead). Not engaged, the test is one comparison.  A batch finds
  its textures' cache entries through a hint table indexed by a hash of
  the key (format, sizes, level offsets), checked in full against the
  entry, before any scan of the 1024 entries; and its triangles append to
  the open DRAW record after one check per batch that the record carries
  the batch's header and 512-byte uniform, not one per triangle. A
  batch drawn with the state of the one before (most of Quake III's
  45,000 a second) skips the state's rebuild: the walker remembers every
  register its gather read, with the value, and reuses the gathered state
  while each still holds it and the fog table is unwritten (a reset or
  restore forgets it); each new gather has a generation, and the
  takeover keeps its classification and uniform for the generation (the
  uniform also for the target's size and depth buffer), so the open
  record's uniform is compared only when it was rebuilt.
- **The 2D engine's fills** of a surface — no source, no destination read,
  a solid brush or none, no colour compare, every bit written — are GPU
  fills, so a Z buffer cleared every frame (Quake III's) never comes back
  to VRAM.
- **Engagement.** Under `gpu=auto` a 3D draw into a *screen-shaped*
  surface (the scanout's stride and pixel format) engages; `gpu=always`
  (the e2e) engages on any. It ends after 120 vblanks without 3D, on a
  readback storm (more than 32 bands in each of three vblank intervals,
  then 300 vblanks before the next engagement), on a reset or checkpoint
  restore (discarding the GPU's pixels: VRAM is the restored truth), or on
  device loss (logged; the walker draws from there on). A checkpoint save
  reads everything back first.
- **Presentation.** At vblank, when the scanout is a colour surface, the
  worker presents it onto an
  overlay canvas (`#screen3d-r128`) through the display table — the DAC's
  direct-colour table composed with the monitor's response, indexed by
  the channel code at the scanout's width, as the renderer does — and
  `display_t.presented_externally` tells the WebGL renderer to skip its
  upload. The hardware cursor is composited in the same pass: a CURSOR
  record carries its position, and its 64 × 64 map (each entry
  transparent, inverting, or a pixel in the frame's format) whenever the
  map changes. Without that, a visible cursor (Quake III's CD key and
  menu screens) would leave the scanout to the CPU, which reads the whole
  frame back from the GPU every vblank. For the same reason a
  double-buffer flip does not compose the new front buffer while the GPU
  presents. Presents are paced: the worker counts each one whose GPU work
  has completed (`PRESENTS_DONE`), and a vblank waits while two are still
  pending, so a slow GPU cannot build a backlog that the next readback
  would have to wait out. A screenshot reads the frame back (`sync_pixels`). The design
  follows what Quake III does, measured natively: two colour buffers
  ($8000 and $F5A000, 640 × 480 ARGB1555, swapped by immediate
  `CRTC_OFFSET` writes) and a 16-bit Z buffer at $EC0000 cleared by one 2D
  fill a frame, textures in VRAM through host-data blits, no CPU access to
  VRAM in a frame. The path runs Quake III's `demo four` in Chrome on
  WebGPU (at 39–40 fps when measured).
- **Threading.** Unlike the Voodoo2's, this translator runs on the
  emulator thread, synchronously (the card has no command queue to put a
  thread behind): a fence blocks it on the GPU worker. Waits keep the
  page's stall watch fed (`platform_gpu_keepalive`) — a software adapter
  compiles a pipeline on first use and can take seconds — and count as a
  lost device after 20 s. The worker starts lazily, on the card's first
  attach, so a page that never boots the card creates no second device;
  the attach shares the Voodoo2's transport seam and is routed by the
  control block's magic.
- **Not exact.** What the GPU draws is held to a tolerance, not the
  walker's bit-exact output: interpolation is float32 rather than double,
  and a blended pixel is dithered/packed only on its way back to VRAM.

**Interrupts.** `GEN_INT_STATUS` latches VBLANK and VSYNC every frame
whether or not they are enabled (write 1 to clear); `GEN_INT_CNTL` gates
the INTA line, which is level and held until acknowledged. `CRTC_STATUS`
bit 0 is the live blank, bit 1 the since-last-cleared latch.

## 4. Object-model / shell surface

`<slot>.card` carries `framebuffer` (the shared display node
the generic layer attaches; its `base` is linear aperture 0 — BAR0 — plus
the live CRTC scan offset, 0 while blanked), `monitor` (`id`, `ddc`,
`apple_sense`) and, under the advanced category, `regs` (`vram_size`,
`crtc_gen_cntl`, `config_cntl`, `microcode`, `cce_packets`, `prims3d`,
`flips` (page flips), `raster` (`sw` or `webgpu`), `gpu_engaged`, `gpu_presenting`, `gpu_stats` (the
takeover's counters, fallbacks by reason, and the worker's), `read(offset)`
without side effects, `pll(index)`).

## 5. Checkpointing

The register file, PLL file, AGP/power latches, palette and indices, the
DDC slave's state, a 2D host-data operation in flight, the 3D fog table,
the CCE (microcode RAM and partially gathered packets) and VRAM. The ROM is not in the card's block: the checkpoint's description names it
and carries its bytes.
Under the WebGPU takeover VRAM is made current (every GPU-newer row read
back) before it is written; a restore disengages, discarding the GPU's
surfaces. The rasteriser is not state: a checkpoint names the card kind.
A checkpoint from a card of another memory size fails the size-tagged read
loudly.

## 6. Testing

- `tests/integration/rage128-prom` — the ROM catalogue (milestone 4a).
- `tests/integration/suite-tnt`, row `pm9500-76-rage128` — System 7.6 from
  the MESH disk to the Finder on the card (chime, mount, goldens), then
  256 colours and millions from the Control Strip, each a golden.
- `tests/integration/rage128-2d` (tier `unit`) — the 2D engine with no
  guest code: the row assigns the BARs itself, drives the registers and
  asserts VRAM equalities for fills, blits (overlapping included),
  transparency, mono and colour host data with the big-endian swap,
  brushes, the ROP3, the write mask, the scissors and lines.
- `tests/integration/rage128-cce` (tier `unit`) — the CCE the same way:
  the microcode RAM, packet types 0–3 through the PIO FIFO,
  `SOFT_RESET_GUI`, a bus-mastered ring through the PCI GART (gated by
  `BUS_MASTER_DIS` and `BUS_MASTER_EN`, wrapping, `RPTR` written back or
  not), the indirect buffer called from the ring and by PIO, the
  GART-disabled linear window, and the 2D packets — VRAM and `RPTR`
  equalities. Guest RAM is not usable before POST programs the memory
  controller, so the row stands the card's own VRAM, reached as a PCI peer
  through BAR0, in for host memory.
- `tests/integration/rage128-3d` (tier `unit`) — the 3D engine through the
  CCE with Mesa's state values: the fill rule's edges, Gouraud and flat
  shading, culling, Z (test and mask), stencil (replace, equal, increment),
  blending, the alpha test, vertex fog, a nearest-filtered textured quad,
  `MODULATE`, pre-multiplied S/T (`TEXTURE_ST_FORMAT`), a two-unit
  lightmap-style stage, the vertex walker's list and indexed walks through
  the GART, lines, points and a 565 target — every one a VRAM equality —
  then the CRTC flip and the palette in the 32 bpp DAC path (a screen
  match). It ends with the WebGPU kinds and options natively: Rendering
  offers Software alone, and `rage128_webgpu` and `raster=webgpu` come up
  on the software rasteriser.
- `tests/e2e/web2-specs/rage128-webgpu.spec.ts` — the takeover in Chromium
  on its software WebGPU adapter: `rage128-3d`'s drawing sections replayed
  with the GPU engaged from the first draw, every equality read back from
  the GPU's surfaces through the aperture (batches the GPU does not take
  run on the walker, so the hand-over is covered both ways). The scheduler
  stays halted, as in the Voodoo2's spec: headless Chromium destroys the
  device on the first canvas present, so the present is a real-browser
  check.
- `tests/integration/g3-rage128-macos921` (tier `extended`) — Mac OS 9.2.1
  from the MESH disk on a G3 whose only display is the card: the desktop on
  the card's framebuffer, ATI's own microcode, PM4 mode 7, over a thousand
  CCE packets, the hardware cursor, a desktop golden.
- `tests/integration/g3-rage128-opengl` (tier `extended`) — the same G3
  with Apple's OpenGL SDK 1.2 CD: three GLUT book samples on ATI's OpenGL
  renderer, drawn through the 3D engine — `checker` (a texture flat and in
  perspective, ATI's pre-multiplied S/T), `mipmap` (six mip levels, each
  its own colour, receding in perspective) and `fog` (lit teapots in
  exponential fog, Z buffered), each a golden.
- `tests/integration/g3-rage128-quake3-demo` (tier `extended`) — the same
  G3 with 256 MB, the stripped 9.2.1 disk and the Quake III 1.30 CD cut to
  its demo (gs-test-data `apps/quake3_1_30_demo_four_cd.iso`): Quake runs
  from the CD and plays `demo four` (q3dm6, eight players, 63 s) to its
  end, found in Quake's console in guest RAM.  Prints the run's host
  wall-clock and CPU time, guest time, instructions, frames (page flips,
  `regs.flips`) and frame rate; asserts the demo loads no missing file.
- `tests/integration/g3-rage128-quake3-demo-jit` (tier `extended`) — the
  same script (`CPU_ENGINE=jit`) under the wasm build run by Node, with the
  predecoded loop and the PowerPC JIT on, supervisor code included: the
  CPU side of the browser's "JIT + kernel" (the 3D is still the software
  rasteriser's).  Next to the native row's timing, the interpreter and the
  JIT on one host.  Both rows end with the status lines over the demo: the
  card's names its host time in 3D, 2D and scanout.
- `tests/integration/tnt-pci-rage128` — the config header before any
  instruction; the node Open Firmware 1.0.5 builds from the FCode, read
  back with `.properties` over the serial console, for each cable and for
  the Nexus ROM; the same node under the beige G3's Open Firmware 2.4; the
  ndrv driving the grey desktop in thousands of colours; the apertures,
  swappers and the index pair.

## 7. Known debts

- No pixel clock: refresh is the host's, and PLL dividers are stored only.
- `CRTC_VLINE` interrupts, display tiling (`CRTC_TILE_EN`) and packed
  24 bpp are not modelled.
- RAVE (QuickDraw 3D's ATI engine) has not been run; OpenGL has (the
  GLUT samples above).
- The CCE does not interpret microcode: a guest that uploads its own and
  depends on behaviour other than appendix F's would diverge.
- `SMALL_TEXT`, `SCALE`, `TRANS_SCALE` and `LOAD_PALETTE` are not executed.
- The 3D engine's undocumented conventions (fill rule, interpolator
  precision, LOD, dither matrix, fog-table indexing) are chosen, not
  measured; a real-card capture would pin them. The texture palette, YUV
  textures, edge anti-aliasing, tiled layouts and AGP colour and Z buffers
  are not modelled. The software rasteriser is a single synchronous walker (no
  worker-thread backend); the WebGPU takeover covers triangles, not
  points, lines, stencil or 24/32-bit Z.
- The revision byte is `$00` until a real card is read.

## 8. See also

- [`rage-128.md`](../../../../../reference/hardware/pci/cards/rage-128.md) — the chip.
- [`pci.md`](../../pci.md) — the bus, config header, bus mastering.
- [`prom.md`](../../../memory/prom.md) — PROM identity and the catalogue.
