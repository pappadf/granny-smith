# 3dfx Voodoo2 (CVG)

Third-party 3D-only **pass-through** PCI accelerator (not an Apple
product; the Mac boards — TechWorks Power3D II, Micro Conversions Game
Wizard — were the PC reference design with Mac drivers and a monitor
pass-through cable). Modelled in
[`src/core/peripherals/pci/cards/voodoo2.c`](../../../../../../src/core/peripherals/pci/cards/voodoo2.c) (the register
file, triangle setup, the BAR faces, the object model and the card kind),
[`voodoo2_lfb.c`](../../../../../../src/core/peripherals/pci/cards/voodoo2_lfb.c) (LFB and texture-memory addressing),
[`voodoo2_fifo.c`](../../../../../../src/core/peripherals/pci/cards/voodoo2_fifo.c) (the CMDFIFO engine) and
[`voodoo2_display.c`](../../../../../../src/core/peripherals/pci/cards/voodoo2_display.c) (the ICS5342 DAC and PLLs,
pass-through, gamma, scanout and the VBL), sharing the card's state through
[`voodoo2_priv.h`](../../../../../../src/core/peripherals/pci/cards/voodoo2_priv.h); the raster executor is
`voodoo2_raster.c` and the WebGPU translator `voodoo2_gpu.c`.
The card's hardware reference page is
[`voodoo2.md`](../../../../../reference/hardware/pci/cards/voodoo2.md)
(section 2 for the register file, section 3 for behaviour); this page
covers the emulator's model and its deliberate divergences from silicon.

This file adopts, for PCI, the per-card documentation convention NuBus
uses under [`nubus/cards/`](../../nubus/cards/); retro-fitting a
Mach64 GX page is follow-on work.

| | |
|---|---|
| **Card kind** | `voodoo2`, with one user option, **Rendering**: Software (the exact walker on a worker thread, the default) or WebGPU (the host GPU; offered only where a WebGPU device exists). `voodoo2_webgpu` survives only as a `variant_of` alias that selects the WebGPU option |
| **PCI ID** | `121A:0002`, class `$038000`, revision `$02` (pinned; real revision 4 in `initEnable[15:12]` — Glide requires config==2 AND initEnable rev ≥4, else the board is dropped from `grSstQueryHardware` after a fully successful bring-up) |
| **ROM** | **none** — no expansion ROM, no FCode; OF builds a bare `pci121a,2` node and the guest's user-space Glide library claims the card by PCI ID |
| **BAR** | one: BAR0, 16 MB prefetchable memory (registers / LFB / texture faces) |
| **Memory** | the 12 MB SKU (4 MB/TMU); `pci_option="memory=8m"` gives the 8 MB one (unadvertised — nothing needs less; the tests and goldens use it); 4 MB framebuffer either way |
| **Display** | drives the monitor only while pass-through is taken (`fbiInit0[0]`); never the machine's display device (`card_class = "3d"`) |

## 1. Status

Delivered in steps; this document grows as each one lands.

- **Substrate (landed):** `PIXEL_16BPP_565` in the display layer
  (below), the register-name table `scripts/voodoo2/voodoo2-regs.py`,
  this directory.
- **Enumeration and bring-up (landed):** the card model in
  [`voodoo2.c`](../../../../../../src/core/peripherals/pci/cards/voodoo2.c)
  — config declaration, the vendor block at `$40`–`$57`, the three-face
  aperture, the register file with its gating rules, the ICS5342 DAC and
  PLL, LFB with memory-sizing aliasing, and the idle contract — gated by
  `tests/integration/tnt-pci-voodoo2` (below).
- **The rasteriser (landed):** both triangle paths (host setup and
  the on-chip setup engine with strips/fans/culling), the full pixel
  pipeline in the p.15 order, two TMUs with single-pass multitexture,
  all fourteen texture formats (0–6, 8–14) with the NCC/palette decode, the packed
  mip-chain address calculator (pinned by the spec's three worked
  examples), the LFB's write formats/lanes/bypass-vs-pipeline split,
  `fastfillCMD`, the five statistics counters, and the raster-backend
  seam ([`voodoo2_raster.h`](../../../../../../src/core/peripherals/pci/cards/voodoo2_raster.h))
  with the software walker as the normative default and a null backend
  pinning the analytic-timing invariant.  See "The fill convention and
  the divergence list" below.
- **Pass-through and display (landed):** `v2_drives_monitor()` —
  the one place the pass-through state is computed (fbiInit0[0] under
  the driver's 1-= -drives convention, gated by video reset, software
  blanking and the output enables, with the fbiInit6[29:28] override) —
  and `v2_display()`, which returns the descriptor while driving and
  NULL while passing through, flagging `shape_dirty` on both edges.
  The scanout raster converts the displayed buffer at the card's own
  edge to the display layer's `PIXEL_32BPP_XRGB` — the DAC's 8-bit
  per-channel output: 5-6-5 expanded and pushed through the 33-entry
  gamma CLUT (interpolated per [Glide-src init/gamma.c]; applied
  while fbiInit5[22] enables gamma correction, as the chip gates it —
  Quake's 1.3 ramp is what retired the earlier identity-scanout
  simplification); each swapbufferCMD flips the
  front/back mapping at issue.  Checkpoint
  restore of a socketed card fixed in the GENERIC layer
  (the restore's build makes the slots from the saved description's slot
  entries, NuBus and PCI alike).  web2's
  Expansion Slots section gains the one non-display socket picker.
  Gate: `suite-tnt`'s `tnt-voodoo2-display` row — take/release against a
  live 7.6 desktop with the release matching the pre-takeover golden
  byte-identically, and a mid-drive checkpoint restoring to the same
  framebuffer checksum.
