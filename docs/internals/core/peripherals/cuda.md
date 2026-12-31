# Cuda — the AV system-management MCU

Cuda (Apple 341S0788, firmware 2.37) is Egret's successor: a 68HC05 owning
ADB, PRAM, the real-time clock, the one-second tick, power control and the
I²C bus to the video-in chips. The AV Quadras are the first Macs to carry it.
Implementation: [src/core/peripherals/cuda.c](../../../../src/core/peripherals/cuda.c) /
[cuda.h](../../../../src/core/peripherals/cuda.h). Hardware reference:
[cuda.md](../../../reference/hardware/cuda.md), cited by section below.

## 1. Responsibilities & design

The model reproduces the host-visible wire protocol rather than executing the
68HC05. The usual argument applies (the boot-time surface is small, a core
brings pin wiring, second-CPU checkpoint state and a host↔MCU timing coupling
that threatens determinism), but this family has an unusual advantage: the
firmware **has been disassembled**, so the behavioral model is written against
what Cuda 2.37 actually does — not only against the host's view of it. That is
where the rejected-command list,
the exact PRAM geometry and the handshake polarities below come from.

Cuda and [egret.c](../../../../src/core/peripherals/egret.c) both live in
`src/core/peripherals/`, since each crosses family lines, and share one
transport engine,
[adb_mcu_link.c](../../../../src/core/peripherals/adb_mcu_link.c)
(`adb_mcu_t`, embedded in each chip): the receive and send buffers and the
transport state, the response header and the reply to an ADB command packet,
the two auto-poll packets that may wait (`adb_mcu_autopoll_t`) and the
auto-poll Talk, the send watchdog and the re-presentation of what it reaped,
the 1-second tick, and the pseudo-commands both answer alike (RdTime, WrTime,
Rd6805, RdPram, Wr6805, WrPram, APoll, SetAutoPoll, RdAutoRate, PwrDown).
What stays per chip, through `adb_mcu_ops_t`, is the pin handshake — Cuda's
ByteAck toggle, sync cycle and idle acknowledge — its own pseudo-commands
(I2C, RdDevList, Wr1SecMode with Mode3Clock, Reset), its rejection table and
PRAM-page check with their error packet, and the reply to an unknown packet
type. The engine also holds the microcontrollers' device selection
(`adb_autopoll_next`, the IOP ADB Driver ERS's rule), which the IIfx's SWIM
IOP uses too.

## 2. Key types & files

| File | Holds |
|---|---|
| `src/core/peripherals/cuda.c`, `cuda.h` | `cuda_t`: the pin handshake and sync cycle, Cuda's own pseudo-commands, the rejection table and PRAM-page check, the I²C bus, the object class |
| `src/core/peripherals/adb_mcu_link.c`, `adb_mcu_link.h` | the transport engine shared with Egret (`adb_mcu_t`, `adb_mcu_ops_t`, `adb_mcu_autopoll_t`) |
| `src/core/peripherals/rtc.c` | the clock and PRAM store the time and PRAM commands reach |

## 3. Behaviour

### 3.1 Transport

(Reference: [cuda.md](../../../reference/hardware/cuda.md) §2.3 for the
port-B bit map, §3.2 for the line states.)

VIA1's shift register (Cuda is the external shift clock) plus three port-B
pins:

| Pin | Direction | Line | Behavior |
|---|---|---|---|
| PB3 | host input | `vCudaTREQ` | Cuda's transaction request, active **low** |
| PB4 | host output | `vCudaBYTEACK` | a **level**, toggled once per byte |
| PB5 | host output | `vCudaTIP` | transaction in progress, active **low** |

The differences from Egret that matter: BYTEACK is a toggle rather than a
pulse, TIP is active-low where `sysSes` was active-high, and Cuda runs a
**sync cycle** at init that Egret has no analogue for.

### 3.2 The three flows

(Reference: [cuda.md](../../../reference/hardware/cuda.md) §3.3–§3.5 for
the three flows, §3.6 for the packet formats.)

**Host → Cuda (command packet).** The host puts the SR in output mode, writes
the first byte, then asserts TIP. Each further byte is written to the SR and
announced with a BYTEACK toggle. Negating TIP ends the packet, which is when
the model processes it.

**Cuda → host (response or unsolicited).** Cuda asserts TREQ and clocks the
attention byte into the SR. The host answers by asserting TIP; every BYTEACK
toggle clocks the next byte. **TREQ rises with the last byte** — that is the
host's per-byte "was this the last?" test. When the host terminates the
transaction, Cuda clocks one extra **idle acknowledge** byte, which
`CudaMgr`'s `@waitIdleAck` spin-waits on.

**The sync cycle (`CudaInit`).** With the bus idle, the host asserts BYTEACK
alone. Cuda asserts TREQ and clocks a byte; when BYTEACK rises it negates TREQ
and, after a delay, clocks the idle acknowledge. The cycle's documented
purpose is to silence every asynchronous source (autopoll, RTC, power), so the
model disables them here.

#### 3.2.1 The delay is load-bearing

(Reference: [cuda.md](../../../reference/hardware/cuda.md) §3.5 and §5 —
the idle acknowledge is a real byte that must arrive late.)

Cuda's idle acknowledge arrives ~25 µs after TREQ negates, and the host
*clears the SR interrupt first*. Pushing the byte synchronously means the host
consumes it before it is looking, `CudaInit` never sees its acknowledge, and
the ROM reaches `DeadCuda` and plays death chimes. So Cuda-initiated bytes go
through a scheduled delayed push.

Each further response byte is paced too: Cuda clocks it one byte time
(`CUDA_BYTE_NS`, 65 µs — the "byte transfer nominal ~65 µs incl. handshake"
of the reference) after the host's ByteAck toggle, not inside it.  A RdTime
round trip then costs about ten byte times, as on the real part, which code
that times Cuda by iteration count relies on: MacTest Pro's Keyboard
Controller test waits for two RTC ticks out of one 4096-call RdTime budget
and failed when every call took a fifth of a millisecond.

The mirror-image hazard: a *stale* delayed push must never land inside the
next transaction, or it sets the SR interrupt out of phase and garbles the
byte stream. The polled `CudaRdXByte` path (used for the very early PRAM reads,
before the Cuda Manager exists) legitimately consumes an in-flight byte as its
idle acknowledge and moves straight on. Any new bus activity — a shift-out, or
starting a fresh response — therefore cancels whatever push is pending.

Two rules keep a host that masked interrupts for longer than a poll period in
step (Mac OS 8.1's LocalTalk driver, 21 ms for each frame it sends):

- The idle acknowledge is followed by a gap (`CUDA_IDLE_GAP_NS`) before a
  waiting packet is presented. Its attention byte on the heels of the
  acknowledge would share one SR interrupt with it, and be lost.
- An unsolicited packet — auto-poll data, the tick — keeps TREQ asserted until
  the host takes it, as the chip does; the send watchdog withdraws it after a
  second only (`ADB_MCU_UNSOLICITED_ABANDON_NS`), a solicited reply after 20 ms.

### 3.3 Command surface

(Reference: [cuda.md](../../../reference/hardware/cuda.md) §3.6 for the
packet formats, §3.7 for the pseudo-command set, §2.5 for the PRAM.)

Response packets are `[attn][pktType][flags][cmd]` then data; error packets
are the 5-byte `[attn][errorPkt][code][pktType][cmd]` (the host reads the
fifth byte only for `errorPkt`).

Implemented: RdTime/WrTime against the RTC, RdPram/WrPram and Rd6805/Wr6805
over the PRAM window, APoll/SetAutopoll, Wr1SecMode, Reset, RdDevList (`$1A`,
the 16-bit bitmap of ADB addresses the firmware polls, high byte first —
built from where the keyboard and mouse live now), PwrDown (`$0A`: pulses
`cuda_power_off`, which the AV Quadras and every PowerPC board connect to
`system_power_off`, so a guest Shut Down switches the machine off; a board
that leaves it unconnected keeps running into the OS's "safe to switch off"
box), and accept-and-log for the rest.

RdDevList is the command the Macintosh never sends and AIX cannot do
without: its `cfgcuda` method defines the keyboard and mouse adapters from
the bits (address 2 → `cudaka0`, 3 → `cudama0`).  A model that answers zero
describes a machine with no keyboard, and the graphics console configures
without one — output only, forever.

**Twelve of Apple's pseudo-commands are rejected by this firmware** —
`$04 $05 $06 $0F $15 $17 $18 $1C $1D $1E $1F $20` — returning an `errorPkt`
with code 2, as does anything above `MaxPseudoCmd`. A model must *reject*
them, not implement them; the dispatch table in the firmware is where that
list comes from.

**PRAM is one 256-byte page.** A nonzero address high byte is rejected with
error code 4 — again from the firmware, which builds its access stub in RAM
and range-checks the page.

### 3.4 Interrupt masking

(Reference: [cuda.md](../../../reference/hardware/cuda.md) §4.6.)

Cuda transactions mask only to **IPL 3**, not 7. A model that assumes atomicity at IPL 7 starves the DMA, DSP and
MIDI interrupts that live above it. Nothing in the emulator masks on Cuda's
behalf, so this is satisfied by construction — recorded here because it is the
kind of thing a future "optimization" would break.

### 3.5 The I²C bus — pseudo-command `$22`

(Reference: [cuda.md](../../../reference/hardware/cuda.md) §3.10.)

`$22` (`RdWrIIC`) is the only route to the video-in chips. In the host
driver's wire format the first parameter byte is the I²C slave address and its
**bit 0 is the direction** (even = write, odd = read); the remaining header
bytes are what goes on the I²C wire, which for these parts means the
subaddress first. Writes get the ordinary 4-byte acknowledgement; reads append
the data bytes to it. The board populates the bus: on the AV it holds the two
Philips slaves (`$8A`/`$8B` DMSD, `$B8`/`$B9` VDC), on other machines their own
parts (Control's synthesiser, the Gossamer's SPD EEPROMs); an address no slave
answers gets an error packet and a warning.
The chips themselves are [vdc.md](../../machines/av/vdc.md); the AV family puts
them on the bus through `cuda_connect_i2c` (`av_vdc_connect`), so
the model includes no family header.  The bus is one typed interface
(`cuda_i2c_ops_t`: a read that returns a count or -1, a write that returns
whether a slave answered) that the board connects; unconnected, every slave
NAKs.

The same model serves the Power Macs' Cuda. There the bus carries what the
board attaches: TNT's Control pixel-clock synthesiser (`$50`, write-only),
the Gossamer's whole bus (DIMM SPD and the rest), or nothing at all (PDM).
A slave nobody claims gets an error packet, as a NAK does on the wire. The
ROMs and System 7.5 tell an empty socket from a fitted part that way:
System 7.5's TV patch builds Gestalt `'tv  '` from the TV-tuner parts that
answer at `$41`/`$4F`/`$80`/`$C1`. When every probe was acknowledged, a 7500
claimed a video decoder, and the `'jbtv'` digitizer then bus-errored at
startup.

### 3.6 The auto-poll packet queue

An auto-poll packet carries key transitions already taken from the
device, so it is never thrown away short of a sync or reset. While one is
on its way to the host the next Talk may already have built another
(`adb_mcu_autopoll_t.pkt`). If the host then leaves the first unclaimed
(the send watchdog reaps it) or starts a command over it (a collision),
it goes back to the head of the queue and the newer one waits behind it
(`adb_mcu_autopoll_requeue`; Egret does the same). Copying the returning
packet over the waiting one instead would lose a report: with
`keyboard.type` running ahead of the polls, a `[B8 0E]` report (Shift up,
`e` down) would vanish, leaving Shift down and the `e` gone.

## 4. Object-model / shell surface

The chip is a `cuda` object, built by the AV Quadras, the boards that use
`rbv_board.c` with a Cuda, and every PowerPC board. It has no attributes
or methods; it declares its timers as scheduler events — `adb_talk`,
`resend`, `sendto` and `tick` are the shared engine's, `push`, `gap`, `reset`
and `treqrel` Cuda's own — so they are saved and shown under its node. The ADB
devices it polls are the shared ADB device nodes ([adb.md](adb.md)).

## 5. Checkpointing

`cuda_checkpoint`/`cuda_load` save the chip's block, and the engine's state
is its own block after it. At power-on the host side of the handshake goes
down (`cuda_host_power_cycle`) while the Cuda, battery-powered, keeps its
state; the self-re-arming tick runs from power-on, and a power cycle leaves
the running one alone, so a loaded machine's tick is the checkpoint's.

## 6. Testing

- `tests/unit/suites/egret` and `tests/unit/suites/adb` cover the shared
  transport engine and its auto-poll queue;
  `tests/unit/suites/vdc` links the real `cuda.c` for the AV's I²C video-in
  chips.
- Every Cuda board's boot rows run it: `suite-av`, `suite-pdm`,
  `suite-tnt`, `suite-tnt-1997` and `suite-gossamer`; `soft-power-off`
  checks the power-off output PwrDown pulses.

## 7. Known debts

Autopoll uses
the shared ADB device model rather than reproducing the firmware's polling
state machine.

## 8. See also

- [cuda.md](../../../reference/hardware/cuda.md) (reference): the chip, cited by section above.
- [adb.md](adb.md): the shared ADB bus and devices.
- [rtc.md](rtc.md): the clock and PRAM store.
