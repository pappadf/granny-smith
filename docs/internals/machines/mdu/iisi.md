# Macintosh IIsi (`src/machines/mdu/iisi.c`)

Modelling notes for the IIsi, moved out of the hardware page
([reference iisi.md](../../../reference/machines/mdu/iisi.md)); the MDU/RBV
family internals are [rbv.md](rbv.md) and [iici.md](iici.md).

## CPU and execution model

- Emulate a 68030-class MMU environment, not a 68020 + external PMMU/HMMU machine.
- The IIsi ROM expects to discover RAM size at startup, then program the MMU to construct logical memory from physical Bank A and Bank B.
- FPU should be configurable: absent in a base model, present when an expansion adaptor with 68882 is installed.

## Logical address spaces and 24-bit compatibility mapping

- The on-board video frame buffer is physically in Bank A, but the OS maps it into **NuBus super-slot logical address `$E`**, i.e. `$FE00_0000` range in 32-bit addressing and `$xxE0_0000` in 24-bit compatibility mapping.
- A PDS expansion card should be modeled as occupying pseudo-NuBus address spaces `$F900_0000` - `$FBFF_FFFF`, corresponding to geographic pseudo-slots `$9`, `$A`, and `$B`.
- A NuBus card via the IIsi NuBus adaptor is mapped as slot/geographic address `$9`.

## RAM subsystem

A functional emulator can usually ignore DRAM refresh as long as RAM contents persist. A cycle-accurate emulator should account for refresh-induced stalls only for RAM accesses, and independently for Bank A vs Bank B if modeling contention.

## ROM subsystem

- Map the ROM image both at reset-vector address zero during the initial power-up map and at true ROM address `$4000_0000`.
- Switch to the normal map after the first access in `$4000_0000` - `$4FFF_FFFF`.
- Model ROM aliases/mirrors as needed; the map shows ROM-size alias boundaries at 512 KB, 1 MB, 2 MB, 8 MB, and 32 MB within the ROM region.

## Serial and SCSI - Combo chip

- Treat the Combo chip as SCC 85C30-compatible plus NCR 53C80-compatible at the documented I/O addresses.
- Software that uses standard drivers should work; direct hardware access expects the IIsi address map.

## Floppy subsystem

Emulate a SWIM-compatible floppy controller. The IIsi-specific note mainly affects supported external drive types, not disk-image formats.

## Sound output and sound input

- For basic emulation, ASC output compatibility is more important than analog details.
- If supporting IIsi-specific sound input, emulate a mono 8-bit capture device with FIFO and interrupt behavior at the sound I/O address range.
- The developer note does not provide full sound input register definitions.

## ADB microcontroller, RTC, PRAM, power, and reset

- Model RTC/PRAM access through the IIsi ADB microcontroller mechanism if emulating ROM-level behavior.
- Support PRAM persistence and a 32-bit RTC-like counter.
- Implement keyboard reset/NMI sequences if emulating user input at that level.
- Power-control behavior can be simplified unless boot/shutdown accuracy is important.
