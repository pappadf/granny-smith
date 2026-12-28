# PDM family — Power Macintosh 6100/7100/8100 and Workgroup Server 9150

`src/machines/pdm/` implements the first-generation Power Macintosh
platform ("PDM"): the first machines whose main CPU is the PowerPC 601
(`src/core/cpu/ppc/`, docs/internals/core/cpu/ppc.md).  `config_t.cpu` is NULL on
these machines — the classic 68k world (Toolbox, drivers, the 68LC040
emulator) exists only as bytes in the 4 MB ROM that the 601 executes.

Models (five profiles): `pm6100` (6100/60, 60 MHz), `pm7100` (7100/66,
66 MHz), `pm8100` (8100/80, 80 MHz), all 2:1 bus; and the Workgroup Server
9150 pair `wgs9150` (80 MHz, 2:1) and `wgs9150_120` (120 MHz, 3:1), each on
its own ROM (wgs9150.md).  The three Power Macintosh models share the
1994-03 ROM (stored
checksum `9FEB69B3`, covering the image's 3 MB 68k half — the trailing
megabyte holds the PPC exception tables, HWInit, the nanokernel, and the
68k-emulator code/dispatch tables).

Sources: Apple, *Power Macintosh Computers* Developer Note (1994); the
Power Macintosh 8100 schematic set; the MPC601 User's Manual; the shipping
ROM itself, whose hardware-init sequence is the primary behavioral oracle.
Hardware reference: [pdm.md](../../../reference/machines/pdm/pdm.md)
(family), [pm6100.md](../../../reference/machines/pdm/pm6100.md) /
[pm7100.md](../../../reference/machines/pdm/pm7100.md) /
[pm8100.md](../../../reference/machines/pdm/pm8100.md) (machines) and the
device pages they link, cited by section below.

## 1. Responsibilities & design

(Reference: [pdm.md](../../../reference/machines/pdm/pdm.md) §2.1 for the
one-board layout, §4 for the device roster.)

Two Apple ASICs around Tier-1 silicon:

- **HMC** (`hmc.c`) — memory controller: one 35-bit bit-serial config
  register, the RAM bank windows with probe/alias/relocation semantics,
  the machine-ID register at `$5FFFFFFC`, and the wait-state timing model
  HWInit's bus-ratio measurement depends on.  See `hmc.md`.
- **AMIC** (`amic.c`) — the I/O controller: all `$50Fxxxxx` decode, a
  pseudo-VIA1 (a real 6522 core instance at stride `$200`), the
  pseudo-VIA2/RBV-style slot+device interrupt bank, the top-level
  interrupt control register driving the 601's single level-sensitive INT
  line, the DMA-engine register file, and the VBL raster.  See `amic.md`.

Behind AMIC's decode, these datapaths have their own modules:

- **AWACS + sound engine** (`awacs.c`) — the codec command port and the
  double-buffered output DMA engine, rendering into the shared host audio
  stream.  See `awacs.md`.
- **Onboard video** (`ariel.c`) — the Sonora-model control registers, the
  Ariel II CLUT/DAC, and the scanout of the framebuffer that lives at
  physical DRAM 0.  See `video.md`.
- **SWIM III + the floppy** (`swim3.c`, `swim3_xfer.c`) — the third-
  generation Sony controller at `$50F16000`, the Sony drive-register
  sense/strobe protocol, and the sector transfer engine behind the AMIC
  floppy DMA channel: MFM and GCR reads and writes, whole-track format,
  and raw capture, against the one internal manual-inject SuperDrive every
  model in the family has.  See `swim3.md`.
- **BART** (`bart.c`) — the NuBus '90 bridge on the 7100 and 8100: the
  `$F0000000` register file, the slot and super-slot windows for the three
  connectors `$B`/`$C`/`$D`, and the recoverable faults an empty slot
  answers a Slot Manager probe with.  The 6100's bridge ships on an
  optional PDS adapter that is not modeled, so that machine presents no
  bridge at all and the ROM's probe finds that out.  See `bart.md`.

Reused models: the behavioral **Cuda** (`core/peripherals/cuda.c`, the same
341S0788 firmware 2.37 part) on the pseudo-VIA1 shift-register transport;
the Tier-1 **6522** core; the shared **NuBus** slots and card models
(`core/peripherals/nubus/`) behind BART; the shared **floppy**
module (`core/peripherals/floppy.c`) for the drive and its media.

## 2. Key types & files

| File | Holds |
|---|---|
| `pdm.c` / `pdm.h` | the board object, the memory layout (`pdm_memory_layout`), the `ppc_family_t` descriptor (`pdm_family`: `pdm_core_opts`, `pdm_emit_board`, `pdm_connect`, `pdm_take_core`), the clock-calibration hold |
| `pm6100.c`, `pm7100.c`, `pm8100.c`, `wgs9150.c` | the profiles and board descriptors ([pm6100.md](pm6100.md), [pm7100.md](pm7100.md), [pm8100.md](pm8100.md), [wgs9150.md](wgs9150.md)) |
| `hmc.c`, `amic.c`, `awacs.c`, `bart.c`, `swim3.c`, `ariel.c` (`runtime/`) | the chips ([hmc.md](hmc.md), [amic.md](amic.md), [awacs.md](awacs.md), [bart.md](bart.md), [swim3.md](swim3.md), [video.md](video.md)) |
| `../ppc/ppc_build.c` | the PowerPC core spine the PDM, TNT and Gossamer families share |

