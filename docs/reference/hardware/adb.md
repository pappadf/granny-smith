# Apple Desktop Bus (ADB)

The Apple Desktop Bus is a single-master, multi-slave serial bus used for low-speed
input devices (keyboard, mouse, graphics tablets). This document covers the ADB
implementation in the Macintosh SE/30, IIx, and IIcx, which all share the same
hardware architecture and ROM-level ADB code.

## 1. Hardware Architecture

### 1.1 Two-Chip Design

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

### 1.2 Architecture Diagram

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

### 1.3 Model-Specific Differences

The ADB interface circuit differs between:

- **SE and SE/30**: No keyboard power-on feature. The POWER.ON pin (pin 2 on the
  ADB connector) is not connected.
- **IIx and IIcx** (and other Mac II family): Keyboard power-on supported. A key on
  the ADB keyboard momentarily grounds the POWER.ON pin to switch on the power
  supply.

At the VIA memory-map level, all three machines present **identical base addresses**
and the same ADB transaction sequencing model. The SE/30 ROM is identical to the
IIx ROM.

### 1.4 ADB Connector

4-pin mini-DIN connector (active devices limited to 3 daisy-chained, cables max 5m):

| Pin | Signal | Description |
|-----|--------|-------------|
| 1 | ADB | Bidirectional data bus. Open-collector, pulled up to +5V through 470 ohm |
| 2 | POWER.ON | Keyboard power-on (Mac II family only; NC on SE/SE/30) |
| 3 | +5V | +5 volts (all ADB devices combined must not draw more than 500 mA) |
| 4 | GND | Ground |

### 1.5 Electrical Characteristics

| Parameter | Min | Max |
|-----------|-----|-----|
| Low input signal voltage | -0.2 V | 0.8 V |
| High input signal voltage | 2.4 V | 5.0 V |
| Low output signal voltage | — | 0.45 V (at 12 mA) |
| High output signal voltage | 2.4 V | — |
| Device output current when off | — | -20 uA (at 0.4 V) |
| Device input capacitance | — | 150 pF |

## 2. Memory Map and VIA Registers

### 2.1 VIA Base Addresses

All three target machines use identical addresses (from ROM universal tables):

| Model | VIA1 Base | VIA2 Base |
|-------|-----------|-----------|
| SE/30 | `0x50F00000` | `0x50F02000` |
| IIx   | `0x50F00000` | `0x50F02000` |
| IIcx  | `0x50F00000` | `0x50F02000` |

Note: Classic Mac hardware often partially decodes I/O address lines, creating
register aliases. Use canonical base addresses only.

### 2.2 VIA Register Offsets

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

### 2.3 ADB-Relevant VIA1 Port B Bits

| Bit | Mask | Name | Function |
|-----|------|------|----------|
| 3 | `0x08` | vADBInt | ADB interrupt / service request (active low) |
| 4 | `0x10` | vADBS1 (ST0) | ADB transaction state bit 0 |
| 5 | `0x20` | vADBS2 (ST1) | ADB transaction state bit 1 |

### 2.4 VIA Shift Register Modes (ACR bits 4-2)

| ACR bits 4-2 | Mode | Direction |
|--------------|------|-----------|
| `111` (7) | Shift out under external clock (CB1) | CPU → transceiver |
| `011` (3) | Shift in under external clock (CB1) | Transceiver → CPU |

The OS switches modes with:
- `ORI.B #$1C, vACR` — sets bits 4-2 to `111` (shift-out)
- `BCLR #4, vACR` — clears bit 4, leaving `011` (shift-in)

### 2.5 VIA Interrupt Sources for ADB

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

## 3. ADB Transaction State Machine

### 3.1 States

Two signal lines (ST0, ST1) from VIA1 port B to the transceiver define the current
transaction state:

| ST1 | ST0 | State | Meaning |
|-----|-----|-------|---------|
| 0 | 0 | 0 | Start a new command |
| 0 | 1 | 1 | Transfer data byte (even) |
| 1 | 0 | 2 | Transfer data byte (odd) |
| 1 | 1 | 3 | Idle |

The default transaction state after startup/reset is **3 (idle)**.

### 3.2 Transaction Sequence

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

## 4. ADB Command Byte Format

