# Macintosh II and Macintosh II FDHD

The Macintosh II is the 68020 ancestor of the GLUE family: the same GLUE, the same address map, the same VIA pair and interrupt architecture as the Macintosh IIx, IIcx and SE/30 ([glue.md](glue.md)), with an MC68020 and MC68881 in place of the 68030 and 68882, an IWM driving 800 KB drives, and a socket between the CPU and the GLUE that holds Apple's Address Management Unit (AMU) or, as an option, a Motorola MC68851 PMMU. The Macintosh II FDHD is the same board after the FDHD upgrade: the SWIM, SuperDrives and the 256 KB universal ROM the IIx carries. This page records what differs from the family doc and from [iix.md](iix.md), the IIx being a Macintosh II with an MC68030 [1] p. 55.

## 1. Identity

| Identity value | Value | Witness |
|---|---|---|
| CPU / clock | MC68020, 15.6672 MHz | [1] pp. 27, 476 |
| FPU | MC68881 | [1] pp. 27, 476 |
| Memory management | the AMU; replaceable by an MC68851 PMMU in the same socket | [1] pp. 105–106, 476 |
| ROM, Macintosh II | 256 KB, two revisions: checksum `$97851DB6` (v1) and `$9779D2C4` (v2) | [3] |
| ROM, Macintosh II FDHD | the universal IIx/IIcx/SE/30 image, `$97221136` | [3]; glue.md §1.3 |
| VIA1 PA6 (CPU.ID1) | 0, "tied low in the Macintosh II and the Macintosh IIx" | glue.md §4.2 |
| VIA2 PB3 | vFC3, the AMU's mode line (§3.1), read as 1 by the universal ROM's identity test | glue.md §6.4 |
| Box flag (`$0CB3`) | 0 on all three ROMs (*observed* [3]) | [3] |
| About This Macintosh (System 7.1) | "Macintosh II" on both models (*observed* [3]) | [3] |

The spec appendix lists 1 MB of RAM expandable to 128 MB, one internal 800 KB drive with an optional second, six NuBus slots, ADB, two serial ports, SCSI and stereo sound [1] p. 476. The two 800K ROMs stop in their memory test with 16 MB or more (4 MB SIMMs in bank A); the universal ROM of the FDHD upgrade starts with any total (*observed* [3]).

## 2. Deltas vs the family doc

| Area | Family baseline (glue.md) | Macintosh II |
|---|---|---|
| Processor | MC68030 with on-chip MMU | MC68020; no MMU on the chip [1] p. 64 |
| Memory management | the 68030's PMMU | the AMU (§3.1), or an MC68851 (§3.2) |
| FPU | MC68882 | MC68881 [1] p. 27 |
| Floppy controller | SWIM | IWM, "one or two 800 KB" drives, no external connector [1] pp. 80–81; the II FDHD has the SWIM |
| ROM | the universal image | the 800K ROMs (v1, v2); the II FDHD runs the universal image |
| RAM and ROM wait states | one per access | two: one for the AMU or PMMU translation, one for the access [1] p. 138 |
| VIA2 PB3 | not used (IIx, IIcx), tied low (SE/30) | vFC3 [1] p. 175 |
| Display card shipped | none on the board; a NuBus card | the Macintosh II Video Card |

The address map itself is the family's: "The Macintosh II, Macintosh IIx, and Macintosh IIcx have the same address map" [1] p. 135.

## 3. Per-subsystem wiring

### 3.1 The Address Management Unit

The AMU sits between the 68020 and the GLUE and "takes the 24-bit addresses used by the Macintosh Operating System (in 24-bit mode) and translates them into 32-bit addresses for use by the GLUE IC. In order to do this, the AMU ignores the top 8 bits of the address from the main processor and translates bits LA24 through LA20 into bits A31 through A20" [1] p. 105. In 32-bit mode "the AMU performs no address translation; the full 32-bit address from the main processor is sent to the GLUE IC" [1] p. 105. The translation is per megabyte, the 24-bit map of Table 3-8 [1] p. 131:

| 24-bit range | 32-bit range |
|---|---|
| `$000000`–`$7FFFFF` | `$00000000`–`$007FFFFF` (RAM) |
| `$800000`–`$8FFFFF` | ROM (`$4000 0000` in the table) |
| `$s00000`–`$sFFFFF`, s = 9..E | `$Fs000000`–`$Fs0FFFFF`, the first megabyte of slot s's standard space [1] p. 139 |
| `$F00000`–`$FFFFFF` | I/O (`$5000 0000` in the table) |

The ROM runs at `$408xxxxx` and addresses the I/O at `$50Fxxxxx`; both windows mirror (glue.md §3.3), so a translation that keeps LA23–LA20 in A23–A20 for those two rows reaches the same bytes — and is the translation the universal ROM programs into a 68030's MMU for the same map (*observed* [3]).

The mode is VIA2 PB3, vFC3: "When the Macintosh II has the AMU installed, the vFC3 bit is used for output and controls whether 24-bit mode or 32-bit mode is used. When vFC3 is set to 0, the AMU performs a 24-bit to 32-bit address translation" [1] p. 175; "In the Macintosh II only, VIA2 provides a signal (FC3) that can be used to switch the AMU to 32-bit mode" [1] p. 155. The 800K ROMs' SwapMMUMode, with the AMU (low-memory MMUType `$0CB1` = 1), sets or clears ORB bit 3 and then sets DDRB bit 3, with interrupts masked, after storing the new mode in MMU32Bit (`$0CB2`); System 6 and 7 patch the routine and write ORB alone (*observed* [3]). The VIA powers up with the pin an input; the ROM's identity read of it returns 1 on this board (glue.md §6.4), which is the level that selects 32-bit mode, the mode the ROM starts in.

