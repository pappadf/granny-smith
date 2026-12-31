# Apple Macintosh Display Card 24AC

Third-party OEM NuBus display card (Apple-branded, 1992) with a hardware
QuickDraw fill/raster **acceleration engine**. Modelled in
[`src/core/peripherals/nubus/cards/display_card_24ac.c`](../../../../../../src/core/peripherals/nubus/cards/display_card_24ac.c).
Indexed in [`video-overview.md`](../../../../../reference/hardware/video-overview.md) §3; the card's
hardware reference page is [`display-card-24ac.md`](../../../../../reference/hardware/nubus/cards/display-card-24ac.md);
vROM byte-layout reference in
[`declaration-rom.md`](../../../../../reference/hardware/nubus/declaration-rom.md).

| | |
|---|---|
| **Card kind** | `display_card_24ac` |
| **vROM** | `display-card-24ac-d8daab87.vrom` (carries its own System 7 video driver) |
| **Slot** | any NuBus socket — IIcx video slot `$9` in the tests, and slot `$C` of a Power Macintosh 7100/8100 behind BART (selectable via `machine.boot video_card=` or `slots=`) |
| **VRAM** | 4 MB, flat aperture at slot offset 0 (no VideoBase/RowWords register) |
| **Depths** | 1 / 4 / 8 / 16 / 32 bpp (no 2 bpp) |
| **Distinctive** | a pattern-fill/copy accelerator the OS's cdev drives in 32-bit mode |

## 1. Responsibilities & design

Two halves:

- **Display** — loads the genuine vROM and presents a linear framebuffer + CLUT
  + VBL slot IRQ. The card's own vROM video driver programs the standard video
  registers; we model the ones it touches (CLUT, depth/mode latch, VBL mask/ACK,
  monitor sense, the CRTC file's raster size) and **accept-and-log** the rest
  (RAMDAC command, serial PLL) so an OS write that should be a no-op never
  bus-errors. The raster is the one the CRTC is programmed for, taken at the
  MODE write that ends a mode switch: every monitor here answers the sense code
  of a multiple-scan one, so Mac OS 7.5 on offers other sizes than its own. An
  unwritten CRTC (the substitute ROM's) means the connected monitor's size.
- **Engine** — STATUS/CONFIG/CONTROL registers, the operand aperture (+ commit
  alias), and the `+0x400000` active-bank alias that transforms writes into
  run-length pattern fills / block copies. Implemented as a synchronous
  software-equivalent straight into the passive VRAM model; its output must
  match the driver's own CPU fallback (the built-in oracle: §4, `engine.enabled`). **The engine
  only engages in 32-bit addressing mode with the cdev installed** — a 24-bit
  IIcx boot uses the plain framebuffer path.

Notable vs the 8•24 ([`display_card_8_24.md`](display_card_8_24.md), the JMFB
ASIC): no VideoBase/RowWords register
(the framebuffer base is a driver-private VRAM pointer, so VRAM is a flat
aperture at offset 0), and the standard video registers share the high slot
pages with the engine behind one dispatcher.

## 2. Key types & files

| File | Holds |
|---|---|
| `src/core/peripherals/nubus/cards/display_card_24ac.c`, `.h` | `display_card_24ac_priv_t` (registers, engine latches, display head, VRAM), the slot dispatcher, the engine, the `engine` view, checkpoint |
| `src/core/memory/vrom.c` | declaration-ROM identity (§3.3) |

## 3. Behaviour

### 3.1 Slot register map

All display registers are byte-wide on lane 3. Offsets are slot-relative
(add `nubus_slot_base($9)` = `0xF9000000` on the IIcx).

| Offset | Register | Notes |
|---|---|---|
| `0x000000`–`0x3D2FFF` | **VRAM** (host-mapped visible bank) | flat; `VRAM_VISIBLE` = `0x3D3000` covers the largest raster, 1152×870×32 (`0x3D2C00` bytes) |
| `0x3D3000`–`0x3FFFFF` | rest of the bank | VRAM too, through a device region, because the operand aperture is here |
| *(driver's choice)* | **Operand aperture** | where the driver stages the operand / pattern bytes — **not a fixed offset**, see below |
| `0x400000`+ | **Active-bank alias** | engine-transforming write window (see §3.2) |
| aperture + `0x400000` | operand **commit** / pattern-row select | write `4` = latch 4 bytes; write `8`, `16` or `32` = latch this row's pattern bytes (8 pixels at 8, 16 or 32 bpp) |
| `$s00000`, 1 MB | **24-bit window** | VRAM mirrored at the card's minor-slot offset (`nubus_minor_slot_base`; `$900000` in slot `$9`), where 24-bit-mode boot drawing lands; the register pages keep precedence over it in slots `$C`/`$D` |
| `0xC8000A` / `0xC8000E` | CLUT init data / index | |
| `0xC80016` | CLUT end-of-load strobe | accept-and-log |
| `0xC8001A` / `0xC8001E` | CLUT runtime data / index | index write resets the R/G/B sub-counter; 3 data writes load R,G,B. A pixel of `b` < 8 bits looks up entry `n << (8 - b)` (`update_pixel_clut`) |
| `0xD00402` | **STATUS** (read) | `[2:0]` depth code, `[3]` class, `[4]` vertical blanking, from the raster (`nubus_card_beam`) |
| `0xD00403` | **VIDCTL** (r/w) | bit 7 VBL mask, bit 5 commit strobe, bit 3 direct/"magic"; bits 2–0 always read 2, which PrimaryInit requires each time it runs |
| `0xD40402` | **CONFIG** (read) | `[0]` geometry variant |
| `0xD40403` | **CONTROL** (write) | latches the engine op mode (§3.2) |
| `0xD80001` | **MODE** | bits 7-5 depth code, bits 4-0 timing (= CRTC[9]) |
| `0xD80015`–`0xD80035` | **CRTC file** | nine timing bytes: the raster size and its blanked lines (`raster_size`, `raster_vtotal`) |
| `0xD80005` | **DEPTH** | low nibble depth/clock |
| `0xD8000D` | **SENSE / PLL** | sense read (bits 7-5, inverted) + serial-PLL bit-bang |

The operand aperture's **address is chosen by the driver at init and must not
be hardcoded**. Measured with the same card and the same cdev: a IIcx uses
`0x3FE000` and a Power Macintosh 8100 uses `0x3F8000` (the hardware spec also
documents `0x0FE000` for a small-VRAM card). The driver always puts it above
the scanned raster, so the model takes a longword written through the alias as
an aperture command when it is aimed at or above the end of the current
raster (and never below `0x380000`, so the engine's work in lower VRAM stays a
fill or copy at every mode), and takes the pattern bytes from the VRAM the
driver just staged them in. That works at any aperture base, the
1152×870×32 mode included (its raster ends at `0x3D2C00`).

Two kinds of command arrive, and both mean "these N bytes are the current
pattern":

- **`4` — operand commit.** The solid-colour path: one longword, replicated.
- **`8`, `16`, `32` — pattern-row select.** QuickDraw expands an 8×8 pattern
  into 8 rows of 8 pixels — 8, 16 or 32 bytes at 8, 16 or 32 bpp — and the
  driver stages them at the aperture; before each scanline's fill it points
  the engine at the row that scanline needs, cycling 0–7. The command is the
  row's length (`QCOD 0` `bXMAIN8` `$110A`: 4 + QuickDraw's pattern-row mask).
  This is the ROM's per-row pattern selector, offloaded. The selects are
  interleaved *between* the fills, one per row, and are **not** followed by a
  commit — which is what makes a dither alternate line to line. Treating them
  as fills collapses every patterned fill to a solid colour (the symptom: a
  white or black Finder desktop instead of the 50% gray). The model used to
  take only `8`, so at Thousands and Millions every select was refused and
  the desktop came out white with dashes (E5-10).

The pattern's phase is the **run's**, not the address's: the driver stages
the row already rotated to the phase of the run's first long (`$10FE`) and
continues one run across several executes when it straddles a stripe
boundary. So the engine's position in the pattern starts at 0 on each load
and runs on across the executes (`engine_pat_pos`). A phase taken from the
VRAM address agreed only for runs starting on a multiple of the row length;
at 8 bpp a 50% dither hid the difference, at 32 bpp it seamed the dither
wherever a region-masked run started on an odd pixel.

⚠ The RAMDAC/CLUT port is **active-low**: both the palette index and each R/G/B
component arrive as the one's-complement; the model inverts them back
(`clut_set_index` / `clut_write_data`). See `video.md` and errata **E7**.

**Depth ladder** (vROM `cscSetMode` table, chip `0x1F88`) — there is no 2-bpp mode:

| MODE[7:5] | `0x00` | `0x20` | `0x40` | `0xA0` | `0xC0` |
|---|---|---|---|---|---|
| bpp | 1 | 4 | 8 | 16 | 32 |
| depth code | 0 | 1 | 2 | 3 | 4 |

### 3.2 Acceleration engine

`CONTROL` (`0xD40403`) latches the op mode; writes through the **active-bank
alias** (`dst + 0x400000`) then drive it. `$7F` is the **block copy**; every
other code is a **pattern fill**. The expanded-pattern fills (`QCOD 0`
`bXMAIN8`, `rXMASK8`, `slXMASK8`) write the pattern row's length in longs
minus one — `$01`, `$03`, `$07` for an 8-, 16- or 32-byte row — not a raster
op; `SetUpStretch` writes `$03` ahead of an 8-byte pattern. (The model used to
fill on `$01` only and run every other code as a block copy, from a source
nobody had latched.)

Two command flags ride the longword: **bit 30 (`0x40000000`)** marks the
"execute" write, for fill and copy alike, and **bit 31 (`0x80000000`)** marks a
backward copy (destination above source, a left scroll).  The byte count is the
low bits with both flags stripped.

#### 3.2.1 Fill (`$01`, `$03`, `$07`) — errata E8

The cdev OR-s the command flag into every run-length write (a 640-byte scanline
fill arrives as `$40000280`). The run length is the low bits; **mask the flag**
before using it as a byte count. Modelled in `engine_fill_run`, which replicates
the current pattern (the operand, or the selected row) across `len` bytes from
the run's pattern position (a `memset` when the pattern's bytes are all equal,
whole pattern periods otherwise).

#### 3.2.2 Copy (`$7F`) — two-write handshake, errata E9

A VRAM→VRAM block copy is **not** "store the written longword as source pixels".
It is a two-write handshake:

```
write LONG [srcPos + 0x400000] = L                 ; no flag  → LATCH source = srcPos, len = L
write LONG [dstPos + 0x400000] = 0x40000000 | L    ; flag bit → COPY L bytes srcPos → dstPos
```

Modelled in `engine_store_long`: latch on the no-flag write, `memmove` on the
flagged write (source/dest may overlap; the driver issues scanlines in
overlap-safe order).

#### 3.2.3 Source pointer auto-increments — errata E10

The latched source is an **auto-incrementing pointer**: it advances by each
executed length, so one latch can feed several executes. The driver uses this
when a copy's *destination* would straddle an **8 KB VRAM boundary**
(`dst & 0x1FFF`) — it splits into two executes from one latch and lets the engine
continue the source:

```
LATCH src=$a788 len=512
COPY  dst=$7f88 len=120        ; 0x7f88+120 = 0x8000 (boundary)
COPY  dst=$8000 len=392        ; src auto-advances 0xa788+120 = 0xa800
```

`engine_store_long` steps the source pointer by `len` after every execute, in
the copy direction. Pinning
the source made the second execute re-read the source head, leaving a **dotted
"....." artifact** on every boundary-crossing scanline — visible only on
one-line (scrollbar / drag) scrolls, not page jumps. Trace tell: COPY writes
outnumber LATCH writes by exactly the number of boundary crossings.

#### 3.2.4 Backward copy — errata E11

For a backward copy (bit 31) the latch and every execute name the **last**
longword of the run: the driver walks from the run's exclusive right end with
its pointers already decremented by 4. So an execute of `len` bytes at `addr`
copies `[src + 4 - len, src + 4)` to `[addr + 4 - len, addr + 4)`, and the
source pointer then steps **down** by `len` for a split's second execute.
Taking the address as the run's first byte, as a forward copy does, moved the
span to the right of the scrolled rectangle on every left scroll.

### 3.3 vROM identity

`catalog.vroms.identify` keys the card off the declaration ROM's **NuBus
Format-Block CRC** (`chip[size-12..size-9]`, big-endian; TestPattern
`$5A932BC7` at `chip[size-6..size-3]`), the analog of `rom.identify`'s checksum.
It returns `card_id = "display_card_24ac"` and `compatible = [...]`. The
human-readable card name is owned by the card kind (`catalog.profile`), not the
identify result. See [`declaration-rom.md`](../../../../../reference/hardware/nubus/declaration-rom.md) and
[`src/core/memory/vrom.c`](../../../../../../src/core/memory/vrom.c).

## 4. Object-model / shell surface

The card is a NuBus card node, `machine.nubus.slot[N].card`. Its kind
declares one advanced view, `engine` (label "Accelerator"):

| Member | Meaning |
|---|---|
| `enabled` (read/write) | the acceleration gate; clear it to force the driver's software fallback, the oracle of §3.2 |
| `mode`, `operand` | the latched CONTROL op byte and fill operand |
| `fill_ops`, `fill_bytes`, `copy_ops`, `copy_bytes` | diagnostic counters |

## 5. Checkpointing

The card's block is the VRAM (a private allocation, not part of the RAM
image), the plain-data prefix of `display_card_24ac_priv_t` up to its first
host pointer, and the display head. The pointers, the slot base and the
memory-map region bindings are left out: `card_init` re-registers them.
Save and load walk one field list. After a load the scanout is re-derived
from the restored width and format and the whole display is marked dirty.

