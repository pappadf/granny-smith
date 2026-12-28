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

## 1. Responsibilities & design

The PDM's onboard video is AMIC's timing and the Ariel II CLUT/DAC over a framebuffer in main DRAM. `runtime/ariel.c` holds the Sonora-model control registers, the Ariel and the scanout; AMIC supplies the VBL.

## 2. Key types & files

| Name | What it is |
|---|---|
| `runtime/ariel.c` / `ariel.h` | the control registers, the Ariel CLUT/DAC, the scanout |
| `amic.c` | the VBL raster ([amic.md](amic.md)) |
| HMC configuration bit 33 | the scan base: physical 0 or `$100000` ([hmc.md](hmc.md) §3.1) |

## 3. Behaviour/algorithms

### 3.1 Monitor sense

(Reference: [ariel.md](../../../reference/machines/pdm/ariel.md) §3.5 for
the HDI-45 sense lines and the wired-AND readback.)

The three HDI-45 sense lines are open-collector with pull-ups; a monitor
grounds a subset, so the strap IS the monitor (Apple, *Designing Cards and
Drivers for the Macintosh Family*, 3rd ed., ch. 9).  `pdm_monitors[]` in
ariel.c lists the straps this model can present, and `machine.boot`'s
`monitor=` picks one; the readback is wired-AND(drive, strap), which also
answers the ROM's six-bit extended-sense walk correctly.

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

### 3.2 Registers

(Reference: [ariel.md](../../../reference/machines/pdm/ariel.md) §2.2 for
the Ariel II cell, §2.4 for the AMIC video-control registers.)

- **Video control** (`$50F28000`, decoded in amic.c → here):
  `+0` mode — bit 7 = blank, low bits = monitor code (6 = Hi-Res 640×480
  66.67 Hz, the default monitor — the monitor is selectable; codes 1/2/9/11/13 decode their raster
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

### 3.3 Scanout model

(Reference: [ariel.md](../../../reference/machines/pdm/ariel.md) §3.1–§3.2
for the fetch pipeline and the framebuffer's three addresses, §3.4 for the
depth-windowed palette.)

The video class's display operation (`display_role_ops_t`) publishes a `display_t` over host RAM at
the scan base, which HMC serial-configuration bit 33 selects: set =
physical 0 (the ROM's and Mac OS's constant state), clear = `$100000`
(MkLinux's and Copland's base, which keep their vector page at 0); there is
no framebuffer-base register (`hmc.c`, `ariel.c`).  Both bases are inside the soldered bank, which the HMC never
relocates, so the window is host-contiguous on every model and every RAM
configuration.  Geometry derives entirely from mode + depth (stride =
width × depth / 8, packed — there is no stride register on this hardware); the VBL raster marks the framebuffer dirty every frame.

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
(the V8 family's one-gun Classic II CRT shows green: `v8/v8.md` §7).  Gamma is software-side (the driver pre-corrects CLUT writes);
the response is the monitor's, from the catalogue ([display.md](../../core/peripherals/display.md) §3.4).

Everything here is derived presentation state, rebuilt from the register
file on init, reset, and checkpoint restore — the framebuffer bytes are
guest RAM and ride the RAM image.

`pdm-rom-ladder` L20 matches the boot's gray desktop (640×480×8, the
`$00`/`$FF` checker dither through the driver's gamma-corrected CLUT)
as a screen golden.

## 4. Object-model / shell surface

The built-in port's monitor choice; the display is `machine.screen`.

## 5. Checkpointing

The video block holds the control registers and the CLUT; the framebuffer is main RAM.

## 6. Testing

`pdm-rom-ladder` (the gray desktop against a screen golden), `suite-pdm` (the Finder desktops).

## 7. Known debts

None.

## 8. See also

- [amic.md](amic.md), [pdm.md](pdm.md)
- [reference/machines/pdm/ariel.md](../../../reference/machines/pdm/ariel.md)
