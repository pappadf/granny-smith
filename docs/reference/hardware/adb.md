# Apple Desktop Bus (ADB)

The Apple Desktop Bus is a single-master, multi-slave serial bus used for low-speed
input devices (keyboard, mouse, graphics tablets). This document covers the ADB
implementation in the Macintosh SE/30, IIx, and IIcx, which all share the same
hardware architecture and ROM-level ADB code.

## Hardware Architecture

### Two-Chip Design

The ADB subsystem uses a two-chip arrangement:

| Component | Role |
|-----------|------|
| **ADB transceiver IC** (Apple 342S0440-B) | 4-bit microcontroller that drives the ADB bus, converts TTL to/from open-collector variable-pulse-width signalling, performs automatic polling, and detects service requests |
| **VIA1** (6522-compatible) | Provides the CPU-visible interface: shift register for byte-serial transfers, port B bits for transaction state control and interrupt signalling |

There is no independent "ADB register file" that software reads or writes. All ADB
interaction goes through VIA1 registers.

The ADB transceiver IC (Apple part 342S0440-B) is a mask-programmed **PIC16CR54**
microcontroller. Its firmware has been extracted via die imaging by the
reverse-engineering community.

This two-chip arrangement is the design of the SE/30/IIx/IIcx generation — the
SE/30's wiring is given in [se30.md](../machines/glue/se30.md) §"ADB Subsystem
Wiring". Later machines folded the transceiver into a single system-management
microcontroller with its own CPU-visible interface: Egret on the MDU-family
machines ([egret.md](egret.md) §1) and Cuda on the AV machines
and later ([cuda.md](cuda.md) §1).

### Architecture Diagram

```
68030 CPU ──MMIO──► VIA1 (SR/ACR/PCR/IFR/IER + ports)
                      │
                      │ 8-bit serial via Shift Register
                      │ + ST0/ST1 transaction-state lines
                      │ + vADBInt status line
                      ▼
                ADB Transceiver IC
                (Apple 342S0440-B)
                      │
                      │ Open-collector ADB line
                      │ (variable pulse-width encoding)
                      ▼
                   ADB Bus
                   ├── Keyboard
                   ├── Mouse
                   └── Other ADB devices
```

### Model-Specific Differences

The ADB interface circuit differs between:

- **SE and SE/30**: No keyboard power-on feature. The POWER.ON pin (pin 2 on the
  ADB connector) is not connected.
- **IIx and IIcx** (and other Mac II family): Keyboard power-on supported. A key on
  the ADB keyboard momentarily grounds the POWER.ON pin to switch on the power
  supply.

At the VIA memory-map level, all three machines present **identical base addresses**
and the same ADB transaction sequencing model. The SE/30 ROM is identical to the
IIx ROM.

### ADB Connector

4-pin mini-DIN connector (active devices limited to 3 daisy-chained, cables max 5m):

| Pin | Signal | Description |
|-----|--------|-------------|
| 1 | ADB | Bidirectional data bus. Open-collector, pulled up to +5V through 470 ohm |
| 2 | POWER.ON | Keyboard power-on (Mac II family only; NC on SE/SE/30) |
| 3 | +5V | +5 volts (all ADB devices combined must not draw more than 500 mA) |
| 4 | GND | Ground |

### Electrical Characteristics

| Parameter | Min | Max |
|-----------|-----|-----|
| Low input signal voltage | -0.2 V | 0.8 V |
| High input signal voltage | 2.4 V | 5.0 V |
| Low output signal voltage | — | 0.45 V (at 12 mA) |
| High output signal voltage | 2.4 V | — |
| Device output current when off | — | -20 uA (at 0.4 V) |
| Device input capacitance | — | 150 pF |

## Memory Map and VIA Registers

### VIA Base Addresses

All three target machines use identical addresses (from ROM universal tables):

| Model | VIA1 Base | VIA2 Base |
|-------|-----------|-----------|
| SE/30 | `0x50F00000` | `0x50F02000` |
| IIx   | `0x50F00000` | `0x50F02000` |
| IIcx  | `0x50F00000` | `0x50F02000` |

Note: Classic Mac hardware often partially decodes I/O address lines, creating
register aliases. Use canonical base addresses only.

### VIA Register Offsets

Registers are accessed at sparse 0x200-byte steps from the VIA base:

| Offset | Register | Name |
|--------|----------|------|
| `0x0000` | vBufB | Data Register B (port B) |
| `0x0400` | vDirB | Data Direction Register B |
| `0x0600` | vDirA | Data Direction Register A |
| `0x0800` | vT1CL | Timer 1 Counter Low |
| `0x0A00` | vT1CH | Timer 1 Counter High |
| `0x1000` | vT2CL | Timer 2 Counter Low |
| `0x1200` | vT2CH | Timer 2 Counter High |
| `0x1400` | vSR | Shift Register |
| `0x1600` | vACR | Auxiliary Control Register |
| `0x1800` | vPCR | Peripheral Control Register |
| `0x1A00` | vIFR | Interrupt Flag Register |
| `0x1C00` | vIER | Interrupt Enable Register |
| `0x1E00` | vBufA | Data Register A (port A) |

### ADB-Relevant VIA1 Port B Bits

| Bit | Mask | Name | Function |
|-----|------|------|----------|
| 3 | `0x08` | vADBInt | ADB interrupt / service request (active low) |
| 4 | `0x10` | vADBS1 (ST0) | ADB transaction state bit 0 |
| 5 | `0x20` | vADBS2 (ST1) | ADB transaction state bit 1 |

### VIA Shift Register Modes (ACR bits 4-2)

| ACR bits 4-2 | Mode | Direction |
|--------------|------|-----------|
| `111` (7) | Shift out under external clock (CB1) | CPU → transceiver |
| `011` (3) | Shift in under external clock (CB1) | Transceiver → CPU |

The OS switches modes with:
- `ORI.B #$1C, vACR` — sets bits 4-2 to `111` (shift-out)
- `BCLR #4, vACR` — clears bit 4, leaving `011` (shift-in)

### VIA Interrupt Sources for ADB

| IFR Bit | Source |
|---------|--------|
| 2 (IFR_SR) | Shift register — "complete 8 shifts" |
| 7 | Any enabled interrupt (summary bit) |

IER bit 7 controls set/clear: writing with bit 7 = 1 sets enables, bit 7 = 0 clears.

**Important**: In shift-register mode 7 (shift-out under external clock), the VIA's
internal SR timer must NOT fire IFR_SR. On the SE/30, mode 7 means the ADB
transceiver (GLU) controls timing. A spurious IFR_SR causes the ADB handler to
enter a polling loop at the wrong time, blocking level-1 interrupts and hanging
the machine.

