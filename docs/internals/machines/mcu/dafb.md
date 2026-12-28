# DAFB — the Quadra built-in video

The **DAFB** is the Quadra family's stand-alone video controller,
implemented in [src/machines/runtime/dafb.c](../../../../src/machines/runtime/dafb.c) /
[dafb.h](../../../../src/machines/runtime/dafb.h). One chip page, four
sub-blocks, two fixed CPU apertures:

| Aperture | Address | Size |
|---|---|---|
| VRAM | `$F9000000` | 2 MiB CPU window (installed VRAM may be smaller) |
| Registers | `$F9800000` | low `$400`, longword-decoded (`>>2`) |

Register sub-blocks: **DAFB core** `+$000`, **Swatch** CRTC `+$100`,
**AC842/AC842a** RAMDAC `+$200`, **DP8531** clock generator `+$300`.
The core offsets:
`VidBaseHi $0`, `VidBaseLo $4`, `RowWords $8`, `Config $10`, `Sense $1C`,
`Reset $20`, `Swatch_Mode $100`. Unknown registers stay accept-and-log
with readback. (Hardware reference:
[dafb.md](../../../reference/machines/mcu/dafb.md) — apertures §2.1,
register sub-blocks §2.2–§2.5, reset state §2.6.)

## 1. Responsibilities & design

DAFB is a stand-alone register file at fixed apertures; the model derives the display from the Swatch timing and the RAMDAC's mode, answers the monitor sense from the board's monitor, and drives the video interrupt from the programmed timing. It serves the MCU boards and, through `quadra040.c`, the MEMC boards (`runtime/dafb.c`; the internals README registers the placement).

## 2. Key types & files

| Name | What it is |
|---|---|
| `dafb.c` / `dafb.h` | the chip, its class, params and monitor table |
| `dafb_t`, `dafb_video_t` | the chip, and the board's video wrapper around it |
| `dafb_monitor_any_at`, `dafb_monitor_passive_at`, `dafb_monitor_sense` | the monitor table (`quadra040_monitor_*` are aliases) |
| `dafb_reset`, `dafb_power_on` | /RESET (scanout blanked, VRAM kept) and power-on (VRAM cleared) |
| `dafb_checkpoint` | the block |

## 3. Behaviour/algorithms

### 3.1 Geometry (Swatch)

From the ROM's captured mode-set sequence, cross-checked against the
reference [R]:

- `width = (HFP − HAL) × pixel_divide`, `height = (VFP − VAL) / 2`
- `h_total = HPIX + 2`, `v_total = VFPEQ / 2`
- `pixel_divide` is PCBR0's, except that with the timing control's bits 10:9
  clear (32 bpp on the 16-inch) it is 1: the counts are dots
  (`pixel_multiplier`)
- a line fetch that starts before tick `$10` (the 12-inch at 1 bpp) lags half
  a line: one line fewer, starting half a stride past the base
  (`fetch_lags_half_line`)
- frame-buffer base `= (VidBaseHi & $FFF) << 9 | (VidBaseLo & $F) << 5`
- The DP8531 nibble sequence reproduces the ROM's 640×480 program as
  exactly **25.175 MHz**; the System's driver re-programs a 66.9 Hz
  Apple-timed mode.

### 3.2 Monitor sense (`$1C`)

(Reference: [dafb.md](../../../reference/machines/mcu/dafb.md) §3.5.)

Three rules, all cross-checked against the display driver [R]:

1. drive bits are **active-low** (bit clear = drive that line low);
2. reads return the line states **inverted** (the driver's sense read does a
   `NOT.b`);
3. **the drive latch wakes up tristated (`$7`)** — the ROM's very first
   `$1C` read (before writing anything) is the standard-sense identify.
   A zero reset value reads as sense code 0 and the ROM silently
   configures a 21-inch two-page display.

A plain 13-inch monitor is code 6; the cross-drive tuples produce the
`extendedHR $2B` extended sense naturally.

### 3.3 RAMDAC: AC842 vs AC842a (Q950)

(Reference: [dafb.md](../../../reference/machines/mcu/dafb.md) §2.4.)

The palette port (`$200` index, `$210` data) is the shared RAMDAC sequencer
(`src/core/peripherals/display_ramdac.h`): R, G, B are latched and the
entry is stored on blue, and a run-read walks entries the same way — the index
advances after each blue read, as after each blue write.

The ACDC address register (`$200`) selects which PCBR the config register
(`$220`) reaches: 0 → **PCBR0**, 1 → **PCBR1**. On the plain AC842 there
is no PCBR1 — a "PCBR1" write clobbers PCBR0, which is exactly what
PrimaryInit's presence probe tests (write PCBR0=`$06`, write "PCBR1"=0,
read PCBR0 back: `$06` ⇒ AC842a, 0 ⇒ AC842) [R]. On the AC842a
(the `dafb` node's `ac842a` parameter, `dafb_set_ac842a`):

- PCBR1's low nibble is read-only manufacturer/revision (0 here — the
  driver loads the sparse Trans5to8 CLUT);
