# The Macintosh II on the GLUE family — the AMU and the 68020 boards

Granny Smith's model of the 68020 Macintosh II: the Macintosh II (`macii`),
the same board with the optional MC68851 (`macii_pmmu`) and the Macintosh II
FDHD (`maciifdhd`).  The hardware is described in
[reference/machines/glue/macii.md](../../../reference/machines/glue/macii.md);
this page is how the emulator models it.  The Address Management Unit is
`src/machines/glue/amu.c`; the three profiles live in
`src/machines/glue/iix.c` beside the IIx, whose board they share.

## 1. Responsibilities & design

The three models differ from the IIx, and from each other, only in data:

| Field | `macii` | `macii_pmmu` | `maciifdhd` |
|---|---|---|---|
| `cpu_model` | 68020 | 68020 | 68020 |
| `mmu_kind` | `MMU_NONE` (the AMU) | `MMU_68851` | `MMU_NONE` (the AMU) |
| `glue_board_t.iwm` | true | true | false (SWIM) |
| floppy positions | two 800K | two 800K | two SuperDrives |
| ROMs (`roms`) | the 800K ROMs v1, v2 | the 800K ROMs v1, v2 | the universal ROM |
| slot $9 default | `mac_ii_video_card` | `mac_ii_video_card` | `mac_ii_video_card` |

Clock, RAM banks, storage, PRAM and the family are the IIx's
(`GLUE_II_PROFILE_COMMON`); the board descriptor (`iicx_iix_board_desc`),
VIA1 hook and I/O table are the IIcx/IIx ones.  The 851 is a profile of its
own rather than a configuration option because it is a construction fact
the machine's checkpoint depends on (the 851's registers follow the 68030's
in the PMMU's block, `machine.cpu.mmu`, `pmmu_life` in `cpu.c`), and the
model is what the checkpoint's description names.

## 2. Key types & files

| File | Holds |
|---|---|
| `src/machines/glue/iix.c` | the IIx and the three Macintosh II profiles (`GLUE_II_PROFILE_COMMON`, the six-slot table `GLUE_SIX_SLOTS`), the `macii_board` / `maciifdhd_board` hooks: VIA2 PB3 to the AMU, the PA6 strap, the memory-layout tail |
| `src/machines/glue/amu.h`, `amu.c` | the AMU: its 24-bit translation (`amu_translate24`), its claim of the 24-bit window and its `cpu_decode` |
| `src/machines/glue/glue.c` | the GLUE family every member builds through; it picks the floppy chip from `glue_board_t.iwm`, gives the board its AMU child (`machine.board.amu`, class `glue_amu`) on a 68020 board with no 851 |
| `src/core/memory/memory.c` | claims and `decode_claim_t.cpu_decode`, the run-time address mask and bus-error window |
| `src/core/peripherals/nubus/nubus.c` | the slots' decode, and the Mode-24 slot window the AMU answers in 32-bit mode |

Nothing in the CPU knows about the Macintosh II.  The 68020 core and the
851 are the CPU's ([cpu_68020.md](../../core/cpu/cpu_68020.md)):
the CPU makes its MMU (`machine.cpu.mmu`) from the profile: a 68020 board
with `mmu_kind = MMU_NONE` has none, so coprocessor ID 0 answers nothing,
and `MMU_68851` an 851.

## 3. Behaviour/algorithms

The AMU ([macii.md](../../../reference/machines/glue/macii.md)):

### 3.1 The mode line