QuickDraw under the 800K ROMs turns a 24-bit frame-buffer address `$9xxxxx` into `$F99xxxxx` for 32-bit access (*observed* [3]: `ScrnBase` reads `$F9900020` on the v2 ROM), which reaches the card only because a card decodes as few address bits as it needs: the Macintosh II Video Card decodes 20, so its megabyte repeats across the slot ([mac-ii-video-card.md](../../hardware/nubus/cards/mac-ii-video-card.md)). The v1 ROM's Slot Manager reads the declaration ROMs through the 24-bit windows, at `$sFFFFC`, that is at `$Fs0FFFFC` — the top of the first megabyte, which a 20-bit decode answers from the declaration ROM at the slot top (*observed* [3]).

### 3.2 The optional MC68851

"The AMU can be replaced by the optional Paged Memory Management Unit (PMMU), which is a Motorola MC68851 IC. The MC68851 plugs directly into the same socket used by the AMU" [1] p. 105; it "performs address translation, either from 24-bit to 32-bit addresses (as done by the AMU) or from logical to physical addresses" [1] p. 106. A/UX and virtual memory need it; "System software version 7.0 can operate in 32-bit mode on the Macintosh II with either the AMU or the PMMU, but requires the PMMU in order to provide virtual memory" [1] p. 106. With the PMMU fitted vFC3 is an input, which the PMMU drives to 1 while it reads its tables [1] p. 175.

The 800K ROMs detect the 851 and program it themselves: TC = `$80F84500` (initial shift 8, translation from tables the ROM keeps) for 24-bit mode; their SwapMMUMode with MMUType 3 writes TC with PMOVE, and 32-bit mode is TC = 0, translation off (*observed* [3]).

### 3.3 Floppy

The Macintosh II has the IWM, clocked from C16M (15.6672 MHz), which the startup code divides by two for the 800 KB drives [1] pp. 80, 333; its two internal connectors take 800 KB drives only [1] p. 81. The device window is the family's (glue.md §3.3); the ROM selects the IWM base `$50F16000` by reading VIA1 PA6 low (*observed* [3]). The II FDHD has the SWIM and SuperDrives, as the IIx (iix.md §3.3).

### 3.4 Video, sound, SCSI, serial, ADB

As the family doc: no built-in video, the display is a NuBus card; the ASC; the 5380; the 85C30; ADB through VIA1. The interrupt levels are the family's (Table 3-4 [1] p. 99), with the power switch on level 6 on the original hardware (glue.md §5.1).

## 4. Expansion

Six NuBus slots, `$9`–`$E`, as on the IIx (iix.md §4.1); the PMMU socket (§3.2); RAM SIMMs in two banks of four [1] p. 476.

## 5. Boot sequence summary

The family boot contract (glue.md §2.7) with these branch points: the ROM starts in 32-bit mode at `$408xxxxx`; the machine-type read gives the Macintosh II; the ROM looks for an MC68851 at coprocessor ID 0 (*inferred*: an AMU board answers nothing there, and the 68020 takes the F-line) and records MMUType 1 (AMU) or 3 (PMMU); it then switches to 24-bit mode through vFC3 or the PMMU's TC before the System loads (*observed* [3]).

## 6. Open questions

1. **The AMU's exact ROM and I/O translation.** Table 3-8 prints `$4000 0000` and `$5000 0000` as the targets of the `$8x` and `$Fx` megabytes; whether the AMU keeps LA23–LA20 there is not printed. Both reach the same bytes on this board.
2. **The slot megabyte.** [1] p. 139 says `$sx xxxx` becomes `$Fs0x xxxx`; QuickDraw's own 24-to-32 conversion gives `$Fssx xxxx`. Which address the AMU drives is not printed; the cards Apple shipped decode few enough bits for both to work.
3. **vFC3's idle level with a PMMU.** The PMMU drives the line during table searches; its level at other times, and how the universal ROM's identity read sees it on a PMMU board, are not printed (glue.md §7 item 14).
4. **The FDHD upgrade's exact parts.** Which board revision, ROM SIMM and SWIM part the upgrade kit carried is not printed in this evidence set.

## References

1. Apple Computer, *Guide to the Macintosh Family Hardware*, 2nd ed. (Addison-Wesley, 1990): ch. 1 §"Macintosh II" pp. 27–28; ch. 2 §"Macintosh II family" pp. 55–64; ch. 3 §"Memory management units in the Macintosh II computer" pp. 105–106, Table 3-4 p. 99, Table 3-8 p. 131, §"Address map for the Macintosh II, Macintosh IIx, and Macintosh IIcx computers" pp. 135–140; ch. 4 Table 4-15 p. 175, p. 155; ch. 9 pp. 80–81, 333; Appendix A §"Macintosh II" p. 476.
2. Apple Computer, *Designing Cards and Drivers for the Macintosh II and Macintosh SE* (Addison-Wesley, 1987), ch. 1 (the AMU, "The mode change is controlled by a bit in VIA2").
3. Macintosh II ROM disassembly and observed boots, `$97851DB6`, `$9779D2C4` and `$97221136`: SwapMMUMode, the IWM base probe, the MC68851's TC, `ScrnBase`, the box flag and the About box under System 6.0.8 and 7.1.