```
Bit 7  6  5  4    3  2    1  0
    |  address  | cmd  | reg  |
    └──────┬────┘ └──┬──┘ └─┬──┘
     4-bit addr  2-bit   2-bit
     (0-15)      type    register
```

### 4.1 Command Types

| Bits 3-2 | Command | Description |
|----------|---------|-------------|
| 00 | SendReset | Reset all devices to power-on state (address field ignored) |
| 01 | Flush | Clear device's internal data buffers |
| 10 | Listen | Host sends data bytes to device register |
| 11 | Talk | Host reads data bytes from device register |

### 4.2 Key Command Bytes

| Byte | Meaning |
|------|---------|
| `0x00` | SendReset |
| `0x20` | Keyboard Flush |
| `0x2C` | Keyboard Talk R0 |
| `0x2F` | Keyboard Talk R3 |
| `0x30` | Mouse Flush |
| `0x3C` | Mouse Talk R0 |
| `0x3F` | Mouse Talk R3 |

## 5. ADB Bus Protocol

### 5.1 Signals

| Signal | Generated by | Description |
|--------|-------------|-------------|
| Attention | Computer | Long low pulse (800 us) marking start of every command |
| Sync | Computer | Short high pulse (65 us) following Attention, establishes bit timing |
| Global Reset | Computer | Bus held low for >= 3.0 ms; all devices reset |
| Service Request | Device | Device extends the stop bit, holding the bus low for 300 us +/-30% in all, to request service |

### 5.2 Bit Encoding

Each bit is a "bit cell" consisting of low-then-high, distinguished by the
relative duration of the low portion:

- **"0" bit**: 65 us low, 35 us high (65% low time)
- **"1" bit**: 35 us low, 65 us high (35% low time)
- Total bit cell: 100 us nominal

### 5.3 Timing Specifications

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

### 5.4 Error Conditions

- If bus stays low >= 3.0 ms, all devices interpret as Global Reset
- If bus stays high beyond max bit-cell time during a transaction, all devices
  ignore the command and wait for the next Attention signal

## 6. ADB Devices

### 6.1 Default Addresses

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

### 6.2 Device Registers

Each device may have up to 4 registers (0-3), each 2-8 bytes:

| Register | Purpose |
|----------|---------|
| 0 | Primary data register (key events, mouse movement). Must have data when device asserts SRQ |
| 1 | Device-specific data |
| 2 | Device-specific data (e.g., modifier key state on keyboards) |
| 3 | Status and identification: device address (bits 11-8), handler ID (bits 7-0), SRQ enable (bit 13) |

### 6.3 Register 3 Bit Layout

| Bit | Description |
|-----|-------------|
| 15 | Reserved (must be 0) |
| 14 | Exceptional event, device specific (always 1 if unused) |
| 13 | Service Request enable (1 = enabled) |
| 12 | Reserved (must be 0) |
| 11-8 | Device address |
| 7-0 | Device Handler ID |

### 6.4 Reserved Device Handler IDs

| ID | Function (via Listen R3) |
|----|--------------------------|
| `$FF` | Initiate self-test |
| `$FE` | Change address if no collision detected |
| `$FD` | Change address if activator is pressed |
| `$00` | Change address and enable fields to new values |

`$00` as a Talk R3 response indicates self-test failure.

### 6.5 Service Request (SRQ)

When a non-active device has data, it asserts SRQ by holding the bus low during the
stop bit of any transaction: 300 us +/-30% of low time in all (Guide 2e
Table 8-14, p. 319), lengthening the stop by at least 140 us (p. 318).
(The Guide's prose on p. 325 gives "140 to 260 us"; that is the range of the
stop-to-start time in Table 8-14, not the Service Request low time.) The transceiver
reflects this as VIA1 port B bit 3 going low. The ADB Manager then polls each device
with Talk R0 until it finds the requester.

The last device to send data becomes the "active device" and receives automatic
Talk R0 polling every ~11 ms while idle.

## 7. Keyboard

The keyboard's key matrix, key codes and Register 2 semantics are covered in
[keyboard.md](keyboard.md).

### 7.1 Register 0 (Talk R0) — 2 Bytes

