# AMIC — the PDM I/O controller

`src/machines/pdm/amic.c`.  AMIC implements essentially all PDM I/O
logic: the whole classic-Mac interrupt model, a 10-channel DMA engine, the
AWACS sound engine, built-in video timing, and all `$50Fxxxxx` address
decode.  Sources: Apple, *Power Macintosh Computers* Developer Note (1994)
Fig 2-2 and pp. 15–23, the 8100 schematics, and the shipping ROM's
hardware-init writes.  Hardware reference:
[amic.md](../../../reference/machines/pdm/amic.md), cited by section
below.  The sound block dispatches to `awacs.c` (`awacs.md`), video
control and the Ariel CLUT to `ariel.c` (`video.md`); of the remaining DMA
datapaths the SCSI (Curio/53CF96) channels, the floppy channel, the
SCC serial engines and the Ethernet DMA (`amic_enet.c`) below are modelled.

## 1. Responsibilities & design

AMIC is the PDM's whole I/O side: the `$50Fxxxxx` decode, a pseudo-VIA1 (a real 6522 at stride `$200`), the pseudo-VIA2 slot and device interrupt bank, the interrupt control register that drives the 601's one level-sensitive INT line, the DMA register file and the VBL raster. The sound, video and floppy datapaths behind it have their own modules.

## 2. Key types & files

| Name | What it is |
|---|---|
| `amic.c` | the decode, the interrupt model, the DMA register file, the SCC DMA engines, the Ethernet's pacing, MACE cell and ID PROM |
| `amic_enet.c` | the Ethernet DMA datapath: the receive page ring and the two transmit sets (`amic_enet_t`) |
| `pdm_amic_set_slot_irq` | a NuBus slot's /NMRQ into the slot bank |
| `awacs.c`, `runtime/ariel.c`, `swim3.c` | the datapaths ([awacs.md](awacs.md), [video.md](video.md), [swim3.md](swim3.md)) |

## 3. Behaviour/algorithms

### 3.1 Decode (island offsets from `$50F00000`)

(Reference: [amic.md](../../../reference/machines/pdm/amic.md) §2.1.)

| Offset | Block |
|---|---|
| `+$00000` | pseudo-VIA1 — a real 6522 core instance, register *n* at `n×$200` (IFR `$50F01A00`, IER `$50F01C00`) |
| `+$14000` | sound block ($20 bytes: codec control/status, buffer size, phase, run bits, in/out IRQ status) |
| `+$24000` | Ariel II CLUT/DAC (address/data/control/key; data auto-advances the RGB phase) |
| `+$26000` | pseudo-VIA2 bank: slot IFR `+2`, device IFR `+3`, slot IER `+$12`, device IER `+$13` |
| `+$28000` | video control: mode (`$9F` = blanked at reset), depth, monitor sense, vtest, beam counters |
| `+$2A000` | interrupt control register (ICR) + DMA flag mirrors at `+8`/`+$A` |
| `+$2C000` | diagnostic register — **bit 0 must read 1** or boot detours into the ROM serial monitor |
| `+$31000` | DMA register file (window base, per-channel address/count/control through `+$122xx`) |
| `+$40000` | the HMC serial config port (hmc.md) |

All registers are byte-wide; wider accesses decompose big-endian.  The
decode is a range table (`amic_io_ranges`, one row per block with its
read, peek and write side together) walked by the shared I/O engine,
`machines/runtime/board_io.c`, the one the 68k II families use; offsets
no row claims read 0 and are logged once per 4 KB under the `board`
category.

### 3.2 Interrupt model

(Reference: [amic.md](../../../reference/machines/pdm/amic.md) §2.3 for
the pseudo-VIA banks, §2.4 for the ICR, §3.1 for the CPU interrupt line,
§3.2 for the nanokernel dispatch.)

One level-sensitive wire into the 601 (`ppc_set_ext_irq`), recomputed
after **every** flag/enable write:

- ICR (`$50F2A000`): bits 5..0 are live source levels (NMI, DMA, MACE,
  SCC, pseudo-VIA2, pseudo-VIA1); bit 6 INTMODE; bit 7 the CPUINT latch.
  With INTMODE=1 (the shipping state) the latch is **"interrupt on
  change"**: any CHANGE of the source picture — assertion OR deassertion
  — sets CPUINT; a write with bit 7 set acks it; toggling INTMODE clears
  it.  A source that merely stays asserted does NOT re-latch after the
  ack.  Both halves are load-bearing: assertion-only re-latching would
  livelock the early 68k boot (which runs at IPL 7 with a pending VIA
  source the kernel keeps redelivering), and WITHOUT deassertion latching
  the nanokernel never re-reads the flags, never sees 0, and never clears
  the 68k emulator's posted interrupt level — the emulator then redelivers
  the stale level forever.  The 68k dispatcher's "no source" jump-table
  entry exists precisely for the deassertion-change interrupts.  The
  source summary bits stay live levels, which is where the warning
  "a pure edge model that drops interrupts while masked will hang
  drivers" applies — the 68k handlers loop on the flag registers.
