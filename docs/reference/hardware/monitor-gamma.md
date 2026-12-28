# Monitor gamma: the correction tables of Apple's display drivers

Which gamma table each Macintosh ROM and display-card ROM loads by default
for each monitor, what the tables contain, and where the ROMs disagree. The
mechanism (the sResource entries and the driver calls) is specified in
[declaration-rom.md](nubus/declaration-rom.md) §6.3 and §11.

## 1. Overview

A Macintosh display driver writes its colours to the DAC through a **gamma
table**: for each channel, 256 bytes giving the byte to send for each level.
The table corrects for the monitor: a video display's light is not
proportional to its input, so the driver bends the levels the other way [1].

Each monitor a ROM's driver supports has a video sResource, and that
sResource's gamma directory (`sGammaDir`, entry ID 64) lists the tables that
fit the monitor. The first, ID 128, is the default: the driver loads it when it
opens. The others are what the Monitors control panel offers when Options is
clicked with the Option key held, together with tables an extension file
supplies as `gama` resources [1].

The tables say what a driver sends, not what a monitor does with it. No
measurement of any of these monitors is among the sources of this page (§6).

## 2. The tables

Apple's ROMs share one small set of 8-bit, 256-entry tables. The same name has
the same bytes in every ROM examined, with the exceptions below. "Power" is the
exponent *p* in `out = 255 · (in / 255)^p` that fits the middle of the table.

| Table | Channels | First, last byte | Power | Contents |
|---|---|---|---|---|
| `Mac Std Gamma` | 1 | 0, 255 | 0.70 | Appendix A |
| `Mac RGB Gamma` | 1 | 5, 255 | 0.78 | Appendix B |
| `Mac Gray Gamma` | 1 | 0, 255 | 0.53 (dark) to 0.66 (light) | Appendix C |
| `Page-White Gamma` | 3 | 0; 255, 247, 214 | 0.69 to 0.76 | Appendix D |
| `NTSC/PAL Gamma` | 3, all alike | 0, 255 | about 2 | Appendix E |

- **Other names.** `Mac Std Gamma` is called `Mac HiRes Std Gamma` in the
  512 KB ROMs, `Mac Standard Gamma` in the PCI Power Macintosh ROMs and
  `Mac II High-Res Gamma table` in the first Display Card 8•24 GC ROMs.
  `Mac RGB Gamma` is `Mac RGB Std Gamma` and `Mac II Medium-Res Gamma table`
  there; `Mac Gray Gamma` is `Mac Portrait Std Gamma`, `Mac II Portrait Gamma
  table` and `Mac II two page Gamma table`.
- **`Mac Gray Gamma` with the bytes of `Mac RGB Gamma`.** In the ROMs of the
  PCI Power Macintosh 7200 to 9600 and of the Network Servers, both native
  video drivers carry a table named `Mac Gray Gamma` whose 256 bytes are those
  of Appendix B, not Appendix C (*observed*, in all nine images examined). A
  second copy follows under the name `Mac RGB Gamma`. No copy of Appendix C is
  in these ROMs.
- **`Mac RGB Gamma` does not reach black.** Its first byte is 5, so black is
  sent as (5, 5, 5).
- **`Page-White Gamma`** is the only one with unequal channels: white is sent as
  (255, 247, 214), which is cream on a monitor with a neutral response.
- The Power Macintosh 5200's and the PCI machines' ROMs add
  `Active Color LCD Gamma`, for a flat panel.
- ATI's cards (the Mach64 GX and the Rage 128 GL, and the Rage Pro of the
  Power Macintosh G3) carry the first four under the same names. Their
  `Mac Std Gamma` is Appendix A to within one step (*observed* on the palette
  each driver loads).
- `gama` resources on Mac OS disks repeat the same tables. The Display
  Card 8•24 GC's system extension carries `Page-White Gamma` and, for the
  monochrome monitors, the bytes of Appendix C.

