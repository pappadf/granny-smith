# PCI expansion ROMs

A PCI expansion ROM is the firmware a PCI card carries on board. On a
Macintosh card it holds an IEEE 1275 **FCode** program that Open Firmware
runs when it probes the card, building the card's device-tree node, and
usually a PowerPC native driver (an *ndrv*) that the FCode publishes so Mac
OS can drive the card with nothing installed from disk [3]. This page covers
the ROM's layout and how the host finds and runs it. The bus is
[pci.md](pci.md); the NuBus counterpart is the declaration ROM,
[declaration-rom.md](../nubus/declaration-rom.md).

## 1. Overview

Every PCI card may decode an expansion ROM through the **Expansion ROM Base
Address** register at configuration offset `$30`. The register is sized like
a memory base register; bit 0 enables the ROM's address decode, which also
needs the Memory Space bit of the Command register [1]. A ROM may hold
several images, one per code type, one after another; the Macintosh looks for
the Open Firmware one [2].

## 2. Layout

### 2.1 ROM header

Each image starts with a header [1] §6.3.1.1:

| Offset | Size | Field |
| -----: | ---: | ----- |
| `$00` | 1 | `$55` |
| `$01` | 1 | `$AA` |
| `$02` | 22 | processor-architecture data (unused by Open Firmware) |
| `$18` | 2 | offset of the PCI Data Structure from the image start, little-endian |

### 2.2 PCI Data Structure

The PCI Data Structure lies within the first 64 KB of the image and is
little-endian [1] §6.3.1.2:

| Offset | Size | Field |
| -----: | ---: | ----- |
| `$00` | 4 | signature `PCIR` |
| `$04` | 2 | vendor ID |
| `$06` | 2 | device ID |
| `$08` | 2 | pointer to vital product data |
| `$0A` | 2 | length of the PCI Data Structure |
| `$0C` | 1 | PCI Data Structure revision |
| `$0D` | 3 | class code |
| `$10` | 2 | image length, in 512-byte units |
| `$12` | 2 | revision level of the code or data |
| `$14` | 1 | code type: `$00` Intel x86 (PC BIOS), `$01` Open Firmware; others reserved |
| `$15` | 1 | indicator: bit 7 set on the last image in the ROM |
| `$16` | 2 | reserved |

The vendor and device IDs say which card the image is for. An image with
code type 0 is a PC option ROM: a Macintosh does not run it.

### 2.3 FCode program

In an Open Firmware image the FCode program follows the headers. It starts
with an 8-byte FCode header [4] §5.2.2.4:

| Offset | Size | Field |
| -----: | ---: | ----- |
| 0 | 1 | start token: `start0` (`$F0`), `start1` (`$F1`), `start2` (`$F2`) or `start4` (`$F3`), giving the token spacing |
| 1 | 1 | format |
| 2 | 2 | checksum: the 16-bit sum of the program bytes after the header |
| 4 | 4 | length of the program, header included |

## 3. Behaviour: the Open Firmware probe

At startup Open Firmware probes each PCI function [3]:

1. It sizes the Expansion ROM Base Address register. If the register is
   implemented, it maps a window of that size, programs the register, sets
   its enable bit and the card's Memory Space bit.
2. It reads the start of the ROM looking for `$55AA`, then follows the
   pointer at `$18` to the PCI Data Structure and looks for an Open Firmware
   image.
3. It copies the FCode to RAM and runs it. The FCode builds the card's
   device-tree node and its properties.
4. It disables the card's memory space and the ROM decode and clears the
   Expansion ROM Base Address register.

## 4. Programming model

A Macintosh card's FCode publishes its native driver as the property
`driver,AAPL,MacOS,PowerPC`; Mac OS loads the driver from that property
during startup [3]. What the device tree says about a card is therefore what
the card's own ROM said about itself.

## 5. Open questions

- Which FCode formats (the format byte of §2.3) shipping Macintosh cards
  use is not recorded here.
- How a Macintosh behaves on a ROM holding both an x86 and an Open Firmware
  image, beyond looking for the Open Firmware one, is not recorded here.

## Appendix A. Granny Smith implementation notes

The emulator does not interpret the ROM: it serves the card's ROM image
through the expansion-ROM BAR and the guest's own Open Firmware runs it. How
ROM files are identified, catalogued and picked is
[prom.md](../../../internals/core/memory/prom.md).

## References

1. PCI Special Interest Group, *PCI Local Bus Specification*, Revision 2.1,
   1995, §6.2.5.2 (Expansion ROM Base Address register) and §6.3
   (expansion ROMs).
2. Apple Computer, Technote 1044, *Open Firmware, Part III: PCI Expansion
   ROM*, rev. 1.1, 1996.
3. Apple Computer, *Designing PCI Cards and Drivers for Power Macintosh
   Computers*, revised ed., 1999: "Expansion ROM Base" (the probe),
   ch. 5 "PCI Open Firmware Drivers" and ch. 7 "Finding, Initializing, and
   Replacing Drivers" (the `driver,AAPL,MacOS,PowerPC` property).
4. IEEE Std 1275-1994, *IEEE Standard for Boot (Initialization
   Configuration) Firmware: Core Requirements and Practices*, §5.2.2.4.