- **Guest software (Mac OS 8.1 + `Quake 3Dfx`) — COMPLETE:
  detection AND real in-game rendering.**  Running the SHIPPED 3dfx
  driver exposed nine model gaps, all closed, none found by the
  hand-written tests.  Detection round: the **CMDFIFO engine** (V2 §11
  — once wrongly believed off the Glide 2.x path; Mac
  Glide's whole render path uses it and polls `cmdFifoRdPtr` for
  room), **TMU send-config** (`trexInit1[18]` — how software counts a
  board's TMUs), and a **calibratable dither** (unique 4×4 un-dither
  tile sums demanded by the driver's own self-test).  Render round —
  each one the difference between "the query passes" and a drawn
  frame:
  1. **siProcess (config `$54`)** — Glide measures the die's speed
     grade through the ring-oscillator down-counter *inside*
     `grSstQueryHardware`; read-as-written froze the countdown and the
     guest polled forever (`v2_cfg_read`, divergence 11).
  2. **initEnable[15:12] revision ≥ 4** — the board scan drops a CVG
     below revision 4 *after* the whole bring-up succeeds; the query
     then reports zero boards, Quake's GL wrapper leaves its screen
     dims 0, every vertex collapses to one point, and the game runs
     on a black screen (`V2_CHIP_REVISION`).
  3. **The SGRAM fill** (`bltCommand` FRECTFILL) — grBufferClear
     clears the page-aligned screen span with the 2D engine;
     `fastfillCMD` only mops sub-page remainder rows.  Treating
     2D BLT as a non-goal was wrong by exactly this one operation
     (`v2_blt_go`).
  4. **TSU float→12.4 truncation** — clients hand the setup unit
     coordinates still carrying the `+786432.0` snap bias (3dfx's own
     splash screen does); the conversion keeps only the low 16 bits,
     as the classic latches do, or every triangle lands ~786k pixels
     off-screen (`v2_setup_draw`).
  5. **Packet-5 byte addressing** — the base word is a byte offset,
     not a word address; the `<<2` smeared every texture row and LFB
     span 4× apart (`v2_fifo_execute`).
  6. **seq_8_downld S-decode** (`textureMode[31]`) — sequential 8-bit
     downloads pack four texels per CONTIGUOUS word (S from address
     bits 8:2); decoding them with the legacy even-address shift (8:3)
     made every second word of a row overwrite the previous one.
     Quake's I8 LIGHTMAP atlases came out shredded — surfaces went
     near-black under broken lightmaps while every 16-bit texture
     stayed correct — found by A/B against software-renderer
     screenshots of the same scene, chased with the pixel-provenance
     watch down to non-smooth atlas texels, and pinned against the
     vendor download code's two address shifts [Glide-src gtexdl.c]
     (`v2_tex_write`).
  With all nine, `Quake 3Dfx` launches from the Finder, the real
  `3DfxGlideLib2.x` completes `grSstQueryHardware`, opens the screen
  with `grSstWinOpen`, switches the pass-through, and plays its
  attract demos at 640×480 — thousands of textured, mip-mapped, lit,
  dithered triangles per frame through the CMDFIFO setup path, HUD
  via packet-5 LFB spans — gated by
  `tests/integration/tnt-voodoo2-glide` (tier extended, media-gated),
  whose golden `quake-ingame.png` is a hand-inspected in-game frame.
- **Raster performance (branch `voodoo2-raster-perf`):** the seam
  becomes a command layer with a draw-state snapshot, the walker gets
  its bit-exact optimization ladder (12m38s → 6m39s on the glide row,
  golden unchanged), and a worker-thread backend (`raster=thread`,
  the default on every build, byte-identical) lands behind it — see
  "The raster seam" below.
- **The WebGPU takeover (branch `voodoo2-webgpu-takeover`):** an
  ALTERNATIVE rasteriser for the browser — the host's GPU draws the
  guest's triangles from the same command stream, the software walker
  keeps the driver's bring-up and every fallback, and the frame is
  presented on an overlay canvas.  Surfaced as the `voodoo2` card's
  one user option, **Rendering** (Software / WebGPU, the latter offered
  only where a WebGPU device exists); the former second card kind
  `voodoo2_webgpu` remains only as an alias (`variant_of`) that selects
  it.  `memory=8m|12m` and `raster=thread|sw|null|webgpu` stay accepted
  through `pci_option` for the tests and the terminal.  See "The WebGPU
  takeover" below, and divergences 12–16.

## 2. Provenance

The model is documentation-first from 3dfx's own material: the *Voodoo2
Graphics Specification* rev 1.16 (Dec 1999) and 3dfx's own released Glide
2.x source (`glide2x/cvg/`, first-party vendor source — used for sequence
and constants, no code copied). Apple's *Designing PCI Cards and Drivers
for Power Macintosh* (revised 1999) specifies the ROM-less enumeration
path. Linux `sstfb` and MacGLide are cross-check only (hardware facts
cited, never code copied). No emulator's device model is used.

## 3. The 5-6-5 pixel format

The Voodoo2's framebuffer is natively 5-6-5 RGB, and the display layer
had no such format (1/2/4/8 indexed, 1-5-5-5, 32-bpp XRGB). Rather than
have the card convert to a neighbouring format — which would throw away
one bit of green on every pixel and make every golden a lossy record —
`PIXEL_16BPP_565` was added to
[`display.h`](../../../../../../src/core/peripherals/display.h):

- big-endian byte order, matching `PIXEL_16BPP_555` (the display layer's
  convention; a card owns any byte-order conversion at its own edge);
- expansion rule: 5-bit channels replicate their top 3 bits
  (`(c5 << 3) | (c5 >> 2)`), the 6-bit green its top 2
  (`(g6 << 2) | (g6 >> 4)`) — in the PNG encoder and `screen.match`
  path ([`debug.c`](../../../../../../src/core/debug/debug.c)) and the
  WebGL shader ([`em_video.c`](../../../../../../src/platform/wasm/em_video.c));
- the Mach64 GX's `CRTC_PIX_WIDTH = 4` refusal became a real mode
  ([`mach64gx.c`](../../../../../../src/core/peripherals/pci/cards/mach64gx.c)),
  which is also what tests it today: `tnt-pci-mach64` programs a 5-6-5
  raster and pins the expansion against fixtures computed independently
  in `make-fixtures.py`, with the same bytes reinterpreted as 5-5-5 as
  the positive control.

## 4. The model — what is enforced where

Each rule lives in exactly one place in `voodoo2.c`:

- **Enumeration** is entirely the generic layer's: one declaration (BAR0
  16 MB prefetchable, `rom_size = 0`, subsystem zero, only
  `PCI_CMD_MEM_SPACE` writable). The guest's real Open Firmware sizes
  and assigns the BAR and — this being a ROM-less card — loads no driver
  and leaves Memory Space Enable **clear** (Apple, printed p.97); the
  integration test observes exactly that, then sets the bit itself the
  way the Glide library does through `ExpMgrConfigWrite*`.
