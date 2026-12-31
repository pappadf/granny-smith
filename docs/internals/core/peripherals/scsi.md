# SCSI in the Macintosh Family

This document describes the SCSI subsystem at the Macintosh-system level:
how the bus is wired, how pseudo-DMA is implemented on each machine,
and how classic Mac OS and A/UX drive the NCR 5380 so differently that
a single emulator must model both flows correctly.  Chip-internal
register-level details live in [ncr-5380.md](../../../reference/hardware/scsi/ncr-5380.md); SCSI
protocol / command-set details are at the end of this file.

Status of our emulator — the NCR 5380 is modelled on every 68K machine that
carries it:

* **Macintosh Plus** — polled SCSI, `/DTACK`-stalled pseudo-DMA.
* **SE, SE FDHD, Classic** — the same decode as the Plus; the IRQ is wired.
* **Macintosh SE/30** — fully interrupt-driven SCSI via VIA2.
  Both Mac OS ROM driver and A/UX 3.0.1 kernel boot from SCSI in the
  emulator.
* **II family, IIcx, IIci, IIsi** — same wiring as SE/30 (VIA2 or the
  RBV/MDU), identical SCSI driver.
* **IIfx** — the 5380 behind Apple's SCSI DMA wrapper.

Three other controllers drive the same bus model (`src/core/peripherals/scsi_bus.c`): the
NCR 53C96 ([scsi_53c96.md](scsi_53c96.md)), MESH and the 53C8xx SCRIPTS
engine.

