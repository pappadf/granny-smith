# Onboard video — AMIC timing + Ariel II over a DRAM framebuffer

`src/machines/pdm/ariel.c`.  PDM has no VRAM: built-in video scans a
framebuffer in ordinary system DRAM, **forced to physical address 0** by
the boot allocator (an HMC fetch-engine requirement), through AMIC's
timing generator and the Ariel II CLUT/DAC.  The software model is
"Sonora with no VRAM" — AMIC implements the LC III's Sonora video
register model and the shipping ROM drives it with the same
`.Display_Video_Apple_Sonora` driver.  Sources: the Developer Note
(Table 3-10 timing, Table 3-8 depths), the 8100 schematics, and the
shipping ROM's Sonora driver/PrimaryInit access idioms.  Hardware
reference: [ariel.md](../../../reference/machines/pdm/ariel.md), cited by
section below (§1.4 for the "Sonora with no VRAM" model).

## Monitor sense

(Reference: [ariel.md](../../../reference/machines/pdm/ariel.md) §3.5 for
the HDI-45 sense lines and the wired-AND readback.)

The three HDI-45 sense lines are open-collector with pull-ups; a monitor
grounds a subset, so the strap IS the monitor (Apple, *Designing Cards and
Drivers for the Macintosh Family*, 3rd ed., ch. 9).  `pdm_monitors[]` in
ariel.c lists the straps this model can present, and `machine.boot`'s
`monitor=` picks one; the readback is wired-AND(drive, strap), which also
answers the ROM's six-bit extended-sense walk correctly.

The straps are `hires` (13" RGB, code 6, the default), `portrait` (15"
monochrome Portrait, code 1), `portrait_color` (15" RGB Portrait, code 5:
the ROM's `RGBFPc` row, 640×870 in colour), `rubik` (12" RGB, code 2) and
`none`.

`monitor=none` (code 7, grounding nothing) is the interesting one: the
shipping ROM reads all-ones from the extended walk and turns built-in video
off entirely — its PrimaryInit prunes every built-in video sResource, and
the Start Manager skips carving the framebuffer out of DRAM.  The video
class's display operation (`pdm_video_class`, `display_role_ops_t`) returns
NULL to match; the configuration connects the monitor
to a seated card instead, and `system_display()` shows that card.
Verified against the ROM's own arithmetic: MemTop is 618,496 bytes (604 KB)
higher with the port unconnected — exactly the framebuffer that was never
allocated.

## Registers

(Reference: [ariel.md](../../../reference/machines/pdm/ariel.md) §2.2 for
the Ariel II cell, §2.4 for the AMIC video-control registers.)

- **Video control** (`$50F28000`, decoded in amic.c → here):
  `+0` mode — bit 7 = blank, low bits = monitor code (6 = Hi-Res 640×480
  66.67 Hz, the wired monitor; codes 1/2/9/11/13 decode their raster
  geometry too); `+1` depth code 0–4 = 1/2/4/8/16 bpp; `+2` sense
  (amic.md "Monitor sense"); `+3` vtest.
- **Ariel II** (`$50F24000`): address / data (R,G,B per entry,
  auto-increment after blue) / config (low 3 bits mirror the depth code,
  bit 3 "master mode"; reads back its low seven bits) / key.
  Register-compatible with the LC's V8/Ariel DAC, and modelled by the same
  code: `runtime/ariel.c` holds the register file (`ariel_t`, embedded in
  `pdm_amic_t` where its fields always sat), the depth-windowed palette, the
  depth codes and the Sonora timing-set table; `ariel.c` here keeps PDM's
  parameters (depth codes 5-7 read as 8 bpp; mode code 10, the Vail
  560-wide set, selects no timing; a one-gun monitor shows the blue
  component).

## Scanout model

(Reference: [ariel.md](../../../reference/machines/pdm/ariel.md) §3.1–§3.2
for the fetch pipeline and the framebuffer's three addresses, §3.4 for the
depth-windowed palette.)

The video class's display operation (`display_role_ops_t`) publishes a `display_t` over host RAM at
physical 0 — always inside the soldered bank, which the HMC never
relocates, so the window is host-contiguous on every model and every RAM
configuration.  Geometry derives entirely from mode + depth (stride =
width × depth / 8, packed — there is no scan-base or stride register on
this hardware); the VBL raster marks the framebuffer dirty every frame.

While the blank bit is set (or the mode code selects no timing set, e.g.
the `$9F` power-on state), the descriptor presents a black stub buffer
instead: a real monitor shows black without syncs, and the alternative —
blanking the raster bytes — would write live guest memory.

At reduced depth the hardware feeds the DAC eight index lines with the
unused low lines driven high, so a pixel value *i* reads CLUT entry
`(skip−1) + i×skip` with `skip = 256/2^depth` — the V8/Sonora convention
(the driver programs `$7F` white / `$FF` black at 1 bpp).  The model
materializes that window into the descriptor's palette; 16 bpp bypasses
the CLUT.  A monochrome monitor (the 15" Portrait) has one video input:
the ROM's Sonora driver loads its grays into the blue channel only
(measured), so the palette shows the blue component on all three channels
(the V8 family's one-gun Classic II CRT shows green: `v8/v8.md` §7).

Gamma is software-side: the driver pre-corrects every CLUT write with a
`'gama'` table from the ROM, and the monitor's response takes it back
out.  The model carries that response per monitor
(`display_t.crt_response`, see `display.h`): the exact inverse of the table
the driver loads, which was measured rather than assumed. Booting System 7.5
on each strap and comparing every on-screen palette index with Apple's
palette, the CLUT matched one ROM table with no error:

| Strap | Table (ROM offset) |
|---|---|
| `hires`, `portrait_color` | Mac Std Gamma (`$2F7216`) |
| `rubik` | Mac RGB Gamma (`$2F5FC2`) |
| `portrait` (screen run as a 256-gray ramp) | Mac Gray Gamma (`$2F62FE`) |

`scripts/gen-pdm-gamma.py` reads those tables from the ROM and writes the
inverses to `src/machines/pdm/pdm_gamma.h` (its docstring has the inversion
rules).  The round trip is exact at every multiple of `$11` (every
value of Apple's standard palettes and gray ramps); only the table's flat
top steps, where two inputs drive one level, are one off.  The response is
the monitor's, so it holds at every depth (at 16 bpp the CLUT is bypassed
and the CRT shows the raw pixel) and stays fixed if software loads another
table.  As for every source, `screen.save`/`screen.match` capture the bus's
bytes, before the response; the renderer, `recorder.snapshot` and recordings
apply it.  `suite-pdm` row `7100-75-hd` matches the monitor picture of the
7.5 desktop against `pm7100-7.5-640x480-finder-monitor.png`, every pixel of
which equals Apple's palette colour for its framebuffer index.

Everything here is derived presentation state, rebuilt from the register
file on init, reset, and checkpoint restore — the framebuffer bytes are
guest RAM and ride the RAM image.

`pdm-rom-ladder` L20 matches the boot's gray desktop (640×480×8, the
`$00`/`$FF` checker dither through the driver's gamma-corrected CLUT)
as a screen golden.
