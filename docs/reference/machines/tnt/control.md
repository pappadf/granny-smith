# Control and RaDACal — the TNT onboard video

> **Partial** — the registers below are the ones the sources establish; the
> gaps are in §6.
<!-- gs-doc-status: partial -->

Control (Apple 343S1154) is the display controller of the Power Macintosh
7300, 7500, 7600, 8500 and 8600: it generates video timing and addresses
the frame buffer. It sits on the display (VCI) bus behind the Chaos bridge
([bandit.md](bandit.md) §3.10), and works with the RaDACal, the RAMDAC
whose byte registers Grand Central decodes at `+$1B000`
([grand-central.md](grand-central.md) §2.5). The 7200 has Platinum in its
place ([platinum.md](platinum.md)); the 9500 and 9600 have no onboard video.

## 1. Overview

### 1.1 What the part is

"Control, a custom IC, provides addressing and control for the video
subsystem", while Chaos buffers its data to the processor bus; "the timing
on the video bus is synchronous with the main system bus" [1] pp. 20–21.
The frame buffer is VRAM in four 1 MB SIMM slots, 2 MB or 4 MB fitted
([tnt.md](tnt.md) §2.4).

### 1.2 Machines that carry it

| Machine | Control | Reference |
|---|---|---|
| Power Macintosh 7500, 8500 | yes | [pm7500.md](pm7500.md), [pm8500.md](pm8500.md) |
| Power Macintosh 7300, 7600, 8600 | yes | [pm7300.md](pm7300.md), [pm7600.md](pm7600.md), [pm8600.md](pm8600.md) |
| Power Macintosh 9500, 9600 | no onboard video | [pm9500.md](pm9500.md) |
| Power Macintosh 7200 | Platinum instead | [platinum.md](platinum.md) |

### 1.3 As a PCI function

Control is device 11 on the Chaos bus, `control` (`AAPL,343S1154`) in the
device tree [4]. It has two memory BARs: `$14`, a 4 KB register block, and
`$18`, a 64 MB VRAM aperture [4]. Open Firmware sizes and assigns both
inside the `$90000000` VCI space; on a 7500 it assigns VRAM at `$90000000`
and the registers at `$94000000` [4] (*observed*).

## 2. Register file

### 2.1 Control's registers

32 little-endian 32-bit registers on `$10` centres in the BAR `$14` block
[2] (`struct control_regs`):

| Index | Offset | Name | Use |
|---|---|---|---|
| 0 | `+$000` | `vcount` | vertical counter, read |
| 2 | `+$020` | `vsblank` | vertical start of blank (end of active), half-lines |
| 3 | `+$030` | `veblank` | vertical end of blank (start of active), half-lines |
| 7 | `+$070` | `vperiod` | vertical period, half-lines |
| 9 | `+$090` | `hperiod` | horizontal period − 2, in 2-pixel units |
| 10 | `+$0A0` | `hsblank` | horizontal start of blank, 2-pixel units |
| 11 | `+$0B0` | `heblank` | horizontal end of blank, 2-pixel units |
| 18 | `+$120` | `ctrl` | display control: `$400` blanks the raster; `$03`/`$30` gate the syncs |
| 19 | `+$130` | `start_addr` | frame buffer start, low 5 bits zero |
| 20 | `+$140` | `pitch` | bytes between scan lines |
| 21 | `+$150` | `mon_sense` | monitor sense: drive and read the three sense lines |
| 22 | `+$160` | `vram_attr` | VRAM bank enable and geometry (`$31`, `$39`, `$51` observed) |
| 23 | `+$170` | `mode` | depth and mode, with RaDACal `$20` |
| 25 | `+$190` | `intr_ena` | interrupt enable |
| 26 | `+$1A0` | `intr_stat` | interrupt status |

The remaining indices are timing registers [2] whose individual function
the sources here do not pin down (§6).

### 2.2 RaDACal

Byte-wide index/data cells on `$10` centres at Grand Central `+$1B000`
[3]: address `+$00`, cursor palette `+$10`, indexed register data `+$20`,
CLUT `+$30`. Indexed register `$20` holds the depth in bits 3:2 (0, 1, 2 =
8, 16, 32 bpp) and the hardware-cursor enable in bit 1; `$21` the VRAM bank
select; `$10`/`$11` the cursor's X position, high and low [2], [3].

## 3. Behaviour

### 3.1 Raster geometry

Active width is (`hsblank` − `heblank`) × 2 pixels and active height
(`vsblank` − `veblank`) / 2 lines. The line total is (`hperiod` + 2) × 2
pixels and the frame total `vperiod` / 2 lines [2]. `pitch` is only the
line stride: the ROM's 640×480 32 bpp mode programs 2592, 640 × 4 plus a
32-byte margin [4] (*observed*).

### 3.2 Frame buffer

