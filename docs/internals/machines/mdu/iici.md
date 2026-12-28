# Macintosh IIci

The **Macintosh IIci** (25 MHz 68030, September 1989) is the first
of the RBV/MDU-class colour Macs. Granny Smith models it in
[src/machines/mdu/iici.c](../../../../src/machines/mdu/iici.c) /
[iici_internal.h](../../../../src/machines/mdu/iici_internal.h).
Hardware reference: [iici.md](../../../reference/machines/mdu/iici.md)
(identity §1, deltas §2, per-subsystem wiring §3 — video §3.3, the RBV §3.4,
the NuBus sockets §4.1).

## 1. Profile

Architecturally the IIci is **"the IIcx with VIA2 replaced by the RBV
chip and built-in video scanned out of main RAM."** It shares the IIcx's 68030 + integrated PMMU, the
ASC / SCC / SWIM / NCR 5380 peripheral set, the classic VIA1-based ADB +
RTC path, and the same canonical I/O addresses — so the implementation is
the IIcx dispatcher with three changes.

**Construction.**

The device run after VIA1 -- ADB on the VIA1 transceiver, the 5380 (its
IRQ/DRQ into the RBV flags), the ASC (its interrupt into `RvSndIRQ`), SWIM,
then the RBV under the board -- is `rbv_board.c`'s, which the IIsi (with
Egret) and the V8 family (with Egret or Cuda) build through as well.  The
board object (`machine.board`, `mdu_state_t`) holds the MDU's own state --
the overlay and the I/O island -- and its peers, which the family's
construct and connect name; `iici_memory_layout` is the IIci's address
decode (its two RAM banks), and `mdu_connect` binds the island's chips and
adds the RBV's soft power-off and its depth and blank outputs to the
built-in video card.  The machine-ID strap is VIA1's parameter.  The I/O island is
`mdu_io_ranges_tbl` (`runtime/mdu_io.c`), whose rows `mdu_io.h` exposes as macros
for the V8 family's Sonora island.

## 2. Deltas from the family model

**What differs from the IIcx.**