- Pseudo-VIA2 slot IFR reads **active-low** with unused bits high (reset
  `$7F`); slot bits are live card levels (`bit = slot - 9`) — bits 2/3/4 =
  the connectors `$B`/`$C`/`$D`, bit 5 = the PDS video pseudo-slot `$E`
  ([bart.md](bart.md)), driven by each slot's `irq` line
  (`card_slots_connect_irq`) through `pdm_amic_set_slot_irq` (each
  connector's `/NMRQ` runs to an AMIC pin; the bridge only forwards the
  connection — see bart.md); VBL (bit 6) is the only
  software-clearable bit (write `$40`).  The device bank aggregates
  SCSI/FDC/any-slot levels gated by set/clear-convention IERs (writable
  masks: slot = the board's slot lines | VBL, `$7C` or `$7E` with the
  9150's slot `$A`; device `$7B` — bit 6 is the 8100's fast-SCSI-B
  enable).
- **VBL**: a free-running raster event asserts the slot IFR VBL
  flag (drives bit 6 LOW) every frame at the strapped monitor's refresh
  — 66⅔ Hz for the Hi-Res 640×480 (an exact cycle count, freq×3/200, on
  every PDM clock), 75 Hz for the 15" Portrait, 60.15 Hz for the 12" RGB.
  This resolves the polarity question empirically:
  the ROM's `SonoraWaitVSync` clears the flag with a `$40` write and then
  spins until bit 6 **reads 0**, so assertion is active-low — and without
  the raster that spin is exactly where the boot hangs.  The enable bit
  (`SonoraSlotIER` bit 6) gates only the interrupt, never the flag.

- **DMA flag registers**: `+8`/`+$A` are read-only **combinational** mirrors of
  the per-engine flag∧enable bits (the sound engine's `+$14014`/`+$14018`
  for `+$A`, the channel control bytes for `+8`); acks go to the engine's
  own register — the ROM never writes the mirrors — and any set mirror
  bit asserts the ICR's DMA source level
  ([amic.md](../../../reference/machines/pdm/amic.md) §2.4).

### 3.3 Monitor sense

(Reference: [amic.md](../../../reference/machines/pdm/amic.md) §3.9.)

`SonoraVdSenseRg` (`+$28002`) models the three open-collector HDI-45
sense lines with 10 kΩ pull-ups: readback bits 6:4 = wired-AND of the
drive nibble (bit *n* = 0 drives line *n* low; `$07` = tristate) and the
monitor's straps.  The emulated monitor is the **14" AppleColor Hi-Res**
(sense code 6: A,B floating, C grounded), chosen because `HMCMerge`
allocates the framebuffer window only when a monitor senses present
(rung L18) and it is the gray-desktop profile.  The extended-
sense walk over a strap-only monitor yields the non-Multiple-Scan code,
so the ROM falls back to the plain Hi-Res configuration — the real
hardware behaviour for this monitor.  Hi-Res is the default; the monitor
is selectable (video.md).

### 3.4 DMA register file (subset)

(Reference: [amic.md](../../../reference/machines/pdm/amic.md) §2.5, §3.3
for the DMA buffer window.)

