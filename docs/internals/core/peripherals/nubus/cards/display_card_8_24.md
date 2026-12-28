# Apple Macintosh Display Card 8•24

Apple's 1990 NuBus display card built on the **Jackson / JMFB / Elmer** ASIC.
Implemented in
[`src/core/peripherals/nubus/cards/jmfb.c`](../../../../../../src/core/peripherals/nubus/cards/jmfb.c)
(the card: VRAM, declaration ROM, the Endeavor PLL block, the monitor table)
over the JMFB chip model in
[`jmfb_family.c`](../../../../../../src/core/peripherals/nubus/cards/jmfb_family.c),
which the 8•24 GC shares (the source keeps the ASIC codename `JMFB`, per
Apple's own engineering naming). Indexed in [`video-overview.md`](../../../../../reference/hardware/video-overview.md) §3; the card's
hardware reference page is [`display-card-8-24.md`](../../../../../reference/hardware/nubus/cards/display-card-8-24.md)
(section 1.4 for the family and variants); vROM
byte-layout reference in [`declaration-rom.md`](../../../../../reference/hardware/nubus/declaration-rom.md).

> **Naming:** this file is named by the *product* (8•24) to sit parallel with
> [`display_card_24ac.md`](display_card_24ac.md); the implementation unit is
> `jmfb.c` (`JMFBCSR`, `JMFBVideoBase`, …). Apple video parts are known by ASIC
> codename; the third-party 24AC has none, only a brand — hence the two docs read
> by product name but point at differently-named sources.

| | |
|---|---|
| **Card kind** | `mdc_8_24` |
| **ASIC** | Jackson / JMFB / Elmer (successor to Toby/TFB) |
| **vROM** | `mdc-8-24-revb-d1629664.vrom` (ROM `341-0868`, Rev B) |
| **Slot** | `$9` **default** video card on IIcx, IIx, IIfx |
| **VRAM** | 2 MB (`defMinorLengthB`) |
| **decl-ROM** | 32 KB chip → 128 KB bus footprint (byteLanes `$78`), at slot `0xFE0000` |
| **Depths** | 1/2/4/8 bpp on every monitor, and 24 bpp ("Millions", stored as 32-bit XRGB) on the 13" and 12" RGB, on every machine; the substitute ROM offers 1/2/4/8 |
| **Accelerator** | none (contrast the [24AC](display_card_24ac.md)) |

## 1. Responsibilities & design

The card is split in two along the hardware's own line. The JMFB chip
model in `jmfb_family.c` (its contract `jmfb_family.h`) holds the register
blocks and one I/O dispatcher, and the 8•24 GC uses the same chip. The card
in `jmfb.c` (its contract `jmfb.h`) holds what belongs to the board: VRAM,
the declaration ROM, the Endeavor PLL block and the monitor table. The card
presents the bytes of its vROM and leaves the mode tables to the guest's
driver, which walks them.

## 2. Key types & files

| File | Holds |
|---|---|
| `src/core/peripherals/nubus/cards/jmfb_family.c`, `jmfb_family.h` | the JMFB chip: `jmfb_regs_t`, the JMFB / Stopwatch / CLUT register blocks, `jmfb_bus_read`/`jmfb_bus_write` |
| `src/core/peripherals/nubus/cards/jmfb.c`, `jmfb.h` | the 8•24 card: VRAM, the declaration ROM, the Endeavor block, `mdc_8_24_monitors[]`, checkpoint |
| `src/core/memory/vrom.c` | declaration-ROM identity (§3.4) |

## 3. Behaviour

### 3.1 What is modelled

The model covers what the guest's driver uses: System 7 boots to a colour
desktop and the Monitors control panel switches depth.

- The bus seats the declaration ROM — Apple's `mdc-8-24-revb-d1629664.vrom`,
  or the [substitute ROM](../../nubus_generic_vrom.md) — before the card's
  `card_init`, which allocates the VRAM; VRAM, the declaration ROM and the
  register window are the card's on the bus.
- One I/O dispatcher handles all four register blocks (JMFB / Stopwatch / CLUT /
  Endeavor): `jmfb_bus_read` / `jmfb_bus_write` in `jmfb_family.c` take the
  CPU's access width apart (a long is two 16-bit register halves) and hand
  the Endeavor block to the card. The registers the boot path depends on are
  **modelled**; everything else is **accept-and-log** so an OS write that
  should be a no-op never bus-errors.
- **Sense lines** satisfy the JMFB `PrimaryInit` read, so the OS picks up the
  monitor the slot entry connects (its seat's `sense`, one of the
  `mdc_8_24_monitors[]` rows).
- **CLUT** writes feed `display.clut` (`clut_dirty`); depth changes via
  `CLUTPBCR` feed `display.format` (`shape_dirty`). The driver loads a palette
  entry in one of two ways, by monitor: three longs whose low bytes are R, G
  and B (the 12"/13" RGB and the 21" RGB), or two cleared longs and one long
  carrying `$00BBGGRR` (the Portrait). The register state does not say which
  (CLUTPBCR is `$98` on the 13" and `$B8` on the Portrait at 8 bpp, bit 1
  clear in both), so the model reads the protocol from the entries and an
  entry whose values fit both takes the protocol last seen. A **byte** write
  to the data port's low lane is a component in that lane (`$000000vv`);
  a byte write anywhere in the address port's long loads the index (Linux's
  `macfb` does both).
- **CSR**: the software bits (everything but the sense field) store and read
  back, as the ROM's read-modify-write bring-up expects (`PIXSEL1` `$2000`,
  `VRSTB` `$8000`, `REFEN` `$0008`, `VIDGO` `$0040`). `VRSTB` is an active-low
  reset level; its 1 → 0 edge resets the RAMDAC's R/G/B phase.