`macii_via2_pb` reads VIA2 PB3: an output at 0 is 24-bit mode; an
output at 1, or the pin left an input (power-on, and every 851 board, whose
board has no AMU), is 32-bit mode.  The level goes to `amu_set_line`, which
does nothing while it is unchanged — the hook also runs for every PB7 timer
edge.  `/RESET` (the guest's RESET instruction included) turns PB3 back into an
input; the VIA does not report its released pins, so the AMU's own reset
(`glue_amu_life`) puts the level high.  The 851 is on the same net
(`pmmu851_life`, translation off): the ROM sizes the RAM in 32-bit mode.

### 3.2 24-bit mode as a decode, not a translation

The AMU's 24-bit mode is a fixed function of the address, at 1 MB
granularity, so it is modelled as the AMU's own decode: a level-2 claim of
`$800000`–`$FFFFFF` (`amu_claim`, from the memory-layout tail) with a
`cpu_decode`:

- In 24-bit mode the `cpu_decode` narrows `g_address_mask`, which every
  guest access is reduced by before the page lookup, to `$00FFFFFF` — the
  AMU ignoring LA31–LA24 — and makes the six slot megabytes
  (`$900000`–`$EFFFFF`) the bus-error window, so an empty slot still times
  out.  In 32-bit mode it leaves the board's mask and window.
- In 24-bit mode the claim resolves each page of the window to what the
  page `amu_translate24` gives decodes: ROM, the slot's first megabyte (host
  memory or a card's device window, its offsets kept), or the I/O island.
  In 32-bit mode it passes the window through, but for the Mode-24 slot
  window above installed RAM that every NuBus GLUE board has, which it
  answers from the slots' decode (`nubus_decode_mode24_resolve`).
  `$000000`–`$7FFFFF` is RAM in both modes and is not claimed.

A switch is one `memory_decode_changed` over the window: its pages resolve
again on their next use, and the CPU reads the mask again.  Region
registration (`memory_map_add` and friends) uses the page table's own span,
not the narrowed CPU mask, so a region registered in 24-bit mode lands at
its full address.

The AMU is armed after the memory layout (`amu_arm`).  Its checkpoint block
(`machine.board.amu`, `glue_amu_life` in `glue.c`) is the level of the mode
line it last saw; loading it sets the line, whose map follows
(`amu_set_line`, one `memory_decode_changed`).  No VIA output is re-driven.

### 3.3 The cards' alias windows

A card's alias windows (`nubus_region_alias`: the JMFB's and the
Macintosh II Video Card's 24-bit window at slot offset `$s00000`, `s` the
slot number — `nubus_minor_slot_base`) are regions of the card, which the
slot holder's claim (`machine.nubus`, `nubus_decode_claim`) resolves, a
register window winning a page it shares with a mirror.  The Macintosh II
runs untranslated in 32-bit mode — the AMU passes addresses through and the
ROM turns an 851 off — and reaches them at their physical addresses.  QuickDraw needs
them: it addresses the frame buffer at `$Fssxxxxx` in 32-bit mode (`$F99xxxxx` for a card in slot $9).  For the
v1 ROM, whose Slot Manager reads declaration ROMs through the 24-bit
windows, the Macintosh II Video Card also aliases its declaration ROM at the
top of its first megabyte.

## 4. Object-model / shell surface

`machine.cpu.mmu` exists only on `macii_pmmu` (class `mmu851`); the AMU
boards have none, so a script reads the box flag with
`machine.memory.peek.b(0xCB3)`.  The capability probe reports `mmu.kind`
`"none"` for the AMU boards and `"68851"` for `macii_pmmu`.  The AMU logs
each mode switch at level 2 of the `glue_amu` log class.

## 5. Checkpointing

The AMU's block (`machine.board.amu`, §3.2) holds the level of its mode
line; nothing re-derives it from VIA2.  The 851's registers are the CPU's
(`machine.cpu.mmu`).  `suite-macii`'s `macii-checkpoint` row
round-trips a 24-bit-mode machine through a different model.

## 6. Testing

`tests/integration/suite-macii`: System 6.0.8 off the 800K disk on the v1
and v2 ROMs, 7.1 off SCSI with the AMU and with the 851, 7.1 off the 1.4 MB
Disk Tools and 6.0.8 off SCSI on the II FDHD, and the checkpoint row; every
row reaches the Finder and the About box ("Macintosh II" under 7.1).
`machine-capabilities` and `machine-profile-schema` pin the profiles.

## 7. Known debts

- The 68881 is the 68882 model (cpu_68020.md §1.2).
- The two wait states per RAM/ROM access the AMU or PMMU adds are not
  modelled; timing is the 68030 boards'.
- No Macintosh II-specific power-switch interrupt (level 6 on the original
  hardware).

## 8. See also

- [cpu_68020.md](../../core/cpu/cpu_68020.md) — the 68020 core and the MC68851
- [memory.md](../../core/memory/memory.md) — the page table, `g_address_mask`
- [reference/machines/glue/glue.md](../../../reference/machines/glue/glue.md) — the family
