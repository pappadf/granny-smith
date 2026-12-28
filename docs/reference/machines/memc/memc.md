# The MEMC family — Centris 610/650, Quadra 610/650/800, LC 475/575, Quadra 605

> **Partial** — the board architecture, the address map and the device roster are written from
> the developer notes; the MEMC, MEMCjr, IOSB and PrimeTime register files are open (§7).
<!-- gs-doc-status: partial -->

The 1993 68040 generation built around the MEMC memory controller, the IOSB I/O controller, the
Kiwi NuBus controller and a DAFB-compatible frame-buffer controller, and its cut-down sibling built
around the MEMCjr and the PrimeTime I/O controller.

## 1. Overview & membership

### 1.1 The two board lines

The Centris 610, Centris 650 and Quadra 800 "all have the same architecture … based on the MC68040
microprocessor and use the same custom ICs" [1] p. 14. The Quadra 610 and 650 "are essentially the
same as the Macintosh Centris 610 and Macintosh Centris 650 models with the processor clock speeds
increased to 25 MHz and 33 MHz, respectively" [2]. The LC 475 and Quadra 605 are "electrically …
similar to the Macintosh Centris 650" [3] Table 1-1, and the LC 575's "electrical design is similar
to that of the Macintosh LC 475" [4].

| Machine | CPU | Clock | Memory controller | I/O controller | Expansion | Page |
|---|---|---|---|---|---|---|
| Centris 610 | MC68LC040 | 20 MHz | MEMC | IOSB | one slot, PDS or 7-inch NuBus adapter | [c610.md](c610.md) |
| Centris 650 | MC68040 or MC68LC040 | 25 MHz | MEMC | IOSB | three NuBus, one PDS | [c650.md](c650.md) |
| Quadra 610 | MC68040 | 25 MHz | MEMC | IOSB | as the Centris 610 | [q610.md](q610.md) |
| Quadra 650 | MC68040 | 33 MHz | MEMC | IOSB | as the Centris 650 | [q650.md](q650.md) |
| Quadra 800 | MC68040 | 33.33 MHz | MEMC | IOSB | three NuBus, one PDS | [q800.md](q800.md) |
| LC 475 | MC68LC040 | 25 MHz | MEMCjr | PrimeTime | LC-style 96/114-pin slot | [lc475.md](lc475.md) |
| Quadra 605 | MC68LC040 | 25 MHz | MEMCjr | PrimeTime | LC-style 96/114-pin slot | [q605.md](q605.md) |
| LC 575 | MC68LC040 | 33 MHz | MEMCjr | PrimeTime | LC-style 96/114-pin slot | [lc575.md](lc575.md) |

Sources: [1] Table 1-1 and "Processor Clock Speeds"; [2]; [3] "Summary of Features"; [4]
"Features". Apple's board names are "Wombat" (Centris 650, Quadra 650, Quadra 800), "WLCD"
(Centris 610, Quadra 610), "Primus" (LC 475), "Aladdin" (Quadra 605) and "Optimus" (LC 575).

## 2. Board architecture common to the family

### 2.1 Buses

"The computer architecture has two internal buses, plus the NuBus" on the models with slots: a
system bus connected directly to the 68040 at its clock rate, and an I/O bus, partially buffered
from the 68040 and synchronous with the system bus, whose data portion is 16 bits wide [1]
"Block Diagram". The 68040's cache snooping is not used; a bus master on the system bus must drive
SC0/SC1 to indicate no snooping [1] "The MC68040 Microprocessor".

### 2.2 The custom ICs

- **MEMC** "provides the control and timing signals for the ROM, RAM, and VRAM. It also includes
  the logic that controls the system bus arbitrations and the frame buffer controller that provides
  the video timing and control signals" [1] "MEMC IC". **MEMCjr** has the same three functions and
  "is similar to the MEMC IC" [3] "MEMCjr IC". "The frame buffer controller in the MEMC and MEMCjr
  ICs is compatible with the DAFB IC used in the Macintosh Quadra 700, 900, and 950"
  [3] "MEMCjr IC", so its programming model is [dafb.md](../mcu/dafb.md)'s.
