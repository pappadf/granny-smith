# Display: the descriptor every video producer fills

Every video source in the emulator — a built-in framebuffer, a NuBus or PCI
card, the Lisa's raster — describes what it shows in one `display_t`, and
the renderers (the browser's, the headless screen) read only that. The
descriptor, its pixel formats and its dirty contract are
`src/core/peripherals/display.h`; `src/core/peripherals/display.c` holds
the shared checkpoint of a descriptor's head, the write tracking of shown
frames and the cursor overlay; `src/core/peripherals/display_class.c` is
`machine.screen`.

## 1. Responsibilities & design

A producer owns its pixels and its descriptor; the consumer takes a frame
when it draws one and trusts the descriptor's flags to say what changed.
The flags are an exact contract, not a hint: while `fb_dirty` is false,
`bits` and the bytes it points at are what the consumer last took, so the
renderer compares nothing and copies only the rows the flags name (§3.2).
Two kinds of producer keep the contract:

- **the card or chip**, for every change it makes itself — a pointer swap,
  an engine's drawing, a store a register handler serves, a conversion into
  a buffer of its own — by marking the frame or the rows it touched;
- **the memory system**, for guest stores into a frame the CPU maps as host
  pages: the machine's RAM, or a card's VRAM the card names in `cpu_mem`.
  Taking a frame write-watches its pages, and the first store into one
  marks that page's rows (§3.3).

The contract can be checked: `machine.screen.dirty_audit` takes every frame
headless as the renderer does and counts a changed row the flags did not
name (§4).

## 2. Key types & files

| File | Holds |
|---|---|
| `src/core/peripherals/display.h` | `display_t`; `pixel_format_t` and the format helpers; the dirty calls `display_mark_dirty`, `display_mark_rows`, `display_host_written`, `display_mark_all_dirty`; `display_head_t` |
| `src/core/peripherals/display.c` | `display_frame_shown` and the page watch behind it; `display_head_save`/`display_head_restore`; `display_cursor_overlay` |
| `src/core/peripherals/display_class.c` | `machine.screen`: geometry, captures and matching, the dirty audit |
| `src/core/memory/memory.h` | the write marks the page watch uses: owner `MEM_CODE_FB`, `g_mem_fb_written_hook` |
| `src/platform/wasm/em_video.c` | the browser renderer, which trusts the flags |

The fields of `display_t` that carry the contract:

| Field | Meaning |
|---|---|
| `bits`, `width`, `height`, `stride`, `format` | the frame |
| `fb_dirty` | `bits` may have changed since the consumer took it, pointer swaps included |
| `dirty_y0`, `dirty_y1` | while `fb_dirty`: the rows `[dirty_y0, dirty_y1)` that may have changed (`dirty_y1` may exceed `height`) |
| `shape_dirty` | geometry or format changed; implies new pixels too |
| `clut_dirty`, `response_dirty` | the palette, or the CRT response / DAC table, changed |
| `cpu_mem`, `cpu_mem_size` | the host buffer `bits` lies in when the CPU maps it page for page (a card's VRAM); NULL when the producer reports every change itself |
| `presented_externally`, `sync_pixels` | someone else presents the frame (the Voodoo2 under the WebGPU takeover); `display_sync_pixels` brings `bits` current before a read |

## 3. Behaviour

### 3.1 The producer side

- `display_mark_dirty(d)`: `bits` changed anywhere, or now points
  elsewhere; the dirty rows become the whole frame.
- `display_mark_rows(d, y0, y1)`: rows `[y0, y1)` changed; the range widens
  to cover them.
- `display_host_written(d, host, len)`: `len` bytes at `host` changed (a
  handler-served store, an engine's write); the frame rows they cover, if
  any, are marked. The Control, Mach64, Rage 128 and Cirrus apertures and
  the 8•24 GC's DRAM writes report this way.
- `display_mark_all_dirty(d)`: everything the consumer caches is stale
  (geometry, pixels, palette, response), as after a construction or a
  checkpoint load.

A producer whose frame lies in a buffer the CPU writes directly names the
buffer in `cpu_mem` and need not mark guest stores at all. Some marks stay
per frame because no store reveals the change: a hardware cursor composited
into the frame, a new scanout pointer, the Civic overlay compose, and the
Lisa, whose MMU sends stores through a path outside the write marks.

### 3.2 The consumer side

The consumer reads the flags when it draws, uses the dirty rows, then calls
`display_frame_shown(d)`: every flag clears and the frame's pages are
watched again. Only the renderer and the headless audit call it; nothing
else clears the flags. The browser renderer copies only the dirty rows of
the frame into its slot (`em_video.c`), and skips the copy when nothing is
dirty. The slot keeps the rows changed since its render thread last took
it, joined over the publishes in between; the render thread copies and
uploads only those rows into the frame texture (a new shape, and the first
frame after a blank, go in full).

### 3.3 Guest stores into a shown frame

`display_frame_shown` puts a write mark on every host page of the frame it
took (owner `MEM_CODE_FB`, beside the code caches' marks). A store into a
marked page leaves the fast path once: `g_mem_fb_written_hook` marks that
page's rows dirty on every display showing it and drops the mark, so the
page's later stores in the frame run fast. The machine's RAM is region 0 of
the marks; a card's `cpu_mem` becomes a marked region on first use. A
display is remembered with the memory map's generation it was armed in, so
a display of a machine that is gone is never touched. Headless arms no
watch unless the audit takes frames, so its cost there is nil.

## 4. Object-model / shell surface

`machine.screen` is the display the machine's monitor is on. Besides its
geometry (`width`, `height`, `stride`, `depth`, `format`, `par_w`,
`par_h`, …) and its capture and matching methods (`save`, `match`,
`matches`, `match_or_save`, `checksum`), two advanced attributes check the
contract:

| Member | Meaning |
|---|---|
| `dirty_audit` (read/write) | each frame, take the display as the renderer does and compare it with the last frame taken; a row that changed outside the rows the flags name is a miss, logged as an alert. Setting the environment variable `GS_DISPLAY_AUDIT=1` turns it on when the machine is built, and when the machine is torn down the count of frames with misses is printed to stderr |
| `dirty_misses` | the frames in which the audit found such a row |

## 5. Checkpointing

A producer that saves its display saves the descriptor's head
(`display_head_save`): width, height, stride, the pixel aspect and the
format, in fixed widths. The pixels are the producer's own block (its VRAM,
or RAM for a built-in framebuffer), and the dirty flags are not saved: a
load ends with `display_mark_all_dirty`, so the consumer takes a whole new
frame. The page watch is not saved either; the next `display_frame_shown`
arms it.

## 6. Testing

- `display-dirty-audit` boots the ROMs of the Plus, SE/30, IIcx (JMFB),
  IIci (RBV), LC (V8), Quadra 700 (DAFB), Quadra 840AV (Civic), Power
  Macintosh 6100 (PDM), 7500 (Control, host-backed) and 7200 (Platinum)
  with the audit on: each must change the screen and miss nothing.
- Any integration row can run with `GS_DISPLAY_AUDIT=1` to check the
  producers it exercises.
- `tests/unit/suites/display_dac` and `display_ramdac` cover the DAC and
  RAMDAC tables the descriptor points at.

## 7. Known debts

- **The Lisa marks every frame**, because its MMU routes stores outside the
  write marks.

## 8. See also

- [memory.md](../memory/memory.md): the write marks and the code-page
  coherence they share.
- [record.md](../record/record.md): recording frames from the same
  descriptor.
- The card pages under [nubus/cards/](nubus/cards/) and
  [pci/cards/](pci/cards/): what each producer marks.