| Byte | Bit 7 | Bits 6-0 |
|------|-------|----------|
| 1 | Key status (0 = down, 1 = up) | ADB key code (7-bit) |
| 2 | Key status (0 = down, 1 = up) | ADB key code (7-bit) |

- Two key events can be reported per Talk R0
- Idle (no keys): `0xFF 0xFF`
- Key codes are 7-bit ADB virtual key codes (0x00-0x7F)
- Key-up transition codes = key-down code with bit 7 set

### 7.2 Register 2 (Modifier Keys) — 2 Bytes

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
and written by **Listen R3 with handler `$00`** — the form the *Guide to the
Macintosh Family Hardware*, 2nd ed., p. 326 names: *"To disable a device's ability to send a Service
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
transceiver's `adb_idle_talk_event` nor the microcontrollers' shared `adb_autopoll_next`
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
powered on, and the only one whose state a bus reset does not change. Two
consequences follow:

- A reset leaves every key still held — a latched Caps Lock, a finger on a
  key — so Register 2 keeps reporting the held modifiers. Register 2 is the only
  place the latch is visible *as state*.
- Every held key is reported again, in the order they went down, as fresh
  Register 0 key-downs after anything that clears what the keyboard last sent
  — **a reset and a Flush**. A matrix-scanning keyboard reports changes against its
  own internal map, and that map is what those events clear, so the next scan sees
  the still-closed switches as new.

The second half is what makes "latch Caps Lock, then start the machine" reach software
at all, and the Flush is the easy one to miss: the Mac ROM's ADB init is SendReset →
enumerate → **Flush each device**, so a key-down replayed only at the reset is
discarded microseconds later.

It matters because classic Mac OS never reads Register 2 — measured as zero Talk R2
commands across full boots of System 7.0.1 and 7.5 on three machines. It builds
`KeyMap` from the Register 0 transition stream, and `KeyMap` is what software actually
tests: Copland's boot blocks pick between the NuKernel loader and an ordinary boot on
`btst #1,($017B).w`, the KeyMap bit for key `$39`.

### 7.3 Handler IDs

- Apple Standard Keyboard: `$01`
- Apple Extended Keyboard: `$02` default; `$03` enables separate right-hand modifier
  codes

## 8. Mouse

The mouse device model and its handler IDs are covered in
[mouse.md](mouse.md).

### 8.1 Register 0 (Talk R0) — 2 Bytes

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

### 8.2 Handler IDs

- `$01`: 100 +/-10 counts per inch (default on startup/reset)
- `$02`: 200 +/-10 counts per inch
- `$04`: Apple Extended Mouse protocol (below)

### 8.3 Extended Mouse Protocol (Handler `$04`)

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

A host may select `$04` without reading Register 1: MkLinux DR3 selects
`$04` for its middle and right buttons but never reads Register 1, and
decodes only bits 6-0 of each delta (*observed*).

## 9. ROM and OS Interaction

### 9.1 Boot Sequence (ADB Init)

1. ROM calls `_ADBReInit`
2. `SendReset` (`0x00`) sent to reset all devices to defaults
3. `Talk R3` sent to addresses 1-15 to enumerate connected devices
4. Start Manager resolves address conflicts via `Listen R3` with handler ID `$FE`
   (move device if no collision detected)
5. ADB device table built with default address, current address, and handler ID
6. Normal polling begins via `RunADBRequest` / VBL handler

### 9.2 Address Conflict Resolution

At startup, if multiple devices share an address:
1. Start Manager sends Talk R3 — colliding devices detect collision
2. Losing device sets internal collision flag and disables movable address
3. Start Manager sends Listen R3 with handler ID `$FE` and new address — the
   non-colliding device moves
4. Repeat until Talk R3 times out (no more devices at that address)
5. Move one device back to the default address
6. Proceed to next address

### 9.3 ADB Manager Traps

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

### 9.4 Polling Protocol

After startup:
1. ADB Manager sends Talk R0 to address `$03` (mouse, the default active device)
2. Transceiver repeats this Talk R0 every ~11 ms while idle
3. If a device asserts SRQ, the ADB Manager polls each device with Talk R0 until
   it finds the requester
4. The responding device becomes the new active device
5. The ROM's ADB VBL task fires every ~30 ticks (~500ms) to check device state

## 10. SE/30 OS-Level Interrupt Handler