## 6. Testing

| Test | Coverage |
|---|---|
| `tests/integration/suite-iicx` (rows `iicx-24ac` / `iicx-24ac-restart`) | end-to-end 32-bit SCSI boot → 8-bpp colour Finder; Apple-menu fill (E8); Control-Panels list scroll (E9/E10) — all pixel-exact |
| `tests/integration/iicx-24ac-sysinfo` | the same boot, launching the Symantec "System Info" application (its benchmark window reads back "Apple Macintosh 24AC (8 bit)") |
| `tests/integration/iicx-display-card-24ac` | engine decode + engine-vs-CPU-fallback oracle; 16- and 32-byte pattern rows with a split run off the row's phase; copy-handshake Part A; object-model nodes |
| `tests/integration/iicx-24ac-direct-depths` | System 7.1, Monitors → Millions, then Thousands: each screen pixel-exact (the expanded-pattern fills at 32 and 16 bpp), and a restart at Thousands; on Apple's ROM and on the substitute |
| `tests/integration/iici-24ac-modes` | Mac OS 7.6's Control Strip: 16 colours, 832×624, and a restart that comes back at both |
| `tests/integration/vrom-identify` | CRC identity + `card_id` / `compatible` |

## 7. Known debts

- The RAMDAC command register and the serial PLL are accepted and logged, not
  modelled: the frame rate is the monitor row's of the raster's size.

## 8. See also

- [display-card-24ac.md](../../../../../reference/hardware/nubus/cards/display-card-24ac.md) (reference): the card, and its errata (section 5).
- [declaration-rom.md](../../../../../reference/hardware/nubus/declaration-rom.md) (reference): the vROM layout.
- [display_card_8_24.md](display_card_8_24.md): the 8•24, which has no engine.
- [video-overview.md](../../../../../reference/hardware/video-overview.md) (reference): which machine carries which video.
