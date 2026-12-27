# Apple Macintosh Display Card 8•24 GC

The 8•24 GC ("Dolphin") is the 8•24's display chip with an Am29000 RISC
accelerator on the same board. Implemented in
[`display_card_824gc.c`](../../../../../../src/core/peripherals/nubus/cards/display_card_824gc.c)
(the card: address map, bring-up, RPC transport) and
[`display_card_824gc_qd.c`](../../../../../../src/core/peripherals/nubus/cards/display_card_824gc_qd.c)
(the "GC QuickDraw" drawing engine), sharing the JMFB chip model with the
8•24 ([`display_card_8_24.md`](display_card_8_24.md),
[`jmfb_family.c`](../../../../../../src/core/peripherals/nubus/cards/jmfb_family.c)).
The card's hardware reference page is
[`display-card-8-24.md`](../../../../../reference/hardware/nubus/cards/display-card-8-24.md).

| | |
|---|---|
| **Card kind** | `824gc` |
| **vROM** | any of the three GC ROMs (v1.1 `341-0266`, v1.0, the alpha), found by content; or the substitute ROM |
| **Accelerator** | simulated, not emulated: the firmware the driver downloads is stored, never run |
| **Monitors** | `gc_640x480` (the config-0 raster the model is verified at); `gc_832x624` is offered but not modelled (sense and clip masks are config 0's) |

## 1. Address map

The card answers in two spaces.

- **Standard slot space** (`$Fs000000`): the 2 MB VRAM the early boot screen
  uses, the declaration ROM at the top, the JMFB register window at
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

## 2. Bring-up and transport

`gc_check_triggers` drives the state machine from DRAM writes: the boot magic
publishes the command block (`gc_boot`); the arm magic arms it; the doorbell
runs one RPC synchronously (`gc_rpc` / `gc_dispatch_func`); a queue publish
drains the DrawMultiObject opcode stream into the engine (`gc_drain_queue`).
A VidComm request (GO = `$80000000` at `$7300`) applies a mode change through
`display_set_scanout` against the DRAM. It is honoured before the boot
handshake too, which is how the substitute ROM's driver (no firmware to boot)
changes depth: its `SetDepth` op publishes the record, raises GO and waits for
the ack. Before the boot a GO pattern that does not decode is left alone, since
the page still holds firmware bytes.

The card's VBL runs at its monitor's refresh, on its own frame event
(`nubus_card_start_frames`); the firmware's heartbeat advances once a frame
and its millisecond counter by the milliseconds the frame took.  The sync
bits the card-sync loop polls (`$4C00000` bit 31, the MFB sync cell) read
vertical blanking from the raster (`nubus_card_beam`), so a `cardSync` takes
the frame it takes on hardware.

## 3. The drawing engine

Func `$2D` (SetPort) accepts a port that draws to the screen at 1, 8, 16 or
32 bpp, and the engine interprets the queue over it: rectangles, round
rectangles, ovals and arcs, polygons, regions, lines, text from downloaded
fonts, and func `$15` (StretchBits) blits. Anything outside the accept
envelope, and everything while `gc.force_decline` is set (the differential
oracle), declines to QuickDraw's ROM path. Spans of a copy-mode classic
pattern over a fully drawable run take a fast path (`gc_span_fast`): the row
is eight pixel values repeated, a `memset` for a solid colour at 8 bpp.
Font and region records are fetched from guest memory in blocks.

## 4. Checkpoint

One plain-data range (field order is the format), the display head, VRAM,
SRAM, DRAM, the register window's non-zero pages, the font, width-table and
PixPat caches, and the clip and vis regions. The save records which buffer
the display scans and at what offset (`scan_store`, `scan_offset`), and which
cache entries are current (`cur_wt_idx`, `cur_strike_idx`); the restore
rebinds the descriptor and the current-font pointers from them. The slot's
interrupt line rides the card's block (`card_slot_save_irq`).

## 5. Tests

| Test | Coverage |
|---|---|
| `tests/integration/iicx-824gc` | boot, accelerator bring-up, pixel-exact drawing |
| `tests/integration/iicx-824gc-16bpp`, `iicx-824gc-arith8` | the direct depth and the arithmetic modes |
| `tests/integration/iicx-824gc-sysinfo` | System Info's display benchmark, accelerated and declined |
| `tests/unit/suites/gc824_vidcomm` | VidComm geometry that does not fit the DRAM |