## ADB Transaction State Machine

### States

Two signal lines (ST0, ST1) from VIA1 port B to the transceiver define the current
transaction state:

| ST1 | ST0 | State | Meaning |
|-----|-----|-------|---------|
| 0 | 0 | 0 | Start a new command |
| 0 | 1 | 1 | Transfer data byte (even) |
| 1 | 0 | 2 | Transfer data byte (odd) |
| 1 | 1 | 3 | Idle |

The default transaction state after startup/reset is **3 (idle)**.

### Transaction Sequence

1. ADB Manager writes the command byte to VIA shift register (SR)
2. ADB Manager sets ST1/ST0 = 00 (state 0: start command)
3. Transceiver shifts the command byte in from VIA, converts to ADB protocol,
   transmits on bus
4. VIA fires IFR_SR interrupt when byte transfer completes
5. ADB Manager alternates between states 1 and 2 for each data byte:
   - **Listen**: bytes shift out from VIA → transceiver → device
   - **Talk**: bytes shift in from device → transceiver → VIA
6. After last byte, ADB Manager sets state to:
   - **0** to send another command, or
   - **3 (idle)** where the transceiver auto-repeats the last Talk command every ~11 ms

```
OS/ADB Manager          VIA1 (SR + ports)       ADB Transceiver        ADB Device
      |                       |                       |                    |
      |-- Write cmd to SR --> |                       |                    |
      |-- Set ST=00 -------> |-- Shift byte -------> |                    |
      |                       |                       |-- Attention+Sync+Cmd -->|
      |<- IFR_SR interrupt -- |                       |                    |
      |                       |                       |                    |
      |-- Set ST=01 -------> |                       |<-- Data byte 0 ---|
      |<- IFR_SR interrupt -- |<- Shift byte in ----- |                    |
      |                       |                       |                    |
      |-- Set ST=10 -------> |                       |<-- Data byte 1 ---|
      |<- IFR_SR interrupt -- |<- Shift byte in ----- |                    |
      |                       |                       |                    |
      |-- Set ST=11 (idle) -> |                       |                    |
      |                       |     (auto-poll every ~11ms in idle)        |
```

## ADB Command Byte Format

```
Bit 7  6  5  4    3  2    1  0
    |  address  | cmd  | reg  |
    └──────┬────┘ └──┬──┘ └─┬──┘
     4-bit addr  2-bit   2-bit
     (0-15)      type    register
```

### Command Types

| Bits 3-2 | Command | Description |
|----------|---------|-------------|
| 00 | SendReset | Reset all devices to power-on state (address field ignored) |
| 01 | Flush | Clear device's internal data buffers |
| 10 | Listen | Host sends data bytes to device register |
| 11 | Talk | Host reads data bytes from device register |

### Key Command Bytes

| Byte | Meaning |
|------|---------|
| `0x00` | SendReset |
| `0x20` | Keyboard Flush |
| `0x2C` | Keyboard Talk R0 |
| `0x2F` | Keyboard Talk R3 |
| `0x30` | Mouse Flush |
| `0x3C` | Mouse Talk R0 |
| `0x3F` | Mouse Talk R3 |

## ADB Bus Protocol

### Signals

| Signal | Generated by | Description |
|--------|-------------|-------------|
| Attention | Computer | Long low pulse (800 us) marking start of every command |
| Sync | Computer | Short high pulse (65 us) following Attention, establishes bit timing |
| Global Reset | Computer | Bus held low for >= 3.0 ms; all devices reset |
| Service Request | Device | Device holds bus low for 140-260 us during stop bit to request service |

### Bit Encoding

Each bit is a "bit cell" consisting of low-then-high, distinguished by the
relative duration of the low portion:

- **"0" bit**: 65 us low, 35 us high (65% low time)
- **"1" bit**: 35 us low, 65 us high (35% low time)
- Total bit cell: 100 us nominal

### Timing Specifications

| Parameter | Nominal | Host Tolerance | Device Tolerance |
|-----------|---------|---------------|-----------------|
| Bit-cell time | 100 us | +/-3% | +/-30% |
| "0" low time | 65 us | 65% +/-5% | 65% +/-5% |
| "1" low time | 35 us | 35% +/-5% | 35% +/-5% |
| Attention low time | 800 us | +/-3% | — |
| Sync high time | 65 us | +/-3% | — |
| Stop bit low time | 70 us | +/-3% | +/-30% |
| Global Reset low time | 3 ms min | 3 ms min | 3 ms min |
| Service Request low time | 300 us | — | +/-30% |
| Stop-to-start time | 200 us | 140 us min / 260 us max | 140 us min / 260 us max |

### Error Conditions

- If bus stays low >= 3.0 ms, all devices interpret as Global Reset
- If bus stays high beyond max bit-cell time during a transaction, all devices
  ignore the command and wait for the next Attention signal

## ADB Devices

### Default Addresses

| Address | Device Type | Example |
|---------|------------|---------|
| `$00-$01` | Reserved | — |
| `$02` | Encoded devices | Keyboard |
| `$03` | Relative devices | Mouse |
| `$04` | Absolute devices | Graphics tablet |
| `$05-$07` | Reserved | — |
| `$08-$0F` | Any other | — |

Although ADB can address 16 devices, daisy-chaining more than 3 is not recommended
due to connector resistance and signal degradation.

### Device Registers

Each device may have up to 4 registers (0-3), each 2-8 bytes:

| Register | Purpose |
|----------|---------|
| 0 | Primary data register (key events, mouse movement). Must have data when device asserts SRQ |
| 1 | Device-specific data |
| 2 | Device-specific data (e.g., modifier key state on keyboards) |
| 3 | Status and identification: device address (bits 11-8), handler ID (bits 7-0), SRQ enable (bit 13) |

### Register 3 Bit Layout

| Bit | Description |
|-----|-------------|
| 15 | Reserved (must be 0) |
| 14 | Exceptional event, device specific (always 1 if unused) |
| 13 | Service Request enable (1 = enabled) |
| 12 | Reserved (must be 0) |
| 11-8 | Device address |
| 7-0 | Device Handler ID |

### Reserved Device Handler IDs

| ID | Function (via Listen R3) |
|----|--------------------------|
| `$FF` | Initiate self-test |
| `$FE` | Change address if no collision detected |
| `$FD` | Change address if activator is pressed |
| `$00` | Change address and enable fields to new values |

`$00` as a Talk R3 response indicates self-test failure.

### Service Request (SRQ)

