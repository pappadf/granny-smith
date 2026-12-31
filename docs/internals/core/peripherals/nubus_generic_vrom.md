# Generic NuBus video declaration ROM

A NuBus video card is invisible to Mac OS without its declaration ROM (the
on-card firmware the Slot Manager reads at startup; see
[declaration-rom.md](../../../reference/hardware/nubus/declaration-rom.md) for the byte layout and the data structures
it contains). On real hardware that ROM is soldered onto the card, so every
card model needs a *dumped* copy of
the corresponding Apple ROM to be supplied before the card would work — with
no dump the Slot Manager finds a zero-filled window, skips the slot, and the
machine boots with no video.

This document describes the **generic declaration ROM** — each card's
*substitute ROM*: firmware we write and build into the emulator so those
cards work with no user-supplied ROM file at all. It is not a dump of any Apple ROM; it is a fresh implementation
of the same interface — the Slot Manager data structures plus a Mac OS video
driver — written against the published declaration-ROM contract.

The generator is `src/core/peripherals/nubus/gsvrom_data.c` (`gsvrom.h`),
with the 68K driver and per-card fragments in
`src/core/peripherals/nubus/vrom68k/`; the bus seats the result in
`src/core/peripherals/nubus/declrom.c`.

## 1. Responsibilities & design

The register interfaces of the emulated cards differ sharply: the 8•24
(JMFB) exposes 16-bit registers in a `+$200000` block, the Display Card 24AC
uses byte-wide registers on lane 3 at high slot offsets with an active-low
RAMDAC, the 8•24 GC drives an accelerator in super-slot space with a RISC
heartbeat, the Macintosh II Video Card puts its TFB registers and RAMDAC
behind an inverted data bus, and the SE/30 built-in video is a bare
framebuffer with no registers at all. A single ROM image can only drive one of these interfaces,
so we build **one image per card model**.

The insight that keeps this maintainable is that those images are almost
entirely the same program. The Slot Manager data structures, the whole
`PrimaryInit` bring-up flow, and the entire runtime video driver are dictated
by the OS, not by the card — only the handful of leaf routines that actually
touch a register differ. So the source is organised as:

- a **shared core** — one copy, byte-identical in every image: the sResource
  directory framework, `PrimaryInit` control flow (read the monitor sense →
  prune the declared modes to the sensed monitor → program the boot depth →
  gray the screen → default the slot PRAM), and the complete video `DRVR`
  (Open/Close, the Control 0–9 / Status 2–10 `csCode` dispatch, gamma and
  CLUT bookkeeping, gray fills, and the slot-VBL interrupt handler); and

- a per-model **personality** — the small amount that is card-specific:
  register addresses, a few data tables (the monitor list, depth codes, gray
  fill patterns), and about eight leaf routines the shared core calls through
  by name: `ReadSense`, `SetDepth`, `ClutWrite`, `VblEnable`/`VblDisable`/
  `VblAck`, `FbBase`, `BaseAddr`, and `HwInit`.

The shared core never names a register address; it drives the hardware only
through the personality's leaf routines. Adding support for another card
model is therefore a new personality (a few register equates, its tables,
its eight routines), not a new ROM.

There are five personalities today — **JMFB** (8•24), **Boogie** (Display
Card 24AC), **MDCGC** (8•24 GC), **TOBY** (Macintosh II Video Card), and
**SE30** (built-in video).

A structural constraint worth knowing when reading the source: the Slot
Manager copies each executable block (`PrimaryInit`, the `DRVR`) out of the
ROM and into RAM before running it, so each block must be self-contained.
`PrimaryInit` and the `DRVR` therefore each embed their **own** copy of the
personality's leaf routines rather than sharing one copy in ROM data space.

## 2. Key types & files

| File | Holds |
|---|---|
| `src/core/peripherals/nubus/gsvrom_data.c`, `gsvrom.h` | `gsvrom_generate`: the records generated per card personality and monitor list, with the spliced code |
| `src/core/peripherals/nubus/vrom68k/` | the 68K driver (`gsvrom_drvr.s`), `PrimaryInit` and `SecondaryInit`, the per-personality ops (`ops_jmfb.s`, `ops_boogie.s`, `ops_mdcgc.s`, `ops_toby.s`, `ops_se30.s`) and `vrom68k.mk` |
| `src/core/peripherals/nubus/declrom.c`, `declrom.h` | seating a declaration ROM: `declrom_seat`, `declrom_install_builtin` |
| `src/core/peripherals/nubus/nubus.c` | `nubus_entry_substitute`: which ROM a seat gets |

