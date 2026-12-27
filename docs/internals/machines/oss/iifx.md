# Macintosh IIfx (`src/machines/oss/iifx.c`)

Modelling notes for the IIfx SCSI DMA path. The chip is
[reference scsi-dma.md](../../../reference/machines/iifx/scsi-dma.md); the machine is
[reference iifx.md](../../../reference/machines/iifx/iifx.md).

The SCSI DMA wrapper is a device of its own, `machine.scsi_dma`
(`src/machines/oss/iifx_scsi_dma.c`): a register port the IIfx's I/O island
decodes (the register is the offset in the `$50F08000` window), the 5380's
/IRQ and DRQ lines as its inputs, and a gated /INT output the board routes
to OSS source 9.  The board file keeps the FMC, the OSS-extension registers
and the RPU probe.

## What the SCSI DMA model must expose

To support the path above end-to-end, an IIfx emulator has to
expose:

- The polled aperture at `$50F0_A000` with the standard 5380
  semantics (selection, arbitration, command/data/status phases,
  ICR/MR/TCR/CSR/BSR/IDR/ODR).
- The pseudo-DMA read/write apertures at `$50F0_C000` / `$50F0_D000`
  that pull bytes through the 5380's data path one at a time. This
  is enough to run the legacy `FastRead` paths used by ROM-resident
  drivers and by every Mac OS version through 7.6.1 when the wrapper
  is bypassed.
- The DMA-wrapper register file at `$50F0_8080..$50F0_81FF` (DCTRL,
  DCNT, DADDR, DTIME, TEST), including the 5380 passthrough for
  offsets `$00..$7F` so the SCSI Mgr can address the chip through
  the wrapper window too.
- A wrapper-side bus-master DMA engine ([reference scsi-dma.md](../../../reference/machines/iifx/scsi-dma.md) §3) triggered by a write to
  `sIDMArx` (`$70`, data-in) or `sDMAtx` (`$50`, data-out) when
  `DCTRL.DMAEN` is set: it moves `sDCNT` bytes between the 5380 and RAM
  at the **physical** address in `$100`, **auto-increments** the internal
  address counter, leaves `sDCNT` zero and `DMAEN` cleared on success, and
  asserts OSS source 9 if `INTREN` is set. It must drive the **physical**
  memory bus (the address is already physical — no CPU MMU), reload the
  `$140` watchdog on activity (→ `TIMEP` on stall), and set `DMABERR` on a
  faulting access.
- The scatter-gather re-arm behaviour of the scatter-gather re-arm — keep `/REQ` asserted while
  the inbound buffer is non-empty (so a multi-segment read re-arms each
  scattered page), don't force-complete a data-out command on a
  mid-transfer segment EOP (so a multi-segment write re-arms each scattered
  source page), and let the engine's first data-out byte supersede the
  iHSKEN primer. Without these, A/UX delivers only the first page of a
  scattered transfer (read) or writes shifted/garbage data (write).
- Routing of the 5380's `/IRQ` line into OSS source 9 (not VIA2,
  which the IIfx doesn't even have a software-visible second copy
  of).

Despite a widespread belief that shipping Mac OS never used the wrapper's
true DMA mode, Mac OS 7's universal SCSI Manager calls `FastReadOSS` (and
the symmetric `FastWriteOSS`) on every machine that reports
`sSCSIDMAExists`, so a working IIfx emulator must service `sIDMArx` /
`sDMAtx` writes accordingly.

A/UX drives the wrapper hardest: it uses the bus-master engine for **both**
directions and for **scattered** multi-page transfers — not via a hardware
descriptor list but by re-arming the engine per page (the scatter-gather re-arm), leaning on the
auto-incrementing internal address counter ([reference scsi-dma.md](../../../reference/machines/iifx/scsi-dma.md) §3) to continue across
segments. The write direction (`sDMAtx`) is symmetric to the read
direction (`sIDMArx`) but, as the re-arm rules require, is **not** a trivial mirror: the
per-segment re-arm and the iHSKEN-primer interaction were where the real
modelling bugs lived. See "Modelling history and pitfalls" below.

## Modelling history and pitfalls

The IIfx SCSI DMA path was the single hardest part of the A/UX bring-up.
The durable lessons:

- **Apple disabled bus-master SCSI DMA under Mac OS on the IIfx** (it was
  reported to corrupt disks). Mac OS therefore drives the chip in
  pseudo-DMA / iHSKEN mode, while **A/UX is the only shipping OS that uses
  the bus-master engine** — including for writes. The two OSes exercise
  *different* paths through the same chip, and both must keep working: a
  change made for A/UX (e.g. the iHSKEN-primer rule) must not regress
  the Mac OS pseudo-DMA path.
- **The address is physical; pump the physical bus, not the CPU MMU.**
  A/UX hands the engine a `realvtop` physical address.
- **The "kernel-credit shim" was a dead end — now removed.** While the
  write path was mis-modelled, the model carried a workaround that decoded
  the SCSI CDB's LBA (which the real 343S0064-A engine cannot see) to
  "credit" overlapping re-issued reads/writes. It papered over the missing
  per-segment re-arm (the scatter-gather re-arm) and *caused* the on-disk corruption it appeared
  to fix. Once the three re-arm rules were in place the shim was verified inert
  (zero credits across a full boot) and **removed**. The general
  lesson: when a load-bearing workaround has to read guest state the
  hardware can't, the real bug is elsewhere — fix that and the workaround
  drops out cleanly.
- **Breakpoints perturb this path.** The SCSI FSM is cycle-timing
  sensitive; a breakpoint or logpoint forces single-step and shifts IRQ
  timing enough to move (or hide) the failure. Use no-breakpoint,
  event-gated diagnostics (`GS_*` env gates) for SCSI-DMA bugs, and a fresh
  disk-image copy per run — a buggy write persists corruption into the
  image.
- **Read and write are mirror-symmetric *bugs* too.** The read "deliver
  only segment 1" defect and the write "shift / wrong-source" defect were
  the same missing per-segment re-arm seen from both directions; fixing one
  without the other still corrupts.