When a non-active device has data, it asserts SRQ by holding the bus low during the
stop bit of any transaction (140-260 us beyond normal duration). The transceiver
reflects this as VIA1 port B bit 3 going low. The ADB Manager then polls each device
with Talk R0 until it finds the requester.

The last device to send data becomes the "active device" and receives automatic
Talk R0 polling every ~11 ms while idle.

## Keyboard

The keyboard's key matrix, key codes and Register 2 semantics are covered in
[keyboard.md](keyboard.md).

### Register 0 (Talk R0) — 2 Bytes

| Byte | Bit 7 | Bits 6-0 |
|------|-------|----------|
| 1 | Key status (0 = down, 1 = up) | ADB key code (7-bit) |
| 2 | Key status (0 = down, 1 = up) | ADB key code (7-bit) |

- Two key events can be reported per Talk R0
- Idle (no keys): `0xFF 0xFF`
- Key codes are 7-bit ADB virtual key codes (0x00-0x7F)
- Key-up transition codes = key-down code with bit 7 set

### Register 2 (Modifier Keys) — 2 Bytes

**Apple Standard Keyboard:**

| Bit | Key |
|-----|-----|
| 15 | Reserved |
| 14 | Delete |
| 13 | Caps Lock |
| 12 | Reset |
| 11 | Control |
| 10 | Shift |
| 9 | Option |
| 8 | Command |
| 7-0 | Reserved |

**Apple Extended Keyboard** adds:

| Bit | Key |
|-----|-----|
| 7 | Num Lock/Clear |
| 6 | Scroll Lock |
| 2 | LED 3 (Scroll Lock) |
| 1 | LED 2 (Caps Lock) |
| 0 | LED 1 (Num Lock) |

A 0 indicates key is down or LED is on. LEDs can be set via Listen R2.

#### Listen R3's handler byte is a command, not a value

`Listen R3` carries `[address | flags, handler]`, and the handler byte
selects an operation: `$FE` (and `$00`) move the device to the new address
and **preserve** the handler ID, `$FF` is self-test, `$FD` is
"move if the activator is pressed", and only a plain ID is adopted as the
handler (a real device adopts only IDs it implements). Storing `$FE`
literally breaks any host that reads R3 back to verify an enumeration
move: Mac OS never does, but Copland's ADB server does — it moved the
mouse, read back handler `$FE`, concluded "not a mouse", and dropped the
device (its verbose boot console prints `ADB device @ 0 = 3-FE` when this
model gets it wrong).

#### Bit 13 is taken from the `$00` form only

`adb_device_t` carries `srq_enabled` as real per-device state, set at reset
and written by **Listen R3 with handler `$00`** — the form Guide 2e
`:7810-7812` names: *"To disable a device's ability to send a Service
Request signal, set bit 13 in register 3 to 0 by using a Listen Register 3
command with a Device Handler ID of `$00`… To enable the Service Request
ability, set this bit to 1."*

The `$FE` form moves the address and leaves bit 13 alone. Nothing ties bit
13 to `$FE`, and the two readings are not symmetric in cost: a host that
moves a device with `$FE` and a bare address in bits 11–8 would, on the
other reading, silently switch that device's Service Request off and stop
receiving its input unasked.

The state is real, not readback: a device with bit 13 clear still answers
when it is polled, but it no longer raises the SRQ path — neither the VIA
transceiver's `adb_idle_talk_event` nor the shared `adb_autopoll_next`
counts it as "another device is asking". If it did not change behaviour the
bit would be decoration.

#### What a Talk R3 answers

Byte 0 is **not** the bare address. Per the table above it is bit 14 set
("exceptional event … always 1 if unused"), bit 13 = `srq_enabled`, bits
11–8 the address — so an ordinary idle device answers `$6X`. That value is
*derived* from the bit table, not quoted: the Guide has register-0 and
register-2 content tables per device (8-4, 8-7, 8-8, 8-10, 8-11) and no
register-3 one. The model once answered `$0X` — bits 14 and
13 both clear, which reads as "an exceptional event is in progress and I
cannot service-request".

#### Caps Lock is a locking switch, and that has consequences

Caps Lock is the only key here that is a mechanically *locking* switch rather than a
momentary contact, so it is the only one that can already be down when the machine is
powered on, and the only one whose state a bus reset does not change. Granny Smith
models both halves of that:

- `adb_reset()` clears every other key but keeps a latched Caps Lock, so Register 2
  keeps reporting it. Register 2 is the only place the latch is visible *as state*.
- `kbd_relatch_capslock()` re-reports it as a fresh Register 0 key-down after anything
  that clears what the keyboard last sent — **a reset and a Flush**. A matrix-scanning
  keyboard reports changes against its own internal map, and that map is what those
  events clear, so the next scan sees the still-closed switch as new.

The second half is what makes "latch Caps Lock, then start the machine" reach software
at all, and the Flush is the easy one to miss: the Mac ROM's ADB init is SendReset →
enumerate → **Flush each device**, so a key-down replayed only at the reset is
discarded microseconds later.

It matters because classic Mac OS never reads Register 2 — measured as zero Talk R2
commands across full boots of System 7.0.1 and 7.5 on three machines. It builds
`KeyMap` from the Register 0 transition stream, and `KeyMap` is what software actually
tests: Copland's boot blocks pick between the NuKernel loader and an ordinary boot on
`btst #1,($017B).w`, the KeyMap bit for key `$39`.

### Handler IDs

- Standard Keyboard: `$02` (Apple Standard), `$01` (old)
- Extended Keyboard: `$02` default, `$03` enables separate right-hand modifier codes

## Mouse

The mouse device model and its handler IDs are covered in
[mouse.md](mouse.md).

### Register 0 (Talk R0) — 2 Bytes

