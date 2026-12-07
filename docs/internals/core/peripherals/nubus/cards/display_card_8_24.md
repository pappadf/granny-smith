# Apple Macintosh Display Card 8•24

Apple's 1990 NuBus display card built on the **Jackson / JMFB / Elmer** ASIC.
Implemented in
[`src/core/peripherals/nubus/cards/jmfb.c`](../../../../../../src/core/peripherals/nubus/cards/jmfb.c)
(the source and its whole register set keep the ASIC codename `JMFB`, per Apple's
own engineering naming). Catalogued in [`video.md`](../../../../../reference/hardware/video-overview.md) §2.2; the card's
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
| **Depths** | up to 24 bpp per the vROM mode tables (modelled monitors list 1/2/4/8) |
| **Accelerator** | none (contrast the [24AC](display_card_24ac.md)) |

## 1. What is modelled

Minimum-viable: enough to boot
System 7 to a colour desktop and let the Monitors control panel switch depth.

- The bus seats the declaration ROM — Apple's `mdc-8-24-revb-d1629664.vrom`,
  or the [substitute ROM](../../nubus_generic_vrom.md) — before the card's
  `card_init`, which allocates the VRAM; VRAM, the declaration ROM and the
  register window are the card's on the bus.
- One I/O dispatcher handles all four register blocks (JMFB / Stopwatch / CLUT /
  Endeavor). The registers the boot path depends on are **modelled**; everything
  else is **accept-and-log** so an OS write that should be a no-op never
  bus-errors.
- **Sense lines** satisfy the JMFB `PrimaryInit` read, so the OS picks up the
  monitor the slot entry connects (its seat's `sense`, one of the
  `mdc_8_24_monitors[]` rows).
- **CLUT** writes feed `display.clut` (`clut_dirty`); depth changes via
  `CLUTPBCR` feed `display.format` (`shape_dirty`).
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
  (`machine.restart`) also clears VRAM.

## 2. Register map

Four blocks live in a `0x400`-byte window based at slot offset `0x200000`
(add `nubus_slot_base($9)`). Offsets below are within each block.

**JMFB block** (base `0x200000`):

| Off | Register | Notes |
|---|---|---|
| `0x00` | `JMFBCSR` | Control & Status; monitor **sense bits live in bits 9-11** (mask `0xF1FF`) |
| `0x04` | `JMFBLSR` | Load / Sync |
| `0x08` | `JMFBVideoBase` | framebuffer base in VRAM, units of 32 bytes |
| `0x0C` | `JMFBRowWords` | stride encoding (depth-dependent) |

**Stopwatch block:**

| Off | Register | Notes |
|---|---|---|
| `0x48` | `SWClrVInt` | clear pending VBL interrupt (write-1-to-clear) |
| `0xC0` | `SWStatusReg` | Stopwatch status (VBL toggle state) |

**CLUT block** (base `0x200200`):

| Off | Register | Notes |
|---|---|---|
| `0x00` | `CLUTAddrReg` | RAMDAC palette index; also resets the R/G/B sub-counter |
| `0x04` | `CLUTDataReg` | palette data; 3 sequential writes load R, G, B |
| `0x08` | `CLUTPBCR` | Pixel Bus Control; bits 3-4 select depth on the RAMDAC |

VBL: clearing the `JMFBCSR` interrupt-enable bit makes the card raise a slot IRQ
on every VBL; setting it masks the VBL IRQ.

## 3. No acceleration engine

The 8•24 has no QuickDraw fill/copy accelerator — QuickDraw draws straight into
the linear framebuffer and the OS uses its software `CopyBits`/`ScrollRect`. (The
**8•24 GC** added an AMD Am29000 RISC for accelerated QuickDraw; it is a separate
driver lineage, and is modelled as its own card in
[`display_card_824gc.c`](../../../../../../src/core/peripherals/nubus/cards/display_card_824gc.c) — an
HLE card shell plus the "GC QuickDraw" engine in
`display_card_824gc_qd.c`, with anything outside the engine's accept envelope
declining to QuickDraw's ROM path.) The card with a hardware engine in
this tree is the [24AC](display_card_24ac.md).

## 4. vROM identity

`catalog.vroms.identify` keys off the declaration ROM's NuBus Format-Block CRC and
returns `card_id = "mdc_8_24"` with `compatible = [...]`. See
[`declaration-rom.md`](../../../../../reference/hardware/nubus/declaration-rom.md) and
[`src/core/memory/vrom.c`](../../../../../../src/core/memory/vrom.c).

## 5. Tests

| Test | Coverage |
|---|---|
| `tests/integration/iicx-video-modes` | JMFB depth/mode switching across monitors |
| `tests/integration/vrom-identify` | CRC identity + `card_id` / `compatible` |
| IIcx / IIx / IIfx boot tests | exercised as the **default** slot-`$9` video card |

## 6. Provenance

Design contract: `jmfb.h`. Historical
survey and the Toby→JMFB→DAFB lineage: [`video.md`](../../../../../reference/hardware/video-overview.md) §2.
