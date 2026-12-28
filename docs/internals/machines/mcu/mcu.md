# The MCU family — Quadra 700, 900 and 950

The **MCU/Orwell generation** is the first 68040 Quadras. The shared family lives in
[src/machines/mcu/mcu.c](../../../../src/machines/mcu/mcu.c) /
[mcu.h](../../../../src/machines/mcu/mcu.h); the machines bind it through an
`mcu_board_t` (per-machine hooks) + `mcu_board_desc_t` (per-machine data),
the same pattern the GLUE/MDU/OSS families use. MCU is the memory
controller that defines the generation (like GLUE, MDU, OSS before it);
the family also carries the JDB/Relayer datapath, the YANCC NuBus bridge,
and the stand-alone DAFB video controller ([dafb.md](dafb.md)).

The devices and plumbing this generation shares with the MEMC family
(Centris/Quadra 610/650/800, LC 475/575, Quadra 605 —
[../memc/memc.md](../memc/memc.md)) live in
[quadra040.c](../../../../src/machines/runtime/quadra040.c) /
[quadra040.h](../../../../src/machines/runtime/quadra040.h), and the YANCC
register file in [yancc.c](../../../../src/machines/runtime/yancc.c) /
[yancc.h](../../../../src/machines/runtime/yancc.h) (see "Shared 040 Quadra
block" below).

Machine pages: [q700.md](q700.md), [q900.md](q900.md), [q950.md](q950.md).
Hardware reference: [mcu.md](../../../reference/machines/mcu/mcu.md) (family),
[q700.md](../../../reference/machines/mcu/q700.md),
[q900.md](../../../reference/machines/mcu/q900.md),
[q950.md](../../../reference/machines/mcu/q950.md) (machines),
[dafb.md](../../../reference/machines/mcu/dafb.md) — cited by section below.
Evidence labels: **[A]** Apple-documented, **[R]** reverse-engineered,
**[U]** unresolved, **[I]** inferred, **[D]** datasheet.

## 1. Responsibilities & design

- **Access-triggered ROM overlay [A].** Out of reset the 1 MiB boot ROM is
  mapped at `$00000000`. The **first access to the normal ROM aperture**
  (`$40000000–$4FFFFFFF`) drops the overlay — RAM appears at zero and the
  aperture becomes direct ROM mirrors. Unlike GLUE/MDU there is no VIA
  overlay bit; `mcu.c` registers the shared `m68k_board_overlay` trigger
  device over the aperture and arms it (`m68k_board_overlay_arm`), and the
  first access drops the overlay.
- **MCU/Orwell register file at `$5000E000`.** Orwell has a single config
  data bit, written and read one bit at a time through a run of longword
  addresses (bit N at byte offset N*4, only bit 0 of the datum wired). The
  model implements the Orwell's configuration semantics (bank start
  addresses, DRAM/ROM speed, refresh, page mode — the `orwell_cfg` word,
  with the bank starts latched when the matching latch address is poked).
  (Reference: [mcu.md](../../../reference/machines/mcu/mcu.md) §2.4–§2.7.)
  The YANCC bridge file at `$50028000` is **accept-and-log with readback**
  (`yancc.c`): 64 longword slots latch writes and read back verbatim; the first read
  of a slot and every write are logged at level 4 under class `yancc`
  (`log.set class=yancc level=4`). Bits 7 (write-buffer
  error) and 10 (its enable) together request level 7; `/RESET` clears the
  file and drops the request.
- **256 KiB I/O island at `$50000000`**, mirror mask `$3FFFF`, run on the
  shared board_io engine (reference: [mcu.md](../../../reference/machines/mcu/mcu.md)
  §3.2). Q700 decode: VIA1 `$0000`, VIA2 `$2000`, MAC
  PROM `$8000`, SONIC `$A000`, SCC `$C000`, MCU `$E000`, 53C96 `$F000`,
  SCSI pseudo-DMA `$F100`, EASC `$14000`, SWIM `$1E000`, YANCC `$28000`.
  The towers swap direct SCC/SWIM for IOP apertures and add the external
  53C96 windows (see [q900.md](q900.md)).
- **Interrupts:** VIA1→IPL1, VIA2→IPL2, SCC→IPL4, NMI→IPL7 — the same
  routing table as the GLUE family, so `m68k_board_update_ipl` is reused
  verbatim. Slot-level sources aggregate on **/SLOTIRQ** (below).
  (Reference: [mcu.md](../../../reference/machines/mcu/mcu.md) §5.1–§5.2.)
- **Bus-side physical resolver.** The 68040's MMU is on-chip
  ([mmu040.md](../../core/memory/mmu040.md)); the CPU makes its bus
  `mmu_state_t` over the memory map and attaches its own register file to
  it with `mmu_attach_mmu040`; the board straps it (`quadra040_connect`), so
  table walks and physical DMA (SONIC) resolve through one place.

## 2. Key types & files