- **IOSB** holds the I/O data-bus buffers, a SWIM II floppy controller, VIA1 and VIA2, the I/O
  address decoding and the sound circuits with separate input and output buffers; it provides the
  byte steering and dynamic bus sizing the 68040 lacks [1] "IOSB IC". **PrimeTime** has the same
  functions, with three sound buffers (one input, two output) [3] "PrimeTime IC".
- **Kiwi** (MEMC boards with NuBus) "incorporates the functions of the YANCC IC used in the
  Macintosh Quadra 700 and 950 … along with the bus transceivers" and "is completely compatible with
  the YANCC IC": a one-longword pended-write buffer, block transfers between NuBus masters and main
  memory, pseudo-block transfers to NuBus slaves, NuBus '90 functions, the ability to disable pended
  writes, and an interrupt on a write-buffer error controlled through its control and status
  register [1] "Kiwi IC".
- **Antelope** is the video CLUT and DAC, and **DFAC II** the sound-input processor, on the MEMCjr
  boards [3] "Custom ICs".

The standard parts are the 85C30 SCC, the 53C96 SCSI controller, the DFAC, and the SONIC Ethernet
controller on the MEMC boards [1] "Custom ICs"; the MEMCjr boards have Cuda as the ADB controller
[3] "Custom ICs".

### 2.3 RAM

72-pin SIMMs on every member. The Centris 610 has two SIMM slots (68 MB maximum), the Centris 650
and Quadra 800 four (136 MB) [1] "RAM"; the LC 475, Quadra 605 and LC 575 have 4 MB on board,
expandable to 36 MB [3], [4]. "In the Macintosh Centris 650 and Macintosh Quadra 800 computers, the
memory controller provides interleaved access to RAM bank pairs … Interleaved memory access requires
that the bank pairs be the same size" [1] "RAM SIMMs". The ROM supports memory on 64 MB boundaries
[1] "Support for Memory on 64 MB Boundaries".

### 2.4 VRAM

Separate VRAM: 512 KB minimum, 1 MB maximum on the MEMC boards [1] Table 1-1.

## 3. Memory map & address decode shared by the family

The 32-bit map [1] Figures 2-4 and 2-5:

| Range | Contents |
|---|---|
| `$00000000`–`$3FFFFFFF` | RAM |
| `$40000000`–`$4FFFFFFF` | ROM |
| `$50000000`–`$5FFFFFFF` | I/O: the device block at `$50000000`–`$5003FFFF`, its images repeating through `$53FFFFFF`; reserved above; the CPU ID register in `$5FFF0000`–`$5FFFFFFF` |
| `$60000000`–`$EFFFFFFF` | NuBus super slot space |
| `$F0000000`–`$F0FFFFFF` | reserved |
| `$F1000000`–`$FFFFFFFF` | NuBus standard slot space; slots `$C`, `$D`, `$E` at `$FC000000`, `$FD000000`, `$FE000000` |

The I/O device block, offsets from `$50000000` [1] Figure 2-4:

| Offset | Device |
|---|---|
| `$00000` | VIA1 (IOSB) |
| `$02000` | VIA2 (IOSB) |
| `$08000` | Ethernet PROM |
| `$0A000` | Ethernet |
| `$0C000` | SCC |
| `$0E000` | MEMC |
| `$10000` | SCSI |
| `$14000` | sound (IOSB) |
| `$16000` | ADB (IOSB) |
| `$18000` | IOSB |
| `$1E000` | SWIM II (IOSB) |
| `$28000` | Kiwi controls |

The Centris 610's expansion connector "is normally addressed as expansion slot `$E`" [1]
"Address Maps".

## 4. Device roster