The bus names no chip.  Every controller, the 5380 included, registers its
class operations with `scsi_set_controller` (`scsi_controller_ops_t` in
`scsi.h`), and the bus reports wire events through them: a phase change, DATA
OUT and STATUS entered, the bus gone free, a selection time-out, and the
bus-master byte paths (whether the chip is in its DMA mode when a pump takes a
DATA IN byte; the chip's own path for a pumped DATA OUT byte).  Each operation
is optional.  The 5380 is the bus's controller like the others
(`scsi_5380_of(bus)` finds it), and its DRQ-service and status-IRQ events are
its own.

A complete CDB reaches `scsi_run_cmd`, which applies the checks every command
passes (logical unit, pending UNIT ATTENTION, medium present), then dispatches
through one table indexed by operation code: the handler that runs the CDB for
every device type, a CD-ROM's own handler taken first where it has one, and the
handler that finishes the command once its DATA OUT has arrived
(`scsi_command_complete`).  An opcode with no handler for the target's type is
refused with ILLEGAL REQUEST / INVALID OPERATION CODE.

---

## 1. Responsibilities & design

The SCSI model is one bus and many controllers. `scsi_bus.c` owns the wire —
phases, selection, the target and device models, the command dispatch —
and names no chip; each controller (the 5380 here, the 53C96, MESH, the
53C8xx) drives it through the same external-initiator calls and hears it
through its registered operations. A machine therefore differs only in
how its controller is wired: the pseudo-DMA path, the interrupt and DRQ,
and where the CPU waits (§3.2–§3.4). The page also records how classic
Mac OS and A/UX drive the 5380, because the two flows pin different parts
of the model (§3.5, §3.6).

### 1.1 Plus vs. SE/30 vs. A/UX — side-by-side

| Aspect                      | Mac Plus + Mac OS           | SE/30 + Mac OS                      | SE/30 + A/UX                              |
| --------------------------- | --------------------------- | ----------------------------------- | ----------------------------------------- |
| SCSI base                   | `$580000` (24-bit)          | `$50010000` within I/O page         | same as SE/30 + Mac OS                    |
| Pseudo-DMA aliases          | one, `/DTACK`-stalled       | DRQ path `$06000` + blind `$12000`  | blind `$12000`                            |
| IRQ wiring                  | not wired                   | VIA2 CB2                            | VIA2 CB2                                  |
| DRQ wiring                  | drives `/DTACK` glue only   | VIA2 CA2                            | VIA2 CA2                                  |
| Driver posture              | polled, synchronous         | polled, synchronous                 | interrupt-driven, task-based              |
| Data phase                  | pseudo-DMA                  | pseudo-DMA (DRQ path)               | pseudo-DMA (blind)                        |
| Status phase                | ICR/ACK (no DMA)            | ICR/ACK (no DMA)                    | `MR.DMA=1`, pseudo-DMA blind read         |
| Message-in phase            | ICR/ACK                     | ICR/ACK                             | `MR.DMA=1`, pseudo-DMA blind read         |
| Arbitration                 | arbitrates (MR.ARBITRATE)   | arbitrates                          | skipped (non-arbitrated)                  |
| Assumed host ID             | 7                           | 7                                   | 7 (but kernel says `host_id=7` in table)  |
| Surprise CHECK_CONDITION    | phase-mismatch IRQ recovery | same                                | watchdog (`unjam`) path                   |

---

## 2. Key types & files

| File | Holds |
|---|---|
| `src/core/peripherals/scsi.h` | the public API, `scsi_controller_ops_t`, `scsi_set_controller` |
| `src/core/peripherals/scsi_internal.h` | the bus's shared types and the device records |
| `src/core/peripherals/scsi_bus.c` | the bus: phase machine, targets and devices, `scsi_run_cmd` and the opcode table, the hard disk |
| `src/core/peripherals/scsi.c` | the NCR 5380, the bus's checkpoint, the `scsi` and `scsi_device` objects |
| `src/core/peripherals/scsi_msgsession.c` | the message phases |
| `src/core/peripherals/scsi_cdrom.c` | the CD-ROM device ([scsi_cdrom.md](scsi_cdrom.md)) |
| `src/core/peripherals/scsi_53c96.c`, `scsi_mesh.c` | the other controllers ([scsi_53c96.md](scsi_53c96.md)) |

## 3. Behaviour

### 3.1 The SCSI-1 bus

The Macintosh uses a single-ended, asynchronous SCSI-1 bus:

* 8 data lines DB[0..7] + 1 parity line DBP, open-collector / wired-OR.
* 9 control lines: BSY, SEL, C/D, I/O, MSG, REQ, ACK, ATN, RST.
* Apple's external connector is a DB-25; the internal ribbon on
  machines with internal drives is the standard 50-pin IDC header.
* No terminator power is provided by the Plus; later machines supply
  it through a terminator-power diode.
* Bus speed is asynchronous — in practice 1.5–3 MB/s depending on
  cable length and target firmware.

#### 3.1.1 Bus phases

In strict order for a normal transaction:

`BUS FREE → ARBITRATION → SELECTION → {COMMAND → [DATA IN | DATA OUT] →
STATUS → MESSAGE IN} → BUS FREE`

plus two exceptional phases:

* **MESSAGE OUT** — initiator asserts ATN to send a message
  (IDENTIFY, ABORT, BUS DEVICE RESET, queue tags).
* **RESELECTION** — a disconnected target reconnects the initiator.

Each information-transfer phase is a stream of single-byte REQ/ACK
handshakes.  The target drives MSG/C/D/I/O to encode which phase is
active; the initiator's TCR encodes which phase it *expects*.  The
5380 computes **phase match** (BSR.PM) combinationally from these two.

#### 3.1.2 SCSI IDs

IDs 0–7; 7 is highest priority and is reserved for the host on every
Apple Macintosh.  Peripherals default to ID 0 (internal HD) and 3
(CD-ROM); the external DB-25 chain covers 1, 2, 4, 5, 6.

#### 3.1.3 Arbitration vs. non-arbitrated selection

The real bus spec requires every initiator to arbitrate.  Apple's ROM
SCSI Managers do (Plus `$4172C0`, SE/30 `$408268EC`: ODR = ID 7, MR =
ARBITRATE, wait for ICR.AIP).  A/UX's driver skips the arbitrate step and
performs **non-arbitrated selection**: write the target ID to ODR,
assert `ICR.SEL`, `ICR.DATA`, then drop BSY.  The model supports both.  The 5380 is perfectly willing to do this — see
[ncr-5380.md §5.2](../../../reference/hardware/scsi/ncr-5380.md).

---

### 3.2 Host integration — shared mechanism

All 5380-based Macs use a common trick for data transfer: the chip's
**DMA MODE** (`MR.DMA=1`) offloads the REQ/ACK handshake, but the CPU
itself is still responsible for moving each byte between memory and
the chip.  This is commonly called **pseudo-DMA**.

Two different strategies appear across the family:

* **Plus**: a single memory-mapped alias for CDR; bus cycles stall via
  `/DTACK` until the chip is ready.  No IRQ wiring.
* **SE/30 / IIcx**: two aliases (DRQ-synchronised and blind) plus
  SCSI IRQ and DRQ routed into VIA2 as edge-triggered interrupt
  sources.

The chip doesn't know or care which it is — it just sees register
accesses arrive and raises DRQ.

#### 3.2.1 Pseudo-DMA byte moves

During a pseudo-DMA read (target → initiator) the host:

1. Issues a read at the pseudo-DMA alias address.
2. Bus cycle hits the glue logic.  Glue routes the read to the 5380's
   CDR register *and* drives an internal `DACK` so the chip treats it
   as a DMA cycle — the chip returns the latched byte and pulses ACK
   to the target.
3. If the chip isn't ready (`BSR.DR=0`), glue holds `/DTACK` high
   (Plus) or simply returns whatever CDR happens to contain (SE/30
   blind path).  In the DRQ path on SE/30, `/DTACK` assertion is also
   gated on DRQ.

Writes work symmetrically: the host writes to an alias; glue routes
the byte to ODR and asserts DACK.

#### 3.2.2 Where the CPU waits

The CPU has to know *when* the next byte is ready:

* **Plus**: doesn't know.  It relies on `/DTACK` to freeze the CPU
  mid-instruction until DRQ asserts.
* **SE/30 DRQ path (`$06000`)**: same as Plus — `/DTACK` stalling.
* **SE/30 blind path (`$12000`)**: glue always completes the cycle.
  Either the target is known to be ready (because the host has already
  polled BSR) or the byte is irrelevant because the chip is in DRQ-less
  status phase.  This path is what A/UX's `SPH_STAT` uses to fetch the
  status byte via pseudo-DMA.
* **SE/30 register path (`$10000`)**: direct register read, no DACK.
  Used for control registers (ICR/MR/TCR/CSR/BSR).

---

### 3.3 Host integration — Macintosh Plus

#### 3.3.1 Memory map

| Address range         | Function                                     |
| --------------------- | -------------------------------------------- |
| `$580000–$5FFFFF`     | NCR 5380 registers, mirrored across 512 KB   |
| Mirror reads          | Must be on **even** CPU addresses (UDS)      |
| Mirror writes         | Must be on **odd** CPU addresses (LDS)       |
| `$5800drn`            | Address formation: R/W, DMA, register-number |

The compact family (Plus, SE, SE FDHD, Classic) registers the SCSI memory
interface at `0x00580000` spanning 512 KB (A19 is decoded, A18-A10 are not)
— see `compact.c`, not the chip model.  Where a controller
answers is the machine's decode: the chip is a register port
(`ncr5380_reg_port`: its three select pins, and /DACK cycles in both
directions -- a read takes the input-data latch, a write the pseudo-DMA
handshake), and every 5380 machine decodes it itself; the Plus mapping used to be
compiled into `scsi_5380_attach()` in `src/core`, which meant one
machine's address lived inside the chip.  The one 512 KB entry covers every
alias, because *Guide to the Macintosh Family Hardware*, 2nd ed., ch. 3
notes that "A18
through A10, A8, A7, and A3 through A1 have no significance for the SCSI
in the Macintosh Plus computer, so there are thousands of possible
addresses that will access the same register".

Bit semantics of the address LSBs:

* A4–A6 select which of the eight chip registers is accessed.
* A9 (the "DMA" alias bit) distinguishes a regular register access
  from a DACK-ing pseudo-DMA access.  `$580200` is ODR with DACK
  asserted; `$580000` is ODR with DACK off.
* Word or longword accesses fault with a bus error on real hardware.

#### 3.3.2 No IRQ, no DRQ

On the Plus, **neither IRQ nor DRQ is wired into the 68000's IPL
lines** or into the VIA.  (The SE and Classic, which share the Plus's
decode, do wire the IRQ.)  The chip's IRQ latch is observable only by
explicit polling of `BSR.INT`.  Mac OS copes by running the entire
transfer synchronously — the CPU stays inside the SCSI Manager from
command issue until message-in.

#### 3.3.3 `/DTACK` pseudo-DMA

The Macintosh Plus glue logic implements the classic trick: it
**with­holds `/DTACK`** on pseudo-DMA addresses until the chip raises
DRQ.  The 68000 enters wait states mid-instruction; when DRQ finally
asserts, `/DTACK` goes low, the MOVE completes, and the next
iteration of the host's blind-transfer loop fires immediately.

The loop therefore contains **no polling** — every MOVE is a
byte-transfer that stalls until the byte is ready.  The whole
transfer is clocked at chip speed, not at CPU speed.

Drawbacks:

* The CPU is unavailable during the transfer.  A slow disk can starve
  VBL interrupts for hundreds of microseconds.
* `/DTACK` timing is very tight; later machines added dedicated
  handshake hardware partly to relax this.

#### 3.3.4 What the emulator implements

* Full register model at `$580000–$5FFFFF` (512 KB, every alias).
* `scsi_phase_data_in` / `scsi_phase_data_out` that stuff the buffer with
  exactly the expected number of bytes, so blind reads always
  succeed.
* No `/DTACK` modelling — pseudo-DMA aliases return bytes
  synchronously.  For a single-initiator Plus this is indistinguishable
  from real hardware unless a timing-sensitive diagnostic is run.

---

### 3.4 Host integration — Macintosh SE/30 (and IIcx)

#### 3.4.1 Memory map

Within the SE/30 I/O decode, the SCSI chip occupies four sub-ranges
(see [src/machines/se30.c](../../../../src/machines/glue/se30.c)):

| Offset from I/O base     | Function                                        |
| ------------------------ | ----------------------------------------------- |
| `$06000–$07FFF`          | Pseudo-DMA **with DRQ handshaking**             |
| `$08000–$0FFFF`          | (reserved — decoded but unused)                 |
| `$10000–$11FFF`          | Direct register access (register-select in A4–A6)|
| `$12000–$13FFF`          | Pseudo-DMA **blind** (no DRQ check)             |

All four map through the chip's register port, `ncr5380_reg_port`
(`ncr5380_reg_read` / `ncr5380_reg_write`, and the /DACK entries for the
pseudo-DMA windows).  The
emulator does *not* need to distinguish blind-vs-DRQ: our chip model
asserts `BSR.DR` only when the bus phase matches TCR (see
[ncr-5380.md §3.3](../../../reference/hardware/scsi/ncr-5380.md)), which is the real signal behind the
glue logic's DRQ wait.

The absolute SCSI base on the SE/30 I/O page is `$50010000`.

#### 3.4.2 IRQ and DRQ wiring to VIA2

The SE/30 routes both 5380 interrupt outputs into VIA2:

* **IRQ** → VIA2 **CB2** (active-low).  Fires on a phase mismatch
  during DMA, the end of DMA, and a bus reset (parity is not modelled).
  The chip's /IRQ is a latch set on edges — a mismatch when REQ goes true
  with MR.DMA set (design manual §8.5), END OF DMA becoming true (§8.2),
  RST — and cleared only by reading the Reset Parity/Interrupt register
  (§6.9) or a chip reset; clearing MR.DMA clears the BSR's END OF DMA bit
  (§6.7), not the latch.  MR.DMA itself cannot be set while BSY is false
  (§3.6.3).  VIA2 raises the
  SCSI bit of its IFR; the SE/30's IPL glue promotes that to IPL 2
  (plus IPL 1 from the VIA itself → level 2 effective).
* **DRQ** → VIA2 **CA2** (active-low).  Fires whenever the chip
  asserts DRQ.  The SCSI DRQ interrupt is masked in most drivers; its
  main use is debugging / polling.

See `scsi_update_irq()` and `scsi_update_drq()` in
[scsi.c](../../../../src/core/peripherals/scsi.c) for the emulator plumbing:
they drive the chip's IRQ and DRQ output lines (`ncr5380_irq_line`,
`ncr5380_drq_line`), which the GLUE board connects to VIA2 when the machine
is built; the receivers drive both "active-low" through `via_input_c()`.

#### 3.4.3 Three distinct access paths

Classic Mac OS and A/UX each prefer a different SE/30 pseudo-DMA
alias:

* **Mac OS (ROM SCSI Manager)** — uses `$06000` with DRQ handshaking
  for bulk data.  Status and message-in are read via register access
  at `$10000` with ICR/ACK handshaking (`MR.DMA=0`).
* **A/UX retail 3.0.1 kernel** — uses `$12000` blind for data phases
  *and* status phase.  The kernel programs TCR to the expected phase
  before setting `MR.DMA=1`; the chip's phase-match gate enforces
  correctness.

---

### 3.5 How classic Mac OS uses SCSI

The Apple ROM SCSI Manager was written for the Plus but extended to
drive later chips with roughly the same state machine.  Key properties:

* **Synchronous.**  The caller (File Manager, a device driver, a
  utility like Apple HD SC Setup) blocks until the command completes.
* **Arbitrates before selecting.**  See §3.1.3.
* **Pseudo-DMA for data phases only.**  Command, status, and message-in
  are all driven by programmed I/O through ICR (`ACK` toggling).