- **`initEnable[0]`** gates every `fbiInit*` write at the register
  file's edge (`v2_reg_write`); `initEnable[2]` remaps `fbiInit2` reads
  to the DAC read latch (`v2_reg_read`). `busSnoop0/1` are write-only
  and read zero; `cfgStatus` aliases the live status register so a
  driver can poll before mapping; the undocumented `$C0`/`$E0` writes
  fall through to the generic reserved behaviour (no fault, logged once).
- **The idle contract is inverted from silicon** (documented divergence 1
  below): work completes synchronously and `status` is
  *composed*, never stored — FIFO fields read empty, busy bits read 0,
  the retrace bit and beam counters derive from the scheduler
  (`v2_scanline`, the `mach64_scanline` idiom) so anything spinning on
  beam position advances, and buffer swaps COMPLETE AT ISSUE — a
  fifo'd swapbufferCMD stalls everything behind it until vsync on real
  silicon, and Glide draws the next frame the moment it issues the
  swap, so a deferred flip paints half-drawn frames into the displayed
  buffer (Quake's static view strobed between a lit finished frame and
  an unlit world-only pass until this was made instant; the pending
  count in status therefore always reads 0).
- **Register decode** (`v2_reg_face_*`): wrap aliases discarded, chip
  select routes TMU writes (reads always answer from Chuck), bit 21
  selects the alternate triangle mapping under `fbiInit3[0]`
  (`v2_alt_to_std`, the same generation rule `voodoo2-regs.py --check`
  validates), bit 20 selects the per-access byte swizzle under
  `fbiInit0[3]`. Narrow register accesses are undefined bus behaviour:
  logged once, reads all-ones.
- **The ICS5342** is modelled exactly and alone: the PLL register file
  behind write/read address latches with M-then-P/N data phases, the
  three power-on M values Glide's detection checks (`$79`/`$55`/`$71`),
  and `Fout = 14.318 MHz × (M+2)/(2^P (N+2))`. The AT&T/TI back-door
  probes read the read-mask register and fail their ID compares — one
  family answered correctly beats three answered halfway.
- **Memory aliasing is load-bearing**: LFB addressing maps buffers
  linearly (colour buffer K at K × `memOffset` pages, aux after them,
  row stride `tilesInX`×64 bytes) and wraps modulo the 4 MB
  framebuffer; texture writes wrap modulo the addressable TMU size,
  which `trexInit0`'s second-RAS bit halves — because both Glide and
  sstfb *size memory by watching which addresses alias*.
- **LFB transforms** are two separate functions with the documented
  opposite orders (writes swizzle→wordswap→lanes, reads
  lanes→wordswap→swizzle, V2 p.53/p.56) — deliberately not one helper
  with a direction flag, which is the shape in which the order gets
  inverted by a later edit.

Gate: `tests/integration/tnt-pci-voodoo2` (tier unit) — the config
probe before any instruction runs, the guest firmware's own assignment,
and `glide-init.lua`, a step-by-step replay of 3dfx's own bring-up
order with every step's postcondition asserted in place and every wait
bounded. The empty slot's all-ones read is the positive control.

## 5. The fill convention, and the divergence list

**The triangle fill rule is 3dfx's documented one.**  The Voodoo2
spec's own §7.2 defers the TRIANGLE command to the SST-1 programming
guide, but the vendor states the rule in the *Glide 2.4 Programming
Guide*, and Glide hands the chip its coordinates unmodified (the
shipped Mac `3DfxGlideLib2.x` writes the vertex x/y words into the
CMDFIFO as they are): "the pixel coordinate (0.5, 0.5) represents the
exact center of the first visible pixel" (p.22); pixels "are rendered
if and only if their center lies within the triangle … left edges are
in, right edges are out; horizontal edges with the smaller y value are
in, those with a larger y value are out" (p.38).  The same library's
`grDrawPoint` draws a half-pixel triangle anchored at the pixel centre,
which lights exactly one pixel only under centre sampling.  The
rasteriser therefore implements:

- sample points at pixel centres, (x + 0.5, y + 0.5) — the edge
  functions are evaluated at `(x << 4) + 8`, `(y << 4) + 8` in 12.4;
- inside/outside by edge functions oriented by the **command's** area
  sign (a sign that disagrees with the geometry draws nothing here; on
  SST-1 silicon it is an infinite rendering loop, so no client issues
  one);
- half-open top-left inclusion, so triangles sharing an edge tile with
  no seam and no double-drawn pixel (asserted in the gate);