The declaration ROM is **not** a committed image. It is built at machine
construction, in two halves:

- The **declarative records** — the sResource directory, the board
  sResource (BoardId, vendor strings, PRAM defaults), and one functional
  video sResource per monitor with its `mVidParams` (PixMap) blocks — are
  *generated in C* by the declaration-ROM builder (`declrom.c`), fed from
  the card kind's `monitors[]` table. That table is the **single source of
  truth for mode geometry**: `gsvrom_generate` reads each monitor's width,
  height, and depth list straight out of it, so a mode declared to the OS
  and a mode the HLE displays can never disagree. The builder serialises
  the image bottom-up (every record before the list that points at it, so
  every offset is a backward self-relative reference) and computes the
  Format-Block CRC in C — the job the old `crc.py` did at build time.

- **Two sisters per monitor where the family declares `f32BitMode`** (the
  8•24, 24AC and GC personalities): the functional sResource at the row's
  spID, with `f32BitMode`, and a 24-bit sister at the spID with bit 4 set
  (`$A6` / `$B6`), without it and with only the modes of 8 bpp or less that fit
  standard slot space, as in Apple's ROMs: a machine that boots the sister has
  no 32-bit QuickDraw yet, so it can neither draw a direct depth nor reach past
  the slot's 1 MB.  The Slot Manager gives an
  `f32BitMode` sResource its device base in the 32-bit form (`$Fs000000`),
  which a 24-bit system's code reaches as low RAM; the sister's base is the
  `$Fss00000` form.  `PrimaryInit` keeps the 24-bit sister on a machine
  whose ROM has no 32-bit QuickDraw (ROM version below `$067C`: the II,
  IIx, IIcx, SE/30), and the `f32BitMode` family otherwise (`GS_SISTER24`),
  and records the family's own spID in slot PRAM, as Apple's 8•24 ROM boots
  its `$Bx` family on a IIcx while PRAM names `$A6`.  The driver's
  `csBaseAddr` gives a 24-bit caller the `$Fss` form too.

- **The move to the 32-bit family.**  On the cards with frames beyond the
  slot's 1 MB, the 24AC and the 8•24 GC, a machine that booted the sister
  gets the f32BitMode family once 32-Bit QuickDraw is loaded: `SecondaryInit`
  (`gsvrom_sinit.s`) replaces the sister's record with it and moves the
  screen -- the GDevice's PixMap, `ScrnBase`, the DCE and the driver's private
  base.  That is when Monitors gets Thousands and Millions, and why a IIcx
  whose saved depth is a direct one starts in black and white and changes
  over during startup.  The personality's `SecBases` macro gives the new
  addresses: `$Fs000000` on the 24AC, super-slot space (a `MajorBaseOS`
  window) on the GC.

- **The GC's alternate rasters.**  An NTSC or PAL encoder's second raster (`GS_ALT_BIT`: `$A8`, `$AC`)
  is chosen by the slot PRAM record; the one not in use stays in the slot
  resource table disabled, for Monitors.  A record that names another
  configuration is replaced, its depth included.

- The **68K code blocks** — `PrimaryInit`, the `DRVR`, and the
  `SecondaryInit` of the 24AC and the GC — are per-personality fragments under
  `src/core/peripherals/nubus/vrom68k/`, assembled by the core build (see
  below) and spliced into the generated image verbatim. Because the Slot
  Manager copies each block to RAM before running it, the fragments are
  self-contained; the builder only wires the directory entries that point
  at them. What the fragments still carry beyond code is *logic-only*
  data: the sense-probe strategy, the per-depth gray-fill patterns, and a
  bare list of the personality's top-level video spIDs (the sister ids the
  emulator seeds into PRAM) that `PrimaryInit`'s prune walks, with the
  personality's sense map (`SenseMap`, by raw code) or extended-sense map
  (`ExtMap`). These tables are written by hand beside the code, so
  `gsvrom_generate` checks them first (`gsvrom_tables_check`) and refuses
  an image whose tables disagree with `monitors[]`: every row's spID is in
  `SpidTab` and nothing else is, every row's sense or extended code selects
  its own spID, and every depth a row offers is one the personality's driver
  programs (only the 24AC's and the 8•24 GC's drive direct depths). The build finds the
  tables through the assembler's symbols (`build/vrom68k/gsvrom_tables.h`,
  written by `vrom68k.mk`). Mode
  geometry is **not** in the fragments — `PrimaryInit` and the `DRVR` read
  the boot mode's `vpRowBytes`/bounds back out of the generated records
  through the Slot Manager (`sRsrcInfo` → `sFindStruct` → `sReadStruct`),
  exactly as the genuine Apple drivers do.

