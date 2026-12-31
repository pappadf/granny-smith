# Apple Macintosh Display Card 8•24 GC

The 8•24 GC ("Dolphin") is the 8•24's display chip with an Am29000 RISC
accelerator on the same board. Implemented in
[`display_card_824gc.c`](../../../../../../src/core/peripherals/nubus/cards/display_card_824gc.c)
(the card: address map, bring-up, RPC transport) and
[`display_card_824gc_qd.c`](../../../../../../src/core/peripherals/nubus/cards/display_card_824gc_qd.c)
(the "GC QuickDraw" drawing engine: the DrawMultiObject interpreter, its
rasterizers and the region clip), with the engine's func-$15 blit in
[`display_card_824gc_blit.c`](../../../../../../src/core/peripherals/nubus/cards/display_card_824gc_blit.c),
its text (func $30, ops $67/$06) in
[`display_card_824gc_text.c`](../../../../../../src/core/peripherals/nubus/cards/display_card_824gc_text.c)
and the pixel cores all three draw through in
[`display_card_824gc_qd.h`](../../../../../../src/core/peripherals/nubus/cards/display_card_824gc_qd.h); sharing the JMFB chip model with the
8•24 ([`display_card_8_24.md`](display_card_8_24.md),
[`jmfb_family.c`](../../../../../../src/core/peripherals/nubus/cards/jmfb_family.c)).
The card's hardware reference page is
[`display-card-8-24.md`](../../../../../reference/hardware/nubus/cards/display-card-8-24.md).

| | |
|---|---|
| **Card kind** | `824gc` |
| **vROM** | any of the three GC ROMs (v1.1 `341-0266`, v1.0, the alpha), found by content; or the substitute ROM |
| **Accelerator** | simulated, not emulated: the firmware the driver downloads is stored, never run |
| **Monitors** | every configuration the card's ROM boots: `gc_13in_rgb`, `gc_12in_rgb`, `gc_15in_bw` (Portrait), `gc_832x624` (16"), `gc_21in_rgb`, `gc_21in_mono` (two-page), `gc_ntsc` and `gc_ntsc_full` (the NTSC encoder's 512×384 and 640×480), `gc_640x480` and `gc_pal_full` (the PAL encoder's 640×480 and 768×576); the substitute ROM carries the same |

## 1. Responsibilities & design

The card does not run the Am29000: the firmware the driver downloads is
never executed. The model recognises the driver's handshakes in the shared
DRAM (boot magic, arm magic, doorbell, queue publish) and answers each RPC
itself, with a drawing engine that implements what the "GC QuickDraw"
firmware draws. A port or an operation outside the engine's accept envelope
declines, and QuickDraw's ROM path draws it instead, as it does on a card
whose accelerator is off. The display side is the JMFB chip model shared
with the 8•24.

## 2. Key types & files

| File | Holds |
|---|---|
| `src/core/peripherals/nubus/cards/display_card_824gc.c`, `.h`, `_priv.h` | the card: address map, monitors, bring-up, the RPC transport, the `gc` view, checkpoint |
| `src/core/peripherals/nubus/cards/display_card_824gc_config.c`, `.h` | the display configurations: each one's raster, frame-buffer offset, row bytes per depth and CRTC words, one table for the card and the substitute ROM |
| `src/core/peripherals/nubus/cards/display_card_824gc_qd.c`, `_qd.h` | the drawing engine: the DrawMultiObject interpreter, rasterizers, region clip, the pixel cores, the engine's life and checkpoint |
| `src/core/peripherals/nubus/cards/display_card_824gc_blit.c` | func `$15` (StretchBits) |
| `src/core/peripherals/nubus/cards/display_card_824gc_text.c` | text, func `$30` (ops `$67`/`$06`) |
| `src/core/peripherals/nubus/cards/jmfb_family.c` | the JMFB display chip |

## 3. Behaviour

### 3.1 Address map

The card answers in two spaces.

- **Standard slot space** (`$Fs000000`): the frame buffer, from `$10000` up
  (the card's DRAM at the same offsets, §3.2), VRAM below it (the store the
  JMFB registers address), the declaration ROM at the top, the JMFB register window at
  `$200000` (blocks 0-2 shared with the 8•24, the Endeavor block unanswered),
  and the frame buffer mirrored in the card's 1 MB window at `$s00000`
  (`nubus_minor_slot_base`).  The GCQD command-block window `gcp` (DRAM
  `$7000-$8FFF`) answers at offset `$8C00` of both: GCQD's pointer is the
  24-bit form `$Fss08C00`, which a 32-bit-mode access puts on the bus as it
  is (the mirror) and the ROM's 24-bit page tables fold to `$Fs008C00` (the
  slot base).  The pages around the window (`$8000-$AFFF`) are a device
  region at both places; outside the window they answer VRAM (`gc_cb_pages`).
  No transparent-translation register is involved: the II-family ROMs set
  none.