## 3. Behaviour/algorithms

### 3.1 Memory map

(Reference: [pdm.md](../../../reference/machines/pdm/pdm.md) §3.1 for the
physical map, §3.2 for the DRAM bank windows, §3.5 for the slot windows.)

| Range | Contents |
|---|---|
| `$00000000-$3FFFFFFF` | DRAM bank windows (HMC-owned; layout per model + config) |
| `$40000000-$4FFFFFFF` | the 4 MB ROM repeating every 4 MB (HWInit self-rebases to the `$40300000` alias; the OS view is `$40800000`) |
| `$50F00000-$50F4FFFF` | AMIC-decoded I/O island (+ the HMC serial port at `$50F40000`) |
| `$5FFFF000` page | machine-ID register (`$5FFFFFFC`) |
| `$B0000000-$DFFFFFFF` | NuBus super slot space `$B`–`$D`, 256 MB per slot (BART; 7100/8100; `$A` too on the 9150) |
| `$F0000000` page | BART register file (7100/8100); a read faults on a 6100, which is how the ROM learns it has no bridge |
| `$FB000000-$FEFFFFFF` | NuBus standard slot space `$B`..`$E`, 16 MB each (BART); the three connectors are `$B`/`$C`/`$D`; `$E` is the PDS video pseudo-slot, decoded but not a connector |
| everything else in `$60000000-$FEFFFFFF` | decoded by nobody — reads `$FF` (AMIC's error here is the unrecoverable 40 µs kind, which no ROM path exercises) |
| `$FF000000-$FFFFFFFF` | ROM alias (reset vector fetch at `$FFF00100`) |

An address a BART window claims but no seated card answers takes a
*recoverable* transfer error: the 601 seam delivers a machine check, and
the nanokernel reflects it into the 68k emulator as an ordinary bus error
— which is exactly what the Slot Manager's declaration-ROM probe catches
to record an empty slot.  See `bart.md`.

### 3.2 Timing model

(Reference: [pdm.md](../../../reference/machines/pdm/pdm.md) §2.2 for the
CPU:bus ratio, §5.4 for the clock tree and the 60.15 Hz VIA tick.)

CPI is 1.0 (with 601 branch folding in the core), which makes HWInit's
DEC-timed measurement loops land exactly: measured CPU clock snaps to the
profile frequency and the bus-ratio measurement computes 2 — the values
the ROM stores into NKProcessorInfo and uses to pick the Gestalt box
class.  The 60.15 Hz tick drives VIA1 CA1; VIA timers run on the
exact-rational 783.36 kHz scaling (`via_set_exact_clock`), so
guest-measured timer rates are exactly φ2-equivalent.

That only holds at the authentic speed: below 1× the pacing governor
raises the effective CPI and the loop measures a slower CPU (an 8100/80
at 0.25× read 20 MHz, box flag 55, an unknown model). The measurement runs
about 11.0 M instructions after reset, inside the governor's start at the
floor, so the board holds the governor at 1× or faster for the first 16 M
instructions after power-on and after every reset
(`scheduler_hold_authentic_speed`, `PDM_CLOCK_CALIBRATION_INSTR` in
`pdm.c`; the scheduler doc's governor section).

## 4. Object-model / shell surface

`machine.board` (the PDM board), with `board.amic`, the HMC, BART and the video as its children; the 7100 and 8100's NuBus slots are `machine.nubus`.

## 5. Checkpointing

Each chip saves its own block; see the chip pages.

## 6. Testing

`tests/integration/pdm-rom-ladder`
boots the ROM headless and asserts every marker of its ladder up to
**L20**: HWInit end-to-end, kernel entry, the nanokernel's HTAB and
translation set-up, the 68k emulator dispatching the
Start Manager through Cuda/PRAM init and video init, the boot chime
matched sample-exactly against a golden WAV, and the gray desktop matched
as a screen golden — parking at the SCSI-scan wall.

Beyond it, `tests/integration/suite-pdm` boots System 7.5 from SCSI to
the Finder desktop on all three models, and covers the NuBus bridge: a
Macintosh Display Card 24AC in slot `$C` of an 8100 (enumerated, driven, and
carried as a second screen), the empty-socket fault contract, and a
save/restore round trip with a card seated — plus the SWIM3 floppy rows
(mount, GCR-800K media, write/eject, format).

## 7. Known debts

- The MACE Ethernet is declared in AMIC's decode with nothing behind it, and AMIC's Ethernet DMA is a set of latches; networking needs that engine modelled.
- The 6100's PDS NuBus adapter is not modelled.

## 8. See also

- [tnt.md](../tnt/tnt.md) — the next PowerPC family
- [core/cpu/ppc.md](../../core/cpu/ppc.md)