### 2.1 Building the 68K fragments

The fragments are ordinary targets of the main build. `Makefile` and
`Makefile.headless` (and so the wasm and headless builds) both include
`src/core/peripherals/nubus/vrom68k/vrom68k.mk`, which assembles each
`frag_<block>.s` per personality with **GNU binutils targeting m68k**
(`m68k-linux-gnu-as` + `objcopy -O binary`, from the
`binutils-m68k-linux-gnu` package; any m68k-targeted binutils works —
override `M68K_AS`/`M68K_OBJCOPY`) and embeds the raw blocks into a
generated header `build/vrom68k/gsvrom_fragments.h` (never committed).
Editing a `.s` file rebuilds fragment → header → object with real
dependency tracking. There is deliberately **no** fallback when the
assembler is absent: the build fails with an actionable message rather
than producing environment-dependent content. The source is gas syntax
in `.altmacro` mode; two port hazards are fenced in the macros —
list-entry offsets use `+` not `|` (gas silently mis-folds a masked
forward difference OR'd with a constant), and strings use
`.ascii`/`.asciz` (gas's `dc.b` silently drops string operands).

## 3. Behaviour

### 3.1 Three 68K correctness rules

Three non-obvious hazards, handled in the shared driver and worth calling
out because they are easy to reintroduce:

- The saved `_SwapMMUMode` state is kept in a **register (D7)**, never in the
  driver's private storage. The card's registers live above the 1 MB minor
  slot space, so the driver enters 32-bit addressing to touch them; a VBL
  interrupt that fires inside such a window swaps modes too, and a shared
  memory slot would be clobbered — leaving the machine stuck in 32-bit mode.
- Every RAM pointer dereferenced inside a 32-bit window is first passed
  through `_StripAddress`. On a 24-bit machine a Memory Manager master
  pointer carries flag bits in its high byte; those bits address nothing once
  the CPU is in 32-bit mode, so an unstripped pointer reads garbage.
- The `DRVR` header carries a **version word** after its name, as every driver
  does, because ROMs and Systems replace old ones. The Macintosh II Video
  Card's must be 0, as in Apple's ROM: the Power Macintosh 6100/7100/8100 ROM
  puts its own driver in place of a version 0 driver for that card (DrHW 1),
  and with any other version its `sGetDriver` goes on with a stale spBlock
  pointer and overwrites master pointers of the system heap. System 7
  replaces a `.Display_Video_Apple_TFB` older than version 5 as well, on every
  machine, and carries over the mode, the page, the queue element, the gamma
  table and the gray flag from the old driver's private storage. So the first
  22 bytes of that storage are laid out as in Apple's driver (`gsvrom_equ.i`),
  and this card's driver keeps a gamma table in Apple's complemented form for
  it (`GS_TFB_TAKEOVER`). The other cards' drivers declare version $0100,
  which is newer than any the ROMs and Systems we have looked at replace.

### 3.2 How the emulator uses it

Each card that consumes a declaration ROM is **one card kind with two ROMs**:
Apple's, loaded from a dump, and this generated one, its **substitute ROM**
(`nubus_card_kind_t.substitute`). Both drive the *same* emulated hardware
model; only the declaration ROM differs:

| Card kind | Personality | Substitute ROM's monitors |
|---|---|---|
| `mdc_8_24` | JMFB | 4 monitors × 1/2/4/8 bpp; identity gamma |
| `display_card_24ac` | Boogie | 3 multisync monitors; extended-sense probe; 1/4/8/16/32 bpp |
| `824gc` | MDCGC | every monitor and raster of Apple's ROM, at its depths (the card's own table); extended-sense probe; the GC accelerator |
| `mac_ii_video_card` | TOBY | its one 13″ RGB at 1/2/4/8 bpp (a 1024-pixel line at every depth, the page base at `$20` as in Apple's ROM) |
| `builtin_se30_video` | SE30 | the built-in 9″ screen |

Which ROM a card runs is decided once, as the bus seats it
(`nubus_entry_substitute`): the substitute when the slot asks for it
(`rom=substitute` in a `slots=` entry), when it has a custom geometry, or
when Apple's ROM is not offered; Apple's otherwise. The seat records the
choice (`slot_opts_t.substitute`), the card's name says it ("Macintosh
Display Card 24AC (substitute ROM)"), and `machine.nubus.slot[N].card.substitute`
reads it. The bus then seats the ROM itself, before `card_init`
(`declrom_seat`, for a kind with a `declrom_bus_size`): it allocates
`card->declrom`, calls `gsvrom_generate` with the kind's `gsvrom`
personality and monitors (`substitute_monitors`, or the slot's custom list
from `substitute_monitors_for`) and installs the image directly
(`declrom_install_builtin`) rather than consulting the offer registry -- or
loads Apple's, refusing the slot when that fails, except where the kind
falls back to the substitute (`declrom_falls_back`, the SE/30's built-in
video). The card only reads `card->declrom`; the bus frees it. The finished image is laid out exactly like a
file-backed chip — tail-placed at the top of the card's declaration-ROM
window per its `byteLanes` byte — and the card names it path-lessly, as
`builtin:<card id>` (`machine.nubus.slot[N].card.declrom.path`, with its CRC
in `.crc`). Generation is deterministic within one emulator build, so a
checkpoint carries no image for it: the card's block holds Apple's chip, or
nothing for the substitute, which a restore regenerates from the seat the
saved description carries (card, mode, custom geometry); the CRC is informational,
since it varies with the mode set and with the binutils version that
assembled the fragments.

Selection and identification:

- `catalog.profile` reports a card whose ROM is not offered as status
  `substitute` (it boots with this ROM); the dialog says so and offers the
  upload.
- A card with a substitute ROM is listed once per ROM: "<card> (real video ROM)", the card's own id, only while Apple's
  ROM is offered; and "<card> (generic video ROM)", id `<card>_generic`,
  `variant_of` the card, status `ok`, no `rom` (it needs no file), with the
  substitute's own monitors and modes, always. A document naming the generic
  entry seats the card with `rom=substitute`. The default document seats the
  real entry when its ROM is offered, else the generic one; a document naming
  the real entry without its ROM is read as the generic one (the fallback
  older documents, links and checkpoints rely on). The SE/30's built-in video
  is not a slot card: its choice is the machine option `video_rom` (`real`,
  offered and the default only while its ROM is, or `generic`), listed on
  every model whose built-in video pseudo-slot card has a substitute ROM.
- `custom=WxHxD` in a slot entry (`custom_mode=` for the first socket; the
  8•24 today) boots the card's default monitor at a user-chosen resolution
  on the substitute ROM: the generated records carry a video sResource at
  that geometry and the HLE displays it. The spec is validated at boot
  (well-formed `WxHxD`, supported depth, width a multiple of 32,
  `rowBytes < $4000`) and against the card's framebuffer window
  (`custom_mode_fits`). Modes larger than the 1 MB minor window need the QD32
  re-open path (see gaps) and are rejected.
- `catalog.vroms.identify` recognises a dumped copy of one of these generated images
  **structurally** — a right-sized image whose board sResource carries the
  `granny-smith` VendorId, keyed to its card by its BoardId. A generated
  image has no fixed CRC to match.

## 4. Object-model / shell surface

- `machine.nubus.slot[N].card.substitute` reads whether the seat runs the
  substitute ROM.
- `machine.nubus.slot[N].card.declrom.path` is `builtin:<card id>` for a
  substitute, and `.crc` its CRC (informational: it varies with the mode set
  and the assembler version).
- A slot entry's `rom=substitute` and `custom=WxHxD` (`custom_mode=` for
  the first socket) choose the substitute and its geometry; the SE/30's
  `video_rom` machine option does the same for its built-in video.
- `catalog.profile` and `catalog.vroms.identify` report the substitute as
  §3.2 describes.

## 5. Checkpointing

A checkpoint carries no image for a substitute ROM: generation is
deterministic within one build, so the card's block holds Apple's chip, or
nothing for the substitute, and a load regenerates it from the seat the
saved description carries (card, mode, custom geometry).

## 6. Testing

- `iicx-gsvrom` — a row suite covering the personalities on the generated
  vROM: `gsvrom-sweep` (the 10-cell JMFB sweep — 13" RGB at 1/2/4/8 bpp, 12"
  RGB, 15" portrait, 21" two-page — each a `slots="9=mdc_8_24,rom=substitute,mode=…"`
  entry, a re-run of `iicx-video-modes` against the substitute ROM), `gsvrom-24ac` (the Boogie
  personality at 640×480×8 and 832×624×8), `gsvrom-824gc` (the MDCGC
  personality's accelerator bring-up ladder: attach → boot → arm → gc-on,
  and the Finder it draws),
  and `gsvrom-custom-mode` (the JMFB personality booting at a `custom=`
  resolution (800×600×8) that fits the minor window).
- `iicx-24ac-direct-depths` — the 24AC at Millions and Thousands from Monitors,
  and a restart at Thousands, on Apple's ROM and on the substitute.
- `iicx-824gc-monitors` — every monitor of the 8•24 GC on Apple's ROM and on
  the substitute: raster, chosen sResource and its depths, the Finder, and a
  monitor change between boots.  `iicx-824gc-depth-switch` and
  `iicx-824gc-restart` run on both ROMs too.
- `suite-se30` row `se30-701-gsvrom` — the SE30 personality booting to the
  Finder on the substitute ROM, and the cursor following a mouse move.  The
  SE30 personality has no card registers, but its VBL ops are real: the
  built-in video's vertical-sync interrupt is a slot-$E request gated by
  VIA1 PB6 (vSyncEnA, active low), and the Mac II-family ROM moves the cursor
  from the main screen's slot VBL task.  `VblEnable` drives PB6 low,
  `VblDisable` high, `VblAck` pulses it; page switching touches only PA6.
- `suite-macii` rows `macii-generic-71-hd` and `macii-v1-generic-608-fd` —
  the TOBY personality booting System 7.1 and 6.0.8 (on the v1 ROM, which
  scans the slots through their 24-bit windows) to the Finder, matched
  against the goldens of the rows on Apple's ROM.  Apple's ROM declares no
  `sRsrcFlags`, and neither does this one (only `fOpenAtStart`).
- `boot-vrom-unoffered`, `checkpoint-card-roms` — a card with no ROM offered
  boots its substitute (a Macintosh II's factory card included: a link boot
  in a fresh browser has a screen); a checkpoint restores the ROM it carries.

A host-side unit suite (`tests/unit/suites/declrom`) generates every
personality's image without booting a guest and checks its structure
(directory walk, ascending ids, no zero offsets, verbatim fragment
splicing), identity (BoardId, vendor string, sResource names), and
regeneration determinism.

## 7. Known debts

- **SE30 personality** has no card registers to model: one fixed 1-bpp mode,
  two pages switched by VIA1 PA6, and the slot-$E vSync interrupt gated by
  VIA1 PB6 (see the `se30-701-gsvrom` row above).  Its sense, depth and CLUT
  ops are no-ops by design.

- **Extended resolutions** (e.g. 3440×1440 at 8 bpp) are not
  offered: under stock System 7 every supported machine runs in 24-bit
  Memory Manager mode, so a framebuffer larger than the 1 MB minor slot
  window is only reachable through a 32-bit-addressed sResource family, which
  a `SecondaryInit` moves the screen to once 32-Bit QuickDraw is there. Only
  the 24AC's and the 8•24 GC's personalities have one (`gsvrom_sinit.s`).
- **Custom resolutions on other cards.** A custom geometry is wired for the
  8•24's substitute ROM (JMFB); the other cards take none, and a boot
  document that gives one is rejected (their kinds have no
  `custom_mode_fits`).
- **8•24 GC gamma and names.** The substitute declares no gamma directory and
  no names for the encoders' rasters (`sRsrcVidNames`), and, as on
  the genuine ROM, the model leaves out their convolution
  ([display_card_824gc.md](nubus/cards/display_card_824gc.md) §7).

## 8. See also

- [declaration-rom.md](../../../reference/hardware/nubus/declaration-rom.md) — the declaration-ROM byte layout and Slot
  Manager contract this firmware implements.
- `src/core/peripherals/nubus/vrom68k/` — the 68K fragment sources and
  `vrom68k.mk` (assembled by the core build; no separate toolchain).