The ROM's ADB shift-register handler (`$40807002` in the `$0178` ROM) works as a coroutine. Each
step of a transaction ends by saving its continuation address in the ADB globals and returning
from the interrupt; the next SR interrupt resumes there.

### 10.1 Entry (coroutine dispatcher)

On each SR interrupt the handler clears the VIA's SR flag, loads the ADB globals pointer (A3) from
`$0CF8`, loads the saved continuation, tests port B bit 3 (vADBInt) and jumps to the continuation
with the Z flag of that test intact:

- bit 3 = HIGH → Z=0 → the continuation's "not equal" branches are taken
- bit 3 = LOW → Z=1 → they fall through

### 10.2 Coroutine mechanism

A step "calls" a wait routine with `BSR`; the wait routine pops that return address, stores it as
the continuation and returns from the interrupt, so execution resumes after the `BSR` on the next
SR interrupt. The byte-fetch wait routine also reads the byte from the VIA SR, stores it in the
reply buffer, increments the byte count and toggles the ST bits on port B (the handshake with the
transceiver) before it exits.

### 10.3 vADBInt (Bit 3) Semantics During Talk Reply

| Bit 3 Value | Z Flag | Meaning |
|-------------|--------|---------|
| 1 (HIGH) | 0 (clear) | Data present / line idle — continue fetching bytes |
| 0 (LOW) | 1 (set) | End of transfer or SRQ asserted — exit fetch loop |

The transceiver drives bit 3 high with each real data byte ("more data") and
low with the end-of-transfer dummy byte ("done").

### 10.4 Continuations in a transaction

| Step | Waits for |
|---------|---------|
| send command | the command byte's shift-out to complete |
| first reply byte | the first reply byte; switches the ACR to shift-in |
| next byte | each following reply byte (repeats) |
| send byte | each Listen data byte's shift-out |

### 10.5 Three-Interrupt Sequence for a 2-Byte Talk Reply

| Interrupt | Bit 3 | Z | Action | Byte count (`$163(A3)`) |
|-----------|-------|---|--------|--------|
| 1st | 1 (data available) | 0 | Switch to shift-in mode, clear IFR_SR, toggle state; deliver byte 0 | 0 |
| 2nd | 1 (more data) | 0 | Read byte 0 from SR, deliver byte 1, toggle state | 1 |
| 3rd | 0 (done) | 1 | Read byte 1, leave the fetch loop | 2 |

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

The line therefore means something different in each phase:

| Phase | bit 3 low means |
|-------|-----------------|
| CMD completion | SRQ at command time: re-queue this command, run the poll (`$40807046`) |
| first EVEN byte | device did not answer |
| first ODD byte | some device is service-requesting |
| later EVEN byte | end of data → completion routine |

A transceiver that pulled the ODD byte low after every idle poll would make
the ROM set its SRQ-pending bit each time and never leave the scan loop: two
explicit Talk R0s every ~12 ms, and no auto-poll at all.

### 10.6 Data Replay Phase (Phase 2)

This phase belongs to the RAM-resident ADB manager that System 7.0.1 installs (and to the later
ROMs, which carry the same code); the `$0178` ROM does not contain it. After the completion handler
processes received data, the manager replays processed
data back to the VIA SR using a separate function. This function reads from a
buffer, writes each byte to VIA SR, and toggles EVEN/ODD on port B:

The function at `$4F466` takes the buffer pointer from `$134(A3)`, writes the next byte to the
VIA SR (`$1400(A1)`), stores the advanced pointer, decrements the count at `$163(A3)`, toggles
port B with D1 (EVEN↔ODD), saves its continuation at `$138(A3)` and returns from the interrupt.

Two entry points control which ST bits are toggled:
- Entry at $4F460: `MOVEQ #$10,D1` — toggles ST0 only
- Entry at $4F464: `MOVEQ #$30,D1` — toggles both ST0 and ST1

The EVEN/ODD transitions during Phase 2 are the manager's own SR writes, not
requests for the transceiver to deliver data.

### 10.7 State Flow

1. Send the command: write the command byte to the SR, ACR mode 7, state CMD.
2. On the command's completion, switch the ACR to shift-in, read the SR to clear the SR flag and
   toggle the state bits.
