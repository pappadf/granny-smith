# Macintosh IIsi (`iisi`)

`src/machines/mdu/iisi.c` (with `iisi_internal.h`) is the IIsi's board on
the MDU family: the IIci's board code with the Egret companion chip added.
Hardware reference: [iisi.md](../../../reference/machines/mdu/iisi.md); the
family's model is [iici.md](iici.md) and the RBV [rbv.md](rbv.md).

## 1. Profile

A 20 MHz 68030 with its on-chip MMU and no FPU in the base profile, the
MDU's I/O map and soft power-off, SCSI interrupts through the RBV, and the
Mode-24 framebuffer aliasing, all as on the IIci; the board's device run is
`rbv_board.c`'s ([iici.md](iici.md) §1).

## 2. Deltas from the family model

- **Egret.** VIA1's port B and shift register drive the Egret companion
  (`egret.c`) instead of the classic transceiver and RTC bit-bang; Egret
  owns ADB, the RTC, parameter RAM, the one-second tick and soft power-off.
  ADB is delegated to the shared `adb_t` through `adb_transact()`.
- **The RBV in its IIsi variant** (`RBV_VARIANT_V8_IISI`, [rbv.md](rbv.md)).
- **Built-in video in the slot-`$E` aperture** (`$FEE08000`), where the IIci's
  is in slot `$B` (`$FBB08000`).
- **Machine ID.** VIA1 PA6/PA4/PA2/PA1 read 0/1/1/1 (mask `$56`, value `$16`),
  where the IIci's read `$46`.

## 3. Testing

`suite-iisi`: `iisi-chime` (the chime against a golden WAV), `iisi-701-fd`,
`iisi-608-hd`, `iisi-71-kbd` (the ADB keyboard through Egret), `iisi-75-hd`,
`iisi-701-depths`, `iisi-12in-rgb` and `iisi-checkpoint`.

## 4. See also

- [iici.md](iici.md), [rbv.md](rbv.md)
- [reference/hardware/egret.md](../../../reference/hardware/egret.md)
