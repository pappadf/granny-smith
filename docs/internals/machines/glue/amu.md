# The Macintosh II on the GLUE substrate — the AMU and the 68020 boards

Granny Smith's model of the 68020 Macintosh II: the Macintosh II (`macii`),
the same board with the optional MC68851 (`macii_pmmu`) and the Macintosh II
FDHD (`maciifdhd`).  The hardware is described in
[reference/machines/glue/macii.md](../../../reference/machines/glue/macii.md);
this page is how the emulator models it.  The Address Management Unit is
`src/machines/glue/amu.c`; the three profiles live in
`src/machines/glue/iix.c` beside the IIx, whose board they share.

## 1. Source layout

| File | Holds |
|---|---|
| `src/machines/glue/iix.c` | the IIx and the three Macintosh II profiles (`GLUE_II_PROFILE_COMMON`, the six-slot table `GLUE_SIX_SLOTS`), the `macii_board` / `maciifdhd_board` hooks: VIA2 PB3 to the AMU, the PA6 strap, the memory-layout tail |
| `src/machines/glue/amu.h`, `amu.c` | the AMU: its 24-bit translation (`amu_translate24`) and the remap on its mode line |
| `src/machines/glue/glue.c` | the GLUE substrate every member builds through; it picks the floppy chip from `glue_board_t.iwm`, builds the AMU on a 68020 board with no PMMU, and arms TT1 only on a 68030 PMMU |
| `src/machines/runtime/page_fill.c` | `page_copy_68k`, one page made to decode what another page's entry decodes |
| `src/core/memory/memory.c` | `memory_map_set_cpu_decode`, the run-time address mask and bus-error window |

Nothing in the CPU knows about the Macintosh II.  The 68020 core and the
851 are the CPU's ([cpu_68020.md](../../core/cpu/cpu_68020.md)):
`m68k_board_build_mmu` gives a 68020 board with `mmu_kind = MMU_NONE` a
state that is only the bus map (`MMU_PMMU_ABSENT`), so coprocessor ID 0
answers nothing, and `MMU_68851` an 851.

## 2. A model is a profile

The three models differ from the IIx, and from each other, only in data:

| Field | `macii` | `macii_pmmu` | `maciifdhd` |
|---|---|---|---|
| `cpu_model` | 68020 | 68020 | 68020 |
| `mmu_kind` | `MMU_NONE` (the AMU) | `MMU_68851` | `MMU_NONE` (the AMU) |
| `glue_board_t.iwm` | true | true | false (SWIM) |
| floppy positions | two 800K | two 800K | two SuperDrives |
| ROMs (rom_table.c) | `MACII`: v1, v2 | `MACII`: v1, v2 | `UNIVERSAL` |
| slot $9 default | `mac_ii_video_card` | `mac_ii_video_card` | `mac_ii_video_card` |

Clock, RAM banks, storage, PRAM and the substrate are the IIx's
(`GLUE_II_PROFILE_COMMON`); the board descriptor (`iicx_iix_board_desc`),
VIA1 hook and I/O table are the IIcx/IIx ones.  The 851 is a profile of its
own rather than a configuration option because it is a construction fact
the machine's checkpoint stream depends on (the 851's registers follow the
shared PMMU block, `mmu_checkpoint.c`), and options are not carried by a
checkpoint.

## 3. The AMU

### 3.1 The mode line

`macii_via2_output` reads VIA2 PB3: an output at 0 is 24-bit mode; an
output at 1, or the pin left an input (power-on, and every 851 board, whose
state has no AMU), is 32-bit mode.  The level goes to `amu_set_line`, which
does nothing while it is unchanged — the hook also runs for every PB7 timer
edge.

### 3.2 24-bit mode as a decode, not a translation

The AMU's 24-bit mode is a fixed function of the address, at 1 MB
granularity, so it is modelled in the page table the board already owns:

- `memory_map_set_cpu_decode(map, $00FFFFFF, {$900000, $EFFFFF})` narrows
  `g_address_mask`, which every guest access is reduced by before the page
  lookup, to 24 bits — the AMU ignoring LA31–LA24 — and makes the six slot
  megabytes the bus-error window, so an empty slot still times out.
- The 2,048 pages of `$800000`–`$FFFFFF` are saved and each is pointed, with
  `page_copy_68k`, at what the page `amu_translate24` gives decodes: ROM,
  the slot's first megabyte (host memory or a card's device window, its
  offsets kept), or the I/O island.  `$000000`–`$7FFFFF` is RAM in both
  modes and is not touched.

Back in 32-bit mode the saved entries go back and the decode widens to the
board's.  A switch costs the work of a ROM-overlay flip; the guest switches
modes thousands of times while it boots (every slot access and VIA
interrupt), so per-switch cost matters.  Region registration
(`memory_map_add` and friends) uses the page table's own span, not the
narrowed CPU mask, so a region registered in 24-bit mode lands at its full
address.

The AMU is armed after the memory layout (`amu_arm`), so the saved entries
are the finished 32-bit map.  It saves nothing in a checkpoint: a restore
builds the 32-bit map and `machine_part_pmmu` re-drives VIA2, whose PB3
puts the AMU back in the mode it was in.

### 3.3 The cards' alias windows

A 68030 board reaches a card's alias windows
(`memory_map_host_region_alias`: the JMFB's and the Macintosh II Video
Card's `+$900000`) through its MMU's table walk.  The Macintosh II runs
untranslated in 32-bit mode — the AMU passes addresses through and the ROM
turns an 851 off — so `macii_memory_layout_tail` fills those windows into
the page table, leaving any page a device window claims.  QuickDraw needs
them: it addresses the frame buffer at `$F99xxxxx` in 32-bit mode.  For the
v1 ROM, whose Slot Manager reads declaration ROMs through the 24-bit
windows, the Macintosh II Video Card also aliases its declaration ROM at the
top of its first megabyte.

## 4. Object-model / shell surface

`machine.cpu.mmu` exists only on `macii_pmmu` (class `mmu851`); the AMU
boards have none, so a script reads the box flag with
`machine.memory.peek.b(0xCB3)`.  The capability probe reports `mmu.kind`
`"none"` for the AMU boards and `"68851"` for `macii_pmmu`.  The AMU logs
each mode switch at level 2 of the `board` category.

## 5. Checkpointing

Nothing of its own (§3.2): the AMU's mode is re-derived from VIA2, and the
851's registers are the CPU's.  `suite-macii`'s `macii-checkpoint` row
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
