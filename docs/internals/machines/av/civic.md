# CIVIC + Sebastian — the AV video path

CIVIC (343S1096) is the frame-buffer and video-timing controller; Sebastian
(343S0704) is the RAMDAC/CLUT downstream of it; an Endeavor (840AV) or
Clifton/PUMA (660AV) synthesizer supplies the pixel clock. All three live in
[src/machines/av/civic.c](../../../../src/machines/av/civic.c) /
[civic.h](../../../../src/machines/av/civic.h). Hardware reference:
[civic.md](../../../reference/machines/av/civic.md), cited by section below.

## 1. Responsibilities & design

CIVIC's registers are one bit per longword, Sebastian's CLUT is written in quads, and the clock synthesiser's values are opaque; the model stores what the hardware stores, computes the few slots that are live (§3.1), and derives the display from Sebastian's depth code and the strapped monitor's raster.

## 2. Key types & files

| Name | What it is |
|---|---|
| `civic.c` / `civic.h` | CIVIC, Sebastian and the clock synthesiser; the civic class (`av_civic_class`) |
| `civic_get` | a multi-bit register assembled from its slots |
| `av_civic_install_memory` | the VRAM claims |
| `av_civic_reset`, `av_civic_power_on` | /RESET (registers and VRAM kept, scanout blanked) and power-on (VRAM cleared) |

## 3. Behaviour/algorithms

### 3.1 The register interface is bit-serial

(Reference: [civic.md](../../../reference/machines/av/civic.md) §2.2 for the
protocol, §2.4 for the direct-access registers, §2.3 for the slot map.)

The thing to get right before anything else: **CIVIC's registers are one bit
per longword.** Only D[0] is meaningful, the LSB sits at the lowest address,
and the stride is 4 — so a 12-bit register at `$380` occupies `$380`…`$3AC`.
The driver streams writes LSB→MSB ascending and walks reads MSB→LSB descending
from `base + width*4`. Five 1-bit registers (VBLInt, VBLClr, Reset, SyncClr,
BusSize) are *also* poked as plain longwords.

The model is therefore one stored bit per longword slot, which serves both
access styles with no special-casing. Registers wider than a bit are simply
runs of slots; `civic_get` assembles one when the implementation needs its
value (BaseAddr, for the scanout pointer).

Computed slots, where a plain latch would be wrong:

| Slot | Behavior |
|---|---|
| VBLInt `$000` | live VBL flag, **active high** |
| VDCInt `$008` | live VDC field flag, **active low** — 1 means "no video-in interrupt pending" ([vdc.md](vdc.md)) |
| SyncClr `$06C` | **reads inverted** (the driver's open treats bit 0 == 0 as "driving composite") |
| ReadSense `$080` | the three sense lines from the monitor model |
| CntTest `$140` | reads are a pure settle delay — **side-effect-free**, returns 0 |
| CurLine `$6C0` | 0 |

### 3.2 Monitor sense

(Reference: [civic.md](../../../reference/machines/av/civic.md) §3.4.)

A static monitor is attached: the code strapped on the sense lines is the
description's `builtin_sense`, the built-in port's monitor (the Hi-Res
640×480, indexed code 6). A sense line
reads low when the monitor ties it low or the host drives it: `Sense2` = 1
pulls A, `Sense1` = 1 pulls B, `Sense0` = 0 pulls C (the idle pattern has
`Sense0` = 1, set at power-on), which reproduces the documented drive patterns — `CivicResetSenseLines`,
`CivicDriveA/B/C` — and yields the indexed code directly from an idle read.
The same static answer serves the ROM's extended tie-matrix probe.

### 3.3 VBL

(Reference: [civic.md](../../../reference/machines/av/civic.md) §3.2.)

A scheduler event at the strapped monitor's refresh: 66.67 Hz (15.000 ms) for
the Hi-Res, the machine's 60.15 Hz when nothing is connected. When the timing
generator (Enable) is on and the interrupt is armed, it latches VBLInt; with
VBLEnb set that also asserts PSC-VIA2 SInt bit 6 (active low). VBLEnb gates
only the line: the video driver disables its interrupt by clearing VBLEnb and
then still spins on VBLInt around CLUT and depth changes. The line is not
optional either: without it the level-2 handler never runs, so no VBL tasks
fire and the cursor never blinks. The ack
is the driver's `VBLClr` 0-then-1 dance — 0 clears and disarms, 1 re-arms.

### 3.4 Sebastian

(Reference: [civic.md](../../../reference/machines/av/civic.md) §2.6 for the
register file, §2.8 for the CLUT protocol.)

Byte registers on a `$10` stride at `$50F30800`: index (`$000`), data
(`$010`), PCBR (`$020`). CLUT access is an index write followed by **four**
data bytes — R, G, B, alpha — with the address auto-incrementing after the
fourth. Two CLUT banks (graphics and video-in) are selected by PCBR bit 6; the
alpha byte is real state the driver read-modify-writes to preserve, so the
store is 256 × RGBA per bank.

PCBR bits 2–0 are the depth code (0–5 = 1/2/4/8/16/32 bpp) and drive the
display descriptor's format and stride. Sub-8bpp modes do not pack their
entries at the bottom of the bank: they live at `start + i*skip` where
`skip = 256 / 2^depth` and `start = skip − 1` (so 1 bpp uses `$7F` for white
and `$FF` for black), and the derived display CLUT gathers them from there.

### 3.5 Clock synthesizer

(Reference: [civic.md](../../../reference/machines/av/civic.md) §1.4.)

Pure write latches at `$50F2E000`. The frequency formulas are undocumented —
the per-mode M/N (Endeavor) and W (Clifton/PUMA) values are opaque signatures —
and nothing functional depends on them. The
`IsItPUMA` ID probe reads back all ones (`$FF`), so a 660AV takes the Clifton
path.

### 3.6 VRAM and the display

(Reference: [civic.md](../../../reference/machines/av/civic.md) §2.5; family
doc §2.10 for the VRAM.)

The VRAM the board carries (`av_board_desc_t.vram_size`: 2 MB on the 840AV,
1 MB on the 660AV, which cannot take more) at `$50100000`, host claims of
direct writable pages (`av_civic_install_memory`), which the page table
caches for the CPU and which the 040 table walker and any DMA reach by
physical address too. The `'Nano'` probe at `base + 2 MB − 8` sizes it. The
store is always 2 MB: the video-in buffer is at VRAM offset `$100800`
(`$50200800`) whatever is fitted. How a 1 MB board splits its VRAM between
the frame buffer and video-in is undocumented; the model is the one every
ROM-visible constraint allows: the first megabyte backs the frame buffer,
`$50200000`–`$50280FFF` backs video-in's 512 KB budget (16 bpp video-in is
capped at 512 KB on 1 MB), and the rest of the second megabyte is unbacked,
so the probe reads back wrong and the ROM sizes 1 MB. The 660AV's startup
modes stop at 16 bpp (640×480 at 32 bpp needs 1.2 MB). The civic class's display operation (`display_role_ops_t`) exposes the scanout;
geometry is the strapped monitor's raster (`display_timing_for_sense`; the
Hi-Res 640×480) with the depth from PCBR.

