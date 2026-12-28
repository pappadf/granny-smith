# Macintosh IIcx

The Macintosh IIcx is the GLUE family's small modular machine: the Macintosh IIx's architecture in an
11.9-inch-wide case, with three NuBus slots instead of six, one internal floppy connector plus an external
one, its ROM soldered to the logic board, and the family's most developed soft-power circuit. Everything it
shares with the Macintosh IIx and SE/30 — the GLUE ASIC, the 256 KB universal ROM, the address map, the
I/O windows, the VIA wiring, the interrupt levels, the SCSI pseudo-DMA paths, the boot contract — is
documented once in the family doc ([glue.md](glue.md) §2–§5), and this page cites it by section rather
than restating it. The IIx's own page, [iix.md](iix.md), covers the six-slot NuBus implementation that the
IIcx shares in kind. What follows is what is unique to the IIcx.

**Contents:**

1. [Identity](#1-identity) — what the machine is; identity values; the spec table
2. [Deltas vs the family doc](#2-deltas-vs-the-family-doc) — the delta list; the ROM as fitted; no
   built-in video; power control and the supply
3. [Per-subsystem wiring](#3-per-subsystem-wiring) — the VIA bits that differ; floppy; sound; serial, SCSI,
   ADB and clock
4. [Expansion](#4-expansion) — the three NuBus slots; memory
5. [Boot sequence summary](#5-boot-sequence-summary) — the family boot contract with this machine's
   branch points
6. [Open questions](#6-open-questions)

---

## 1. Identity

### 1.1 What the machine is

"The Macintosh IIcx and Macintosh IIci computers are smaller versions of the modular design of the
Macintosh II family. Both machines have only three NuBus slots and room for a single internal floppy disk
drive" [1] p. 29. Board-level, "The architecture of the Macintosh IIcx is identical to that of the
Macintosh IIx, with the exception that the Macintosh IIcx has only three NuBus expansion slots, has only
one internal floppy disk connector, and has an external floppy disk connector" [1] p. 55. Its component
list is the IIx's — MC68030, MC68882, the GLUE, four or eight RAM SIMMs to 128 MB, ADB, the ASC with two
Sony analog sound ICs, two VIAs, the 8530 SCC, the SWIM, the 5380 SCSI controller — with the ROM in four
512-Kbit ICs plus a ROM SIMM connector, and the NuBus interface controlled by "an Apple custom IC, the
NuChip30" [1] pp. 29–30. The family doc gives its introduction as March 1989 (glue.md §1.1).

### 1.2 Identity values

The identity machinery is the family's (glue.md §6.4). This machine's column:

| Identity value | Value | Witness |
|---|---|---|
| ROM | the universal image, version `$0178`, checksum `$97221136`, 256 KB, based at `$40800000`; byte-identical to the SE/30's | glue.md §1.3; [5] |
| VIA1 port A bit 6 (the CPU.ID1 position) | reads 1 | [4] (*observed*); glue.md §6.4 |
| VIA2 port B bit 3 (the vFC3 position) | reads 1 — the bit is "not used in the Macintosh IIx and the Macintosh IIcx" as a control line [1] p. 175 | [4] (*observed*); glue.md §6.4 |
| Table index / box flag (`$0CB3`) | index 5 / `$02` | [4] (*observed*); glue.md §6.4 |
| Gestalt machine type | 8 (`gestaltMacIIcx`) | [6] p. 3-42 |
| CPUFlag (`$012F`) | 3 — a 68030 | [4] (*observed*) |

### 1.3 Spec table

From the specification appendix [1] pp. 481–482:

| Item | IIcx |
|---|---|
| Processor, clock | MC68030, 32-bit internal, 32-bit external data and address buses; 15.6672 MHz |
| Coprocessor | MC68882 |
| RAM | 1 MB, expandable to 128 MB (2 GB in NuBus cards); 256 bytes of parameter RAM in the RTC; 2 KB of sound RAM in the ASC |
| ROM | 256 KB, expandable to 8 MB |
| Floppy | one internal 1440 KB FDHD drive; one optional external FDHD drive |
| Hard disk | one optional internal 40 or 80 MB SCSI disk; external SCSI connector |
| Video | a separate monitor on a NuBus card |
| I/O | ADB (two connectors); two RS-422 serial ports, synchronous modem support on one; SWIM port, one internal and one external connector; SCSI, one internal and one external connector; stereo sound port |
| Expansion | three internal NuBus slots |
| Sound | four-voice stereo or mono, 22.255 kHz or 44.1 kHz sample rate |
| Real-time clock | CMOS custom chip, 256 bytes of parameter RAM, lithium battery backup |
| Power | 90–140 and 170–270 V (rms), 47–63 Hz; 130 W maximum peak load; 90 W at maximum sustainable load |
| Size | main unit 140 mm high, 302 mm (11.9 in.) wide, 365 mm deep; 6.2 kg (Table A-7) |

## 2. Deltas vs the family doc

### 2.1 The delta list

Against the family baseline (glue.md §2–§5), the IIcx:

1. **Has three NuBus connectors**, for slots $9–$B, behind a NuChip30 (§4.1).
2. **Carries its ROM on the logic board**, with a ROM SIMM connector for upgrades (§2.2).
3. **Has no built-in video** (§2.3).
4. **Has one internal floppy connector and an external one** (§3.2).
5. **Has a trickle-charged soft power-on and a lockable rear switch** (§2.4).

Its identity bits read 1 and 1, the combination that steers the universal ROM onto the IIcx's three-slot
configuration (§1.2, §5).

### 2.2 The ROM as fitted

"The ROM is provided in four 512 Kbit ROM ICs… A connector for a ROM SIMM is also provided" [1] p. 29.
The image is the family's (glue.md §1.3). The ROM SIMM pinout's A0/A1 note applies to this board's
byte-organized ROM (glue.md §2.6; [1] Table 5-11 p. 237).

### 2.3 No built-in video

A monitor needs a NuBus video card [1] p. 481. Slot $E has no connector on this board, so nothing answers
in its space and an access there is a bus error (glue.md §3.5, §3.7). The 60.15 Hz VBL is the family's,
from VIA2's T1 (glue.md §5.6); a video card's own vertical-blank interrupt arrives as a slot interrupt on
level 2 (glue.md §5.4).

### 2.4 Power control and the supply

Pressing the power key on the ADB keyboard discharges a capacitor that switches the supply on; on the IIcx
that capacitor is "kept charged by a trickle current from the power supply" [1] p. 244, so soft power-on
needs no battery. The rear switch can be locked on, and then "the machine will turn itself back on after
a power interruption" [1] p. 245; with it locked, Shut Down restarts the machine instead of switching it
off (glue.md §6.2). Software switches the supply off through VIA2 port B bit 2 (/POWEROFF), which "causes
the power supply to switch off after 2 ms" [1] p. 245 (glue.md §4.3, §5.5).

The supply is the modular unit the Hardware Overview takes as its example (spec 699-0392-A) [3] p. 61:

| Load | +5 V | +12 V | −12 V | Total |
|---|---|---|---|---|
| Minimum | 2.0 A | 20 mA | 20 mA | 10.5 W |
| Maximum | 12.0 A | 1.5 A | 1.0 A | 90 W |
| Peak (15 s maximum, 10% duty cycle) | 12.0 A | 3.0 A | 1.0 A | 108 W |

Input 85–270 VAC, 47–63 Hz single phase, with at least 20 ms of line-dropout immunity; "The supply
continuously provides a low, +5 volt control voltage at a minimum of 1 ma. During soft powerup, this
voltage is applied to a power supply line and the supply begins functioning normally"; short-circuit,
over-voltage, over-temperature and over-current protection [3] p. 61.

## 3. Per-subsystem wiring

### 3.1 The VIA bits that differ

The VIA wiring is the family's (glue.md §4.2, §4.3); on this board:

| Bit | IIcx use | Source |
|---|---|---|
| VIA1 port A bit 6 | identity input, reads 1 (§1.2) | [4]; glue.md §4.2 |
| VIA1 port B bit 6 | not used (vSyncEnA exists only on the SE/30) | [1] pp. 171–172 |
| VIA2 port A bits 0–2 | slot $9, $A, $B interrupt requests | [1] p. 166 |
| VIA2 port A bits 3–5 | slots $C–$E: no connectors (idle level, §6 item 3) | [1] pp. 138, 166 |
| VIA2 port B bit 3 | identity input, reads 1 (§1.2) | [4]; [1] p. 175 |
| VIA2 port B bit 6 | v2SNDEXT — 0 = a plug in the external sound jack (§3.3) | [1] p. 174 |
| VIA2 port B bit 2 | /POWEROFF to the supply (§2.4) | [1] p. 175 |

### 3.2 Floppy

The SWIM at the family's window (glue.md §3.3) drives one internal FDHD drive — "The Macintosh IIcx has
one internal FDHD drive and provision for a built-in hard disk. The Macintosh IIcx also has a connector
for attaching an external floppy-disk drive" [1] p. 30. VIA1 port A bit 5 is the SEL line (glue.md §4.2).
The controller and drive are [swim.md](../../hardware/swim.md)'s subject.

### 3.3 Sound

The chain is the family's: the ASC, two Sony analog sound ICs, a built-in speaker and an external stereo
jack [1] p. 29. The jack sense is live on this board: "The internal speaker provides only monaural sound,
so stereo output is possible only when the sound jack is being used" [1] p. 174, and the Sound Manager
reads v2SNDEXT to tell which is in use [1] p. 156. The ASC's own platform differences are in
[asc.md](../../hardware/asc.md) §14.

### 3.4 Serial, SCSI, ADB and clock

The SCC, the 5380 and its pseudo-DMA windows, the ADB transceiver and the real-time clock are wired as on
the rest of the family (glue.md §3.3, §4.1, §5.5) and described on their chip pages:
[scc.md](../../hardware/scc.md), [ncr-5380.md](../../hardware/scsi/ncr-5380.md),
[adb.md](../../hardware/adb.md), [rtc.md](../../hardware/rtc.md).

## 4. Expansion

### 4.1 The three NuBus slots

"The Macintosh IIcx has connectors for slots $9 through $B only" [1] p. 138, each with its 16 MB standard
space and 256 MB super space (glue.md §3.1, §3.5). The interface is the family's NuBus generation — reserved
pins A2 and C2 grounded [3] p. 29, no block transfers, the NuChip's 256-cycle timeout on an empty slot —
as the IIx page describes it ([iix.md](iix.md) §3.2). Slot interrupts reach VIA2 port A bits 0–2 and are
dispatched by polling (glue.md §5.4). The controller is a NuChip30 [1] p. 29 (the Overview's machine table
says NuChip; glue.md §7 item 10).

Card power: the whole NuBus on the IIcx gets half the current a six-slot machine's does, so each of the
three slots gets the same per-card allowance as on the IIx [2] p. 114 — 2.0 A at +5 V, 0.175 A at +12 V,
0.150 A at −12 V, continuous, with filter capacitance at most 1513, 536 and 698 µF [2] Table 5-7 p. 114.

### 4.2 Memory

RAM follows the family's SIMM rules (glue.md §2.5) and bank decode (glue.md §2.2), including the 4-Mbit
exclusion; 128 MB is the maximum [1] pp. 29, 481. The ROM SIMM connector takes the family's 64-pin SIMM, up
to 8 MB (glue.md §2.6; [1] p. 481).

## 5. Boot sequence summary

The boot contract is the family's (glue.md §2.7). The steps where this board's identity or decode changes
the path:

1. **Reset fetch and early init** as on every member: the overlay map, SSP `$97221136` and PC `$4080002A`
   from the on-board ROM (glue.md §2.6, §2.7; [5]).
2. **Machine-type detection.** VIA1 port A bit 6 reads 1 and VIA2 port B bit 3 reads 1: table index 5, box
   flag `$02` at `$0CB3`; CPUFlag 3 (*observed* [4]; glue.md §6.4).
3. **Peripheral init and the 24-bit map**, in the family's order (glue.md §2.7, §3.2).
4. **Slot scan.** The Slot Manager reads the declaration ROM at the top of each populated slot's standard
   space, $9–$B; an empty slot costs the NuChip's timeout and a recoverable bus error ([iix.md](iix.md)
   §5). With no video card the machine has no display.

## 6. Open questions

1. **The NuBus controller.** NuChip30 [1] p. 29 against the Overview's NuChip (glue.md §7 item 10).
2. **Physical slot order.** Which connector position carries slot $9 and which $B is not printed.
3. **Idle level of the missing slots' interrupt bits.** Whether VIA2 port A bits 3–5 read high with no
   connector behind them is not printed (glue.md §7 item 13).
4. **Line voltage.** The appendix gives 90–140 and 170–270 V [1] p. 482; the Overview's supply
   specification gives 85–270 VAC [3] p. 61. Whether the two describe different supply revisions is not
   settled.
5. **What the standby rail powers.** The +5 V control voltage is printed [3] p. 61; which circuits it keeps
   alive while the machine is off, beyond the soft power-on line, is not.
6. **Part numbers.** No document in this evidence set prints Apple part numbers for this board's SWIM,
   ASC, ADB transceiver, real-time clock or ROM ICs (glue.md §7 item 1 for the GLUE itself).
7. **The watchdog.** Whether the 44 µs bus watchdog printed for the SE/30 and IIsi applies here (glue.md
   §7 item 11).

## References

1. Apple Computer, Inc., *Guide to the Macintosh Family Hardware*, second edition, Addison-Wesley
   Publishing Company, 1990 — Chapter 1: §"Macintosh IIcx and Macintosh IIci computers" pp. 29–30;
   Chapter 2: §"Macintosh II family" p. 55; Chapter 3: §"Address map for the Macintosh II, Macintosh IIx,
   and Macintosh IIcx computers" p. 138; Chapter 4: §"VIA functions in the Macintosh SE/30 and Macintosh
   II-family computers" p. 156, Table 4-9 p. 166, Table 4-14 pp. 171–172, Table 4-15 pp. 174–175;
   Chapter 5: Table 5-11 p. 237; Chapter 6: §"Power up" p. 244, §"Power down" p. 245; Appendix A: the
   Macintosh IIcx entry pp. 481–482 (Table A-7).
2. Apple Computer, Inc., *Designing Cards and Drivers for the Macintosh Family*, third edition,
   Addison-Wesley Publishing Company, 1992 — Chapter 5: §"NuBus power budget" and Table 5-7 p. 114.
3. Apple Computer, Inc., *Macintosh Hardware Overview*, Revision 2, February 11, 1991 — §"4. System
   Expansion" p. 29 (NuBus reserved pins); §"12. Power Supply & Control" p. 61 (the IIcx supply,
   spec 699-0392-A, and soft power-on).
4. Macintosh IIx / IIcx / SE/30 universal boot ROM, version $0178, checksum $97221136, 256 KB image (based
   at $40800000) — annotated disassembly: the machine-type detection at $4083F74A, the type table at
   $4083F79E, the CPUFlag and box-flag stores, and the recorded identity reads on a IIcx boot.
5. Macintosh IIcx/IIci factory diagnostics with the ROM POST path — annotated disassembly of the universal
   ROM: the reset-vector longwords and the byte-identity of the IIcx and SE/30 images.
6. Apple Computer, Inc., *Inside Macintosh*, Volume VI, Addison-Wesley, 1991 — Gestalt Manager, p. 3-42
   (`gestaltMacIIcx` = 8).