3. For each reply byte: read the SR (clearing the flag), store the byte, increment the count,
   toggle the state.
4. Repeat until 8 bytes are collected or bit 3 signals the end.
5. Check the reply and the SRQ state and complete with the byte count.

## 11. Auto-Polling (ROM-Driven)

After the boot scan completes, the ROM's ADB Manager continuously sends Talk R0
commands to poll devices. This is **ROM-driven**, not GLU-driven: the CPU
initiates every transaction through VIA port B and the shift register.

### 11.1 How the ROM Drives Auto-Poll

After the boot scan's final Talk R0 completes, the ADB init code calls
`RunADBRequest`, the core of the auto-poll loop. If an explicit command is queued it runs that;
otherwise, unless initialisation is still in progress (then it returns and the init code drives
the commands), it resumes polling by jumping through the hardware-dependent start procedure, which:

1. Writes the Talk R0 command byte to VIA SR (in shift-out mode 7)
2. Transitions port B ST bits to state 0 (CMD)
3. Sets up the continuation for the first interrupt of the new transaction

The transaction completes through the normal coroutine chain. When the response is fully
received, `ImplicitRequestDone` processes the data (dispatches to the device's completion
routine), then calls `RunADBRequest` again to start the next poll cycle.

### 11.2 Explicit vs Implicit Commands

| Type | Trigger | Completion Handler |
|------|---------|-------------------|
| **Explicit** | `_ADBOp` trap (OS/app request) | `ExplicitRequestDone` → calls user completion routine |
| **Implicit** | `RunADBRequest` auto-poll loop | `ImplicitRequestDone` → dispatches to device handler, then calls `RunADBRequest` again |

Explicit commands take priority: if the command queue is non-empty,
`RunADBRequest` dequeues and runs the explicit command instead of polling.

### 11.3 SRQ During Auto-Poll

The ROM checks vADBInt (bit 3) after receiving each Talk response to detect
Service Requests from other devices: after the wait for the second byte, bit 3 HIGH (Z=0) means
no SRQ; bit 3 LOW sets the SRQ flag (fDBFlag bit 2, `$40807124`).

When SRQ is detected, the ADB Manager polls all devices to find the requester.
The SRQ check uses the Z flag left by the entry's test of port B bit 3.

### 11.4 Timing

| Parameter | Value |
|-----------|-------|
| CPU clock (SE/30) | 16 MHz (62.5 ns/cycle) |
| Auto-poll interval | ~11 ms |
| ADB effective bit rate | ~10 kbps |
| Per-byte transmission time | ~800 us |
| Typical 2-byte response window | ~2-3 ms |
| SR shift duration (8 bits) | ~2.64 ms |

## 12. ROM and RAM addresses

### 12.1 ROM addresses (SE/30 ROM `$0178`, checksum $97221136)

| Address | Function |
|---------|----------|
| `$40806D80` | ADB initialisation during boot |
| `$40806DD8` | `BTST #5,$15D(A3)` — boot-scan completion poll loop |
| `$40806DE0` | the request-run call after the poll loop |
| `$40807002` | the shift-register interrupt handler (Lvl1DT[2] after a ROM-only boot) |
| `$408070DA` | sets fDBFlag bit 1, no reply |
| `$40807100` | jumps through the completion routine at `$134(A3)` |
| `$40807124` | sets fDBFlag bit 2, SRQ |

### 12.2 System 7.0.1 RAM-resident handler (observed on a 4 MB SE/30; addresses vary)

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

## 13. Open questions

- The ADB transceiver IC's (342S0440-B) own firmware timing beyond the bus timings of the ADB chapter is not recorded.
- Behaviour of devices other than the keyboard and mouse (tablets, the Apple Extended Mouse's other handlers) is not covered.

## References

1. Apple Computer, *Guide to the Macintosh Family Hardware*, 2nd ed., Addison-Wesley, 1990. Ch. 8, "Apple Desktop Bus" (Table 8-14 timing).
2. Apple Computer, *Inside Macintosh*, Volume V, Addison-Wesley, 1986, "The Apple Desktop Bus".
3. SE/30 ROM disassembly (checksum `$97221136`) and the System 7.0.1 RAM-resident ADB manager, at the addresses given in the text (*observed*).