- **PCBR1 = `$C0` switches direct color to big-endian x555 16 bpp**
  ("Thousands"; written only when entering the FifthVidMode);
- PCBR1 also latches the acdcPCS clock-select bit (unmodeled).

### 3.4 The monitor's response

The driver pre-corrects each CLUT write with the gamma table the ROM names for
the sensed monitor. The Quadra 700/900 ROM names **`Page-White Gamma`** for the
16-inch and the 21-inch RGB: its channels end at 255, 247 and 214, so the DAC's
white is (255, 247, 214). The Quadra 950's ROM and the MEMC machines' name
`Mac Std Gamma`, which has one channel and is neutral, for the same two
monitors. On the boards that set `page_white` (`dafb_set_page_white`: the
Quadra 700 and 900) the display of those two monitors carries the inverse,
`crt_response_page_white`
([crt_response.h](../../../../src/core/peripherals/nubus/crt_response.h)), and the renderer
and the recorder show neutral grays. The curve is fixed, so another gamma
chosen in the Monitors control panel changes the picture. `machine.screen.save`
captures the DAC's bytes, cream included (`display.h`); `recorder.snapshot`
captures the picture on the monitor.

A monochrome monitor (the catalog's `grays`: the 15" Portrait, the 21"
two-page) has one video input, wired to blue, and the ROM's driver loads
its grays into the blue component only. The board marks such a strap
(`dafb_set_mono`), and the scanout then reads a view of the CLUT with blue
as luminance (`mono_view`, rebuilt from the CLUT, not checkpointed); the
palette port still reads back the triple. Measured: a Quadra 700 on the
Portrait at 2 grays drew its desktop in blue before (E2-10's mechanism);
row `q700-portrait-mono`.

The direct modes go past the CLUT in this model (`clut` is NULL), so they carry
no correction and get no response.

`DAFB_Test` (`$2C`) carries the chip version in bits 11:9
(the `version` parameter, `dafb_set_version`): 0 on Q700/Q900, **3 on the Q950 ("DAFB 3")** — the
driver's 33 MHz path shifts by 9 and compares with DAFB3Vers to decide
16 bpp is always allowed.

### 3.5 TurboSCSI DRQ readback

DAFB channel control registers expose the 53C96's live DRQ in **bit 9**
(`dafb_scsi_drq`, a slot the family's connect points at each 53C96's DREQ
line; channel 0 = internal, channel 1 = the tower's external controller). The functional model always satisfies the
acknowledge timing immediately — see
[scsi_53c96.md](../../core/peripherals/scsi_53c96.md).

### 3.6 Interrupts and scanout

(Reference: [dafb.md](../../../reference/machines/mcu/dafb.md) §3.3–§3.4.)

The Swatch's programmed timing drives the video interrupt (level output →
VIA2 PA6 through the family /SLOTIRQ aggregate); a 60.15 Hz fallback
covers the pre-mode-set window. Scanout renders from VRAM at the
programmed geometry/depth; PCBR0 direct-color + PCBR1 `$C0` selects the
x555 16 bpp pixel format (the same format the 8•24 GC path renders).

A /RESET (`dafb_reset`, `machine.reset`) keeps VRAM but holds the scanout
**blanked**: a black 640×480 1 bpp raster from a private buffer, until the
ROM's first complete mode set (the first `reconfigure()` that derives a mode)
scans VRAM again. The ROM loads its CLUT a few milliseconds before the gray
fill, so the old VRAM contents can show for that window (well under a frame),
as they would on the hardware. A power cycle also clears VRAM
(`dafb_power_on`).

## 4. Object-model / shell surface

`log.set class=dafb` (or `role=display`); level 4 logs every register access.

## 5. Checkpointing

`dafb_checkpoint` covers the full register file, the CLUT **including the
in-flight write phase** (a partial RGB triplet is real state), both
PCBRs, the clock program, VRAM, and the post-/RESET `blanked` flag (a
restore while blanked stays blanked rather than re-deriving a half-programmed
mode).

## 6. Testing

`suite-quadra`'s `q700-dafb-senses` and `q700-75-monitors` (the sense range and the larger desktops), `dafb-modes` (the 12-inch at 1 bpp and the 16-inch at 32 bpp, pixels included), `q950-71-hd` (16 bpp through the Monitors control panel), the MEMC rows ([memc.md](../memc/memc.md)).

## 7. Known debts

- The block-write engine register is a latch only [U].

## 8. See also

- [mcu.md](mcu.md), [memc.md](../memc/memc.md)