- parameter iteration from vertex A's truncated position.  Sub-pixel
  correction (`fbzColorPath[26]`) moves each start value to the centre
  of A's pixel — `start + d/dx·(0.5 − frac(Ax)) + d/dy·(0.5 − frac(Ay))`
  — in the on-chip setup unit (V2 §12.4 p.128) and, for the host-setup
  route, in the start latches themselves; without the bit the start is
  used as given at the integer pixel (the Glide guide's glossary:
  sub-pixel correction adjusts the parameters "to lie at the center of
  the pixel").

`draw.lua` pins pixel values and counts of what *this* rasteriser
draws, now against the vendor's rule — including a `grDrawPoint` strip
that must light exactly one pixel.  The divergences, each deliberate and
localised:

| # | Divergence | Where | Why |
|---|---|---|---|
| 1 | Idle is inverted: work completes at issue, busy reads 0 | `v2_status` | the faithful failure mode is an unbounded guest spin |
| 2 | *(retired: the fill rule is the Glide guide's, above)* | | |
| 3 | The colour-dither threshold rule (remainder threshold over the Bayer 4×4/2×2 orders); dither subtraction (fbzMode[19]) takes the matrix value back out of the destination in the same units | `v2_pack565`, `v2_pixel_pipe_t` (`voodoo2_raster.c`) | the 4×4 matrix is attested (the fog-dither matrix on V2 p.42 is exactly `v2_dither4`); only the colour threshold rule is chosen |
| 4 | Per-pixel LOD from analytic texel-space steps | `v2_texture_chain_full_t` (`voodoo2_raster.c`) | the per-pixel LOD estimate is Bruce-spec material nobody holds; the min/mag boundary (LOD ≥ LODmin), trilinear, LOD dither and lod_zerofrac follow V2 pp.80-83 |
| 5 | *(retired: the 4.12 depth float is the V2 p.48 diagram, `v2_wfloat`)* | | |
| 6 | *(retired: the fog table is addressed and interpolated per the V2 p.42/p.48 diagrams)* | | |
| 7 | Float-mirror→fixed conversion truncates toward zero | `v2_float_to_latch` | conversion rounding unspecified |
| 8 | DAC power-on PLL N/P bytes (M bytes are the detection signature and exact) | `v2_dac_reset` | only the M values are documented |
| 9 | trexInit0/1 opaque except the second-RAS size gate | `v2_tmu_addressable` | V2 p.85: "FIXME. See Bruce spec" |
| 10 | Gamma CLUT interpolation rounding is `(delta·frac + 4) >> 3`, and a descending segment is held flat at its lower entry; the CLUT applies while fbiInit5[22] ("enable gamma correction for 16-bit video output", V2 §5.57) is set | `v2_gamma_rebuild`, `v2_gamma_on` | the 33-entry table and its linear interpolation are vendor-documented [Glide-src init/gamma.c], but the hardware's rounding and treatment of a non-monotonic table (p.75 forbids one) are not in our material; Quake writes entry 32 as 0 — interpolated literally, every saturated channel went to 31 and explosion cores were blue |
| 11 | siProcess (config $54) completes its oscillator measurement at issue and reports fixed mid-grade counts (NAND 6400, NOR 7424) | `v2_cfg_read` | Glide polls the down-counter to zero inside grSstQueryHardware [Glide-src init/util.c]; a frozen counter spins the shipped driver forever — divergence 1 in config space |
| 12 | **(takeover only)** texel filtering, LOD selection, the perspective divide and the depth iterator are the shader's `f32` arithmetic, not the walker's integers and `double`; the walker's own formulae, with the level and the 8-bit bilinear fractions computed the same way | `voodoo2.wgsl.ts` `tmu_sample`, `texture_chain`, `fs_main` | the estimate can land one 4.2 step, or one texel fraction, from the walker's at exact boundaries — visibly equivalent, not identical; bound: ±1 LSB of 5-6-5 per channel on textured pixels, and ±1 depth code on boundary pixels (about 0.2 % of pixels in a random-geometry simulation) |
| 13 | **(takeover only)** blended draws hand the blender the 8-bit combine output and the attachment keeps the 8-bit result; the walker blends against the stored 5-6-5 and dithers after — and subtracts the dither first under fbzMode[19], which the GPU's fixed-function blend cannot | `fs_main` (the `amode[4]` branch) | hardware blend state cannot dither or read the destination; bound: ≤ 1 LSB of 5-6-5 per channel on blended pixels, opaque pixels exact |
| 14 | **(takeover only)** `fbiPixelsIn`/`fbiPixelsOut` advance by the analytic covered area of each GPU-drawn triangle (clipped by the bounding box's visible fraction); `fbiChromaFail`/`fbiZfuncFail`/`fbiAfuncFail` do not move for them | `v2gpu_triangle` | the GPU cannot count per-pixel outcomes cheaply; the walker fallbacks count exactly; `fbiTrianglesOut` is the producer's and exact |
| 15 | **(takeover only)** the stipple register does not rotate for GPU-drawn pixels in rotate mode with masking OFF (a rotate-mode MASK falls back to the walker, exactly) | `v2gpu_triangle` | a per-pixel-ordered register; no held client uses rotate mode |
| 16 | **(takeover only)** the framebuffer shadow holds the GPU's pixels only after a fence read them back; raw byte/halfword stores into the LFB or texture apertures while engaged are not mirrored to the GPU | `v2_raster_sync_fb`, `v2_bar_write8` | every guest-visible read fences; the raw narrow stores are undefined bus shapes nothing held issues |
| 17 | Alpha planes (fbzMode[18]: the aux buffer as destination alpha, LFB alpha into it) are not modelled — destination alpha reads 255, the aux buffer always holds depth; the GPU path has no destination alpha either | `v2_pixel_pipe_t`, `v2gpu_triangle` | no held client sets the bit (0 of Quake's fbzMode writes) |
| 18 | The detail factor (textureMode mselect 4, tDetail) is full strength; tLOD[27] `tdirect_write` is ignored | `v2_texture_chain_full_t` | the spec's formula (V2 §5.88) is ambiguous about its clamp and LOD units; no held client uses detail texturing |
| 19 | Triple buffering (fbiInit5[10:9] ≥ 1) allocates the third colour buffer but a swap only exchanges the first two | `v2_reg_write` (`R_SWAPBUFCMD`) | functional, not faithful (V2 §5.25); Glide on the Mac uses double buffering |
| 20 | The 2D engine implements only the SGRAM fill; screen-to-screen, CPU-to-screen and rectangle-fill blits are logged and dropped | `v2_blt_go` | specified in V2 §5.93-5.105 and §8, issued by no held client |
| 21 | Packet-5 byte disables on a partial LFB word split it into halfword or byte writes of the enabled lanes | `v2_fifo_execute` | the spec defines the lanes, not how a partial 16-bit LFB datum is composed |

What is *not* on this list, because the hardware behaviour is documented
and implemented faithfully: sub-pixel correction (in the setup unit, and
mutating the start latches per FIFO read on the host-setup route, so
resend-less triangles drift — asserted), the setup engine's S0/T0/W0
broadcast to every TMU and its use of the previous values for parameter
groups sSetupMode leaves out, the reversed LFB transform orders and the
LFB lane decode, texture-memory aliasing under the sizing probes, the
CMDFIFO-mode direct-write filter and the read-only strap bits, the Y
origin flip by fbiInit3[31:22] with the clip rectangle in the current
origin's space, and the initEnable gates.

## 6. The raster seam: commands, snapshot, backends

`voodoo2_raster.h` is the seam between the card and its rasteriser,
reshaped into a command layer:

- **The producer** (`voodoo2.c`) owns the register file and turns guest
  traffic into commands: triangle, fastfill, LFB pixel, raw 16-bit
  store, texture download (a packet-5 row per command), palette/NCC
  word, SGRAM fill, statistics clear, stipple write.  Each command
  names a slot in a ring of **draw-state snapshots** (`v2_draw_state_t`
  — every register the pipeline reads, plus its per-draw decode: LOD
  bases and dimensions, combine controls, buffer bases resolved against
  the displayed buffer).  A snapshot is re-captured only when a state
  register is written, and a slot is rewritten only after every command
  that referenced it has retired.
- **The executor** (`voodoo2_raster.c`, `v2_raster_execute`) renders a
  command into the **target** (`v2_target_t`) it owns: the framebuffer,
  the texture RAMs, the palettes and NCC tables, the five statistics
  counters and the stipple register.  The TU never includes the card
  struct — it *cannot* read a live register, which is the "worker never
  reads live state" rule enforced by the compiler.
- **Backends** decide only *where* the executor runs:
  `pci_option="raster=sw"` (inline, **normative** — it defines the
  semantics every golden is checked against), `raster=null` (drops triangles; pins the
  analytic-timing invariant), `raster=thread` (one worker pthread
  draining a bounded SPSC ring).  **The thread is the default on every
  build**: its output is byte-identical to the walker's (the rows below
  assert it), so the goldens are indifferent and the CPU emulation gets
  the overlap.  In the browser the rasteriser takes a second Web
  Worker, created on demand at the card's first boot (no preallocated
  pool: both pool configurations made the startup ready gate flaky in
  CI) and the `voodoo2-thread` e2e spec pins it.  A build defaults to the
  walker with `EXTRA_CFLAGS='-DGS_V2_RASTER_DEFAULT="sw"'`, or leaves
  the thread backend out entirely with `-DGS_RASTER_THREAD_BACKEND=0` (the
  shared raster queue's knob, `raster_queue.{c,h}`, which holds the ring and
  worker for this card and the QuickDraw 3D card; no
  pthread code compiled; `raster=thread` then falls back with a log
  line); any boot picks one with `pci_option`.  `<slot>.card.regs.raster`
  reports which.

**Observation fences.**  Invariant 2 of the seam — the shadow is
authoritative when the guest looks — is a list of `v2_raster_sync()`
call sites, every one guest-visible: LFB reads; reads of the five
counters and of `stipple` (`v2_observe` retires the queue and mirrors
the executor's copies into the register file); scanout
(`v2_display_update`, the once-per-frame fence that bounds the
worker's lag); checkpoint save/restore; reset; teardown; `tex_save`;
the raw byte/halfword stores; and every CMDFIFO write while the fifo
pages overlap a render buffer (the fifo ring lives inside `fb_ram`
— `v2_check_fifo_overlap` re-evaluates the geometry whenever it is
programmed and logs the overlapping configuration once).
`fbiTrianglesOut` counts at *submission*, on the producer, and needs
no fence — part of the contract.  Under `raster=thread` the level-5
`tri` trace still comes from the producer; the pixel-provenance
watch logs from inside the executor, so it runs on the synchronous
walker (its first `watch.add` swaps a thread backend for it at a fence,
its last removal swaps the thread back).

**Equivalence is asserted, not assumed.**  `tnt-pci-voodoo2` draws
its drawing section on the default (the thread) and replays it
entirely on `raster=sw`, the normative walker, against the same pinned
pixel values and counts (including a rotate-mode stipple probe: nine
of tri1's 136 pixels pass `$80000001`, the register ends at `$180`);
`tnt-voodoo2-glide` runs Quake on the default; `tnt-voodoo2-glide-sw`
runs the same boot and launch, saves the machine at the launch and
restores it, switches the card to the walker (`regs.raster = "sw"`, which
fences the old backend and builds the new one on the same target) and
plays the launch from there, against a frame the **thread** backend drew
from the same restored launch.  (A restored run is deterministic but is
not the straight run's timeline: the attract demo is a few frames
elsewhere at the same instruction count, so the restored frame is a golden
of its own.)

**The walker-optimization ladder** (bit-exact by construction; the
three rows above are the oracle; the soak-run cross-check,
`pci_option="xcheck=on"`, recomputes every shortcut the long way and
aborts on a mismatch):

| rung | what | how it stays exact |
|---|---|---|
| snapshot | register decode, mip-chain address arithmetic and buffer bases hoisted per draw | same expressions, evaluated once |
| dither | `v2_pack565`'s two divisions become `s_dith5/6[d][v]` lookups | tables built from the same expressions over the whole 16×256 domain |
| fetch | one clamp/wrap per bilinear coordinate, a 2×2 raw fetch, 8-bit formats through a 256-entry expansion cache keyed by (format, NCC select, palette generation); `ldexp` becomes a multiply by an exact power of two | cache built by `v2_texel_expand`; power-of-two scaling is exact in IEEE double |
| TMU skip | TMU1 not sampled when TMU0's combine consumes nothing from its chain input (`tc_zero_other`, `tca_zero_other`, no `a_other` mselect, not echoing config); the chain not run when `fbzColorPath` never reads `tex_argb` | dataflow: the dead value is multiplied by zero or never selected |
| incremental | edge functions and every iterator evaluated in closed form at the first pixel of a row's inside run, then stepped by the X gradient; the row scan stops when the run ends | integer fixed point: `start + k·d` accumulated equals the closed form; a convex polygon's row is one interval |
| pinned LOD | with `lodmin == lodmax` and equal min/mag filters the estimate (four divides and a `log2` per pixel) is never computed | the clamp pins `lod4` and `magnify` selects nothing |
| inlining | the per-pixel leaf helpers are `always_inline`; the debug instruments are compiled out of the walker the normal run takes (below) | no semantic content |

Measured on the canonical launch (`scripts/voodoo2/bench.sh`: the
glide row to its golden — Mac OS 8.1 boot, Finder launch, the attract
demo to a fixed instruction count — devcontainer, release headless
build; the row's own golden, counters and assertions passed at every
step):

| step | glide row, wall | user |
|---|---|---|
| before (`main` 9c6f25c) | 12m38s | 11m53s |
| snapshot refactor | 9m24s | 8m59s |
| + dither tables, 2×2 fetch, expand cache, inlining | 8m14s | 8m02s |
| + TMU skip | 7m10s | 7m01s |
| + incremental iteration | 6m55s | 6m44s |
| + pinned LOD | **6m39s** | 6m31s |
| `raster=thread`, same code | 6m38s | 8m36s |

Two findings the numbers carry.  **The thread backend cannot show a
wall-clock win on this box**: the devcontainer has ONE physical core
with two SMT threads (`lscpu`), so the producer and the worker share
one core's execution units.  The decomposition (`log.set voodoo2 1`
before the card is created, printed at teardown) of that
run — 2.5 M commands, 2 076 fences of which 265 waited, 512 k
queue-full waits totalling 179 s, 425 worker sleeps — says the design
behaves as intended: the fences are rare and the worker is the longer
pole per frame, which on a true multi-core host puts the row near the
worker's time alone.  The same switch prints the PRODUCER side: the
card's aperture handlers took 42% of that run, of which 39% was the
producer waiting for queue room inside submit — so the card's own
producer-side work (fifo parsing, setup-engine gradients, LFB and
texture command building) is about 3.5% of the run, and the rest of
the producer's time is the PowerPC interpreter running the guest.
Moving the parser or the setup engine onto the worker could therefore
save at most a few percent, at the price of a worker-owned register
file (every register-face read would fence); the worker itself is
where the remaining time is.  **`raster=null` is not a no-raster floor for this flow**:
with nothing drawn the shipped driver's render-based self-tests fail,
`grSstQueryHardware` reports no board and Quake never opens the
screen — the row diverges after ~100 s.  An earlier "68% of host
CPU is rasterisation" figure was measured that way and therefore
compared two different programs; the honest figure on this host is
whatever the ladder removed (at least the 6 minutes it took off) plus
the unknown remainder.

## 7. The WebGPU takeover (Rendering: WebGPU)

In the browser, the host's GPU draws the guest's triangles.  An
**alternative** to the software rasteriser, chosen through the
`voodoo2` card's **Rendering** option (Software / WebGPU): WebGPU is a
way of drawing the same card, not a second card.  The guest cannot tell
the two apart — same ID, revision, register file and memories — so the
driver's detection, the goldens and checkpoints carry across.  The
WebGPU value is OFFERED only where the page found a WebGPU device, so
the New Machine dialog never lists a choice it cannot honour; the old
card id `voodoo2_webgpu` resolves as an alias (`variant_of`) selecting
it.  Asked for anyway where no GPU worker attaches — a checkpoint
restored without WebGPU, a native row — the card comes up on the exact
thread backend and `regs.raster` says so.  `pci_option="raster=..."` still overrides either kind per boot
(the tests use it); nothing in the walker changes, and every native
gate and golden is untouched.  What the user gets is a *rendering* of the scene
the guest described, held to a tolerance; the model's frame is what
native produces (divergences 12–16 above).

**The shape.**  `raster=webgpu` is the thread backend with a
*translator* in its worker
([`voodoo2_gpu.c`](../../../../../../src/core/peripherals/pci/cards/voodoo2_gpu.c)).
While **engaged** the worker turns the same `v2_cmd_t` stream into
records for a JS **GPU worker**
([`app/web2/src/gpu/voodoo2Gpu.worker.ts`](../../../../../../app/web2/src/gpu/voodoo2Gpu.worker.ts))
through a byte ring in the wasm heap
([`voodoo2_gpu_protocol.h`](../../../../../../src/core/peripherals/pci/cards/voodoo2_gpu_protocol.h),
mirrored by `voodoo2Protocol.ts`): triangles become vertex-buffer
entries under a pipeline key and a 512-byte uniform block (the raw
registers plus the per-TMU decode of the snapshot), fastfills and SGRAM
fills become fill draws, texture memory becomes a cache of `rgba8`
mip chains converted from the shadow texture RAM by the normative
`v2_texel_expand`, bypass LFB writes become texture uploads, and the
card's vblank becomes a present through the gamma ramp onto an overlay
canvas (`#screen3d`, shown exactly while engaged).  The GPU
contributes coverage, interpolation, the depth compare
(`depth16unorm`; the walker's code on all but boundary pixels, see
divergence 12) and the alpha blend; everything else in
the p.15 pipe — texture chain, chroma key, colour/alpha combine, fog,
alpha test, dither — is the fragment shader
([`voodoo2.wgsl.ts`](../../../../../../app/web2/src/gpu/voodoo2.wgsl.ts)),
written in `u32` arithmetic beside the C, stage for stage.  The two are
held to one table: `tests/unit/suites/voodoo2_stages/vectors.txt` gives
inputs and outputs of the integer stages (`combine`, the 5-6-5 pack and
dither, the RGBA/Z/W iterators' clamp and wrap, `wfloat`, `blend_mul`,
`tex_coord`); the unit suite runs the C stages over it, and
`make -C tests/unit/suites/voodoo2_stages wgsl` runs the shader's own
functions over it as compute entry points on headless Chromium's WebGPU
(SwiftShader), in CI beside the prod smoke.  The texel fetch, the texture
chain and the full pixel pipe need textures and the draw state, and are
not in the table.  Pipeline
permutations are uniform branches; the pipeline cache holds only the
blend/depth/write-mask combinations WebGPU bakes in (five for Quake).
Every draw binds *both* attachments, whatever its write masks: the
shader writes `frag_depth`, and WebGPU rejects a pipeline that does so
without a depth attachment — and an invalid pipeline poisons the whole
command buffer it is encoded into.  (Quake's colour-only clear fill,
bound without a depth side, took every draw of its submission down
with it — the blue explosion cores and cyan flames of the first
interactive runs.)  What lands is decided by the write masks alone.

**The texture cache.**  Each textured triangle resolves its TMUs'
textures (`v2gpu_tex_resolve`): an entry is found by identity (format,
NCC select, palette generation for the table formats, mask, LOD bases,
LOD-0 size) in a 1024-entry table, and every level the draw can reach
is checked against the 4 KB page generations texture downloads bump,
and uploaded again when stale.  Consecutive triangles nearly always
sample what the previous one did, so each TMU remembers its last
resolve and hands it back without the scan or the page check while no
download has happened since (the generation is unchanged) and the
reachable levels are the same.  Over Quake's attract demo on the
`tnt-voodoo2-glide` scene, 98 % of resolves are answered that way; the
rest scan about 40 of some 100 live entries.  The uniform block is
handled the same way: a command on the draw-state slot of the command
before it reads the same snapshot (the producer only ever moves on to
the next slot), so with the same per-draw inputs (flags, target size,
base levels, bindings, stipple) the last block stands, is not rebuilt,
and joins the open draw it was opened with without the 512-byte compare
(emscripten's `memcmp` is a byte loop: about 0.5 µs a triangle, and the
compare matched every time).  `regs.gpu_stats` counts `resolves`,
`resolve_memo`, `resolve_steps` (the slots the scans visited),
`resolve_miss`, `resolve_pages`, `uniform_build`, `uniform_cmp`/
`uniform_eq` (blocks compared against the open draw, and the matches)
and `tex_live`; `tests/e2e/web2-specs/perf-voodoo2-gpu` samples them.

**Coverage is exact by construction.**  The walker and the GPU both
sample pixel (x, y) at its centre (x + 0.5, y + 0.5) with a top-left
tie rule, so the vertices go to the GPU unshifted.  Each vertex
carries the walker's iterators evaluated in closed form at its real
12.4 position, on the plane the walker steps (anchored half a pixel off
vertex A's truncated position, since the walker gives the pixel whose
centre is (x + 0.5, y + 0.5) the value at offset x − Ax), so linear
interpolation reproduces the walker's value at every pixel centre
(`v2gpu_vertex`).  The e2e gate counts it: the right triangle covers
exactly the walker's 120 pixels on Chromium's software adapter, its
complement exactly 136 more with no seam, and an interior gouraud
pixel comes back with the walker's value.  One case needs help: under
the Y flip of fbzMode[17] (row y lands on row fbiInit3[31:22] − y) the
screen-space top-left rule the GPU applies is the walker's rule
mirrored, so a horizontal edge lying exactly on a row of pixel centres
ties the other way.  The translator settles those ties itself: a walker-"top" edge's
row is added back as a one-row quad on the same plane, a bottom
edge's row is cut by the scissor (`v2gpu_triangle`); the gate draws the
120/136 pair flipped and counts both rows.

**Engagement.**  The driver's bring-up renders and reads back
hundreds of times (dither calibration, TMU census, memory sizing) —
the walker does that exactly and in microseconds — so GPU mode
engages on the edge where the card starts driving the monitor
(`v2_display()`'s `drives` edge → `v2_raster_engage`) and disengages
where it stops, on device loss, on a checkpoint restore, or on a
**readback storm** (more than 16 readback bands of the GUEST's own LFB
reads in one present interval, or in a quarter second of host time
when no present comes — a halted scheduler, a client that never swaps;
re-engagement after 8 quiet vblanks — a checkpoint's or a screenshot's
readback never counts, or web2's 15-second background checkpoint would
drop the GPU every time).  The worker-wait budgets (attach 3 s, an
acknowledgement 5 s) are host time too; they once counted wakeups,
and a worker draining a backlog wakes the translator with every
acknowledgement.
The overlay canvas is shown only after the first present of an
engagement and hidden only after the WebGL canvas underneath has drawn
a fresh frame, so a stale frame is never what is on top.  Engaging uploads the
shadow's colour and aux buffers (exact at that instant, by the fence
audit); disengaging reads every target back so the walker continues
from the GPU's pixels.

**Fences.**  The shadow is still what the guest reads, but
under the takeover its *pixels* are current only where a fence read
them back: `v2_raster_sync_fb(addr, len)` — LFB reads (one 64-row
band of the buffer, cached per row until the next draw touches it),
screenshots and checksums (`display_t.sync_pixels` → the displayed
buffer), checkpoint save (everything) — is a readback of the covering
rows; `v2_raster_sync` alone still makes the counters, the stipple
register, the palettes and the texture RAM authoritative, as before.
Each band is one GPU roundtrip (`copyTextureToBuffer` + `mapAsync`,
~1–5 ms); Quake's in-game phase does none.

**Fallbacks.**  A rotate-mode stipple *mask*, the "colour
before fog" destination blend factor and the zaColor depth compare
are not expressible on the GPU: the translator reads the triangle's
rows back, the walker executes the command against the shadow (so
even its counters are exact), and the rectangle is uploaded again.
Counted by reason in `regs.gpu_stats`, beside engagements, storms,
readback bands, texture uploads and the worker's own frame/draw/
pipeline counts; `regs.gpu_engaged` says whether the GPU presents
right now.  The pixel-provenance watch (`card.watch`) refuses this
backend: the takeover cannot be swapped at run time, so a watch on a
`voodoo2_webgpu` card means booting it with `pci_option="raster=sw"`.

**Availability.**  web2 starts the GPU worker at page load with the
overlay canvas and writes whether a device exists into the bridge
(`mailbox.setGpuAvailable`, read by `platform_gpu_available`) before
the page reports ready: startup awaits the adapter's answer (`whenVoodooGpuReady`, `bus/emulator.ts`; one not in
within 2 s counts as no adapter, and is logged), so no boot and no
`catalog.profile` read can come before it and see a stale "no";
`raster=webgpu` without a
device — or on a native build, which has no transport at all — falls
back to the thread backend at creation, and `regs.raster` reports
`thread` (asserted by `tnt-pci-voodoo2` natively and by the
`voodoo2-webgpu` e2e in a browser launched without WebGPU).  The e2e
runs on Chromium's software WebGPU adapter (`--enable-unsafe-webgpu
--use-webgpu-adapter=swiftshader`), so the gates need no GPU in CI —
with one limit, measured: headless Chromium (the headless shell and
the full binary alike) DESTROYS the WebGPU device on the first canvas
present, from a worker or the main thread, so the e2e keeps the
scheduler halted (no vblank, no present) and covers everything up to
the present pass; the present itself and the gamma-ramp lookup it
applies can only be seen in a real browser.  A device lost that way
is handled: the translator drops to the walker and says so
(`regs.gpu_stats` `lost=1`).

**Gamma, measured.**  Quake's brightness reaches the card on both
paths: at start (and again after a relaunch with the setting saved)
the game loads a 33-entry table through `clutData` with the video
unit running — a linear ramp at the shipped `gamma 0.805`, a curve
after a change (`gamma 0.4` at the console: entry 16 = 150 for a
128 input), applied at once and after the relaunch.  The effect is
mild because the game's own curve is mild; the walker converts the
scanout through it and the takeover presents through the same ramp.
The game's table also writes entry 32 as 0 (its 256-entry source
array read one past its end).  Interpolated literally, the top segment
fell from 248 towards 0 and inputs of 249–255 darkened to ~31: every
saturated channel — the white-yellow core of an explosion, a flame, a
fullbright particle — came out blue, cyan or green, on both the walker's
scanout and the takeover's present (the same ramp).  What silicon does
with a guest's bad top entry is not in our material, but it is not
that; a descending segment is now held flat at its lower entry
(divergence 10).

**Not delivered (deliberately):** the optional internal resolution
scaling — the vertex path is ready for it (positions are
floats, the attachments are ours) but nothing uses it yet; the
browser Quake visual gate — the drawing-section gate runs
every stage the shader has, but the full launch flow in the browser on
a software adapter is many minutes and stays a manual check
(`scripts/voodoo2/bench.sh` for native, the e2e for the takeover's
mechanics).

## 8. The register-name table

`scripts/voodoo2/voodoo2-regs.py` — register offset → name / width /
R-W class / FIFO / pipelined flags, transcribed from V2 spec pp.22-26,
plus the alternate triangle mapping (`fbiInit3[0]` + address bit 21)
from pp.27-29. Used so traces and logpoints name registers instead of
printing offsets. `--check` runs its positive control: the alternate map
is regenerated *by rule* from the standard table (each parameter's
start/dX/dY made adjacent, parameters in start-block order) and must
equal the transcription entry for entry, so a transposed row in either
transcription fails; the gradient blocks are additionally pinned against
the start block, and spot rows are pinned straight off the spec pages.

## 9. The trace instrument

`log.set voodoo2 level=N [pc=true] [file=...]` — level 4: writes to
the non-FIFO'd init/video/CMDFIFO-control block; level 5: **all**
writes — direct register-face writes, LFB writes, one line per CMDFIFO
packet (`fifo pkt @off type hdr len`), every register write the fifo
parser issues (`fifo wr`), SGRAM fills, and one line per drawn
triangle with its vertex positions and the shading state (`tri (..)
fbzcp= fbz= alpha= t0mode= t0lod= t0base=`); level 6: register reads.
`pc=on` stamps the guest PC.  The fifo lines exist because the entire
Mac Glide render path travels through the CMDFIFO: a trace blind to it
shows a card nobody is drawing on — the guest-software diagnosis lost an hour to
exactly that.

The card's debug instruments, each card's own — an SLI pair or a
re-created card never shares or resets another's:

| instrument | turned on by | reports |
|---|---|---|
| the decomposition | `log.set voodoo2 1` before the card is created (`V2_LOG_STATS`) | at teardown, under `voodoo2` level 1: the producer side (`producer stats:`, the card's aperture handlers and their fifo / setup / LFB / texture buckets as fractions of the run) and, on `raster=thread`, the queue's (`raster=thread stats:`) |
| the pixel-provenance watch | `card.watch.add x= y=`, any time (below) | under `voodoo2` level 1 (`V2_LOG_WATCH`, `log.set voodoo2 1`), like a level-gated logpoint; each entry's `hit_count` counts whatever the level |
| the walker cross-check | `pci_option="xcheck=on"` (read when the card is created; `off` is the default) | nothing while every shortcut holds; a mismatch is an always-on (level 0) `xcheck: ...` line, then an abort |

**No instrument costs the normal run anything.**  Every walker function
that carries one is written once over a constant `dbg` and compiled
twice (`voodoo2_raster.c`): the plain copy has no watch or cross-check
code in it at all, and the backend picks the instrumented copy only
while an instrument is on — the synchronous walker's `sw` kind turns
into its instrumented twin while a pixel is watched or `xcheck=on`, and
a worker started with `xcheck=on` takes the instrumented step.  With
both off there is no per-pixel, per-span or per-command test.  The
decomposition's TSC reads stay behind one per-call flag of the card,
as before.

Three further tools trace a single wrong pixel to its texels:

- **`<slot>.card.watch`** — logpoints on screen pixels, in
  the `machine.debug.logpoints` shape: `watch.add x=320 y=240` returns the entry
  (adding a watched pixel returns its entry; at most 8 at once),
  `watch.entries` lists them by id (`x`, `y`, `hit_count`, `id`,
  `remove()`), `watch.clear` removes them all.  The instrument runs
  inside the executor, so it needs the synchronous walker: on the thread
  backend the first add swaps the walker in at a fence (as
  `regs.raster = "sw"` does; `regs.raster` reads `sw` meanwhile, and
  refuses anything else until the watch is cleared) and the last removal
  swaps the thread back.  The WebGPU takeover cannot be swapped at run
  time and the null backend draws no triangles, so there `watch.add` is
  refused: boot with `pci_option="raster=sw"`.  Each watched pixel
  logs every colour-buffer store to it
  with the full shading state, every texel fetch that fed it
  (`watch texel tmuN lodN (s,t) addr lodbase raw argb`), and one
  pipe-internals line per pixel (`watch pipe tex= iter= cc= fogmode=
  fogcolor= post=`) separating texture, combine, and fog stages.  The
  watch is armed in the rasteriser walk, so fetch lines belong to
  exactly the watched pixel.
- **`regs.tex_save(tmu, path)`**: dumps a TMU's raw texture RAM to a
  host file for offline decoding.
- **`regs.gamma(channel, input)`**: the video gamma ramp's output for an
  8-bit input — the interpolated CLUT while fbiInit5[22] enables it,
  identity otherwise.  The blue-explosion diagnosis ended here: the
  framebuffer word under a "blue" pixel was `FFF5` (white-yellow), and
  `regs.gamma(0, 255)` was 31.

This pipeline settled the "magenta sky" question in one pass: the
watched pixel's texels were byte-identical to the 4-4-4-4/5-6-5
quantisation of Quake's own `sky1` miptex (extracted from `PAK0.PAK`
and compared offline) — the pink is the AUTHENTIC id sky through the
1.3 gamma ramp, not an artifact.