VRAM is two 2 MB banks seen through the BAR `$18` aperture. The usable
frame buffer is in the `+$800000` half, with pixel 0 sixteen bytes past
the programmed start [2]. The 16 bytes before each line hold the RaDACal's
hardware-cursor plane: 8 bytes, 16 pixels at 4 bits per row (bit 3 opaque,
bits 2:0 an index into the eight-entry cursor palette), the row stride being
the current pitch [4] (*observed*). The ROM's sizing probe writes and reads
back at `+$600000` and `+0` under `vram_attr` `$31` and `$39`; with both
banks fitted, bank 2 shows through at `+$600000` [4] (*observed*).

### 3.3 Pixel clock

The pixel clock is not in Control's register space: the video driver
programs a clock synthesiser on Cuda's I2C bus, device `$50`, with three
packets per mode-set carrying {p0, p1, p2}. The dot clock is
3.9064 MHz × p1 × 2^p2 / p0 [4] (*inferred* from the values the ROM writes
and the rasters it produces). The ROM's 640×480 mode writes {14, 27, 2}
(30.135 MHz) over 864 × 525, 66.4 Hz; its 1152×870 mode {11, 35, 3}
(99.44 MHz) over 1456 × 915, 74.6 Hz [4] (*observed*).

### 3.4 Retrace interrupt

The vertical-retrace interrupt is bit 2 of `intr_ena` and `intr_stat`, and
reaches Grand Central as source 26 [4] (*observed*: the System's video
driver toggles Grand Central mask bit 26 as it writes `intr_ena`). Bit 3 of
`intr_ena` gates the output; the System driver acknowledges each retrace by
writing `intr_ena` `$C`, `$4`, `$C`, and does not write `intr_stat` [4]
(*observed*). The line stays asserted until acknowledged.

### 3.5 Monitor sense

`mon_sense` drives and reads the three sense lines. The ROM reads the raw
code with no line driven, then the extended answers with one line driven
low at a time, and picks its timing set from the result [4]. Sense code 6
with extended answer `$2B` (the 13″/14″ RGB) selects 640×480; code 0 (all
three lines grounded) selects 1152×870 [4] (*observed*). The multiple-scan
displays answer code 6 with extended answers `$03`, `$0B` and `$23`, and
the ROM starts them at 640×480, 832×624 and 1152×870 [4] (*observed*).

## 4. Programming model

At startup Open Firmware probes the VCI bus, assigns Control's BARs and
builds the `control` node; its own console uses the 640×480 mode. Mac OS's
driver (`mtej` in the ROM) reads the monitor sense, programs the
synthesiser over Cuda, the timing registers, `pitch`, `start_addr`, the
RaDACal depth and CLUT, and enables the retrace interrupt; during a
mode-set it enables `$4`, then `$C`, and spin-polls `intr_stat` bit 2 [4]
(*observed*). The depth Mac OS chooses is saved in the `'gprf'` Name
Registry property in NVRAM ([grand-central.md](grand-central.md) §2.6).

## 5. Quirks & errata

- In the direct-colour modes the RaDACal's table stays in the pixel path:
  MkLinux's console draws palette indexes into 32 bpp pixels and relies on
  it [3] (*observed*).
- With one bank fitted, the 8500's driver places its frame in the second
  bank's window (`vram_attr` bit 3; `ScrnBase $90E00210`, where the 7500's is
  `$90800210`) [4] (*observed* with one bank populated; §6 item 2).

## 6. Open questions

1. The function of Control registers not listed in §2.1.
2. Which VRAM bank the shipped 2 MB fills on the 8500 and 8600, and how the
   ROM sizes a one-bank board.
3. The synthesiser part and its exact M/N/P law (§3.3 is inferred).
4. The monitors Apple distinguishes by per-line strapping beyond the eight
   passive codes and the multiple-scan rows.
5. The `vram_attr` encoding beyond the values the ROM writes.

## Appendix A. Granny Smith implementation notes

The model is [internals/machines/tnt/control.md](../../../internals/machines/tnt/control.md).

## References

1. Apple Computer, Inc., *Developer Note: Power Macintosh 7500 and Power
   Macintosh 8500 Computers*, Developer Press, 1995 — §"Video Subsystem",
   §"Video Subsystem ICs", §"Video Frame Buffer" and §"Video Bus", pp. 20–21.
2. Linux kernel, `drivers/video/fbdev/controlfb.c` and `controlfb.h`
   (the Control frame-buffer driver): `struct control_regs`, the timing and
   offset conventions.
3. MkLinux DR3, the Power Macintosh Control video driver
   (`video_control.c`): the RaDACal address and its register use.
4. Power Macintosh 7500/8500 ROM (1995, checksums `96CD923D` and
   `9630C68B`): the Open Firmware `control` node and its FCode, the ROM's
   mode tables and its `mtej` display driver, as executed (disassembly and
   observed behaviour).