## 3. The default table by monitor

"Sense" is the monitor's code on the sense lines ([display-card-8-24.md](nubus/cards/display-card-8-24.md)
§3.1 for the codes). "8•24", "8•24 GC" and "24AC" are the Macintosh Display
Cards. The declaration ROMs were read from the images; for the PCI machines'
native drivers the table is the one found in the palette after a start
(*observed*).

| Monitor | Sense | Default table | Loaded by | Alternatives offered |
|---|---|---|---|---|
| 13" RGB, 640 × 480 | 6 | Mac Std | every ROM | Page-White on the 24AC |
| 12" monochrome, 640 × 480 | 6 | Mac Std (it has the 13" RGB's code) | every ROM | |
| 16" RGB, 832 × 624 | ext. $2D | **Page-White** | 8•24, 8•24 GC (rev B), Quadra 700/900 | Mac Std |
| | | **Mac Std** | Quadra 950, Centris/Quadra 610–800, LC III to LC 630 and Quadra 605, Quadra 840AV/660AV, Power Macintosh 6100–8100, 24AC | Page-White |
| 21" RGB, 1152 × 870 | 0 | **Page-White** | 8•24, 8•24 GC (rev B), Quadra 700/900 | Mac Std |
| | | **Mac Std** | Quadra 950, Centris/Quadra 610–800, LC 475 and Quadra 605, Quadra 840AV/660AV, 24AC, Power Macintosh 7200/7500, Mach64 GX, Rage 128 | Page-White (68K ROMs and the 24AC) |
| 12" RGB, 512 × 384 | 2 | **Mac RGB** | 8•24, 8•24 GC, LC, LC II, LC III and later, all Quadras, Power Macintosh 6100–8100, 7200, 7500 | |
| | | **Mac Std** | IIci, IIfx and IIsi ROMs (RBV video) | |
| 15" Portrait (monochrome), 640 × 870 | 1 | **Mac Gray** | 8•24, 8•24 GC, 24AC, IIci, IIsi, LC III and later, all Quadras, Power Macintosh 6100–8100 | |
| | | **Mac RGB's bytes** (§2) | Power Macintosh 7200, 7500 | |
| 21" Two-Page (monochrome), 1152 × 870 | 3 | **Mac Gray** | 8•24, 8•24 GC, 24AC, all Quadras | |
| | | **Mac RGB's bytes** (§2) | Power Macintosh 7200 | |
| 15" Color Portrait, 640 × 870 | 5 | Mac Std | every ROM that has it | Page-White (not the Quadra 700/900) |
| 19" RGB, 1024 × 768 | ext. $3A | Mac Std | Quadra 950, 840AV, 24AC | Page-White |
| VGA, 640 × 480; SVGA, 800 × 600 | ext. $17 | Mac Std | every ROM that has them | |
| Multiple Scan 15", 17", 20" | ext. $03, $0B, $23 | Mac Std | Power Macintosh 7500, Mach64 GX | |
| NTSC and PAL encoders | ext. $14, $00 | Mac Std | Quadra 840AV/660AV, Power Macintosh 6100–8100 (the CIVIC records) | NTSC/PAL |
| Built-in 10" colour, 512 × 384 | 2 | Mac RGB | Color Classic, Color Classic II | |
| Built-in 14" colour, 640 × 480 | 6 | Mac Std | LC 520, 550, 575 | |

- **The 512 × 342 screens** of the compact Macintoshes are one bit deep and
  have no table: black and white are the ends of the scale.
- **The first 8•24 GC ROMs** (1.0a16 and 1.0) have neither the 16" nor the 21"
  RGB; revision B (1.1) adds both.
- **Depth.** On indexed depths the table is applied to each palette entry. In the
  direct depths it is loaded into the DAC as a ramp.

## 4. Where the ROMs disagree

Five monitors have two default tables:

- **16" and 21" RGB: Page-White or Mac Std.** The 1991 ROMs load Page-White and
  offer Mac Std; from the Quadra 950 (1992) on it is the reverse. The two tables
  stay available on both.
- **12" RGB: Mac RGB or Mac Std.** Only the 512 KB ROMs that drive the RBV load
  Mac Std. Of these the IIci's (1989) and the IIfx's (1990) are older than the
  monitor. The IIsi came out together with the LC and the 12" RGB in October
  1990, and its RBV records still name Mac Std where the LC's ROM names Mac RGB
  for the same monitor and even for its own RBV records.
- **15" Portrait and 21" Two-Page: Mac Gray or Mac RGB's bytes.** Only the PCI
  Power Macintosh ROMs differ, and there the table is still *named* Mac Gray:
  probably a data error (*inferred*).

## 5. What a default table says about its monitor

If a driver's default is taken to make the picture neutral on the monitor it is
for, the monitor's own response is the inverse of the table, up to a common
reference. `Mac Std Gamma` is the natural reference: it is the default of the
13" RGB and of most others. A monitor whose default is another table *T* then
shows the byte *T*(*i*) as the 13" RGB shows `Mac Std`(*i*). That is an
*inference* from the software, not a property of the tubes that anyone measured,
and where two ROMs disagree (§4) only one of the two tables can be neutral.

## 6. Open questions

1. **The response and white point of the monitors.** No measurement or factory
   specification of any of them was found.
2. **Why the default for the 16" and 21" RGB changed** from Page-White to Mac Std
   between the Quadra 700/900 and the Quadra 950.
3. **Whether the PCI ROMs' `Mac Gray Gamma` is an error**, and whether a later
   Mac OS file replaces it. The Power Macintosh G3's ROMs carry Appendix C again.
4. **The AudioVision 14 Display's** table on the Power Macintosh 6100–8100: its
   record was not told apart from the other 640 × 480 ones.

## Appendix A. `Mac Std Gamma`

One channel, 256 bytes; the offset is the input level.

```text
00: 00 05 09 0B 0E 10 13 15 17 19 1B 1D 1E 20 22 24
10: 25 27 28 2A 2C 2D 2F 30 31 33 34 36 37 38 3A 3B
20: 3C 3E 3F 40 42 43 44 45 47 48 49 4A 4B 4D 4E 4F
30: 50 51 52 54 55 56 57 58 59 5A 5B 5C 5E 5F 60 61
40: 62 63 64 65 66 67 68 69 6A 6B 6C 6D 6E 6F 70 71
50: 72 73 74 75 76 77 78 79 7A 7B 7C 7D 7E 7F 80 81
60: 81 82 83 84 85 86 87 88 89 8A 8B 8C 8C 8D 8E 8F
70: 90 91 92 93 94 95 95 96 97 98 99 9A 9B 9B 9C 9D
80: 9E 9F A0 A1 A1 A2 A3 A4 A5 A6 A6 A7 A8 A9 AA AB
90: AB AC AD AE AF B0 B0 B1 B2 B3 B4 B4 B5 B6 B7 B8
A0: B8 B9 BA BB BC BC BD BE BF C0 C0 C1 C2 C3 C3 C4
B0: C5 C6 C7 C7 C8 C9 CA CA CB CC CD CD CE CF D0 D0
C0: D1 D2 D3 D3 D4 D5 D6 D6 D7 D8 D9 D9 DA DB DC DC
D0: DD DE DF DF E0 E1 E1 E2 E3 E4 E4 E5 E6 E7 E7 E8
E0: E9 E9 EA EB EC EC ED EE EE EF F0 F1 F1 F2 F3 F3
F0: F4 F5 F5 F6 F7 F8 F8 F9 FA FA FB FC FC FD FE FF
```

## Appendix B. `Mac RGB Gamma`

One channel.

