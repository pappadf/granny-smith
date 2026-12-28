# DAFB display modes and VRAM depth ceilings

The **D**irect **A**ccess **F**rame **B**uffer is the built-in video controller
in the Quadra 700, 900 and 950 [1] [2] [4]. The 950 uses 80 ns VRAM and a
modified video circuit that adds a 16-bit "Thousands" mode, so its capabilities
differ from the 700/900 [4] pp. 6–7.

The tables below are Apple's published **maximum** colour depth per display
timing and VRAM fit [1] [3]. Lower supported depths can also be selected [3]
Part 3. They describe **the hardware**, not this emulator — see
[Appendix A](#appendix-a-granny-smith-implementation-notes) before treating a
row as a test target. The DAFB itself — its register file, pixel formats, scan
timing and monitor-sense protocol — is [dafb.md](dafb.md); the machine pages
are [q700.md](q700.md), [q900.md](q900.md) and [q950.md](q950.md).

## 1. Quadra 700 and 900

The table is [3] Part 3, whose rows for the 12-inch RGB, 13-inch, 15-inch
portrait, two-page, NTSC and PAL displays agree with the Quadra 700 developer
note's Table 1-1 [1] p. 16. "512 KB", "1 MB" and "2 MB" are one, two and four
of the four 512 KB VRAM banks [1] p. 16 [3] Part 1; a 1.5 MB configuration is
not supported [3] Part 3. Resolutions are given horizontal × vertical; [3] prints the
12-inch RGB as 384 × 512. For PAL and NTSC, [3] gives the same ceilings for the
underscan and overscan rasters; the 24-bit PAL row needs the PAL monitor cabled
with its extended sense code [3] Part 3.

| Display timing            | Resolution      | 512 KB VRAM | 1 MB VRAM   | 2 MB VRAM   |
| ------------------------- | --------------: | ----------: | ----------: | ----------: |
| 12-inch RGB               | 512 × 384       | 8-bit       | **24-bit**  | **24-bit**  |
| 12-inch monochrome        | 640 × 480       | 8-bit       | 8-bit       | 8-bit       |
| 13-inch RGB / VGA         | 640 × 480       | 8-bit       | 8-bit       | **24-bit**  |
| Super VGA                 | 800 × 600       | 8-bit       | 8-bit       | **24-bit**  |
| 15-inch portrait mono     | 640 × 870       | 4-bit       | 8-bit       | 8-bit       |
| 16-inch colour            | 832 × 624       | 8-bit       | 8-bit       | **24-bit**  |
| Two-page monochrome       | 1152 × 870      | 4-bit       | 8-bit       | 8-bit       |
| 21-inch colour            | 1152 × 870      | 4-bit       | 8-bit       | 8-bit       |
| PAL, convolution enabled  | Interlaced PAL  | unavailable | 8-bit       | 8-bit       |
| PAL, no convolution       | Interlaced PAL  | 8-bit       | 8-bit       | **24-bit**  |
| NTSC, convolution enabled | Interlaced NTSC | unavailable | 8-bit       | 8-bit       |
| NTSC, no convolution      | Interlaced NTSC | 8-bit       | 8-bit       | **24-bit**  |

The Quadra 700's minimum VRAM is **512 KB** and the Quadra 900's **1 MB**: that
is the VRAM soldered to each logic board. Both expand to 2 MB with 256 KB
(128K × 16) VRAM SIMMs, six sockets on the 700 and four on the 900 [1] p. 16
[2] p. 14 [3] Part 3.

## 2. Quadra 950

The Quadra 950 has **1 MB of 80 ns VRAM**, with sockets to expand it to
**2 MB** [4] pp. 6–7. It supports the same displays as the Quadra 900 and adds
16 bits per pixel (32,768 colours, "Thousands"), which gives the displays too
large for 24 bits a step above 8 bits [4] pp. 4, 6–7.

The 12-inch RGB, 13-inch, 16-inch, 19-inch and 21-inch colour rows are stated
in [4] p. 7. The monochrome rows (12-inch, 15-inch portrait, 21-inch) are the
Quadra 900's 1 MB and 2 MB ceilings from §1 [3] Part 3, which [4] does not
change (*inferred*, since [4] adds the 16-bit mode only). The 19-inch display's
1 MB ceiling is *inferred*: [4] p. 7 states only its 2 MB depth, and
1024 × 768 at 16 bits needs 1.5 MB.

| Display timing        | Resolution | 1 MB VRAM  | 2 MB VRAM  |
| --------------------- | ---------: | ---------: | ---------: |
| 12-inch monochrome    | 640 × 480  | 8-bit      | 8-bit      |
| 12-inch RGB           | 512 × 384  | **24-bit** | **24-bit** |
| 13-inch RGB / VGA     | 640 × 480  | **16-bit** | **24-bit** |
| 16-inch colour        | 832 × 624  | **16-bit** | **24-bit** |
| 15-inch portrait mono | 640 × 870  | 8-bit      | 8-bit      |
| 19-inch colour        | 1024 × 768 | 8-bit      | **16-bit** |
| 21-inch monochrome    | 1152 × 870 | 8-bit      | 8-bit      |
| 21-inch colour        | 1152 × 870 | 8-bit      | **16-bit** |

The 950 also supports the Quadra 900's VGA, 800 × 600 SVGA, NTSC and PAL
timings [3] Part 2 [4] p. 4; [4] does not give their ceilings (§4).

## 3. The "24-bit" nuance

On the Quadra 700/900 each 24-bit pixel occupies a full **32-bit longword** in
VRAM [3] Part 1. "24-bit colour" is therefore effectively a **32-bpp
framebuffer**, which is why 640 × 480 at 24-bit needs 2 MB rather than fitting
into 1 MB [3] Part 1:

```
640 x 480 x 4 bytes = 1,228,800 bytes  -> over 1 MB, under 2 MB
```

At that depth and resolution each row is 4096 bytes (1024 pixels), and
successive rows fall in successive VRAM banks, modulo 4 [3] Part 1. Read the
tables with that in mind: a "24-bit" cell is a statement about VRAM consumption
as much as about colour. [3] writes these cells as 32 bpp.

## 4. Open questions

1. **Quadra 950 VGA, SVGA, NTSC and PAL ceilings.** [4] lists no depths for these
   timings; whether the 16-bit mode is offered on them at 1 MB is not known.
2. **Quadra 950 monochrome and 19-inch 1 MB rows** (§2) are inferred, not read
   from an Apple table.
3. **Quadra 950 16-bit row pitch and bank interleave.** [3] gives the 32 bpp
   row layout for the 700/900 only; the 950's layout at 16 bits is not
   documented here.
4. **Quadra 700 two-page row.** The scan of [1] Table 1-1 prints the two-page
   row's values one column to the right; [3] gives 4/8/8 bpp, which is the
   reading used in §1.

## Appendix A. Granny Smith implementation notes

These ceilings are the hardware's, and the emulator does not assert every row
of them. The monitor-sense range is implemented, however — both the passive
codes and the extended (tie-matrix) probe ([dafb.md](dafb.md) §3.5) —
and `suite-quadra` exercises it end to end: `q700-dafb-senses` drives the
whole sense range ROM-only, and `q700-75-monitors` pixel-matches the two
desktop geometries worth a Finder, 832 × 624 and 1152 × 870. The
depth axis follows the PCBR0/PCBR1 fields: 1, 2, 4 and 8 bpp, plus 16 bpp on
the AC842a's x555 mode and 24-bit as 32-bpp XRGB
([dafb.md](dafb.md) §3.2).

So this file is best read alongside the hardware tables: the rows a guest
configuration can actually reach are the ones the sense code and the VRAM
sizing pick, and the tables above say what the ceiling of each combination is.

## References

1. Apple Computer, Inc., *Macintosh Quadra 700 Developer Note*, Developer Technical
   Publications, 1991 — p. 16, "Video" and Table 1-1 (display monitors and pixel depths for
   different amounts of VRAM).
2. Apple Computer, Inc., *Macintosh Quadra 900 Developer Note*, Developer Technical
   Publications, 1991 — p. 14, "Video".
3. D. Adams, Apple Computer, Inc., "Macintosh Quadra Built-In Video", Parts 1–3 (Part 1,
   video architecture; Part 2, supported display configurations; Part 3, VRAM
   configurations), comp.sys.mac.hardware, 25 November 1991; also issued as Macintosh
   Technical Note HW 26, *Macintosh Quadra Built-In Video*.
4. Apple Computer, Inc., *Macintosh Quadra 950 Developer Note*, Developer Technical
   Publications, 1992 — p. 4 (summary of features), pp. 6–7 ("Faster video hardware",
   "Improved video on large monitors").