A /RESET (`av_civic_reset`, the civic class's reset) keeps the registers
and VRAM but holds the scanout **blanked** — a black 1 bpp raster served from
the idle overlay buffer, so the guest's CLUT cannot tint it — until the ROM
writes Enable (`$004`) = 1, which it does just before its gray fill. The
`blanked` flag sits in the checkpointed plain-data block. A power cycle also
clears VRAM (`av_civic_power_on`).

### 3.7 Video input

(Reference: [civic.md](../../../reference/machines/av/civic.md) §3.3 for the
video-in interrupt, §3.7 for the mixing/overlay; the chips themselves are
[vdc.md](../../../reference/machines/av/vdc.md).)

The video-in slots are live: `VDCClk`/`VDCEnb`/`VDCInt`/`VDCClr` are the
field-interrupt quartet, `VidInSize` picks the capture row stride, and
`BusSize` gates the whole path. When Sebastian's PCBR carries both the
video-in enable (bit 4) and overlay (bit 7) bits, the scanout is composed —
graphics underlay plus the capture buffer inside the window
`VInHAL`/`VInHFP`/`VInVAL`/`VInVFP` place — into a 32-bpp buffer the display
descriptor points at while the overlay is on. The digitizer chips and the
frame engine that fills that buffer are [vdc.md](vdc.md).

## 4. Object-model / shell surface

CIVIC is `machine.board.display`; its display operation (`display_role_ops_t`) exposes the scanout. The built-in port's monitor is the description's `builtin_sense`.

## 5. Checkpointing

`machine.board.display`'s block is the plain-data prefix of `av_civic_t` (the slot bits, Sebastian's registers and CLUT banks, the `blanked` flag) followed by the 2 MB VRAM store; the check validates both record sizes.

## 6. Testing

`tests/unit/suites/civic/` pins the serial codec (with explicit per-slot
placement checks), the direct-longword access style, the inverted and computed
slots, the four sense drive patterns, Sebastian's quad protocol with
auto-increment and bank select, the depth code driving format/stride/clut_len,
and the VBL ack dance including its PSC line.

The integration suite's `av-video` row proves the whole path end to end from
the ROM's side: after the slot PrimaryInit runs, the screen is 640×480,
`ScrnBase` points inside the CIVIC VRAM aperture, and the framebuffer is not
blank.

## 7. Known debts

The convolution/flicker
filter, TV-out via Mickey, interlaced modes, and depth/mode switching beyond
what the depth code implies. The per-mode timing values are accepted and
stored but nothing derives geometry from them: what the hardware counts is
nowhere explained, so treating them as opaque signatures is the only defensible
model.

## 8. See also

- [av.md](av.md), [vdc.md](vdc.md), [psc.md](psc.md)