- **VideoBase / RowWords** are modelled; the framebuffer base lives in VRAM
  (units of 32 bytes), unlike the 24AC's driver-private base.
- Mode-table parsing inside the vROM is left to the System 7 driver — we present
  the bytes; it walks them.
- **Reset and power cycle.** A NuBus /RESET (`machine.reset`) returns the chip
  registers to their power-on values and keeps VRAM, but holds the scanout
  **blanked** (`jmfb_regs_t.blanked`, checkpointed with the registers): the
  descriptor shows a black 1 bpp raster instead of the old VRAM picture.
  The guest's next VideoBase write scans VRAM again: every driver writes it
  (Apple's `PrimaryInit`, the GS vROM's), where the CSR strobes are Apple's
  only. Apple's `PrimaryInit` writes it just before its gray fill, so the old
  contents can show for a few milliseconds. Outside the blank there is still no
  blank buffer: a descriptor VRAM cannot back scans nothing. A power cycle
  (`machine.restart`) also clears VRAM, and a cold start is the same power
  cycle: VRAM zero and the raster blanked until VideoBase is written, so a
  restart and a first boot leave the same bytes in VRAM.
- **The 24-bit window.** VRAM is mirrored again at slot offset `$s00000`, 1 MB
  wide (`nubus_minor_slot_base`): in 24-bit mode the Slot Manager gives the
  driver the base `$Fss00000`, and the ROM's MMU setup sends supervisor writes
  through it to NuBus unchanged until the base is rewritten to the 32-bit form.
### 3.2 Register map

Four blocks live in a `0x400`-byte window based at slot offset `0x200000`
(add `nubus_slot_base($9)`). Offsets below are within each block.

**JMFB block** (base `0x200000`):

| Off | Register | Notes |
|---|---|---|
| `0x00` | `JMFBCSR` | Control & Status; monitor **sense bits live in bits 9-11** (mask `0xF1FF`) |
| `0x04` | `JMFBLSR` | Load / Sync |
| `0x08` | `JMFBVideoBase` | framebuffer base in VRAM, units of 32 bytes |
| `0x0C` | `JMFBRowWords` | stride encoding (depth-dependent) |

**Stopwatch block** (base `0x200100`):

| Off | Register | Notes |
|---|---|---|
| `0x3C` | `SWICReg` | bit 0 soft reset; bit 1 VBL interrupt **mask** (active high: clear = interrupt on every VBL) |
| `0x48` | `SWClrVInt` | clear pending VBL interrupt (any write) |
| `0xC0` | `SWStatusReg` | Stopwatch status: bit 2 of the low half is vertical blanking, from the raster (`nubus_card_beam`) |

**CLUT block** (base `0x200200`):

| Off | Register | Notes |
|---|---|---|
| `0x00` | `CLUTAddrReg` | RAMDAC palette index; also resets the R/G/B sub-counter |
| `0x04` | `CLUTDataReg` | palette data; 3 sequential writes load R, G, B |
| `0x08` | `CLUTPBCR` | Pixel Bus Control; bits 3-4 select depth on the RAMDAC |