- **Super slot space** (`$s0000000`): one device region over all 256 MB,
  decoded by `gc_read` / `gc_write`, with the card's plain memories mapped
  over it as host memory, which the decoder prefers to a device region:
  - SRAM (128 KB) and its instruction-space alias at `$2000000`;
  - DRAM bank 0 (`$C000000`, 2 MB) and its mirror (`$D000000`), each as two
    host regions around the comm pages `[$6000, $8000)`
    (`GC824_DRAM_COMM_LO/HI`), which stay on the device path.

  Every longword the bring-up state machine watches (PublicIn `$6400`, the
  command block `$7000` with its doorbell `+$14` and queue publish `+$1C0`,
  VidComm `$7300`) lies in the comm pages, so `gc_check_triggers` sees every
  write that matters, while QuickDraw's pixel traffic to the frame buffer
  (DRAM `+$11400`) runs at memory speed. A static assert keeps the watched
  offsets inside the device pages.
- The **register window** (card-local `$04000000-$07FFFFFF`) is backed as RAM
  so the driver's write-then-read-back probes behave, sparsely: 4 KB pages
  allocated by the first non-zero store. About fifteen cells mean something
  (the sense lines, the serial command latch, the heartbeat, the ACDC RAMDAC
  ports, attach and kick); they are intercepted.

### 3.2 Monitors and configurations

The card answers its monitor-sense lines (`$44/$48/$4C`, bit 31) from the
monitor on its connector: the row's 3-bit code, and for code 7 its extended
code when PrimaryInit drives one line at a time (`gc_sense_line`).
PrimaryInit maps the reading to a configuration and keeps its code in the
slot PRAM (`$49`):

| Monitor | Sense | Configuration | Raster | Depths |
|---|---|---|---|---|
| 13" RGB | 6 | 6 | 640×480 | 1-8, 16, 32 bpp |
| 12" RGB | 2 | 2 | 512×384 | 1-8, 16, 32 |
| 15" Portrait | 1 | 1 | 640×870 | 1-8 (grays) |
| 16" RGB | 7, extended `$2D` | 5 | 832×624 | 1-8, 16 |
| 21" RGB | 0 | 7 | 1152×870 | 1-8 |
| 21" two-page | 3 | 3 | 1152×870 | 1-8 (grays) |
| NTSC encoder | 7, extended `$14` | 4, or `$C` full frame | 512×384, or 640×480 | 1-8, 16, 32 |
| PAL encoder | 7, extended `$00` or `$30` | 0, or 8 full frame | 640×480, or 768×576 | 1-8, 16, and 32 at 640×480 |

