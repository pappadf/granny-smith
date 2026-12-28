# Hammerhead — the TNT memory controller

`src/machines/tnt/hammerhead.c` models Hammerhead (343S1142), the TNT
boards' system-bus, DRAM, ROM and L2 controller at `$F8000000`
(`machine.board.hammerhead`, class `hammerhead`). Every TNT board but the
7200 has one; the 7200 has Platinum instead ([platinum.md](platinum.md)).
Hardware reference:
[hammerhead.md](../../../reference/machines/tnt/hammerhead.md).

## 1. Responsibilities & design

No operating system programs Hammerhead: Open Firmware sizes memory and
every OS reads the device tree. The model is therefore a register file of
128 32-bit registers on `$10` centres, big-endian (the one non-little-endian
block on the board), stored and read back with every access logged, plus
the registers whose values the ROM depends on:

| Offset | Model | Reference |
|---|---|---|
| `+$00` | the part identifier from the board (`hh_id`, `$39…` on TNT) | §2.2 |
| `+$20` | the machine-identity strap (`hh_r20`) | §2.3 |
| `+$30` | the model-identity row, reset from `hh_r30` | §2.4 |
| `+$90` / `+$B0` / `+$C0` | ArbConfig with TwoCPU clear, WhoAmI primary, IntReg accepted | §2.5–§2.7 |
| `+$E0` | the L2 strap (§3.1) | §2.8 |
| `+$F0` | the L2 flush/fill strobe, accepted with no effect | §2.9 |
| `+$1C0`–`+$4F0` | the 26 DRAM bank base pairs, decoded (§3.2) | §2.10 |

Byte-wide registers live in lane 0 of their longword (bits 31–24, the byte
an `lbz` of the register address returns).

## 2. Key types & files

| Name | What it is |
|---|---|
| `tnt_hammerhead_t` | the register file, the DIMM inventory (`bank_size`, `bank_host_off`) and the RAM claim |
| `tnt_hh_reset` | power-on values from the board descriptor |
| `tnt_hh_decode_changed` | the DRAM windows from the bank registers |
| `hh_read8` / `hh_write8` | the `$F8000000` window |
| `tnt_hammerhead_class` | the object class |

## 3. Behaviour/algorithms

### 3.1 The L2 strap

`+$E0` reports what the board's cache socket holds, from
`tnt_board_desc_t.l2_kb`: `$80` 512 KB, `$81` 256 KB, `$82` 1 MB, `$83`
4 MB, `$00` no cache (POST then skips its cache test). The strapped bits
survive a write: POST writes `$70` mid-test and reads the register straight
back.

### 3.2 The DRAM decode

The profile's RAM is carved at construction into matched DIMM pairs
(`hh_bank_inventory`): per pair, the largest power-of-two DIMM, up to
64 MB, that fits half the remainder. Bank *k*'s base is
`(B[31:24] << 22) | (A[24] << 30)`. Each bank with a DIMM shows it, aliased,
through a window from its base up to the next bank's base or 64 MB; an
interleaved pair (lower bank's `A[26]`) decodes as one region of twice the
size from the lower base. Empty space reads nothing, which POST's sizing
loop needs. The windows go to the shared banked-RAM decoder
(`runtime/ram_banks.c`), and are recomputed when a bank base moves, at reset
and after a load.

POST's power-on table puts bank *k* at *k* × 64 MB, probes, re-bases the
banks contiguously from 0 and caches the sizes in NVRAM at `$1048 + 8k`,
which Open Firmware's `dimm-sizes` and the Network Server diagnostic read
([hammerhead.md](../../../reference/machines/tnt/hammerhead.md) §4.2).

## 4. Object-model / shell surface

`machine.board.hammerhead` has no attributes of its own; the registers are
reached through memory.

## 5. Checkpointing

The block is the register file. The DIMM inventory is construction data
from the profile's RAM size; the load re-decodes the banks from the
registers it read.

## 6. Testing

The ROM ladders (`tnt-rom-ladder`, `ans-rom-ladder`) and every boot row:
POST's memory sizing, its L2 test and the Network Server diagnostic's
per-slot memory report all read this model.

## 7. Known debts

- Registers other than those in §1 hold what is written; their functions
  are not modelled.
- The 9600/200MP's second CPU is not modelled, so `+$90` always reports one.

## 8. See also

- [tnt.md](tnt.md) — the family
- [platinum.md](platinum.md) — the 7200's controller