```text
00: 05 07 08 09 0B 0C 0D 0F 10 11 12 14 15 16 18 19
10: 1A 1C 1D 1E 20 21 22 23 24 26 28 29 2A 2C 2D 2F
20: 30 31 33 34 36 37 38 39 3A 3C 3D 3E 40 41 42 43
30: 44 45 46 48 49 4B 4C 4D 4E 4F 50 51 52 53 54 55
40: 57 58 59 5A 5B 5C 5D 5E 5F 60 61 63 63 65 65 67
50: 67 69 6A 6B 6C 6D 6E 6F 70 71 72 73 74 75 76 77
60: 78 79 7A 7A 7B 7C 7D 7E 7F 81 82 83 83 84 85 86
70: 87 88 89 8A 8B 8C 8D 8E 8E 90 90 91 92 93 93 94
80: 95 96 97 98 99 9A 9B 9C 9D 9E 9F A0 A0 A1 A2 A3
90: A4 A4 A5 A6 A7 A8 A9 AA AA AC AD AD AE AE B0 B1
A0: B2 B3 B3 B4 B5 B6 B7 B8 B9 B9 BA BB BC BD BE BF
B0: BF C0 C1 C2 C2 C3 C4 C5 C6 C7 C8 C9 CA CB CC CD
C0: CD CE CE CF D0 D1 D2 D3 D3 D4 D5 D6 D6 D7 D8 D8
D0: D9 DA DB DC DD DE DE DF E0 E1 E1 E2 E3 E4 E4 E5
E0: E6 E7 E7 E8 E9 EA EB EC ED EE EE EF EF F0 F1 F2
F0: F3 F3 F4 F5 F6 F7 F8 F8 F9 F9 FA FB FC FD FE FF
```

## Appendix C. `Mac Gray Gamma`

One channel.

```text
00: 00 0A 14 1D 23 26 2B 2E 30 32 34 37 39 3B 3C 3E
10: 40 41 42 44 45 47 48 4A 4B 4D 4E 4F 50 51 52 54
20: 55 56 57 58 5A 5B 5C 5D 5E 5F 60 61 63 64 65 66
30: 67 68 69 6A 6B 6C 6D 6E 6F 70 71 71 72 73 74 75
40: 76 77 78 79 7A 7B 7C 7D 7E 7F 80 80 81 82 83 84
50: 84 85 86 87 88 89 8A 8A 8B 8C 8D 8E 8F 90 90 91
60: 92 92 93 94 95 96 97 97 98 99 9A 9A 9B 9C 9D 9E
70: 9E 9F A0 A1 A1 A2 A3 A3 A4 A5 A6 A7 A7 A8 A9 AA
80: AA AB AC AD AD AE AF AF B0 B1 B2 B2 B3 B4 B4 B5
90: B6 B6 B7 B7 B8 B9 B9 BA BB BC BC BD BE BE BF C0
A0: C0 C1 C2 C2 C3 C4 C5 C5 C6 C6 C7 C8 C8 C9 CA CB
B0: CC CD CD CE CF CF D0 D0 D1 D2 D2 D3 D3 D4 D5 D6
C0: D6 D7 D7 D8 D9 D9 DA DA DB DC DD DD DE DF DF E0
D0: E0 E1 E2 E3 E3 E4 E5 E5 E6 E6 E7 E7 E8 E8 E9 EA
E0: EA EB EB EC ED ED EE EF F0 F0 F1 F2 F2 F3 F4 F4
F0: F5 F5 F6 F7 F7 F8 F9 FA FA FB FC FC FD FE FE FF
```

## Appendix D. `Page-White Gamma`

Three channels, stored red, green, blue.

Red:

