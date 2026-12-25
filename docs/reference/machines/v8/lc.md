# Macintosh LC

> 🚧 **Placeholder** — this page is planned but not yet written.
<!-- gs-doc-status: stub -->

The first V8 board (1990): a 68020 at 15.6672 MHz with no PMMU and no FPU, 2 MB of RAM soldered, two SIMM sockets, a VRAM SIMM socket, an external monitor port and one processor-direct slot [1] ch. 1. The family-level facts are in [v8.md](v8.md). This page is a partial stub: the facts below are sourced; the sections marked TODO are not yet written.

## 1. Identity

| Property | Value |
|---|---|
| CPU | MC68020, 15.6672 MHz; no FPU on board (the V8 decodes one on a PDS card) [1] pp. 7, 9 |
| ROM | 512 KB, four 128K × 8 parts, checksum `$350EACF0`; 4 MB of space reserved [1] p. 11 |
| RAM | 2 MB soldered plus two SIMM sockets taking 2, 4 or 8 MB: 2, 4, 6 or 10 MB in all [1] p. 11 |
| VRAM | a 68-pin SIMM: 256 KB standard, 512 KB optional [1] p. 12 |
| Machine-ID strap | VIA1 PA6/PA4/PA2/PA1 = 1/1/1/0, shared with the LC II [2] |
| BoxFlag | 13 (Gestalt machine type 19), *observed* under System 6.0.8 to 7.5.3 [3] |

## 2. Deltas vs the family doc

The LC is the reference board of [v8.md](v8.md) §3; the LC II [2] is this
board with a 68030 and 4 MB soldered. What the 68020 changes:

- **The V8 decodes both address maps itself.** No PMMU stands between the
  CPU and the decoder, so the V8 implements "two memory address-mapping
  modes, a 24-bit mode and a 32-bit mode", a control bit choosing between
  them [1] p. 9. In the 24-bit map "the highest address byte (8 bits) is
  not used, and all addressable devices appear in the 16 MB address space":
  RAM `$000000-$9FFFFF`, ROM `$A00000-$DFFFFF`, the PDS `$E00000-$EFFFFF`,
  I/O `$F00000-$FFFFFF`, VRAM `$F40000-$FBFFFF` [1] Table 1-1, p. 9. An
  access to `$FFFFFF` (24-bit) or `$FFFFFFFF` (32-bit) takes a bus error
  [1] p. 10.
- **The map select is bit 3 of the pseudo-VIA2's data register B**
  (`$50F26000`, 24-bit `$F26000`): 0 selects the 24-bit map, 1 the 32-bit
  map. *Observed*: the ROM's addressing-mode switch writes `$87` there
  through the 32-bit address and `$8F` through the 24-bit one [3]. The PDS
  carries the selected map as `/FC3` (low = 24-bit) [1] p. 25.
- **RAM in 24-bit mode.** The 24-bit map has room for the full 10 MB, but
  *observed*: at 10 MB in 24-bit mode the ROM gives the System 8 MB (BufPtr
  just below `$800000`); in 32-bit mode all 10 MB [3].

## 3. Per-subsystem wiring

- **ADB microcontroller**: a Motorola 68HC05 with the ADB, real-time clock,
  parameter RAM, power-on reset and keyboard reset/NMI functions; it also
  drives the DFAC's eight control bits [1] p. 4, p. 17.
- **Sound**: the V8's ASC subset, monaural, no wavetable mode, FIFO buffers
  in main RAM; sound input through the DFAC [1] pp. 4, 17.
- **Video**: the 12" RGB (512 × 384, up to 8 bpp with 256 KB of VRAM, 16 bpp
  with 512 KB), the 13" RGB and the 640 × 480 monochrome display (4 bpp with
  256 KB, 8 bpp with 512 KB); with no monitor connected the 512 × 384 timing
  is selected automatically [1] p. 12.

> **TODO** — the remaining wiring (SWIM, the Combo's SCC and 5380).

## 4. Expansion

One 96-pin processor-direct slot carrying the 68020's full data bus, which
answers as NuBus slot `$E` [1] p. 10, p. 23, p. 31.

> **TODO** — the slot's signals and timing.

## 5. Boot sequence summary

> **TODO**

## 6. Open questions

- Whether the V8's map-select bit resets to the 32-bit map (the ROM writes
  it before any access that would tell).
- Why the ROM limits the 24-bit RAM to 8 MB on a map that decodes 10 MB.

## References

1. Apple Computer, *Macintosh LC Computer Developer Note* (1990).
2. Apple Computer, *Macintosh LC II Developer Note* (1992).
3. Macintosh LC ROM disassembly and observed guest behaviour, `$350EACF0`.