| File | Holds |
|---|---|
| `mcu/mcu.c` / `mcu.h` | the family: the Orwell register file, `mcu_board_t` hooks and `mcu_board_desc_t` data, the board object (`mcu_board`) |
| `mcu/q700.c`, `q900.c`, `q950.c` | the machines ([q700.md](q700.md), [q900.md](q900.md), [q950.md](q950.md)) |
| `runtime/quadra040.c` / `.h` | what the MCU and MEMC families share (§3.2) |
| `runtime/yancc.c` / `.h` | the YANCC (and MEMC's Kiwi) register file |
| `runtime/dafb.c` / `.h` | DAFB ([dafb.md](dafb.md)) |
| `runtime/slot_irq.c` / `.h` | the /SLOTIRQ aggregate (§3.1) |
| `runtime/ram_banks.c` / `.h` | the banked-RAM decode |

## 3. Behaviour/algorithms

### 3.1 /SLOTIRQ aggregate

VIA2 port A carries the slot-level interrupt requests, all active-low:
PA0 Ethernet (SONIC), PA1–PA5 NuBus slots $A–$E, PA6 built-in video
(DAFB). The aggregate is the shared `slot_irq_t` (`runtime/slot_irq.c`, used
by the GLUE boards too): `quadra040_slot_irq_source` sets a source's bit in
the mask, its PA line follows, and CA1 (/SLOTIRQ) follows the OR of all
sources. The mask is the board's checkpointed state and the lines follow it
on a load. A NuBus card's /NMRQ is its slot's `irq` line, which the
family's connect joins to the aggregate (`card_slots_connect_irq`; slot $A →
PA1 … $E → PA5).

### 3.2 The shared 040 Quadra block

`quadra040_t` is the first member of the board object's state
(`machine.board`: `mcu_board_state_t`, and the MEMC family's
`memc_board_state_t`), so the shared code takes it whichever family runs:
the board's lifecycle operations (its /RESET share,
`quadra040_board_reset`), the overlay's change hook and the frame tick
(`quadra040_vbl`) are called with it. It holds the board's own decode —
the island and its I/O engine, the ROM overlay, the `/SLOTIRQ` mask and
its lines, the SONIC write latch, the MAC-PROM bytes — and the board's
pointers to the devices both generations carry (EASC, DAFB, the first
53C96, SONIC, the YANCC/Kiwi `yancc_t`, the VIAs), which the family's
connect sets. `quadra040.c` holds the code over them: the shared
children (`quadra040_children`: the 68k core with the VIAs strapped by
their parameters, SCSI, SONIC, EASC, SWIM, DAFB, bridge), the board's
construct (`quadra040_board_init`: the island's table and claim, the armed
overlay) and the family connect's share (`quadra040_connect`: the peers,
the CPU MMU's strap, the island's devices, the interrupts), the video
mapping (VRAM repeating through the 2 MB aperture), the shared half of
`/RESET`, the board's load, the VBL and display hooks, the IRQ receivers,
the PROM / SONIC / YANCC island rows (register ports bound to the board).
The DAFB monitor table is DAFB's (`dafb.c`; `quadra040_monitor_*` are
aliases of `dafb_monitor_*`). The family's root
keeps no state of its own: the board is an object of its own class
(`mcu_board`, `memc_board`) built by the engine. `M68K040_BOARD_COMMON(chipset, io)` is the
descriptor `.common` block both families use (`MCU_BOARD_COMMON(io)` is
it with `"MCU+DAFB"`).

RAM banks are decoded by the banked-RAM decode every memory controller
shares, `ram_banks_place` (`runtime/ram_banks.c`), as windows of the
board's RAM claim (`ram_banks_claim`, over the Orwell's 316 MB reach): each populated
bank mirrors from its start to the next bank above it or its 64 MB window.
A remap re-decodes the claim's whole reach (`memory_decode_changed`), so a
bank the ROM moves while sizing leaves no stale image, and the bus MMU's
TLB is flushed.

## 4. Object-model / shell surface

- `log.set class=mcu_board level=3` — the machine/board glue;
  `log.set class=dafb`, `class=ncr53c96`, `class=sonic` — per chip, or by
  role (`role=display`, `role=scsi_controller`, `role=ethernet`) to name the
  same part on any model; level 4 logs every register access.
- `machine.cpu.mmu` — the 040 MMU inspector
  ([mmu040.md](../../core/memory/mmu040.md)).

## 5. Checkpointing

Each object the build makes has its own block, keyed by its path
([checkpointing.md](../../core/checkpointing.md)): the CPU (with the 040
MMU's registers), the VIAs, the 53C96s, SONIC, the EASC, the floppy, the
Caboose and the IOPs, DAFB, YANCC, and so on.  The board's own block
(`mcu_board_class`, `mcu_board_save`) is the overlay flag, the
Orwell configuration and bank starts, the /SLOTIRQ mask, the SONIC write
latch and the towers' wire-OR interrupt masks.  Its load re-applies the
overlay (a post-overlay snapshot drops it) and drives no interrupt line:
each receiver's level is in its own block.  The `q900-checkpoint` integration test pins the whole set:
a mid-boot save (IOP mailboxes, Caboose, and both 53C96s live), restored
in a fresh process, must finish booting to the pixel-exact desktop.

## 6. Testing

The machine pages list their rows; `q900-checkpoint` holds the checkpoint set (§5).

## 7. Known debts

- YANCC register semantics remain accept-and-log [U]; annotating the
  captured access logs against the ROM listing would harden them.
- The EASC's record mode has no ADC behind it: FIFO A records mid-scale
  ([sound.md](../../core/peripherals/sound.md), "The ASC producer").
- The DAFB block-write engine register is a latch only [U].

## 8. See also

- [memc.md](../memc/memc.md) — the other family on `quadra040.c`
- [dafb.md](dafb.md), [core/memory/mmu040.md](../../core/memory/mmu040.md)
- [core/peripherals/sound.md](../../core/peripherals/sound.md) — the EASC