```text
00: 00 03 06 09 0C 10 10 12 13 15 16 16 18 1B 1C 1E
10: 1F 22 23 26 28 2B 2C 2F 32 34 37 3A 3C 3F 40 41
20: 42 43 44 45 46 47 47 49 4A 4B 4C 4D 4E 4F 50 51
30: 52 53 54 54 56 56 57 58 59 5A 5B 5C 5D 5E 5F 60
40: 61 62 63 64 65 66 67 68 69 6A 6B 6C 6D 6E 6F 70
50: 71 72 72 73 74 75 76 77 78 79 7A 7A 7B 7C 7D 7E
60: 7F 81 82 83 83 84 85 86 87 88 89 8A 8A 8B 8C 8D
70: 8E 8F 90 91 92 93 93 94 95 96 97 98 98 99 9A 9B
80: 9C 9D 9E 9F A0 A1 A1 A2 A3 A4 A4 A5 A6 A7 A8 A8
90: A9 AA AB AC AD AD AE AF B0 B1 B2 B2 B3 B4 B5 B5
A0: B6 B7 B8 B8 B9 BA BB BC BC BD BE BF C0 C0 C1 C2
B0: C3 C3 C4 C5 C6 C6 C7 C8 C9 C9 CA CB CC CD CD CE
C0: CF D0 D1 D1 D2 D3 D4 D4 D5 D6 D7 D7 D8 D9 DA DA
D0: DB DC DD DE DE DF E0 E1 E1 E2 E3 E4 E4 E5 E6 E7
E0: E7 E8 E9 EA EA EB EC ED EE EE EF F0 F1 F1 F2 F3
F0: F4 F4 F5 F6 F7 F8 F8 F9 FA FB FB FC FD FE FF FF
```

Green:

```text
00: 00 03 06 09 0C 10 10 18 20 20 22 23 24 25 27 28
10: 29 2C 2D 2E 30 32 34 37 38 3A 3D 3F 40 41 42 42
20: 43 44 44 45 46 47 48 49 4A 4A 4B 4C 4D 4E 4F 50
30: 51 52 53 54 55 56 57 58 59 5B 5C 5D 5E 5F 60 61
40: 62 63 64 65 65 66 67 68 69 6A 6B 6C 6D 6E 6F 70
50: 71 71 72 73 74 74 75 76 77 78 79 79 7A 7B 7C 7D
60: 7E 7F 80 81 82 83 84 84 85 86 87 88 88 89 8A 8B
70: 8C 8D 8E 8E 8F 90 91 92 93 93 94 95 96 96 97 98
80: 99 9A 9A 9B 9C 9D 9E 9E 9F A0 A1 A2 A2 A3 A4 A5
90: A5 A6 A7 A8 A8 A9 AA AB AB AC AD AE AF AF B0 B1
A0: B2 B2 B3 B4 B5 B5 B6 B7 B7 B8 B9 BA BA BB BC BD
B0: BD BE BF C0 C1 C1 C2 C3 C3 C4 C5 C6 C6 C7 C8 C9
C0: C9 CA CB CC CC CD CE CF CF D0 D1 D2 D2 D3 D4 D4
D0: D5 D6 D6 D7 D8 D9 D9 DA DB DC DC DD DE DE DF E0
E0: E1 E1 E2 E3 E4 E4 E5 E6 E6 E7 E8 E9 E9 EA EB EC
F0: EC ED EE EF EF F0 F1 F2 F2 F3 F4 F4 F5 F6 F7 F7
```

Blue:

```text
00: 00 02 05 08 0A 0D 10 10 10 20 20 22 23 23 24 25
10: 25 27 28 29 2A 2C 2D 2E 2F 30 32 33 34 36 37 38
20: 3A 3C 3D 3F 40 41 41 42 42 43 44 44 45 45 46 47
30: 47 48 49 4A 4A 4B 4C 4D 4D 4E 4F 4F 51 51 52 53
40: 54 55 56 56 57 58 59 5A 5B 5C 5D 5E 5F 60 60 61
50: 62 62 63 64 64 65 66 66 67 68 69 69 6A 6B 6C 6C
60: 6D 6E 6F 6F 70 71 72 72 73 74 74 75 76 77 77 78
70: 79 79 7A 7B 7C 7C 7D 7E 7F 80 81 82 82 83 84 84
80: 85 86 86 87 88 88 89 8A 8A 8B 8C 8D 8D 8E 8F 90
90: 90 91 91 92 93 93 94 95 95 96 97 97 98 99 99 9A
A0: 9B 9B 9C 9D 9D 9E 9F A0 A0 A1 A1 A2 A3 A3 A4 A4
B0: A5 A6 A6 A7 A7 A8 A9 A9 AA AB AB AC AD AD AE AF
C0: AF B0 B0 B1 B2 B2 B3 B3 B4 B5 B5 B6 B6 B7 B8 B8
D0: B9 BA BA BB BB BC BD BD BE BF BF C0 C0 C1 C2 C2
E0: C3 C3 C4 C5 C5 C6 C6 C7 C8 C8 C9 C9 CA CB CB CC
F0: CC CD CE CE CF D0 D0 D1 D1 D2 D3 D3 D4 D4 D5 D6
```

## Appendix E. `NTSC/PAL Gamma`

Stored three times, for red, green and blue.

```text
00: 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 01
10: 01 01 01 01 01 01 01 01 01 02 02 02 02 02 02 02
20: 03 03 03 03 03 04 04 04 04 05 05 05 05 06 06 06
30: 06 07 07 07 08 08 08 09 09 09 0A 0A 0B 0B 0B 0C
40: 0C 0D 0D 0D 0E 0E 0F 0F 10 10 11 11 12 12 13 13
50: 14 14 15 16 16 17 17 18 19 19 1A 1A 1B 1C 1C 1D
60: 1E 1E 1F 20 21 21 22 23 23 24 25 26 27 27 28 29
70: 2A 2B 2B 2C 2D 2E 2F 30 31 31 32 33 34 35 36 37
80: 38 39 3A 3B 3C 3D 3E 3F 40 41 42 43 44 45 46 47
90: 49 4A 4B 4C 4D 4E 4F 51 52 53 54 55 57 58 59 5A
A0: 5B 5D 5E 5F 61 62 63 64 66 67 69 6A 6B 6D 6E 6F
B0: 71 72 74 75 77 78 79 7B 7C 7E 7F 81 82 84 85 87
C0: 89 8A 8C 8D 8F 91 92 94 95 97 99 9A 9C 9E 9F A1
D0: A3 A5 A6 A8 AA AC AD AF B1 B3 B5 B6 B8 BA BC BE
E0: C0 C2 C4 C5 C7 C9 CB CD CF D1 D3 D5 D7 D9 DB DD
F0: DF E1 E3 E5 E7 EA EC EE F0 F2 F4 F6 F8 FB FD FF
```

## References

1. Apple Computer, Inc., *Inside Macintosh*, Volume VI, Addison-Wesley, 1991,
   chapter 10, "The 'gama' Resources".
2. Apple Computer, Inc., *Designing Cards and Drivers for the Macintosh Family*,
   2nd ed., Addison-Wesley, 1990: the gamma directory and gamma tables of a
   video sResource, and the driver's SetGamma call.
3. The boot ROMs of the Macintosh IIci, IIfx, IIsi, LC, LC II, LC III, Color
   Classic, LC 475, LC 550, LC 580, LC 630, Quadra 700/900, 950, Centris 610 to
   Quadra 800, Quadra 840AV/660AV, Power Macintosh 5200, 6100–8100, 7200–9600 and
   G3, Workgroup Server 9150 and Network Server 500/700: their video sResources,
   gamma directories, native video drivers and gamma tables.
4. The declaration ROMs of the Macintosh Display Card 8•24 (revision B), Display
   Card 8•24 GC (1.0a16, 1.0, 1.1) and Display Card 24AC, and the expansion ROMs
   of ATI's Mach64 GX and Rage 128 GL cards.