| Bit | Meaning |
|-----|---------|
| 15 | Button status (1 = up, 0 = down) |
| 14-8 | Y move counts (7-bit signed, two's complement) |
| 7 | Not used (always 1 for single-button mouse) |
| 6-0 | X move counts (7-bit signed, two's complement) |

- Positive Y = down, negative Y = up
- Positive X = right, negative X = left
- Range: -64 to +63
- Idle (no movement, button up): `0x80 0x80`
- Deltas are accumulated and reset after each Talk R0

### Handler IDs

- `$01`: 100 +/-10 counts per inch (default on startup/reset)
- `$02`: 200 +/-10 counts per inch
- `$04`: Apple Extended Mouse protocol (below)

### Extended Mouse Protocol (Handler `$04`)

A mouse that accepts handler `$04` reports Register 0 in up to 8 bytes.  The
first two are the 2-byte format above (button 0 and Y bits 6-0; button 1 and
X bits 6-0); each byte after them adds three bits of each delta and two
buttons, active-low like the first:

| Byte | Bit 7 | Bits 6-4 | Bit 3 | Bits 2-0 |
|------|-------|----------|-------|----------|
| 2 | button 2 | Y bits 9-7 | button 3 | X bits 9-7 |
| 3 | button 4 | Y bits 12-10 | button 5 | X bits 12-10 |
| 4 | button 6 | Y bits 15-13 | button 7 | X bits 15-13 |

The deltas are two's complement over however many bits the packet carries
(13 in a 4-byte report: -4096 to +4095).  Register 1 holds an 8-byte device
record: a 4-byte device ID, the resolution in counts per inch (word), the
device class (`1` = mouse, `2` = trackball, ...) and the number of buttons.

The Cursor Device Manager in the 1992 and later ROMs (`CrsrDevReInit`) asks each mouse for handler `$04` after every ADB reinit,
confirms with Talk R3, reads Register 1, and from then on decodes the wide
deltas (`CrsrDevHandleADB`).  A mouse that refuses is tried with `$02`, then
left at `$01`.  Older ROMs' mouse drivers read two bytes only.

The Cursor Device Manager also shapes timing: the first report between two
VBLs sets the motion for the next one, and any further reports in the same
frame go into an error term spread over the following VBLs (up to eight).
Motion the device delivers faster than one report per frame therefore
arrives late and evenly paced, which is why a wide report beats more
frequent narrow ones.

The emulated mouse accepts `$04` and then always sends the 4-byte report
(buttons 1-5 up).  It uses deltas beyond +-63 only after the host has read
Register 1: MkLinux DR3 selects `$04` for its middle and right buttons but
never reads Register 1, and decodes only bits 6-0 of each delta.

## ROM and OS Interaction

### Boot Sequence (ADB Init)

1. ROM calls `_ADBReInit`
2. `SendReset` (`0x00`) sent to reset all devices to defaults
3. `Talk R3` sent to addresses 1-15 to enumerate connected devices
4. Start Manager resolves address conflicts via `Listen R3` with handler ID `$FE`
   (move device if no collision detected)
5. ADB device table built with default address, current address, and handler ID
6. Normal polling begins via `RunADBRequest` / VBL handler

### Address Conflict Resolution

At startup, if multiple devices share an address:
1. Start Manager sends Talk R3 — colliding devices detect collision
2. Losing device sets internal collision flag and disables movable address
3. Start Manager sends Listen R3 with handler ID `$FE` and new address — the
   non-colliding device moves
4. Repeat until Talk R3 times out (no more devices at that address)
5. Move one device back to the default address
6. Proceed to next address

### ADB Manager Traps

| Trap | Function |
|------|----------|
| `_ADBReInit` | Reinitialise bus: SendReset, rebuild device table |
| `_ADBOp` | Queue a Talk/Listen/Flush/SendReset (always asynchronous) |
| `_CountADBs` | Return number of ADB devices |
| `_GetIndADB` | Get device info by index |
| `_GetADBInfo` | Get device info by address |
| `_SetADBInfo` | Set device info |

`_ADBOp` is always asynchronous — it returns queueing success, not command success.
Completion is delivered via a completion routine callback.

### Polling Protocol

After startup:
1. ADB Manager sends Talk R0 to address `$03` (mouse, the default active device)
2. Transceiver repeats this Talk R0 every ~11 ms while idle
3. If a device asserts SRQ, the ADB Manager polls each device with Talk R0 until
   it finds the requester
4. The responding device becomes the new active device
5. The ROM's ADB VBL task fires every ~30 ticks (~500ms) to check device state

## SE/30 OS-Level Interrupt Handler (FDBShiftInt)

The ROM ADB handler uses a coroutine-style resume mechanism. Each wait routine
saves its return address to `ShiftIntResume($138(A3))`. When the next SR
interrupt fires, `FDBShiftInt` jumps directly to that saved address.

### FDBShiftInt Entry (Coroutine Dispatcher)

```
FDBShiftInt:
    MOVEA.L  ADBBase,A3             ; A3 → ADB globals (from low-mem $0CF8)
    MOVEA.L  ShiftIntResume(A3),A0  ; A0 → resume address
    BTST     #vFDBInt,vBufB(A1)     ; test bit 3 of port B (sets Z flag)
    JMP      (A0)                   ; jump to resume handler (Z flag preserved)
```

The resume handler sees the Z flag from `BTST #3`:
- bit 3 = HIGH → Z=0 → `BNE` branches are taken
- bit 3 = LOW → Z=1 → `BNE` branches fall through

### Coroutine Mechanism

Each handler uses `BSR` to "call" a wait routine. The wait routine pops the
return address from the stack and saves it as `ShiftIntResume`, then does `RTS`
to return from the ISR. When the next VIA SR interrupt fires, `FDBShiftInt`
dispatches to the saved address, effectively resuming execution after the `BSR`.

```
; Caller:
    BSR.W   @getNextByte        ; "call" — pushes return addr, enters getNextByte
    ; execution resumes HERE on the next SR interrupt
    BNE.S   @noSRQ              ; Z flag set by FDBShiftInt's BTST #3

; @getNextByte:
    MOVE.B  vSR(A1),D0          ; read the byte from VIA shift register
    MOVE.B  D0,buffer(A3,cnt)   ; store in data buffer
    ADDQ.B  #1,fDBCnt(A3)       ; increment byte counter
    EOR.B   D1,vBufB(A1)        ; toggle ST bits (handshake with transceiver)
    MOVE.L  (A7)+,ShiftIntResume(A3) ; save return addr as resume point
    RTS                         ; return from ISR
```

### vADBInt (Bit 3) Semantics During Talk Reply

| Bit 3 Value | Z Flag | Meaning |
|-------------|--------|---------|
| 1 (HIGH) | 0 (clear) | Data present / line idle — continue fetching bytes |
| 0 (LOW) | 1 (set) | End of transfer or SRQ asserted — exit fetch loop |

The emulator sets bit 3 via `set_adb_int()`:
- **Real data byte**: `set_adb_int(true)` → bit 3 = HIGH → "more data"
- **Dummy end-of-transfer byte**: `set_adb_int(false)` → bit 3 = LOW → "done"

### Key Resume Handlers

| Handler | Set By | Purpose |
|---------|--------|---------|
| `@SendExit` | `@sendCmd` | Awaits command byte shift completion |
| `@waitForInput` | `@SendExit` | Awaits first reply byte; switches ACR to shift-in |
| `@getNextByte` | `@waitForInput`, self | Reads subsequent reply bytes from SR |
| `@sendByte` | Listen data phase | Shifts out data bytes to device |

### Three-Interrupt Sequence for a 2-Byte Talk Reply

| Interrupt | Bit 3 | Z | Action | fDBCnt |
|-----------|-------|---|--------|--------|
| 1st | 1 (data available) | 0 | Switch to shift-in mode, clear IFR_SR, toggle state; deliver byte 0 | 0 |
| 2nd | 1 (more data) | 0 | Read byte 0 from SR, deliver byte 1, toggle state | 1 |
| 3rd | 0 (done) | 1 | Read byte 1, exit fetch loop at `@fetchDone` | 2 |

The third interrupt delivers a dummy byte that is not consumed; bit 3 = 0 signals
end of data.

**No-reply scenario**: bit 3 = 0 on the first EVEN byte → sets fDBFlag bit 1
("no reply", `$408070DA`). The byte is still read into the buffer and the ROM
goes on to the ODD byte, whose bit 3 it reads as the **Service Request** line
(`$40807124`: low → fDBFlag bit 2 + `$15D` bit 3 → rescan every device from
`$408071F2`). The completion routine is *not* called on this path — the
no-reply exits through `$4080719C` (next device of an SRQ scan) or `$40807184`
(resume the auto-poll, `$4080724C`) — so the byte count is never seen by a
service routine. In init mode (`$15D` bit 5, the boot enumeration) the ROM
jumps to the completion routine straight from the no-reply EVEN byte with the
count still 0, and the enumerator tests fDBFlag bit 1.

The line therefore means something different in each phase, and the model
delivers it accordingly (`adb_deliver_next_byte`):

| Phase | bit 3 low means | Emulator |
|-------|-----------------|----------|
| CMD completion | SRQ at command time: re-queue this command, run the poll (`$40807046`) | always high |
| first EVEN byte | device did not answer | low for `reply_len == 0` |
| first ODD byte | some device is service-requesting | low only if a device with data has R3 bit 13 set |
| later EVEN byte | end of data → completion routine | low (the end-of-transfer dummy) |

Pulling the ODD byte low after every idle poll used to make the ROM set its
SRQ-pending bit each time and never leave the scan loop: two explicit Talk R0s
every ~12 ms for the life of the machine, and no transceiver auto-poll at all.

### Data Replay Phase (Phase 2)

This phase belongs to the RAM-resident ADB manager that System 7.0.1 installs (and to the later
ROMs, which carry the same code); the `$0178` ROM does not contain it. After the completion handler
processes received data, the manager replays processed
data back to the VIA SR using a separate function. This function reads from a
buffer, writes each byte to VIA SR, and toggles EVEN/ODD on port B:

```
; Data replay function (ROM $4F466):
    MOVEA.L  $134(A3),A0         ; buffer pointer
    MOVE.B   (A0)+,$1400(A1)     ; write byte TO VIA SR
    MOVE.L   A0,$134(A3)         ; update pointer
    SUBQ.B   #1,$163(A3)         ; decrement counter
    EOR.B    D1,(A1)             ; toggle port B state (EVEN↔ODD)
    MOVE.L   (A7)+,$138(A3)      ; save ShiftIntResume
    RTS                          ; coroutine exit
```

Two entry points control which ST bits are toggled:
- Entry at $4F460: `MOVEQ #$10,D1` — toggles ST0 only
- Entry at $4F464: `MOVEQ #$30,D1` — toggles both ST0 and ST1

**Emulation note**: The EVEN/ODD transitions during Phase 2 are ROM-driven SR
writes, NOT requests for the emulator to deliver data. The emulator must
suppress byte delivery scheduling during replay (see `dummy_sent` guard below).

### State Flow

```
@sendCmd       → write cmd to SR, set ACR mode 7, transition to CMD
@SendExit      → coroutine exit; resumes at @waitForInput on next interrupt
@waitForInput  → switch ACR to shift-in, read SR to clear IFR_SR, toggle state bits
@getNextByte   → read SR (clears IFR_SR), increment fDBCnt, store byte, toggle state
@fetchLoop     → repeat until 8 bytes collected or done condition
@fetchDone     → validate reply, check SRQ, return byte count
```

### ADB Low-Memory Globals

| Address | Name | Notes |
|---------|------|-------|
| `$0CF8` | ADBBase | Pointer to ADB globals block (A3 base) |

Offsets from A3 (ADBBase):

In the SE/30 ROM (`$0178`) (*observed* in the ROM's handler at `$40807000`–`$408072A0`):

| Offset | Use in the ROM |
|--------|------|
| `$130(A3)` | reply-buffer pointer (set from `$164(A3)`, read at `$408070A2`) |
| `$134(A3)` | completion routine (`MOVEA.L $134(A3),A0 / JMP (A0)` at `$40807100`) |
| `$138(A3)` | completion data pointer |
| `$15D(A3)` | bit 5 = ADB initialisation in progress (`$40807028`, `$408070E0`); bit 3 = SRQ rescan pending (`$4080712A`, tested at `$40807184`) |
| `$15E(A3)` | fDBFlag: bit 1 = no reply (`$408070DA`), bit 2 = SRQ (`$40807124`); bits 4–7 a state nibble (`$30`/`$70`/`$B0`) |
| `$15F(A3)` | bits 0–3 = transfer phase |
| `$163(A3)` | byte count (set to 8) |

The RAM-resident ADB manager that System 7.0.1 installs uses the same block differently (`$134`
the buffer pointer, `$138` a coroutine resume address).

## Auto-Polling (ROM-Driven)

After the boot scan completes, the ROM's ADB Manager continuously sends Talk R0
commands to poll devices. This is **ROM-driven**, not GLU-driven: the CPU
initiates every transaction through VIA port B and the shift register.

### How the ROM Drives Auto-Poll

After the boot scan's final Talk R0 completes, the ADB init code calls
`RunADBRequest`. This function is the core of the auto-poll loop:

```
RunADBRequest:
    btst.b  #fDBQEmpty,fDBFlag(a3)    ; explicit commands queued?
    beq.s   @runFromQueue             ; yes → run queued command
    moveq.l #0,d2                     ; zero send byte count
    moveq.l #-1,d3                    ; negative = "resume polling"
    btst.b  #FDBInit,fDBFlag(a3)      ; still initializing?
    beq.s   @resumePolling            ; no → resume auto-poll
    rts                               ; yes → return (init drives commands)

@resumePolling:
    movea.l StartReqProc(a3),a0       ; get HW-dependent start procedure
    jmp     (a0)                      ; start the ADB request
```

`StartReqProc` is a hardware-dependent routine that:
1. Writes the Talk R0 command byte to VIA SR (in shift-out mode 7)
2. Transitions port B ST bits to state 0 (CMD)
3. Sets up `ShiftIntResume` for the first interrupt of the new transaction

The transaction completes via the normal FDBShiftInt coroutine chain. When
the response is fully received, `ImplicitRequestDone` processes the data
(dispatches to the device's completion routine), then calls `RunADBRequest`
again to start the next poll cycle.

### Explicit vs Implicit Commands

| Type | Trigger | Completion Handler |
|------|---------|-------------------|
| **Explicit** | `_ADBOp` trap (OS/app request) | `ExplicitRequestDone` → calls user completion routine |
| **Implicit** | `RunADBRequest` auto-poll loop | `ImplicitRequestDone` → dispatches to device handler, then calls `RunADBRequest` again |

Explicit commands take priority: if the command queue is non-empty,
`RunADBRequest` dequeues and runs the explicit command instead of polling.

### SRQ During Auto-Poll

The ROM checks vADBInt (bit 3) after receiving each Talk response to detect
Service Requests from other devices:

```
BSR.W   @getNextByte              ; wait for the second byte
BNE.S   @noSRQ                    ; bit3=HIGH → Z=0 → no SRQ
BSET    #fDBSRQ,FDBAuFlag(A3)     ; bit3=LOW → SRQ detected
```

When SRQ is detected, the ADB Manager polls all devices to find the requester.
The SRQ check uses the Z flag left by FDBShiftInt's `BTST #3,vBufB(A1)`.

### Emulator Auto-Poll: Talks Driven by Data, Paced by the Poll Period

The ROM's `RunADBRequest` → `StartReqProc` loop drives explicit Talk R0
commands during boot and when processing queued requests. However, once the
boot scan completes and the system enters steady state, the real ADB transceiver
IC takes over: it autonomously repeats the last Talk R0 command every ~11 ms
while in idle (state 3), firing IFR_SR whenever a device responds.

Of that, the host can see two things, and the model keeps exactly those
(`adb.h`, "Auto-poll, as the host sees it"):

- **Data arriving**, no earlier than one Talk after the device had it.  A poll
  that finds nothing is invisible, and so is the poll's phase, so there is no
  poll clock: a Talk runs when a device *has* data, and the data arrives when
  that Talk would have finished on the bus — `adb_talk_ns`, from the timing in
  Table 8-14 below (~3.7 ms for a 2-byte reply, ~5.3 ms for the extended
  mouse's 4 bytes).
- **The poll period**, as the most often a busy device can report.  A Talk
  starts no sooner than one period (`ADB_POLL_PERIOD_NS`, 11 ms) after the
  last one started (`adb_poll_wait_ns`).  This is not a detail: the older Mac
  OS cursor task takes one report per VBL and loses motion when several land
  in one frame.

For the VIA-side transceiver, `adb_idle_talk_event` is that Talk:

1. **Scheduled on data**: when input arrives while the bus is idle
   (`device_data_arrived`, from `kbd_enqueue` and `adb_mouse_event`), and when
   `adb_port_b_output` enters state 3 with data still waiting (the rest of a
   motion, or a reply the ROM walked away from) — `xcvr_idle_talk`.  It fires
   after the poll period's remainder plus the Talk's bus time.
2. **Checks for pending data**: Mouse motion or a mouse button change, and
   keyboard queue entries, count as pending.  A button held still does not:
   a real mouse reports the press once and then stays silent until it moves
   or the button changes again.
3. **Polls `last_poll_addr`**: Always repeats the last Talk R0 target issued by
   the ROM (tracked in `last_poll_addr`). The emulator does NOT choose which
   device to poll — this matches real transceiver behaviour.
4. **Has-data path**: If `last_poll_addr` device has pending data, prepares a
   Talk R0 reply and fires IFR_SR with bit3=HIGH and a 0xFF wake-up byte in SR.
   The ROM's `FDBShiftInt` picks up from `ShiftIntResume` and fetches actual
   reply bytes via EVEN/ODD transitions (starting from `reply_index` 0).
5. **SRQ path**: If `last_poll_addr` device has no data but another device does,
   fires IFR_SR with bit3=LOW (SRQ). The ROM's SRQ handler then sends explicit
   Talk R0 commands to each registered device slot. Idle devices return no-reply
   (timeout), so the scan advances until it finds the device with data.
6. **Silence**: If no device the transceiver would hear from has data, nothing
   fires and nothing is rescheduled — new data schedules the next Talk.

Egret and Cuda auto-poll in firmware and are modelled the same way
(`egret_adb_service`, `cuda_adb_service`): `adb_set_data_hook` tells them when a
device gets data; with auto-poll on, they run a Talk (`*_adb_talk_event`, timed
by `adb_autopoll_talk_ns`) paced by the host's own poll period
(`SetAutoPollRate`, $14, in milliseconds; read back with $16; 11 ms by
default).  The finished Talk's packet waits in one slot until the link to the
host is free — the moment the previous packet's exchange ends — and the next
Talk starts only after it has gone.

### Previous Misconception: GLU-Driven Data Delivery

An earlier iteration attempted to have the GLU proactively deliver data by
loading bytes into VIA SR and firing IFR_SR via a timer callback, without
respecting the ROM's transaction state machine. This was incorrect:

1. **ShiftIntResume is invalid between polls**: After a transaction completes,
   `ShiftIntResume` may point to a handler that expects a specific state. Firing
   IFR_SR asynchronously causes the ROM to jump to an invalid or stale handler.

2. **The ROM still drives the byte-fetch loop**: Even with transceiver-initiated
   polls, the ROM's EVEN/ODD transitions control byte delivery. The emulator
   must not push bytes into SR outside the transaction state machine.

### Timing

| Parameter | Value |
|-----------|-------|
| CPU clock (SE/30) | 16 MHz (62.5 ns/cycle) |
| Auto-poll interval | ~11 ms |
| ADB effective bit rate | ~10 kbps |
| Per-byte transmission time | ~800 us |
| Typical 2-byte response window | ~2-3 ms |
| SR shift duration (8 bits) | ~2.64 ms |

## Emulator Implementation Notes

### Entry Points

The ADB controller is driven primarily by the port B output callback:

1. **No `shift_cb` at all.** On the SE/30, VIA1 SR operates in mode 7 (shift
   out under external clock). The ROM sometimes writes SR during interrupt
   handling while ACR is still mode 7, triggering spurious
   `sr_shift_complete` callbacks, so the ADB module reads SR directly at each
   port B state transition instead. The machines that used to register a
   callback forwarding to a no-op `adb_shift_byte` now register `NULL`;
   `via.c` tolerates that.

2. **`adb_port_b_output` (output_cb)**: The main entry point. Called by the
   machine layer on **every** VIA1 port B write — not only on an ST change.
   The ST-transition filter is here, in `adb.c`, not in the machine glue:
   PB0–PB2 are the RTC's bit-banged serial lines and the ROM drives them
   constantly, so a write whose PB5:PB4 do not change is not an ADB event
   (BUG-004). The shadow it compares against, `last_port_b`, is part of the
   checkpointed ADB state and starts at `$30` (ST idle). Handles all four
   states:

   - **State 0 (CMD)**: Read the command byte directly from `via_read_sr()`.
     Decode the command, prepare the reply buffer, and schedule a deferred
     completion event (`adb_shift_complete_deferred`) that fires IFR_SR after a
     realistic ADB bus delay.

   - **State 1/2 (EVEN/ODD)**: If a Listen command is active, read the data
     byte from SR. Otherwise, schedule deferred delivery of the next reply byte
     (or dummy) via `adb_deliver_next_byte_deferred`; a delivery past the
     end of the reply is the end-of-transfer dummy (or, for a no-reply
     Talk's ODD byte, the SRQ status — see "No-reply scenario" above).

   - **State 3 (IDLE)**: Cancel stale `adb_shift_complete_deferred` and
     `adb_deliver_next_byte_deferred` events from the previous transaction.
     This is necessary because the ROM may transition CMD→IDLE without
     fetching reply data (aborted Talk during SRQ scan), leaving stale
     events that would fire spuriously. Detect aborted Talks (reply prepared
     but never fetched) and restore what that Talk consumed (keyboard queue
     tail, or mouse deltas and `mouse_data_pending`; nothing for a register
     Talk) so the next auto-poll can retry delivery. Update vADBInt (bit 3) to reflect
     whether any device has pending data. Cancel any stale idle Talk and, if
     a device has data waiting, start the next (`xcvr_idle_talk`: the rest of
     the poll period, then the Talk's bus time).

### Port B Change Filtering

The machine layer (`se30.c`) forwards **every** VIA1 port B write to
`adb_port_b_output`; the ST-transition filter lives in `adb.c`, which compares
each write against its `last_port_b` shadow and ignores writes whose PB5:PB4 do
not change. The ROM frequently writes port B to update other bits (sound
volume, overlay control, the RTC's bit-banged serial lines) without changing
ST, and treating those writes as ADB events would cause spurious command
decodes.

### Deferred Events

| Event | Delay | Purpose |
|-------|-------|---------|
| `adb_shift_complete_deferred` | `ADB_SHIFT_DELAY` (~800 us) | Fires IFR_SR after command byte shift-out completes. Simulates the real ADB bus timing. |
| `adb_deliver_next_byte_deferred` | `ADB_BYTE_DELAY` (~2.64 ms) | Delivers the next reply byte to VIA SR. Ensures the ROM ISR has time to finish before the next IFR_SR fires. |
| `adb_idle_talk_event` | the rest of the poll period + `adb_talk_ns`, when a device has data | The transceiver's idle-state Talk completing. Prepares a Talk R0 reply and fires IFR_SR to wake the ROM. Scheduled only when there is data; never reschedules itself. |

### dummy_sent Guard

After the end-of-transfer dummy byte is delivered, the ROM's completion handler
may enter a **data replay phase** (Phase 2) where it writes processed data back
to VIA SR and toggles EVEN/ODD on port B. These port B transitions trigger the
EVEN/ODD handler, which would normally schedule another `deliver_next_byte`.

The `dummy_sent` flag records this:
- Set to `true` when the dummy byte is delivered in `adb_deliver_next_byte()`
- Cleared when a new command is decoded in `adb_decode_command()`
- The IDLE handler uses it to tell an aborted Talk (reply prepared, nothing
  fetched, no dummy sent) from a completed one

### The command byte must not complete itself (issue #122)

The ROM writes the command to SR (`$40807406`, ACR already in mode 7) about
120 CPU cycles *before* it writes ST1:ST0 = CMD to port B (`$408073DC`), with
interrupts masked in between. `via.c` used to schedule its generic 8-VIA-cycle
shift-out completion (~160 CPU cycles) at that SR write and rely on
`adb_port_b_output`'s `via_cancel_pending_shift()` to cancel it at the port-B
write. On the wrong E-clock phase the timer won first: IFR_SR was set before
the command was even started, the ROM took the interrupt as the command
completion, stepped to EVEN, and read the SR — still holding the command byte
— as the reply's first data byte. `adb_shift_complete_deferred` then fired in
state 1 and supplied the second byte, the end-of-transfer dummy completed a
two-byte "reply" of `3C FF`, and the mouse service routine posted `$3C` (bit 7
clear) as a button-down: `MBState` flipped to `$00` with no report behind it.
The log signature is `adb_shift_complete_deferred: state=1`.

A 6522 in mode 7 has no clock of its own — CB1 belongs to the transceiver —
so `via.c` now schedules no completion timer for a mode-7 SR write on a VIA
with no shift-out device registered (the SE/30, IIx, IIcx, IIci and Q700 pass
`via1_shift_out = NULL`). The Plus keyboard, Egret and Cuda machines register
one, and for them the timer remains the modelled external clock.

### Null Responses

| Device | Has pending data | Response |
|--------|-----------------|----------|
| Keyboard (keys queued) | yes | 2-byte register 0 data (reply_len=2) |
| Mouse (movement/button change) | yes | 2-byte register 0 data (reply_len=2) |
| Keyboard (no keys pending) | no | no-reply (reply_len=0, bit 3 = LOW immediately) |
| Mouse (no movement, button up) | no | no-reply (reply_len=0, bit 3 = LOW immediately) |
| Unknown/absent address | — | no-reply (reply_len=0, bit 3 = LOW immediately) |

On real ADB hardware, a device with no pending data does **not** drive the bus in
response to Talk R0 — the transceiver sees a timeout. The emulator matches this:
`prepare_talk_reply()` checks `device_has_pending_data()` and returns a no-reply
(timeout) for idle devices. This is critical for the ROM's SRQ scan, which polls
each registered device with explicit Talk R0 commands after detecting an SRQ.
Idle devices must timeout so the scan advances to the device with actual data.

### Timing Constraints

- Do NOT call `via_input_sr()` during shift-out mode (ACR bits 4-2 = 111).
  `via_input_sr` in mode 7 sets IFR_SR only (does not change SR contents).
- The ROM switches ACR to shift-in mode (mode 3) in the ISR before reading SR.
- Reply bytes are delivered via deferred events, not synchronously from the
  port B handler. This ensures the ISR has finished and RTE'd before the next
  IFR_SR fires. Without this delay, the ROM reads uninitialised `ShiftIntResume`
  pointers.
- Cancel `adb_shift_complete_deferred` and `adb_deliver_next_byte_deferred`
  in the IDLE handler. When the ROM transitions CMD→IDLE without fetching
  reply data (aborted Talk during SRQ scan), these stale events would fire
  spuriously and confuse the ROM's ADB state machine. The CMD handler's
  shift-complete fires IFR_SR before IDLE is reached in normal transactions,
  so cancelling on IDLE entry is safe and only catches the orphaned case.

### Checkpointable State

**Save**: bus state, reply buffer (data/length/index), listen state
(active/buffer/index/addr/reg), keyboard queue + pressed-key tracking, mouse
button state + dx/dy deltas + data_pending flag, device addresses + handler IDs,
dummy_sent flag, last_poll_addr.

**Do not serialize**: VIA pointer, scheduler pointer (runtime references).

### Known Emulation Issues (BUG Tracker)

**BUG-003** (fixed): Delivering reply bytes synchronously from the port B handler
caused the ROM to read uninitialised `ShiftIntResume` pointers. Fix: use deferred
events with realistic ADB bus delays.

**BUG-004** (fixed): The ROM sometimes writes SR while ACR is still in mode 7,
triggering spurious `sr_shift_complete` callbacks. Fix: no `shift_cb` is
registered at all; command bytes are read directly from `via_read_sr()` in the
CMD handler. Additionally, `set_adb_int(true)` at CMD start deasserts vADBInt
as real hardware would on seeing an attention pulse. The same bug is why
`adb_port_b_output` filters on ST: the ROM bit-bangs the RTC on PB0-PB2 of the
same port, and real hardware ignores a write whose ST lines do not change
electrically.

**BUG-006d** (fixed): The ROM's data replay phase (Phase 2) toggles EVEN/ODD on
port B, causing the emulator to schedule spurious dummy byte deliveries. Fix:
`dummy_sent` flag suppresses delivery after the end-of-transfer dummy.

**BUG-007** (fixed): After boot, the ROM's auto-poll loop (`RunADBRequest`)
was not issuing Talk R0 commands because the emulator had no transceiver-level
auto-poll. The real ADB transceiver IC repeats the last Talk R0 every ~11 ms in
idle state; this fires IFR_SR to restart the ROM's ADB state machine. Fix:
implemented `adb_autopoll_deferred` (now `adb_idle_talk_event`), a scheduler
callback that prepares a Talk R0 reply and fires IFR_SR when a device has
pending data.

**BUG-009** (fixed): Mouse button release (`mouse-button up`) was lost on
SE/30 when delivered through the ADB hardware path. Two sub-issues:

(a) *Stale events from aborted Talk*: When the ROM transitions CMD→IDLE
without fetching reply data (aborting a Talk during its SRQ scan), pending
`adb_shift_complete_deferred` and `adb_deliver_next_byte_deferred` events
fired spuriously, confusing the ROM's ADB state machine and preventing
subsequent auto-polls from delivering data.

(b) *Lost data on aborted Talk*: During the ROM's SRQ scan, an explicit Talk R0
caused `prepare_mouse_reply()` to fill the reply buffer and clear
`mouse_data_pending`. If the ROM then aborted the Talk (CMD→IDLE without
reading data), the button-up event was lost — `mouse_data_pending` was false
and no future auto-poll would deliver it.

Fix: Cancel stale `shift_complete` and `deliver_next_byte` events on IDLE
entry. Detect aborted Talks (reply prepared but `reply_index == 0` and
`!dummy_sent`) and restore exactly the data the aborted Talk consumed: the
keyboard queue tail for a keyboard Talk R0, the deltas plus
`mouse_data_pending = true` for a mouse Talk R0. An aborted register Talk
(R2, R3) consumed nothing and restores nothing. (An earlier version also set
`mouse_data_pending` for those, so the mouse answered a poll a real one would
have left unanswered.)

**BUG-008** (fixed): Mouse pointer froze on SE/30 after MacTest installed a
custom ADB mouse handler via `_SetADBInfo`. Two sub-issues:

(a) *Autopoll device override*: `adb_autopoll_deferred` (now
`adb_idle_talk_event`) chose which device to
poll based on pending data, overriding `last_poll_addr`. The ROM keeps a
device-handler pointer at `$134(ADBBase)` that corresponds to `last_poll_addr`;
overriding the target caused the ROM to dispatch mouse data to the keyboard
handler, which discarded it. Fix: always poll `last_poll_addr`; signal SRQ
(bit3=LOW) when a different device has data so the ROM's SRQ handler discovers it.

(b) *Talk R0 idle response*: `prepare_talk_reply` always returned 2-byte data for
known devices, even with nothing pending (keyboard: `FF FF`, mouse: `80 80`).
On real ADB, idle devices do not respond (bus timeout). This prevented the ROM's
SRQ scan from advancing past idle devices to the one with actual data. Fix: added
`device_has_pending_data()` check; idle devices now return no-reply (timeout).

## Source References

### ROM addresses (SE/30 ROM `$0178`, checksum $97221136)

| Address | Function |
|---------|----------|
| `$40806D80` | ADB initialisation during boot |
| `$40806DD8` | `BTST #5,$15D(A3)` — boot-scan completion poll loop |
| `$40806DE0` | the request-run call after the poll loop |
| `$40807002` | the shift-register interrupt handler (Lvl1DT[2] after a ROM-only boot) |
| `$408070DA` | sets fDBFlag bit 1, no reply |
| `$40807100` | jumps through the completion routine at `$134(A3)` |
| `$40807124` | sets fDBFlag bit 2, SRQ |

### System 7.0.1 RAM-resident handler (observed on a 4 MB SE/30; addresses vary)

After System 7.0.1 boots, Lvl1DT[2] points into RAM; on a 4 MB SE/30 the handler and its
pieces sit at:

| Address | Function |
|---------|----------|
| `$4F47E` | shift-register interrupt entry |
| `$4F3A2` | auto-poll SRQ handler |
| `$4F3D4` | sends the ADB command byte |
| `$4F3FA` | waits for the first reply byte |
| `$4F40C` | reads the following reply bytes |
| `$4F460` / `$4F464` | data replay entries (D1 = `$10`: ST0 only; D1 = `$30`: both ST bits) |
| `$4F466` | data replay body — writes the buffer to the VIA SR, toggles port B |
| `$4F48C` | completion handler |
| `$F7B8` | VIA2 CA1 RAM handler — dispatches slot interrupts via the SIQ table |