| Aspect | IIcx | IIci |
|--------|------|------|
| 2nd VIA | VIA2 @ `$50F02000` | **RBV** @ `$50F26000` (see [docs/internals/machines/mdu/rbv.md](rbv.md)) |
| Video | NuBus Display Card 8•24 (slot $9) | **Built-in RBV video**, frame buffer at the bottom of Bank A (screen base `$FBB08000` → physical 0) |
| VDAC | (on the card) | Bt478 @ `$50F24000` |
| CPU clock | 15.6672 MHz | 25.0 MHz |
| ROM base | `$40000000` (256 KB universal) | `$40800000` (512 KB dedicated, checksum `0x368CADFE`); the image repeats through the whole `$40000000`-`$4FFFFFFF` ROM space, and A/UX reads the ROM header at `$40000040` |
| SCSI IRQ | via VIA2 | via the RBV (the 5380's IRQ line, `ncr5380_irq_line` → `RvSCSIRQ`) |
| Soft power-off | VIA2 PB2 | RBV `RvPowerOff` (`RvDataB` bit 2) |
| VIAs | 2 | 1 |

Everything else (SCSI pseudo-DMA, ASC, SWIM, SCC, ADB/RTC on VIA1, the
Mode-24 NuBus slot aliasing) matches the IIcx.

**I/O island map (`$50F0xxxx`).**

The MDU decoder places I/O at the same addresses as the IIcx GLUE; the
dispatcher uses a `$3FFFF` mirror mask (wider than the IIcx's `$1FFFF`)
so RBV/VDAC decode distinctly from the SCSI windows:

| Device | Offset | Notes |
|--------|--------|-------|
| VIA1 | `$00000` | ADB + RTC (classic path, no Egret) |
| SCC | `$04000` | |
| SCSI pseudo-DMA / regs / blind | `$06000` / `$10000` / `$12000` | NCR 5380 |
| ASC | `$14000` | |
| SWIM | `$16000` | |
| VDAC | `$24000` | Bt478 RAMDAC (CLUT) |
| RBV | `$26000` | combined video / IRQ / control register file |

VIA2 (`$02000`) is *not* present — the RBV supersedes it.

**Built-in video.**

The IIci's built-in video is presented as a NuBus pseudo-card
([builtin_rbv_video.c](../../../../src/machines/mdu/builtin_rbv_video.c))
seated at the internal NuBus slot `$B` — the slot whose address space
holds the framebuffer. Unlike the SE/30's slot-$E framebuffer it has no
declaration ROM: the boot ROM drives the video from the hard-coded
`VideoInfoMDU` record.

- The frame buffer is main RAM: the RBV scans out the bottom of Bank A,
  physical `$0`. The ROM keeps those 320 KB out of the logical RAM map (its
  level-A descriptor `$00050019` starts logical 0 at physical `$50000`) and
  its tables map the screen base `$FBB08000`, and `$00B08000` in 24-bit
  mode, to physical 0. A/UX builds its own tables to the same layout. The
  card is pointed at Bank A when it is built (the slot's `fb_in_ram`), so every
  path to the screen lands where the renderer reads — the same model as the
  IIsi. There is no private VRAM and no host region at `$FBB00000`.
- The machine does not preset TT1. Reset leaves TT0/TT1 disabled and this
  ROM never loads them, so the ROM's tables govern slot space (as on every
  II-family machine); an identity TT1 for `$F0`–`$FF` would send supervisor screen
  writes past Bank A.
- The default monitor sense is `6` (binary 110 = 13" RGB) → 640×480, at
  1/2/4/8 bpp selected via `RvMonP`; the 15" Portrait (sense `1`) gives
  640×870, and any other code halts video — see [rbv.md](rbv.md),
  "Monitor sense". The CLUT is programmed through the VDAC and surfaces
  via `display.clut`.  The VDAC's palette ports are the shared RAMDAC
  sequencer (`display_ramdac.h`): latched R, G, B stored on blue, and runs in
  either direction advance the one index after blue.
- The slot-0 video VBL interrupt (`RvIRQ0`) is asserted once per frame
  in the card's `on_vbl`, at the decoded monitor's refresh (66.67 Hz on the
  13" RGB, 75 Hz on the Portrait; the card's own frame event, separate from
  the 60.15 Hz VIA1 tick); the boot ROM polls `RvSInt` bit 6 for it during
  video init.
- v1 models the framebuffer pointer + depth/CLUT only — the RBV's
  cycle-stealing DMA-from-RAM (and the associated "RAM bandwidth tax")
  is not modelled.

**Interrupt routing.**

The board routes sources to 68030 IPL the same way as the IIcx, with the
RBV at level 2 in place of VIA2 (`rbv_board.c` connects the RBV's combined
interrupt through `m68k_board_via2_irq`):

```
NMI  -> IPL 7
SCC  -> IPL 4
RBV  -> IPL 2     (combined slot / SCSI / sound interrupt)
VIA1 -> IPL 1
```

## 3. Testing

The IIci boots stock System 7.0.1 from floppy, and 7.1, 7.5 and 7.6 from
hard disk, to a working Finder desktop. The rows `iici-701-fd`,
`iici-71-hd`, `iici-75-hd` and `iici-76-hd` of
[tests/integration/suite-iici](../../../../tests/integration/suite-iici/test.lua)
boot each and pixel-match the desktop.

Not modelled: the Parity Generator chip of special-order boards and the 32 KB L2
cache card. The three NuBus sockets `$C/$D/$E` are declared and
seat cards (the `iici-24ac-dual` row boots a dual-display desktop with a
24AC in socket $C).

## 4. See also

- [docs/internals/machines/mdu/rbv.md](rbv.md) — the RBV chip.
- [iisi.md](iisi.md) — the IIsi, on the same board code
- [src/machines/glue/iicx.c](../../../../src/machines/glue/iicx.c) — the IIcx, the closest relative