* **Byte-exact transfers.**  The Manager knows the expected byte count
  from the CDB and writes exactly that many MOVE instructions in the
  pseudo-DMA loop.  No implicit "drain until phase changes" logic.

#### 3.5.1 Typical INQUIRY transaction

1. **Selection.**  Write target ID to ODR; `ICR = DATA|BSY|SEL`; clear
   BSY; chip enters SELECTION, target drives BSY; chip enters COMMAND.
2. **Command bytes.**  For each of 6 bytes: `TCR=COMMAND(0x02)`; write
   ODR; toggle `ICR.ACK` (assert, then clear).  `scsi_run_cmd` fires after
   the 6th ACK-clear.
3. **Data in.**  `TCR=DATA_IN(0x01)`; set `MR.DMA=1`; read 36 bytes
   from `$06000` — each read transfers one byte via pseudo-DMA.  After
   the 36th byte the buffer is empty; phase stays in DATA_IN until the
   host clears `MR.DMA`.
4. **Status.**  Clear `MR.DMA`.  The emulator transitions the bus to
   STATUS automatically (see `write_mr` in
   [scsi.c](../../../../src/core/peripherals/scsi.c)).  `TCR=STATUS(0x03)`;
   host toggles `ICR.ACK` to consume the status byte via CDR.
5. **Message in.**  Falling edge of ACK in STATUS phase transitions
   to MESSAGE_IN with `COMMAND COMPLETE`.  Host toggles ACK again.
6. **Bus free.**  Falling edge of ACK in MESSAGE_IN returns to
   BUS_FREE.

#### 3.5.2 Surprise CHECK CONDITION

A command with no data phase (TEST UNIT READY, SEEK, PREVENT/ALLOW)
can return **CHECK CONDITION** (`0x02`) from the target.  On real
hardware the bus goes COMMAND → STATUS directly.

Mac OS's Manager, however, has already programmed `TCR=DATA_IN` in
anticipation of data and enabled DMA for some of these flows.  The
result on real hardware: REQ goes true in STATUS with `MR.DMA=1` and TCR
in DATA_IN ⇒ **phase mismatch IRQ** fires; DRQ never asserts.  (A host
that sets MR.DMA only once REQ is already up in STATUS gets no interrupt:
the interrupt is the REQ edge, not the level.)  The
Manager services the IRQ, reads BSR, sees PM=0, and recovers by
re-programming TCR to STATUS and reading the byte.

The emulator **must** reproduce this: the phase-match gate on
`BSR.DR` and the CDR-read auto-transition is what makes the
`se30-format-hd` integration test work.

The same interrupt ends every DMA data-in transfer whose host stays in DMA
mode: the target changes to STATUS some microseconds after the last ACK,
and with TCR still saying DATA IN the 5380 raises the phase-mismatch IRQ.
The 5380's `entered_status` operation defers it by `SCSI_STATUS_IRQ_CYCLES` (1600,
100 µs at 16 MHz) instead of raising it during the read of the last byte,
and the deferred `scsi_status_irq()` acts only on a real mismatch (MR.DMA
set, TCR not STATUS), raising it with BSR's end-of-DMA latch and DRQ clear
— DRQ needs a matching phase.  The deferral stands for the target's
turnaround between the last ACK and the STATUS REQ, which the edge-latched
interrupt needs as much as a level model would.  Two hosts bound it:

* **A/UX 3's `scsiin`** runs its pseudo-DMA at IPL 0 and must not take the
  IRQ mid-loop (it would nest a `scsidintr` that stamps `SST_MORE`); it
  clears MR.DMA well inside the turnaround, so the deferred evaluation
  finds no mismatch.
* **A/UX 1.1's stand-alone shell (`sash`)** reads the data and then spins
  on `BSR_INT`, decoding BSR|CSR against a table whose phase-mismatch row
  (`$1060` under `$B462`) wants EDMA clear and whose status-ready row
  (`$1040` under `$FDC2`) wants DRQ clear.  Without the IRQ it timed out on
  every READ CAPACITY ("Disk c0d0s0 Error: SCSI timeout"); with EDMA or
  DRQ left set it reported "Protocol Error Processing SCSI request".
* **A/UX 1.1's kernel** sets TCR to STATUS and arms a DMA receive for the
  status byte, then polls for its DRQ.  The deferral honours TCR, so that
  DRQ is kept however slow the kernel is; dropping it fires the kernel's
  watchdog, and the REQUEST SENSE recovery that follows corrupts page-ins
  during the floppy install.

#### 3.5.3 Apple HD SC Setup bus scan

On launch, the utility iterates SCSI IDs 0..6 issuing a minimal probe
(TEST UNIT READY / INQUIRY combination) on each.  The scan is
entirely synchronous and in the failing case hangs forever with a
watch cursor — exactly the failure mode we hit in early SCSI commits
before the phase-match gate was in place.

---

### 3.6 How A/UX uses SCSI

A/UX 3.0.1's retail kernel bundles a completely different SCSI
driver.  It is **interrupt-driven** and built around two abstractions:

* `scsitask` — the kernel task that dispatches SCSI requests.
* A state machine keyed on `stp->state` (`ST_WAIT`, `ST_CMD`,
  `ST_READ`, `ST_WRAP`, `ST_STAT`, `ST_MIN`, …) that runs one
  transition per scsitask iteration.

Each state has a handler; the names follow the `SPH_*` convention
(`SPH_SEL`, `SPH_CMD`, `SPH_STAT`, `SPH_MIN`, etc.).  The handlers
use **pseudo-DMA for every phase**, including status and message-in.

#### 3.6.1 Why it matters for the emulator

A/UX enables `MR.DMA=1` in phases where Mac OS never does — in
particular, STATUS and MESSAGE IN.  Two specific flows:

**`SPH_STAT` (status-byte read):**

1. Bus is in STATUS phase (set by the target when it's done with the
   data phase, or — in our emulator — by the `write_mr(MR_DMA=0)`
   hook when the data buffer has drained).
2. Handler writes `TCR=0x03`.
3. Handler sets `MR.DMA=1` via `BSET #1, MODE`.
4. Handler polls `BSR & 0x48`:
   * `0x08` (PM=1, DR=0) — still waiting.
   * `0x48` (PM=1, DR=1) — status byte available.
5. Handler reads CDR through the blind pseudo-DMA port at `$12000`.
   The emulator's `read_uint8` CDR branch, when phase match holds,
   returns the byte *and* transitions the bus to MESSAGE IN.
6. Handler reads the reset-parity register (`$70(A2)`) to
   acknowledge the DMA cycle.

A watchdog counter (`unjam`) guards the poll loop and trips an
`SST_TIMEOUT` if BSR never settles.  This was the origin of most of
the A/UX-investigation notes: our emulator's earlier failure to
assert `BSR_DR` in the status phase caused the watchdog to fire and
the kernel to stamp `SST_TIMEOUT` into `req->ret`, which then
cascaded into "no root file system".

**`SPH_MIN` (message-in read):**

Essentially the same flow: `TCR=0x07`, `MR.DMA=1`, poll BSR, read
CDR via blind pseudo-DMA.  The host treats receiving
`COMMAND COMPLETE` (`0x00`) as the end of the transaction and lets
the bus go free by clearing BSY.

#### 3.6.2 Autoconfig probe

At kernel init, A/UX's `autoconfig_disks()` (`$100080B0`) issues an
INQUIRY followed by a TEST UNIT READY on every SCSI ID.  The
per-probe callback `probe_complete()` writes the detected device
type into `disk_slots[id]` only when **both** `$26(req)` and
`$27(req)` are zero (clean success).  A timeout, phase mismatch, or
short read leaves `$27(req)` non-zero and the slot stays
unpopulated — which is why the chip-model quirks above matter for
A/UX boot.

Once `disk_slots[]` is populated, `vfs_mountroot()` (`$10032BC2`)
walks the fs-types table and calls each type's `probe_root()`
against the rootdev at `$11003544` (hardcoded `$1B06` = SCSI major,
ID 3, slice 6 — the CD-ROM).  A successful match returns via the
`RTS` at `$10032CFC`, which is the assertion target of the
`se30-aux-3` integration test.

#### 3.6.3 Why A/UX never uses `/DTACK` stalling

A/UX runs preemptively scheduled user tasks on top of a real kernel;
freezing the CPU mid-instruction for hundreds of microseconds would
destroy interactive latency.  The entire SCSI driver is IRQ-driven
*and* short-lived: each ISR completes one state transition and then
exits.  The main loop polls BSR only after `MR.DMA=1` has been set
and only until the first DR-asserted sample — the pseudo-DMA
transfer itself happens at bus speed because the blind-read path
succeeds immediately once DR is observed.

#### 3.6.4 The BLIND-write "primer" byte