Any other reading (the RGB Portrait's code 5, no monitor) makes PrimaryInit
delete every video sResource.  (These are the v1.1 ROM's; the v1.0 ROM
declares no 16" or 21" RGB sResource.)  Each configuration puts its frame buffer at
its own DRAM offset with its own row bytes per depth, as the ROM's 32-bit
sResource family declares them (`display_card_824gc_config.c`; `$10000` and
packed rows for the monitors, `$11400` and 1024-byte rows for the encoders);
the model powers the display up there at the seeded depth.  The startup
depths the card's modes offer are those of the ROM's 24-bit family (1-8 bpp;
1-4 on the 21" monitors), which a II, IIx, IIcx or SE/30 boots; a machine
whose ROM has 32-bit QuickDraw starts in the others too, from a record
Monitors saved.  The clip and blit masks cover the largest raster (1152×870)
and every walk is bounded by the live one.
`tests/integration/iicx-824gc-monitors` boots each to the Finder on both
ROMs.

An encoder's full frame is its alternate raster: PrimaryInit takes bit 3 of
the configuration from the slot PRAM record, where Monitors' Options (or a
startup mode naming `gc_ntsc_full` or `gc_pal_full`) puts it.  The card
follows the CRTC, not the record: its 16 registers are cells at `$4400000`,
each loaded with the last 12 bits shifted into the latch at `$4C00000`, and
at the command register's strobe `gc_apply_crtc` compares the active width
and height (registers 3 and 9) with the configuration's and its alternate's.

The frame buffer is one piece of DRAM with two addresses: super-slot space
at `$C000000`, and standard slot space from offset `$10000` up, where the
24-bit sResources declare it.  A system without 32-bit QuickDraw draws only
through the second.

On the two monochrome monitors the driver loads the RAMDAC's blue output
only, the one those monitors are wired to, so the model shows blue as gray.

From there the scan follows the depth the guest programs.  Until the GC OS
runs, PrimaryInit and the video driver program it through the RAMDAC, an AC842A
as on the DAFB machines: PCBR0 (`$6C00008`, address port not 1) holds the depth
in bits 4-2, and `gc_write_pcbr0` gives the display the configuration's row
bytes for it.  That depth need not be the seeded one.  PrimaryInit falls back to
1 bpp when the slot PRAM record does not name the configuration it sensed, and,
for the two encoders, when `savedSRsrcID` and `savedRawSRsrcID` differ.
SecondaryInit rewrites the first to the 32-bit family's `$Ax` id, so the record
the model seeds (`startup_record`) names that id in both; it then still matches
at the next restart.

The ROM names `Page-White Gamma` as the default for the 16-inch and 21-inch RGB,
so the driver sends (255, 247, 214) for white there. The response that makes
that neutral is the monitors' own, not the card's
([display.md](../../display.md) §3.4), and applies at the indexed depths;
`machine.screen.save` captures the DAC's bytes, cream included.

### 3.3 Bring-up and transport

`gc_check_triggers` drives the state machine from DRAM writes: the boot magic
publishes the command block (`gc_boot`); the arm magic arms it; the doorbell
runs one RPC synchronously (`gc_rpc` / `gc_dispatch_func`); a queue publish
drains the DrawMultiObject opcode stream into the engine (`gc_drain_queue`).
A VidComm request (GO = `$80000000` at `$7300`) applies a mode change through
`display_set_scanout` against the DRAM. Before the boot handshake it is
ignored: the page still holds firmware bytes, and either ROM's driver programs
the RAMDAC and the CRTC alone until it finds the GC OS's tag.

The card's VBL runs at its monitor's refresh, on its own frame event
(`nubus_card_start_frames`); the firmware's heartbeat advances once a frame
and its millisecond counter by the milliseconds the frame took.  The sync
bits the card-sync loop polls (`$4C00000` bit 31, the MFB sync cell) read
vertical blanking from the raster (`nubus_card_beam`), so a `cardSync` takes
the frame it takes on hardware.

### 3.4 The drawing engine

Func `$2D` (SetPort) accepts a port that draws to the screen at 1, 8, 16 or
32 bpp, and the engine interprets the queue over it: rectangles, round
rectangles, ovals and arcs, polygons, regions, lines, text from downloaded
fonts, and func `$15` (StretchBits) blits. Anything outside the accept
envelope, and everything while `gc.force_decline` is set (the differential
oracle), declines to QuickDraw's ROM path. Spans of a copy-mode classic
pattern over a fully drawable run take a fast path (`gc_span_fast`): the row
is eight pixel values repeated, a `memset` for a solid colour at 8 bpp.
Font and region records are fetched from guest memory in blocks.

Accepting a port starts the engine's drawing state afresh
(`gc824_reset_draw_state`). The staged port record carries the port's pattern
alignment at +$40; the host queues an op `$75` only when it changes after that.
The Boolean transfer modes follow a source pixel's *ink* (Inside Macintosh:
Imaging With QuickDraw, table 4-1): black draws, white leaves the destination
alone. A one-bit source takes the foreground and background colours through
`gc_bool_ink`; for a same-depth source `gc_bool_src` complements at 16 and
32 bpp, where black is 0 and not all ones.