VBL: clearing `SWICReg` bit 1 makes the card raise a slot IRQ on every VBL;
setting it masks the VBL IRQ (the driver's install writes `$5`, its remove
`$7`).  The VBL runs at the sensed monitor's refresh (66.67 Hz on the 13" RGB,
75 Hz on the Portrait and the 21", 60.15 Hz on the 12"), on the card's own
frame event (`nubus_card_start_frames`), not the machine's 60.15 Hz tick.  The
blanking bit at `SWStatusReg` follows the same frame: it is set for the
vertical blanking lines of the monitor's total (`display_timing.h`), so a
driver that waits for the next blank waits as long as it does on hardware.

Every register is 16 bits in the low half of a long slot (`+2`); the high half
reads zero and discards writes.  The **Endeavor** block (base `0x200300`: PLL
M, N, external clock select) is this card's own: the 8•24 GC leaves it
unanswered.

**Depth.** 24 bpp is depth 3 plus `CLUTPBCR` bit 1 (RAMDAC bypass), stored as
32-bit XRGB. The mode lives in the `$Ax` sister sResources (`$A6` for the 13"
RGB): a boot reaches it on a ROM with 32-bit QuickDraw (a IIci boots a saved
32 bpp mode) but not on the IIcx, whose boot falls back to 1 bpp; at run time
`cscSetMode` reaches it on both. The card offers it as a mode (`13in_rgb_32bpp`,
`12in_rgb_32bpp`) on every machine, since modes are the card's and the
monitor's; where the machine's ROM falls back, so does the boot, as on
hardware. The substitute ROM's driver programs only the indexed depths, so its
seats offer 1/2/4/8 (`gsvrom_tables_check` refuses a direct depth on it).

### 3.3 No acceleration engine

The 8•24 has no QuickDraw fill/copy accelerator — QuickDraw draws straight into
the linear framebuffer and the OS uses its software `CopyBits`/`ScrollRect`. (The
**8•24 GC** added an AMD Am29000 RISC for accelerated QuickDraw; it is a separate
driver lineage, and is modelled as its own card in
[`display_card_824gc.c`](../../../../../../src/core/peripherals/nubus/cards/display_card_824gc.c) — an
HLE card shell plus the "GC QuickDraw" engine in
`display_card_824gc_qd.c`, with anything outside the engine's accept envelope
declining to QuickDraw's ROM path.) The card with a hardware engine in
this tree is the [24AC](display_card_24ac.md).

### 3.4 vROM identity

`catalog.vroms.identify` keys off the declaration ROM's NuBus Format-Block CRC and
returns `card_id = "mdc_8_24"` with `compatible = [...]`. See
[`declaration-rom.md`](../../../../../reference/hardware/nubus/declaration-rom.md) and
[`src/core/memory/vrom.c`](../../../../../../src/core/memory/vrom.c).

## 4. Object-model / shell surface

The card is a NuBus card node, `machine.nubus.slot[N].card`, with the
generic card surface; it declares no views of its own. Its monitor is the
seat's `sense` choice, one of the `mdc_8_24_monitors[]` rows.

## 5. Checkpointing

The card's block is the VRAM, the plain-data prefix of the card state up
to its first host pointer — the register block, `blanked` included — and
the display head. A load re-derives the scanout from
`row_words`, `video_base` and the restored format, so a card saved between
a /RESET and `PrimaryInit` comes back blanked, and marks the whole display
dirty. The slot's interrupt line is saved by the NuBus card node
(`card_slot_save_irq`), so a save between a VBL interrupt and its
acknowledge restores the line asserted.

## 6. Testing

| Test | Coverage |
|---|---|
| `tests/integration/iicx-video-modes` | JMFB depth/mode switching across monitors |
| `tests/integration/vrom-identify` | CRC identity + `card_id` / `compatible` |
| IIcx / IIx / IIfx boot tests | exercised as the **default** slot-`$9` video card |

## 7. Known debts

- Registers the boot path does not depend on are accepted and logged, not
  modelled.

## 8. See also

- [display-card-8-24.md](../../../../../reference/hardware/nubus/cards/display-card-8-24.md) (reference): the card (section 1.4 for the family and variants).
- [display_card_824gc.md](display_card_824gc.md): the 8•24 GC on the same chip.
- [display_card_24ac.md](display_card_24ac.md): the card with a hardware engine.
- [nubus_generic_vrom.md](../../nubus_generic_vrom.md): the substitute ROM.
- [video-overview.md](../../../../../reference/hardware/video-overview.md) (reference): the machine ↔ video index.