The retail A/UX 3.0.1 SE/30 SCSI driver emits an unhandshaken byte
write to the BLIND pseudo-DMA port at the **start** of each
data-out phase, immediately before its byte loop.  The trigger
instruction is at PC `$1004B888` (and three other call sites
within `scsiout`):

```
$1004B884  BEQ.W    *+$0C                ; skip on IIfx
$1004B888  CLR.B    ([$5B20E,])          ; primer write to $50012000
```

`[$5B20E] = $50012000` on SE/30 — the BLIND pseudo-DMA region.  Real
NCR 5380 hardware tolerates this: the chip latches ODR on every
write but only transmits to the bus when the target asserts REQ;
the byte loop's first real `MOVE.B (A2)+,([$5B20E,])` overwrites
the primer's `$00` in ODR before REQ fires, so the primer is
invisible to the target (datasheet §6.8.1, §10.2).

Why does the kernel emit this primer?  It's almost certainly a
defensive quirk — possibly a leftover from an early-revision NCR
chip or a workaround for a glue-logic race.  A/UX gates it on
"non-IIfx" via the `[$5ABBA] != $0B` test at `$1004B884`, so on
SE/30 it always fires.  Either way, it must be silently absorbed
by the chip emulation.

**How the emulator drops it: the handshake, and nothing else.**

A byte is transferred only when the target is asking for one.
X3.131-1986 §5.1.5.1, DATA OUT: "the target shall request information by
asserting REQ.  The initiator shall drive DB(7-0,P) … and assert ACK."
REQ leads.  An initiator that drives data before it is not handshaking,
and nothing moves.

The target reaches that point in two steps, not one.  §5.1.5: the C/D,
I/O and MSG lines "are valid for a **bus settle delay** before the
assertion of REQ of the first handshake" — 400 ns per §4.7.6.  So
`scsi_phase_data_out()` makes the phase visible immediately (an initiator
arming a transfer must see DATA OUT) and leaves REQ false for
`SCSI_DATA_OUT_SETTLE_CYCLES`.  The primer arrives inside that window
and is never handshaked.

The measured timing on `iix-aux3-boot`, from the moment the command
completes:

| event | cycles | writer |
|---|---|---|
| A/UX's primer | 112 | `$1004B890` |
| first real byte | 1308 | `$10049760` |
| the unrolled loop | +28 each | `$100497A4` … |
| polled SCSI Manager's first byte | 464 | `$0001047E` |

The settle sits at 256 — after the primer, before any polled driver's
first write.  Nothing identifies the primer; a driver that polls simply
waits, which is what the hardware makes it do.