The engine's state is its own `gc824_qd_t` (`_priv.h`), apart from the
card's, in one part per piece of the engine: `draw` (what the state opcodes
set: patterns, transfer mode, colours, pen), `port` (the accepted port and
its origin), `clip` (the clip and vis regions and the drawable mask built
from them), `text` (the font and width-table caches and the current font),
`pixpats` (the PixPat cache) and the blit's mask. The card shell starts and
frees it (`gc824_qd_init`, `gc824_qd_free`) and checkpoints it through the
engine (`gc824_qd_save`, `gc824_qd_restore`).

## 4. Object-model / shell surface

The card is a NuBus card node, `machine.nubus.slot[N].card`. Its kind
declares one advanced view, `gc` (label "GC Accelerator"):

| Member | Meaning |
|---|---|
| `state` | bring-up state: reset, booted, armed, gc-on or error |
| `cb` | the published NuBus address of the command block (0 until booted) |
| `seq`, `lastfunc`, `rpc_count`, `queue_bytes` | the next expected RPC sequence word, the last func code, RPCs serviced, queue bytes drained |
| `on` | acceleration turned on (the Control `$0D` kick seen) |
| `error` | the last posted accelerator error code |
| `force_decline` (read/write) | decline the drawing funcs (`$2D`/`$15`/`$30`), so the ROM path renders everything: the differential oracle |

## 5. Checkpointing

The card's plain-data range (field order is the format), the display head,
VRAM, SRAM, DRAM and the register window's non-zero pages; then the
engine's: its `draw` and `port` parts, the clip and vis regions, the font,
width-table and PixPat caches (each PixPat with its tile size and format)
and the draw count. Every scalar in both has a fixed width. The save
records which buffer the display scans and at what offset (`scan_store`,
`scan_offset`), and which cache entries hold the current font and width
table; the restore rebinds the descriptor and the current-font pointers
from them, and rebuilds the drawable mask from the regions. The slot's
interrupt line rides the card's block (`card_slot_save_irq`).

## 6. Testing

| Test | Coverage |
|---|---|
| `tests/integration/iicx-824gc` | boot, accelerator bring-up, pixel-exact drawing |
| `tests/integration/iicx-824gc-16bpp`, `iicx-824gc-arith8` | the direct depth and the arithmetic modes |
| `tests/integration/iicx-824gc-sysinfo` | System Info's display benchmark, accelerated and declined |
| `tests/integration/iicx-824gc-millions` | the card's pictures equal QuickDraw's (`force_decline`) at 32, 16 and 8 bpp |
| `tests/integration/iicx-824gc-monitors` | every monitor configuration on the genuine and the substitute ROM: sense, geometry, declared depths, the Finder; another monitor at the next boot; a system without 32-bit QuickDraw; the IIci's direct startup depths |
| `tests/integration/iicx-824gc-restart` | the picture after a checkpoint load, Special > Restart, and a boot that falls back to 1 bpp |
| `tests/integration/iicx-824gc-32bit` | text, icons and window controls the accelerator draws with 32-bit addressing and RAM above 16 MB |
| `tests/unit/suites/gc824_vidcomm` | VidComm geometry that does not fit the DRAM; the RAMDAC's depth register; the CRTC's choice of raster; the monochrome palette; the source transfer modes at each depth |

## 7. Known debts

- **The encoders' convolved modes show unfiltered.**  The ROM declares each
  NTSC and PAL raster twice, convolved (`$A0/$A4/$A8/$AC`, the default) and
  unconvolved (bit 6 of the spID set).  They differ in one hardware switch,
  the register at `$4000080` (0: convolution on): the same frame buffer goes
  out through a vertical filter that keeps an interlaced picture from
  flickering.  The filter's coefficients are in no source we have (neither
  the declaration ROM nor the driver loads them by that name), so the model
  shows both as the frame buffer is.  The genuine ROM's unconvolved
  sResources work; the substitute declares each raster once.  The black
  border the encoders put around a picture is not shown either.
- The Am29000 firmware is not executed, so the card answers only the RPCs
  the model knows. A func up to `$3B` that the model does not implement is
  accepted as a logged no-op; one above `$3B` sets the error bits in the
  command block's status.

## 8. See also

- [display-card-8-24.md](../../../../../reference/hardware/nubus/cards/display-card-8-24.md) (reference): the card family.
- [display_card_8_24.md](display_card_8_24.md): the 8•24 and the shared JMFB chip.
- [nubus_generic_vrom.md](../../nubus_generic_vrom.md): the substitute ROM, whose driver uses VidComm alone.