The register surface stores and reads back with the documented semantics
(RST self-clears and stops a channel; SCSI keeps DIR and the bus-speed
field — bits 3:2 of `$50F32008` must stick, the ROM's AMIC-revision probe
depends on it; SCSI FLUSH self-clears; RST loads the floppy channel's
address with the full physical address, window base + `$15000`, which the
`.Sony` driver's track-cache pointer is derived from).  The
transfer engines live with their devices — the SCSI DMA pump is the 53C96's
shared bus-master pump (`scsi_53c96_dma_pump`) with the AMIC channel as its
memory side (channel A for the Curio's 53C94, channel B for the 8100's
53CF96; one pump event serves whichever has RUN set), the floppy in its own files, the SCC serial and Ethernet engines below.

### 3.5 SCC serial DMA engines

(Reference: [amic.md](../../../reference/machines/pdm/amic.md) §3.5 for
the channels, §4.4 for the driver sequences.)

Register blocks `$50F32080` / `$50F32090` / `$50F320A0` / `$50F320B0`
(TxA / RxA / TxB / RxB) carry a 32-bit address, a 13-bit count and the
control byte; each channel owns an 8 KB ring inside the DMA window.  The
guest arms a channel by writing RST, the count and RUN, then polls DMAIF
(bit 7) — Mac OS 8.1's SerialDMA HAL and the PDM `.MPP` LocalTalk driver
both use IF with IE clear, so the completion flag, not an interrupt, is
what ends a transfer.

- **Transmit** is one-shot: at terminal count the engine hands the ring's
  bytes to the ESCC write path, flushes the SDLC frame (Tx underrun/EOM)
  and sets IF.  It is delivered after the wire time of `count` bytes —
  35 µs each, one SDLC byte at LocalTalk's 230.4 kb/s.
- **Receive** is the LAP driver's "ReadRest": it reads a frame's 5-byte
  header through the ESCC by hand, then hands the remainder to the engine,
  which drains that many bytes out of the receive FIFO into the ring (the
  trailing CRC stays in the FIFO for the driver to pop) and sets IF.

**Only bytes that have not arrived yet cost wire time.**  The LLAP
transport hands a frame to the ESCC whole and has already paced it onto
the wire (`appletalk.c` holds the next RTS for 35 µs/byte plus the
inter-frame gap), so a receive channel is typically armed with its whole
remainder already sitting in the FIFO; the arm charges wire time only for
the shortfall, and a DMA-burst latency otherwise.  Charging the frame's
wire time a second time stalls the engine for a full frame — and the 8.1
LocalTalk driver polls DMAIF from its `CheckDMA` loop **at IPL 1**, so
each of those stalls is ~20 ms with VIA1 interrupt service starved: `Ticks`
stop, and a Cuda autopoll packet landing inside the blackout desynchronizes
the ADB byte stream and wedges the guest (#124).

### 3.6 Ethernet

(Reference: [amic.md](../../../reference/machines/pdm/amic.md) §3.7 for
the channels, [mace.md](../../../reference/hardware/mace.md) for the chip.)

The MACE in Curio is the shared core (`core/peripherals/mace.c`), a child
of the AMIC (`machine.board.amic.ethernet`): its registers on a `$10`
stride at `$50F0A000` (the whole slot answers), its INTR on ICR source 3
(68k level 3).  The ID PROM at `$50F08000` answers one byte per 16-byte
slot: the station address 02:00:00:09:07:04, each byte bit-reversed, and
bytes 6-7 closing the XOR to `$FF` that `.ENET`'s open checks.  The AAUI
port is cabled to the AppleTalk network's EtherTalk port (`ether_common.h`),
as on the AV and G3 boards; the cable is unplugged before the MACE is freed.

`amic_enet.c` is the DMA between them, unit-tested on its own:

- **Receive**: a ring of 192 pages of 256 bytes at window `+$0000`.  A
  frame (FCS included) goes to the head page + 8, then its status
  `RFS1 RFS0 RFS3 RFS2` to + 0, then the head moves past the frame's pages
  and IF sets — the AMIC4 order, so the driver's early-AMIC workaround is
  not needed.  A frame that would run the head into the tail sets OVRRUN
  and IF and stops the channel; the frame waits in the MACE until the
  driver frees pages and writes `$4A`.  RST stops the channel and clears
  its flags; the head and tail stay (the driver's recovery resets with a
  non-zero tail and carries on).
- **Transmit**: two sets, each a 12-bit count with a fixed 2 KB buffer
  (`+$14000`, `+$14800`).  A set with a non-zero count is loaded; SET0/SET1
  (bits 5/6 of `$50F31C20`) read 1 while their set is empty.  While RUN is
  set the engine hands each loaded set to the MACE's transmit FIFO with an
  EOF, zeroes the count and sets IF — once the MACE takes a frame (Curio's
  one-deep transmit status: the next set waits for the driver's XMTFS
  read).  A read of the control register clears IF (MkLinux acks that way;
  Apple's handler writes `$80`).

The AMIC paces both: a transmit set moves 20 µs after it is armed, and
received frames reach the ring one wire time apart (10 Mb/s plus the
inter-frame gap); the channels' IF & IE are bits 4/5 of the DMA summary
(level 4).

## 4. Object-model / shell surface

`machine.board.amic`, with the interrupt controller's attributes.

## 5. Checkpointing

AMIC's block holds its decode state, the interrupt registers, the DMA register file (the Ethernet channels' registers included) and the SCC engines' state; the pseudo-VIA1 is a 6522 with its own block, the MACE its own (`mace_class`).

## 6. Testing

`pdm-rom-ladder` and `suite-pdm` (every row runs through AMIC's interrupt model and DMA).  The unit suite `amic_enet` drives the Ethernet DMA in front of the real MACE core as the PDM driver does (the loopback self-test frame, the ring's layout, wrap and overrun, the flags, RST, the one-deep transmit status).  `pdm-ethertalk-afp` switches Mac OS 8.1 to EtherTalk and copies a file off the emulated AppleShare server through the ring; `mklinux-boot` checks the Mach kernel brought the interface up.

## 7. Known debts

- The AMIC1-3 receive-head erratum (the head moving before the frame is
  written) is not modelled; the model is an AMIC4.

## 8. See also

- [pdm.md](pdm.md), [bart.md](bart.md)
