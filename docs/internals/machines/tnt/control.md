# Control — the TNT onboard video

`src/machines/tnt/control.c` models Control (343S1154), the onboard video
controller of the 7500, 7600, 8500 and 8600 (and the 9500's stand-in
display), with its RaDACal RAMDAC; `tnt_fb.c` holds what Control and
Platinum share. Control is PCI device 11 on the Chaos bus, the object
`machine.board.display_bridge.display`. Hardware reference:
[control.md](../../../reference/machines/tnt/control.md).

## 1. Responsibilities & design

Control is a registered PCI card kind (`tnt_control`, attach BUILTIN) that
the machine's slot table names as the display bridge's soldered function,
so the runtime device and the configuration view come from one declaration
and the kind can never be offered on a socket. Its node is the PCI card's
(the generic header, its BARs, its block); its device data is the chip
(`tnt_control_t`: registers, VRAM, RaDACal), started by the card's init and
reset by PCI RST#. Open Firmware sizes and assigns its two BARs — `$14` the
4 KB register block, `$18` the 64 MB VRAM aperture — in the `$90000000` VCI
space.

Where Control stands down (a 9500 whose socket supplies the display) or
the board has none (the 7200, the Network Servers), there is no Control
object; the board keeps only its clock synthesiser behind Cuda's I2C
address `$50` ([tnt.md](tnt.md) §5).

## 2. Key types & files

| Name | What it is |
|---|---|
| `tnt_control_t` | the chip: 32 registers, the VRAM, the RaDACal, the monitor strap, the synthesiser packets |
| `tnt_fb_t`, `tnt_dac_pal_t` (`tnt_fb.c`) | the shared video half (§3.5) |
| `tnt_control_i2c_write` | the synthesiser on Cuda's I2C bus |
| `tnt_control_dac` | the RaDACal's ops at Grand Central `+$1B000` |
| `control_monitors`, `tnt_builtin_video` | the built-in port's monitors |
| `tnt_control_vram_options` (`tnt.c`) | the `vram` option |

## 3. Behaviour/algorithms

### 3.1 Registers and VRAM

32 little-endian registers on `$10` centres. VRAM is two 2 MB banks; the
board's `vram_kb` is 4 MB, and the machine's `vram` option (`2mb`/`4mb`,
default `4mb`) fits one or both. An unfitted bank reads nothing back in
every aperture view (`vram_map`). The aperture views follow the VRAM
attribute register as the driver's sizing probe expects: bank 2 shows
through at `+$600000`, and the framebuffer lives in the `+$800000` half with
pixel 0 at `+16`.

With one bank, the 8500 and 8600 driver programs its frame into the second
bank's window (attribute bit 3, `ScrnBase $90E00210` against the 7500's
`$90800210`) and the screen stays black. Which bank the shipped VRAM fills
on those boards is not established, which is why the default fits both.

### 3.2 RaDACal

The RaDACal's byte cells sit in Grand Central's `+$1B000` cell: index,
cursor, misc and CLUT ports on `$10` centres. Misc `$20` bits 3:2 select
8/16/32 bpp; misc indices with no modelled function hold what is written.
In the direct-colour modes the colour table stays in the DAC path:
it is published as `display_t.dac_lut` and applied by the renderer and by
capture alike (MkLinux's console draws palette indexes into 32 bpp pixels).

### 3.3 Monitor sense

The built-in port's monitor (`control_monitors`; the legacy boot argument
`monitor=` names the rows by token) straps lines to ground:

| Monitor | Token | Sense | Starting raster |
|---|---|---|---|
| `13in_rgb` (default) | `hires` | 6, extended `$2B` | 640×480 |
| `21in_rgb` | `twopage` | 0 | 1152×870 |
| `15in_portrait` | `portrait` | 1 | 640×870 |
| `12in_rgb` | `rubik` | 2 | 512×384 |
| `multiscan_15` / `_17` / `_20` | the same | 6, extended `$03` / `$0B` / `$23` | 640×480 / 832×624 / 1152×870 |

The sense read gives the extended answer while the ROM drives one line low
(`runtime/sense_ext.h`). The pick survives `machine.restart` and a
checkpoint.

### 3.4 Retrace

VBL is bit 2 of `INTR_ENA`/`INTR_STAT`, raised as Grand Central source 26
while enabled (the ROM's driver enables `$4`, then `$C`, and spin-polls
status bit 2 during a mode-set). The period is the chip's own: pixel clock
/ (htotal × vtotal), with htotal = (hperiod + 2) × 2 and
vtotal = vperiod / 2 from the timing registers, and the pixel clock from
the synthesiser the driver programs over Cuda's I2C bus (three packets
{p0, p1, p2} per mode-set; dot clock = 3.9064 MHz × p1 × 2^p2 / p0). Until
the synthesiser and both period registers are programmed, the event runs
at a nominal 60 Hz. This retrace is separate from the 60.15 Hz frame tick
that feeds VIA1 CA1.

Scanout geometry derives from the blank-pair timing registers:
width = (hsblank − heblank) × 2, height = (vsblank − veblank) / 2. The
pitch is used only as the line stride: the ROM's 640×480 32 bpp mode
programs pitch 2592 (640 × 4 plus a 32-byte pan margin).

### 3.5 The shared video half (`tnt_fb.c`)

The RaDACal and Platinum's DACula are one RAMDAC design, so their common
part is written once: the address, cursor-palette and CLUT ports at Grand
Central `+$1B000` (`tnt_dac_port_read`/`_write`; each chip decodes its own
indexed register port at `+$20`), the palette (`tnt_dac_pal_t`: the CLUT
and the eight-entry cursor palette), the depth code and the table it
selects, the hardware-cursor composite, the retrace arithmetic and scan-line
position, and the host buffers and `machine.video` node. Each chip keeps
its CRTC, clock, register file, VRAM decode and VBL wiring.

## 4. Object-model / shell surface

`machine.board.display_bridge.display` (the PCI card node, with its
generic header and BARs); the built-in port's monitor choice; the `vram`
machine option. The depth Mac OS saves in NVRAM is `gc.control_depth`
([grand_central.md](grand_central.md) §3.4).

## 5. Checkpointing

The card's block (`control_pci_save`) is the chip: registers, RaDACal,
monitor strap, synthesiser packets and VRAM. The display descriptor is
marked stale after a load.

## 6. Testing

`tnt-rom-ladder` (the ROM's own driver painting the gray desktop against a
screen golden), `tnt-monitor` (the monitor rows, the 17″ and 20″
multiple-scan displays), `suite-tnt` (depths, `pm7500-76-8bpp-restart`),
`suite-tnt-1997`.

## 7. Known debts

- Only the eight passive sense codes and the three multiple-scan rows are
  offered; monitors Apple told apart by per-line strapping are not modelled.
- The default VRAM is 4 MB, not the 2 MB the 7500/8500 shipped with (§3.1).

## 8. See also

- [platinum.md](platinum.md) — the 7200's video, the other user of `tnt_fb.c`
- [grand_central.md](grand_central.md), [bandit.md](bandit.md)
- [core/peripherals/pci.md](../../core/peripherals/pci.md)