The settle is not the only guard.  In DMA mode the 5380 moves a byte only
while the bus phase matches TCR, and the primer is written with TCR still
describing COMMAND (the CDB's Start DMA Send is still armed), so
`scsi_odr_auto_handshake_byte()` drops a DMA-mode write on a phase
mismatch.  That catches the primer when an interrupt between the CDB and
the primer pushes it past the settle — A/UX 1.1 takes clock ticks there,
and the primer went to disk as byte 0 of the payload, shifting a whole
block (fsck "EXCESSIVE BAD BLKS" on `/bin/pr`'s indirect block).

**An armed DMA send waits for REQ instead.**  The table's distances are
guest instructions counted at the authentic CPI.  In accelerated mode an
instruction costs `1/speed` of the cycles, so the same code reaches the
transfer in `464 / speed` cycles: inside the 256-cycle window from 2x up.
System 7's SCSI Manager writes its payload blind, `MOVE.L (A2)+,(A0)` to
the pseudo-DMA window with no poll, and its first bytes used to be dropped
there; the target then still wanted bytes at the end, the ROM padded with
`$EE`, every block went to disk shifted, and the Manager retried each write
(Finder error 41 on the IIci, -127 on the SE/30, A/UX never launching).  A real 5380 in DMA
send mode does not lose such a byte: it latches it and completes the
handshake when the target asserts REQ (design manual §6.8.1).  So
`ncr5380_dack_write()` -- a /DACK write with Start DMA Send armed and the
phase matching TCR -- ends the settle at once
(`scsi_bus_await_data_out_req()`, the 53C96 and MESH models' path) and
charges the remaining cycles to the CPU as bus time.  The primer is not
such a write (its phase does not match), so it is still dropped.  The
suite rows `iici-75-hd-accel` and `se30-75-hd-accel` boot System 7.5 at a
pinned accelerated speed for this.

The MESH's programmed-I/O DATA OUT path (`pump_out`, `scsi_mesh.c`) does
the same: its sequencer holds FIFO bytes until REQ, so a byte loaded while
the target settles ends the window and is sent.  It used to be counted as
sent and lost; Mac OS 9 on the G3, loading a MODE SELECT's parameter list
straight after the CDB at an accelerated speed, then padded the list with
`$EE`, and the "block length" `$EEEEEE` stopped the emulator at Restart,
Shut Down and Sleep (E7-01).  A hard disk now refuses a MODE SELECT block
length it does not serve the way a drive refuses an unsupported parameter
-- CHECK CONDITION, ILLEGAL REQUEST, INVALID FIELD IN PARAMETER LIST --
instead of stopping the emulator (unit suite `scsi_mesh`).

This also protects the case the DRQ window used to protect by accident:
**classic Mac OS legitimately writes leading `$00` bytes** (an HFS volume
bitmap or B-tree node), and dropping them broke System 6.0.8 Apple HD SC
Setup's HFS volume init — it wrote only the MDB and one bitmap block,
then aborted with "unable to mount volume" (guarded by `iici-format-hd`,
which drives the 5380 through the MDU). Those writes follow a poll, so
they land after the settle and are transferred.

No program-counter test decides whether a write reaches the bus: a 5380
cannot see the program counter. Nor does the ODR→bus clock explain the
primer: 1196 cycles is ~75 µs at 16 MHz, and a target that had entered DATA
OUT would have asserted REQ long before that. What saves the primer is that
the target has not entered the phase yet.

Visible symptom the primer handling fixes: A/UX 3.0.1 Easy Install
dialog shows `(SCSI device 0 on bus 1) Untitled` instead of `☐Untitled`
(guarded by `se30-aux-3`).

---

### 3.7 SCSI command set reference

The rest of this document covers the SCSI-1 / SCSI-2 command subset
that Apple's 5380-era machines actually exercise.  The emulator's
direct-access device (hard disk) and CD-ROM models implement the
**Minimal Compliance Matrix** at the end of §3.7.10.

#### 3.7.1 Historical disk models

Apple's original SCSI hard drives in the Plus era were typically
rebranded drives from various manufacturers:

| Apple Model | Vendor     | Model     | Cylinders | Sectors/Track | Heads | Total Blocks |
| ----------- | ---------- | --------- | --------- | ------------- | ----- | ------------ |
| HD20SC      | Seagate    | ST225N    | 615       | 17            | 4     | 41 820       |
| HD20SC      | Miniscribe | M8425S    | 612       | 17            | 4     | —            |
| HD40SC      | Conner     | CP2040A   | 1026      | 40            | 2     | —            |
| HD80SC      | Quantum    | Q280      | 823       | 32            | 6     | —            |
| HD160SC     | CDC        | Vren V HH | —         | —             | —     | —            |

Modern emulation abstracts away CHS addressing in favour of LBA.

#### 3.7.2 Command Descriptor Blocks (CDBs)

The top three bits of the opcode are its *group code*, and the group code fixes
the CDB's length. ANSI X3.131-1986 (SCSI-1) §6.2.1 defines groups 0, 1 and 5 and
leaves 2, 3 and 4 reserved; the Am53C94 datasheet (STATREG bit 3, "Group Code
Valid") records how a target of this era sizes the rest. `scsi_cmd_size()` in
`scsi_bus.c` implements the combined table:

| Group | Opcodes     | Length | Source                                                     |
| ----- | ----------- | ------ | ---------------------------------------------------------- |
| 0     | `0x00–0x1F` | 6      | SCSI-1. Most core commands: READ(6), WRITE(6), INQUIRY, …  |
| 1     | `0x20–0x3F` | 10     | SCSI-1. READ(10), WRITE(10), READ CAPACITY, VERIFY, …      |
| 2     | `0x40–0x5F` | 10     | SCSI-2. The CD-ROM audio set (`0x42`–`0x4B`) lives here.   |
| 3     | `0x60–0x7F` | 6      | Reserved; the 53C94 treats reserved groups as 6-byte.      |
| 4     | `0x80–0x9F` | 6      | Reserved, likewise. 16-byte group 4 is a SCSI-3 addition.  |
| 5     | `0xA0–0xBF` | 12     | SCSI-1. READ(12), WRITE(12), some optical.                 |
| 6     | `0xC0–0xDF` | 10     | Vendor unique: the SONY CD-ROM vendor set (§3.7.6).          |
| 7     | `0xE0–0xFF` | 10     | Vendor unique; the 53C94 always treats these as 10-byte.   |

Group 2 is conditional on real hardware — the 53C94 sizes it at 10 bytes only
when its S2FE bit is set, and treats it as reserved otherwise — but the audio
commands we implement are group 2, so we size it at 10 unconditionally.

Group 6 is the one place the chip's default is wrong for us. The 53C94 guesses
six bytes for group 6, but a vendor group's length is defined by the device, and
the device we model is a Sony CDU-541 whose vendor commands are 10-byte CDBs
(CDU-541 SCSI manual §5.2.23: READ TOC `0xC1` runs byte 0 through byte 9).

Length matters beyond bookkeeping: `scsi_run_cmd()` dispatches the moment the
accumulated byte count matches, so an undersized entry dispatches the command
early and spills the remainder of the CDB into the following bus phase. An
opcode we do not implement must still be counted correctly, so that it can be
declined with ILLEGAL REQUEST / INVALID OPCODE rather than corrupting whatever
comes next.

##### Common 6-byte (Group 0) layout

| Byte | Bits | Meaning                                                                     |
| ---- | ---- | --------------------------------------------------------------------------- |
| 0    | 7..0 | Operation Code                                                              |
| 1    | 7..5 | LUN (legacy addressing)                                                     |
| 1    | 4..0 | High 5 bits of LBA (READ/WRITE/VERIFY) or command-specific                  |
| 2    | 7..0 | Middle 8 bits of LBA                                                        |
| 3    | 7..0 | Low 8 bits of LBA                                                           |
| 4    | 7..0 | Transfer Length (0 = 256 blocks for READ/WRITE) or parameter length         |
| 5    | 7..0 | Control (usually 0)                                                         |

> Some Group 0 commands (TEST UNIT READY, INQUIRY) don't carry LBA;
> bytes 1–4 are command-specific.

##### Common 10-byte (Group 1) layout

| Byte | Meaning                                                                |
| ---- | ---------------------------------------------------------------------- |
| 0    | Operation Code                                                         |
| 1    | Flags (RelAddr, FUA, DPO, etc.; device-type specific) + LUN (obsolete) |
| 2–5  | Logical Block Address (LBA)                                            |
| 6    | Group Number (upper LBA bits in some older devices)                    |
| 7–8  | Transfer Length (number of blocks)                                     |
| 9    | Control                                                                |

#### 3.7.3 Status byte (target → initiator)

|   Code | Name                     | Meaning                                                      |
| -----: | ------------------------ | ------------------------------------------------------------ |
| `0x00` | **GOOD**                 | Command completed successfully                               |
| `0x02` | **CHECK CONDITION**      | Sense data available; initiator must issue REQUEST SENSE     |
| `0x08` | **BUSY**                 | Target/LUN busy; retry later                                 |
| `0x18` | **RESERVATION CONFLICT** | Access denied due to another initiator's reservation         |
| `0x28` | **QUEUE FULL** (SCSI-2)  | Target queue depth exceeded (if tagged queuing)              |

> The emulator should terminate each command with STATUS then
> MESSAGE IN: COMMAND COMPLETE (`0x00`) unless an exception occurs.

#### 3.7.4 Message system (common subset)

**Single-byte messages (Message In unless noted):**

(ANSI X3.131-1986 table 5-2; X3.131-1994 keeps the codes.)

* `0x00` COMMAND COMPLETE
* `0x02` SAVE DATA POINTER
* `0x03` RESTORE POINTERS
* `0x04` DISCONNECT
* `0x05` INITIATOR DETECTED ERROR (Message Out)
* `0x06` ABORT (Message Out)
* `0x07` MESSAGE REJECT
* `0x08` NO OPERATION (Message Out)
* `0x09` MESSAGE PARITY ERROR (Message Out)
* `0x0C` BUS DEVICE RESET (Message Out)
* `0x0D` ABORT TAG (SCSI-2, Message Out)
* `0x20`–`0x2F` two-byte messages: the queue tags (§3.7.9)

**IDENTIFY (Message Out):** `0x80 | lun | (disconnect<<6)`.

**Extended Messages:**

* `0x01, 0x03, 0x01, <period>, <offset>` — SYNCHRONOUS DATA TRANSFER
  REQUEST (SDTR)
* `0x01, 0x02, 0x03, <width>` — WIDE DATA TRANSFER REQUEST (WDTR)

> A 5380-based Mac implementation stays asynchronous 8-bit.  Reject
> SDTR/WDTR unless explicitly emulating negotiation.

In the emulator the 5380's MESSAGE OUT runs through the same message
session MESH and the 53C8xx use (`scsi_msgsession.c`): the target keeps
MESSAGE OUT while the initiator holds ATN, parses the whole message once
ATN drops, and answers an SDTR with offset 0 (asynchronous) and a WDTR with
8-bit, rejects an extended message it does not implement, and releases the
bus on ABORT (`0x06`) or BUS DEVICE RESET (`0x0C`) — BUS DEVICE RESET also
resets the target (modes to their defaults, UNIT ATTENTION 29h), as RST does
every target.  A two-byte message's parameter (a queue tag) is skipped, not
read as a message.  After a message that needs no answer (or once its
answer is sent) the target returns to the phase the message interrupted —
the rest of a data phase, or the status or message byte again — as a
target does.  A command to a logical unit other than 0 is refused before it
runs (CHECK CONDITION, ILLEGAL REQUEST, `25h` LOGICAL UNIT NOT SUPPORTED);
INQUIRY answers for the absent unit ($7F) and REQUEST SENSE is exempt.

#### 3.7.5 Mandatory commands (direct-access disks)

Below, **CDB** shows byte-accurate layouts and **Data** shows exact
payloads.  Multi-byte numeric fields are big-endian.

##### TEST UNIT READY — `0x00` (6)

* CDB: `00 | (lun<<5) | 00 | 00 | 00 | 00`
* Phases: COMMAND → STATUS → MESSAGE IN.
* Status: GOOD if ready; CHECK CONDITION with sense NOT READY when
  media is absent — on **any** device type, not just the CD-ROM.

The additional sense code depends on the device, because the codes
themselves do (see §3.7.7):

| Device   | ASC    | Meaning                        |
|----------|--------|--------------------------------|
| CD-ROM, SONY SCSI-1 caddy family | `0xB0` | Caddy not inserted in drive |
| CD-ROM, SCSI-2 tray family | `0x3A` | MEDIUM NOT PRESENT |
| anything else | `0x3A` | MEDIUM NOT PRESENT        |

The command is deliberately *not* on the "needs medium" list that
fails other commands before they run — reporting readiness is the one
thing a drive with no medium must still do — so it carries its own
check.

##### REQUEST SENSE — `0x03` (6)

* CDB: `03 | (lun<<5) | 00 | 00 | alloc_len | control`
* Fixed-format response (response code `0x70` current or `0x71`
  deferred):

|  Byte | Field                                                             |
| ----: | ----------------------------------------------------------------- |
|     0 | Response Code                                                     |
|     1 | Obsolete                                                          |
|     2 | Sense Key (4-bit)                                                 |
|   3–6 | Information (vendor/command-specific or LBA for certain errors)   |
|     7 | Additional Sense Length (n)                                       |
|  8–11 | Command-specific information                                      |
|    12 | ASC                                                               |
|    13 | ASCQ                                                              |
|    14 | Field Replaceable Unit (FRU) (opt)                                |
| 15–17 | Sense-key-specific (opt)                                          |
|  18.. | Additional bytes as reported by byte 7                            |

Common sense keys: NO SENSE (`0x0`), RECOVERED (`0x1`), NOT READY
(`0x2`), MEDIUM ERROR (`0x3`), HARDWARE ERROR (`0x4`), ILLEGAL
REQUEST (`0x5`), UNIT ATTENTION (`0x6`), DATA PROTECT (`0x7`),
ABORTED COMMAND (`0xB`).

##### INQUIRY — `0x12` (6)

* CDB: `12 | (lun<<5)|evpd | page_code | 00 | alloc_len | control`
* Standard data (EVPD=0):

|  Byte | Field                                              |
| ----: | -------------------------------------------------- |
|     0 | Peripheral Qualifier (3) / Device Type (5)         |
|     1 | RMB (bit 7) removable                              |
|     2 | ANSI version (`0x01` SCSI-1/CCS; a CD-ROM drive's family may report `0x02`) |
|     3 | Response Data Format                               |
|     4 | Additional Length (n)                              |
|   5–7 | Flags (CmdQue etc.)                                |
|  8–15 | Vendor Identification (8 ASCII, space-padded)      |
| 16–31 | Product Identification (16 ASCII, space-padded)    |
| 32–35 | Product Revision Level (4 ASCII)                   |
|  36.. | Optional SCSI-2+ fields                            |

##### MODE SENSE(6) — `0x1A` / MODE SELECT(6) — `0x15`

Both carry a 6-byte header: mode data length, medium type,
device-specific parameter, block-descriptor length.  Block
descriptors are 8 bytes each for direct-access devices: density,
number-of-blocks(3), reserved, block-length(3).

One builder answers both device types (`scsi_mode_sense` in
[scsi_bus.c](../../../../src/core/peripherals/scsi_bus.c)), each from its own
page table:

| Device | Pages |
|---|---|
| hard disk | `0x01` Read-Write Error Recovery, `0x03` Format Device, `0x04` Rigid Disk Geometry, `0x30` Apple vendor-specific |
| CD-ROM | `0x01`, `0x02` Disconnect/Reconnect, `0x07` Verify Error Recovery, `0x08` Caching, `0x09` Audio Control, `0x30`; `0x2A` capabilities in MODE SENSE(10) only |

Page `0x00` returns the header and block descriptor only, `0x3F` every page
in table order, and a page the device does not have is refused with CHECK
CONDITION, ILLEGAL REQUEST, INVALID FIELD IN CDB (SCSI-2 §8.2.10).  DBD
suppresses the block descriptor, whose 24-bit block count saturates at
`FFFFFFh`.  Page `0x30` is Apple HD SC Setup's "APPLE COMPUTER, INC." drive
identification — the emulator returns it to pass Setup's identity check.

###### What MODE SELECT actually honours

The **page data is discarded** on both device types.  With `PF = 0` that
is what it is — X3.131-1994 §8.2.8: *"all parameters after the block
descriptors are vendor-specific"* — and no mode page in this model is
writable.  MODE SENSE with `PC = 1` says so: every page answers a
zero changeable mask.

The **block descriptor is read**, and the two device types differ
because the drives do:

| | `PC = 1` says | MODE SELECT does |
|---|---|---|
| CD-ROM | `FF FF FF` — changeable | switches between 512 and 2048 |
| hard disk | `00 00 00` — not changeable | 512 only |

That is a consistent pair, not an oversight.  The CDU-541 lists six
block lengths (§5.2.2 Table 5-4: 256, 512, 1024, 2048, 2336, 2340) and
A/UX really does switch its install disc to 512.  A hard disk's block
length is fixed here because the medium is a flat image with no
geometry, and on real hardware a new block length is not activated by
MODE SELECT at all — §9.1.2 makes **FORMAT UNIT** the command that
re-maps the medium.

Three outcomes, and the difference between them is the point:

* **A length this emulator serves** (512, or 2048 on the CD-ROM) —
  applied, GOOD.
* **A length the *drive* has but this emulator does not** (256, 1024,
  2336, 2340 on the CD-ROM; anything but 512 on a hard disk) — a
  **host-side fault**, `GS_UNIMPLEMENTED`, naming the function and the
  value.  Deliberately *not* a SCSI error: the request was legal, and
  telling the guest otherwise sends whoever is debugging it to look at
  the driver.
* **A length the drive never had** — CHECK CONDITION / ILLEGAL REQUEST /
  INVALID FIELD IN PARAMETER LIST (`0x26`), which is what the CDU-541
  §5.2.2 requires: *"Any other value will be considered an error."*

A block length of **zero** is "not specified" and changes nothing.
Strictly the manual's "any other value" covers it — zero is not in Table
5-4, and §8.3.3 gives a zero block length a meaning only for
sequential-access devices — but refusing a legal MODE SELECT over a
field the initiator left blank is the worse error.  Both paths read it
the same way.

Measured: the only MODE SELECTs in the test corpus are one per format
from each Apple formatter, both asking for 512 on a 512-byte disk, and
A/UX's switch to 512 on the CD-ROM.

##### READ(6)/WRITE(6) — `0x08` / `0x0A`

* Group 0 layout.  21-bit LBA, 8-bit Transfer Length (`0` → 256
  blocks).
* Phases: COMMAND → DATA IN/OUT → STATUS → MESSAGE IN.

##### READ(10)/WRITE(10) — `0x28` / `0x2A`

* Group 1 layout.  32-bit LBA, 16-bit Transfer Length.

##### READ CAPACITY(10) — `0x25`

* CDB: `25 00 00 00 00 00 00 00 00 00`
* Data (8 bytes): last_lba (4, BE), block_length (4, BE).

The returned value is the address of the **last** block, so it is the
block count minus one — and a count of zero must not be allowed to
wrap.  A medium smaller than a single block reports last block `0`
rather than `0xFFFFFFFF`; there is no honest last-block address for a
medium with no blocks, and every read of block 0 is refused by the
range check regardless.  (This is reachable with the medium genuinely
present: a 1536-byte file attaches as a CD-ROM, and 1536 / 2048 is 0.)

**PMI is accepted and ignored**, and byte 2–5 with it.  X3.131-1994
§9.2.7 requires CHECK CONDITION / ILLEGAL FIELD IN CDB when PMI is
zero and that address is not — but that rule is SCSI-2's.  X3.131-1986
§8.2.1 states the same constraint on the *initiator* and prescribes no
penalty, and these drives report ANSI version `0x01`.  Enforcing it
would describe a drive we are not emulating.

##### Note — "no medium" is not one code

Whether a device has a medium is whether its slot holds an image
(`device_images[n]`, `scsi_device_medium_present`),
and every command that needs one is failed before it can reach for the
absent image.  This applies to **all** device types: a hard disk emptied
through its bay's `eject()` (`machine.scsi.bus.device[N].eject`) answers
TEST UNIT READY and READ CAPACITY with CHECK CONDITION, never GOOD.

A device with no medium still answers selection, on every front-end (the
5380 path and `scsi_external_select` both ask `scsi_device_present`): an
empty CD-ROM drive is on the bus, so the ROM scan and System 7's Apple
CD-ROM driver see it, and a disc inserted later mounts.

##### START STOP UNIT — `0x1B`

* CDB: `1B | immed | 00 | 00 | LoEj|Start | control`

##### PREVENT/ALLOW MEDIUM REMOVAL — `0x1E`

* CDB: `1E 00 00 00 prevent 00`

##### VERIFY(10) — `0x2F`

CDB layout is READ(10)'s: LBA in bytes 2–5, verification length in
bytes 7–8.  Byte 1 bit 1 is **BytChk**.

* **Length zero** returns GOOD without a bounds check — "this
  condition shall not be considered as an error" in both ANSI texts,
  and the same order READ(10) uses.  The CDU-541 adds that the drive
  still seeks to the address, so a strict reading would check it; the
  emulator follows READ(10) instead, to keep one answer per question.
* **Out of range** is CHECK CONDITION / ILLEGAL REQUEST / LBA OUT OF
  RANGE (`0x21`).  The bound admits `lba + length == capacity` — the
  last block is inside the medium.
* **BytChk = 0** is a medium-only verification, which an image cannot
  fail: GOOD.
* **BytChk = 1** enters DATA OUT for `length × block_size` bytes and
  compares them against the medium byte for byte.  A mismatch is
  CHECK CONDITION with sense key MISCOMPARE (`0x0E`) and ASC `0x1D`.

> This is the most-issued command in a format: Apple HD SC Setup 7.3.5
> sweeps the whole disk with it after formatting, 512 blocks at a time,
> and its last chunk ends on the medium's final block.

##### SEEK(6) — `0x0B` / SEEK(10) — `0x2B`

No head to move, so the seek itself is a no-op — but the address is
bounds-checked as **one block**, not as a zero-length range: a seek
addresses the block it lands on, and a zero-length test would admit the
one address exactly past the end.  Out of range is ILLEGAL REQUEST /
LBA OUT OF RANGE, per CDU-541 §5.2.30.

SEEK(6) carries the address in bytes 1–3 (low five bits of byte 1 only;
the rest is the LUN); SEEK(10) in bytes 2–5.

##### FORMAT UNIT — `0x04`

Byte 1 is LUN, then **FmtData** (bit 4), **CmpLst** (bit 3) and the
defect list format (bits 2–0).

* Read-only device → CHECK CONDITION / DATA PROTECT.
* **FmtData = 0** — the mandatory form, and the only one any guest in
  the test corpus sends (both HD SC Setup versions issue exactly
  `04 00 00 00 01 00`) — completes with GOOD and no data phase.
* **FmtData = 1** enters DATA OUT for the four-byte defect list
  header, then keeps requesting inside the *same* phase for as many
  descriptor bytes as its length field declared.  The list is
  discarded: the defects it names are locations on a platter, and an
  image has none to map out.
* **CmpLst** is not consulted and has nothing to do — it chooses
  whether the initiator's list replaces the drive's grown defect list
  or adds to it, and there is no grown defect list.

The format does not erase the medium.  Nothing a guest does afterwards
can observe the difference through this interface, but it is a
divergence rather than a decision the standards support.

The SCSI-2 defect-list-header option bits (FOV, DPRY, DCRT, STPF, IP,
DSP — X3.131-1994 table 111) are *not* validated, deliberately: the
emulated drives report ANSI version `0x01`, and in X3.131-1986 table
8-5 that header byte is Reserved.

#### 3.7.6 CD-ROM extensions

The emulator's CD-ROM handler (`scsi_cdrom.c`) layers the following on
top of the direct-access set:

* `CMD_READ_TOC` (`0x43`)
* `CMD_READ_SUB_CHANNEL` (`0x42`)
* `CMD_READ_HEADER` (`0x44`)
* Audio commands (`0x45`, `0x47`, `0x4B`) — rejected with ILLEGAL
  REQUEST for data-only discs
* Sony vendor commands (`0xC0`..`0xC9`) — the CDU-541 family's set, which
  the AppleCD SC Plus's CDU-8002 speaks; `0xC0` ejects the disc, `0xC1`
  maps to `READ TOC`, rest are rejected

CD-ROM INQUIRY returns type `0x05` with the RMB bit set.  The MODE
SENSE for CD-ROM uses the CD-specific page set.

#### 3.7.7 Sense, Unit Attention, and error policy

1. Target ends command with CHECK CONDITION.
2. Initiator issues REQUEST SENSE on the same I_T_L nexus.
3. Emulator returns fixed-format sense.

Common conditions modelled:

* **UNIT ATTENTION** on power-on, media change, or parameters changed.
  * Power on/Reset: ASC/ASCQ `0x29/0x00`
  * Media change: `0x28/0x00` (ready change) or `0x3A/0x00` (not
    present)
* **ILLEGAL REQUEST** `0x20/0x00` (invalid opcode), `0x24/0x00` (bad
  field), `0x25/0x00` (LUN not supported).
* **DATA PROTECT** `0x27/0x00` on write to read-only media.

The emulator keeps a per-device sense structure that is cleared by a
successful REQUEST SENSE.  Auto-sense is not a SCSI-1 feature; hosts
must issue REQUEST SENSE explicitly.

#### 3.7.8 Data transfer semantics

* **Block length**: 512 for HD, 2048 for CD-ROM (switchable via MODE
  SELECT).
* **Residuals**: on host-supplied length mismatch, prefer CHECK
  CONDITION/ABORTED COMMAND (`0x0B/0x00`).
* **REQ/ACK**: exactly one handshake per byte in the payload.

#### 3.7.9 Tagged command queuing (optional, SCSI-2)

Message Out queue tags:

* `0x20, tag` — SIMPLE QUEUE TAG
* `0x21, tag` — ORDERED QUEUE TAG
* `0x22, tag` — HEAD OF QUEUE TAG

No modelled device advertises CmdQue, so a well-behaved host sends none
(classic Mac drivers never do).  The emulator's message session skips a
tag's parameter byte and answers nothing; the command runs untagged.

#### 3.7.10 Minimal compliance matrix

* Implement **INQUIRY, TEST UNIT READY, REQUEST SENSE,
  READ/WRITE(6|10), READ CAPACITY(10), MODE SENSE(6), MODE SELECT(6)**.
* Implement **START STOP UNIT** (no-op acceptable) and
  **PREVENT/ALLOW MEDIUM REMOVAL** (image lock).
* Implement **UNIT ATTENTION**, **LUN not supported**, **Illegal
  Request** paths.
* CD-ROM: add **READ TOC**, **READ SUB-CHANNEL**, **READ HEADER**,
  and reject audio commands with ILLEGAL REQUEST + INCOMPATIBLE
  MEDIUM (`0x30/0x00`).
* Optional: **FORMAT UNIT**, **VERIFY(10)** (both implemented);
  **REASSIGN BLOCKS** and **Tagged Queuing** are not.

#### 3.7.11 Worked transaction examples

**READ(6) of 2 blocks @ LBA 0x012345 (block size 512):**

1. COMMAND: `08 | 0x01 | 0x23 | 0x45 | 0x02 | 0x00`
2. DATA IN: 1024 bytes over 1024 REQ/ACK handshakes
3. STATUS: `0x00` (GOOD)
4. MESSAGE IN: `0x00` (COMMAND COMPLETE)

**READ CAPACITY(10):**

1. COMMAND: `25 00 00 00 00 00 00 00 00 00`
2. DATA IN (8 bytes): last_lba (MSB…LSB) | block_len (MSB…LSB)
3. STATUS GOOD → COMMAND COMPLETE.

**Failing WRITE(10) to write-protected medium:**

* Emulator detects WP → CHECK CONDITION, stages sense DATA PROTECT,
  ASC/ASCQ `0x27/0x00`.
* Initiator issues REQUEST SENSE; emulator returns the fixed sense
  payload.

#### 3.7.12 Direct-access opcodes used by classic Mac OS

| Opcode | CDB Len | Name                                      |
| -----: | :-----: | ----------------------------------------- |
| `0x00` |    6    | TEST UNIT READY                           |
| `0x03` |    6    | REQUEST SENSE                             |
| `0x04` |    6    | FORMAT UNIT                               |
| `0x07` |    6    | REASSIGN BLOCKS                           |
| `0x08` |    6    | READ(6)                                   |
| `0x0A` |    6    | WRITE(6)                                  |
| `0x0B` |    6    | SEEK(6) (often ignored)                   |
| `0x12` |    6    | INQUIRY                                   |
| `0x15` |    6    | MODE SELECT(6)                            |
| `0x16` |    6    | RESERVE(6)                                |
| `0x17` |    6    | RELEASE(6)                                |
| `0x1A` |    6    | MODE SENSE(6)                             |
| `0x1B` |    6    | START STOP UNIT                           |
| `0x1E` |    6    | PREVENT/ALLOW MEDIUM REMOVAL              |
| `0x25` |   10    | READ CAPACITY(10)                         |
| `0x28` |   10    | READ(10)                                  |
| `0x2A` |   10    | WRITE(10)                                 |
| `0x2F` |   10    | VERIFY(10)                                |
| `0xA8` |   12    | READ(12) (optional)                       |
| `0xAA` |   12    | WRITE(12) (optional)                      |

### 3.8 The NCR 5380 model

The chip is [ncr-5380.md](../../../reference/hardware/scsi/ncr-5380.md); this
section is how `scsi.c` models it.

#### 3.8.1 Registers and phases

Register codes (`scsi_internal.h`): `CDR=0`, `ODR=0`, `ICR=1`, `MR=2`,
`TCR=3`, `CSR=4`, `SER=4`, `BSR=5`, `DMA=5` (Start DMA Send), `IDR=6`,
`TDMA=6` (Start DMA Target Receive), `IDMA=7` (Start DMA Initiator Receive),
`RESET=7` (Reset Parity/Interrupt).

The bus phase is an explicit `scsi_phase_t` (`scsi_bus_free`,
`scsi_arbitration`, `scsi_selection`, `scsi_command`, `scsi_data_in`,
`scsi_data_out`, `scsi_status`, `scsi_message_in`, `scsi_message_out`); CSR
is updated whenever it changes, by the `phase_*()` helpers. The falling edge
of ACK advances the phase (command → data, data_in → status on exhaustion,
status → message_in, message_in → bus_free): `write_icr`,
`bits_cleared & ICR_ACK`. PM is recomputed on every BSR read
(`scsi_phase_match()`), and `write_mr` asserts `BSR_DR` only when the phase
matches. Arbitration always wins and captures ODR's host ID; a selection
with no arbitration (`write_icr`'s "BSY cleared during selection" branch)
takes host ID 7.

#### 3.8.2 DMA arming and the primer

`dma_write_armed` (cleared on the `MR.DMA` rising edge, set on a Start DMA
Send write) drops ODR-alias writes that arrive before Start DMA Send. After
it, a byte moves only when the target asserts REQ, which is what makes the
A/UX primer write vanish (ncr-5380.md §3.8). With `MR.DMA=0`, ODR-alias
writes during `command`/`data_out` are consumed unconditionally, the host's
ICR.ACK handshake gating each byte.

#### 3.8.3 Interrupts

One helper, `scsi_update_irq()`, recomputes the aggregate condition and
drives the IRQ pin into the host's glue. Three of the manual's six sources
are raised: phase mismatch, end of DMA, and bus reset (`rst_irq`, outside the
`MR` test). Selection/reselection is not (no target here disconnects: every
command completes inline, and no guest grants disconnection), nor parity
(the bus carries none) nor loss of BSY (no guest sets `MR.MONITOR BUSY`).
Reading Reset Parity/Interrupt also clears `end_of_dma` and `rst_irq`.
`phase_data_in()` and `phase_data_out()` do not call `scsi_update_irq` at the
first REQ, deferring the phase-mismatch interrupt until the host notices on
its own.

#### 3.8.4 Reset

`scsi_reset()` clears all the chip's state (registers, buffer, EOP flag,
CDR pipeline), re-asserts `BSR.INT`, and calls `scsi_update_irq` and
`scsi_update_drq` so the host's glue sees the edges.

### 3.9 The loopback test card

MacTest's SCSI loopback subtests need the Apple SCSI Loopback Test Card on
the bus ([loopback-card.md](../../../reference/hardware/scsi/loopback-card.md)).
The model fits the card to the 5380's bus in `scsi.c`.

#### 3.9.1 Activation

Loopback mode is the attribute `machine.scsi.bus.loopback` (set it to `true`
or `false`; read it to query). The integration tests set it at the top of the
script, before the machine runs (`tests/integration/se30-mactest/test.lua`,
`tests/integration/iicx-mactest/test.lua`).

#### 3.9.2 The wiring as the model applies it

`compute_loopback_cdr()` computes the bus state the CDR would read:

- **ODR contribution:** if ICR DB bit is set or chip is in target mode, the ODR
  value is OR'd into the result.
- **ICR contribution:** ATN→`$40`, ACK→`$20`, BSY→`$04`, SEL→`$10` — per the
  loopback card wiring table.
- **TCR contribution (target mode only):** I/O→`$80`, C/D→`$02`, MSG→`$08`,
  REQ→`$01` — per the loopback card wiring table.

#### 3.9.3 The two-write CDR delay

The card's wiring and a combinational bus cannot give MacTest's subtests
1–3 the three different CDR values they expect after the same final write
([loopback-card.md](../../../reference/hardware/scsi/loopback-card.md)
§5.1). The model makes them fit with a delay the real
5380 does not have: its CDR reads the active bus, and it has no clock to
count register writes with. The delay is an inferred fit, not a property
of the chip or the card.

When the CPU writes to an NCR 5380 register, the CDR does not immediately
reflect the new bus state.  Instead, the CDR continues to return the bus state
from *before* the second-to-last register write.  In other words, there is a
2-write pipeline delay.

**Example:** If three writes occur in sequence:

| Write # | Action            | Bus state after write | CDR returns        |
|---------|-------------------|-----------------------|--------------------|
| 1       | ICR = `$02` (ATN) | ATN asserted → DB6    | `$00` (pre-write1) |
| 2       | ICR = `$06`       | ATN+SEL → DB6+DB4     | `$00` (pre-write1) |
| 3       | ICR = `$0C`       | BSY+SEL → DB2+DB4     | `$40` (post-write1)|

A CDR read after write 3 returns the bus state that existed after write 1 but
before write 2.

The emulator models this as a 3-element circular buffer (`cdr_pipeline[3]`) with
an index (`cdr_idx`).  On every register write in loopback mode:

1. Capture the current bus state (via `compute_loopback_cdr()`) into
   `cdr_pipeline[cdr_idx]` — this records the bus state *before* the write
   takes effect.
2. Advance `cdr_idx = (cdr_idx + 1) % 3`.
3. Apply the register write.

On a CDR read, the emulator returns:

```c
cdr_pipeline[(cdr_idx + 1) % 3]
```

This is the oldest entry in the ring buffer — the bus state from 2 writes ago.

**Worked example: subtest 1 (ATN)**, counting the writes from its reset:

- The reset itself (from step 1) flushes the pipeline and resets `cdr_idx=0`.
- Write 1: ICR=`$02` — capture pre-write state into pipeline[0], advance to 1.
  Pre-write: `$00` (nothing asserted yet).  Pipeline: `[$00, $00, $00]`, idx=1.
- Write 2: ICR=`$06` — capture into pipeline[1].
  Pre-write: ATN asserted → CDR=`$40`.  Pipeline: `[$00, $40, $00]`, idx=2.
- Write 3: ICR=`$0C` — capture into pipeline[2].
  Pre-write: ATN+SEL → CDR=`$50`.  Pipeline: `[$00, $40, $50]`, idx=0.
- CDR read returns pipeline[(0+1)%3] = pipeline[1] = `$40`.

#### 3.9.4 Write and read paths

In loopback mode, every register write follows this procedure:

1. **Capture pre-write bus state** into the CDR pipeline ring buffer via
   `compute_loopback_cdr()`.
2. **Advance the pipeline index** (`cdr_idx`).
3. **Store the register value** — ICR, MR, TCR, ODR, etc. are stored normally.
4. **ICR-specific:** RST assertion triggers `scsi_reset()`.  RST deassertion
   triggers `scsi_reset()` followed by clearing ICR to `$00`.
5. **MR-specific:** In loopback mode, MR writes skip arbitration and DMA logic.

| Register | Loopback behavior                                                |
|----------|------------------------------------------------------------------|
| CDR      | Returns `cdr_pipeline[(cdr_idx + 1) % 3]` — 2-write delay       |
| ICR      | Returns stored ICR value                                         |
| MR       | Returns stored MR value                                          |
| TCR      | Returns stored TCR value                                         |
| CSR      | Dynamically computed from ICR (BSY/SEL/RST) and TCR in target mode (I/O/C\/D/MSG/REQ) |
| BSR      | Dynamically computed: ICR ACK→BSR ACK, ICR ATN→BSR ATN, plus Phase Match |
| RESET    | Returns `$FF`; side-effect clears BSR bits 5, 4, 2              |

The state is three members of `struct scsi`:

```c
struct scsi {
    ...
    bool loopback;           // loopback mode active
    uint8_t cdr_pipeline[3]; // 3-element ring buffer for CDR delay
    int cdr_idx;             // current write position in ring buffer
    ...
};
```

#### 3.9.5 Reset

Clears all registers to zero (CSR, BSR, MR, TCR, ODR, CDR), flushes the CDR
pipeline, resets `cdr_idx` to 0, clears the DMA buffer, and sets BSR INT (reset
interrupt).  Updates DRQ and IRQ output lines.

RST deassertion runs the same reset and then clears ICR, which is what
subtest 0 expects (ICR reads `$00` after `$80, $84, $0C`); the CDR pipeline
is flushed with the rest. The chip reset procedure clears both ODR and CDR to zero.  If ODR retained a
stale value across reset, subsequent CDR reads in target mode or with DB
asserted would incorrectly include any leftover ODR bits.  Clearing ODR during
reset ensures a clean starting state.

## 4. Object-model / shell surface

- The bus, `machine.scsi.bus` on the 68k machines: `phase`, `target`,
  `initiator`, `loopback`, the methods `attach_hd(path, id)` and
  `attach_cdrom(path, id)`, and `device[id]`.
- Each device, `scsi_device`: `type`, `model`, `model_name`, `vendor`,
  `product`, `revision`, `block_size`, `read_only`, `present`, its `image`,
  `info`, and the methods `insert` and `eject`.
- The 5380 is an `ncr5380` object; the bays a machine offers are its
  storage surface ([image_kind.md](../storage/image_kind.md)).

## 5. Checkpointing

The bus's block is written by `scsi_checkpoint` in one piece: the bus
signals, the command block, all eight device records (their sense state
included, so a save between a CHECK CONDITION and the driver's REQUEST
SENSE restores the sense) and the loopback flag. The image pointers are
kept apart, so the device records are plain data; each medium is its image
node's block, handed back to the slot by the description before the bus
loads. The staged transfer buffer is saved over its whole span with its
read cursor, so a transfer in flight round-trips exactly. A controller's
block carries the bus it drives ([scsi_53c96.md](scsi_53c96.md) §5).

## 6. Testing

- `tests/unit/suites/scsi_registers`, `scsi_bounds`, `scsi_checkpoint`,
  `scsi_msgsession`, `scsi_short_read`, `scsi96`, `scsi_mesh` and
  `scsi_cdrom` cover the 5380, the bus, the message phases and the other
  controllers.
- `se30-format-hd`, `se30-format-hd-apple230`, `iici-format-hd`,
  `scsi-second-bus`, `scsi-pending-checkpoint`,
  `checkpoint-select-timeout-bus` and `scsi-bare-volume`, plus the boot
  rows of every SCSI machine and the A/UX rows (`se30-aux-3`,
  `iix-aux3-boot`).

## 7. Known debts

None recorded.

## 8. See also

- [ncr-5380.md](../../../reference/hardware/scsi/ncr-5380.md) (reference): the chip.
- [loopback-card.md](../../../reference/hardware/scsi/loopback-card.md) (reference): the MacTest loopback card.
- [scsi_cdrom.md](scsi_cdrom.md), [scsi_53c96.md](scsi_53c96.md), [scripts53c8xx.md](pci/cards/scripts53c8xx.md): the CD-ROM device and the other controllers.
- [bare-volume-wrapper.md](../storage/bare-volume-wrapper.md): bare volumes on a SCSI hard disk.