| Device | MEMC boards | MEMCjr boards | Page |
|---|---|---|---|
| CPU | MC68040 / MC68LC040 | MC68LC040 | — |
| Memory controller and frame buffer | MEMC (DAFB-compatible video) | MEMCjr (DAFB-compatible video) | this page; [dafb.md](../mcu/dafb.md) |
| CLUT/DAC | — (§7) | Antelope | — |
| I/O controller, VIA1/VIA2, SWIM II, sound | IOSB | PrimeTime | [via.md](../../hardware/via.md), [swim.md](../../hardware/swim.md), [asc.md](../../hardware/asc.md) |
| NuBus bridge | Kiwi (YANCC-compatible) | — | [mcu.md](../mcu/mcu.md) |
| SCSI | 53C96 | 53C96 | [ncr-53c96.md](../../hardware/scsi/ncr-53c96.md) |
| Serial | 85C30 SCC | 85C30 SCC | [scc.md](../../hardware/scc.md) |
| Ethernet | SONIC (optional on the Centris) | — (communications slot) | [sonic.md](../../hardware/sonic.md) |
| ADB | VIA-shifted transceiver in IOSB (§7) | Cuda | [adb.md](../../hardware/adb.md), [cuda.md](../../hardware/cuda.md) |
| Sound input | DFAC | DFAC II | — |

## 5. Interrupt, bus, and clock architecture

The system bus runs at the processor clock: 20.00 MHz (Centris 610), 25.00 MHz (Centris 650),
33.33 MHz (Quadra 800); the 68040 receives the bus clock and a 2× clock [1] "Processor Clock
Speeds". The I/O bus is synchronous with the system bus [1] "Block Diagram". The interrupt routing
through the IOSB's VIAs is not stated in the developer notes (§7).

## 6. Per-machine index

- [Centris 610](c610.md)
- [Centris 650](c650.md)
- [Quadra 610](q610.md)
- [Quadra 650](q650.md)
- [Quadra 800](q800.md)
- [LC 475](lc475.md)
- [LC 575](lc575.md)
- [Quadra 605](q605.md)

## 7. Open questions

1. The MEMC and MEMCjr register files: the RAM bank configuration, ROM and RAM timing, and the
   frame-buffer controller's registers beyond their DAFB compatibility.
2. The IOSB and PrimeTime register files beyond the VIAs, SWIM II and sound.
3. The interrupt routing of the IOSB boards (which VIA2 lines carry slot, SCSI, Ethernet and sound
   interrupts).
4. The CLUT/DAC on the MEMC boards.
5. The ADB arrangement on the IOSB boards.
6. The Kiwi's register file beyond its YANCC compatibility.
7. The MEMCjr boards' 24-bit map and the communications slot's decode.

## Appendix A. Granny Smith implementation notes

The model is [internals/machines/memc/memc.md](../../../internals/machines/memc/memc.md).

## References

1. Apple Computer, Inc., *Developer Note: Macintosh Centris 610, Macintosh Centris 650, and
   Macintosh Quadra 800 Computers*, Developer Press, 1993 — Chapter 1 "Summary of Features" and
   Table 1-1; Chapter 2 "Architecture": "Block Diagram", "The MC68040 Microprocessor", "Processor
   Clock Speeds", "Custom ICs", "MEMC IC", "IOSB IC", "Kiwi IC", "RAM", "RAM SIMMs", "Address Maps"
   (Figures 2-4, 2-5); Chapter 4 "Support for Memory on 64 MB Boundaries".
2. Apple Computer, Inc., *Developer Note: Macintosh Quadra 610 and Macintosh Quadra 650
   Computers*, Developer Press, 1993 — Chapter 1 "Delta Guide".
3. Apple Computer, Inc., *Developer Note: Macintosh LC 475 and Macintosh Quadra 605 Computers*,
   Developer Press, 1993 — Chapter 1 "Summary of Features", Table 1-1; Chapter 2 "Custom ICs",
   "MEMCjr IC", "PrimeTime IC".
4. Apple Computer, Inc., *Developer Note: Macintosh LC 575 Computer*, Developer Press, 1994 —
   Chapter 1 "Features"; Chapter 2 "Custom ICs".
