# Macintosh Plus Mouse: Technical Reference

This document describes the hardware interface and software handling of the non-ADB mouse used in the Macintosh Plus (and earlier Macintosh 128K/512K/512Ke). This is distinct from the ADB (Apple Desktop Bus) mouse used in later Macintosh models starting with the Macintosh SE.

## Contents

1. [Hardware Overview](#1-hardware-overview)
2. [Quadrature Encoding](#2-quadrature-encoding)
3. [Hardware Connections](#3-hardware-connections)
4. [Interrupt Mechanism](#4-interrupt-mechanism)
5. [Low-Memory Global Variables](#5-low-memory-global-variables)
6. [Interrupt Dispatch Tables](#6-interrupt-dispatch-tables)
7. [Interrupt Handler Operation](#7-interrupt-handler-operation)
8. [Cursor Task and Mouse Acceleration](#8-cursor-task-and-mouse-acceleration)
9. [Mouse Button Handling](#9-mouse-button-handling)
10. [Timing Considerations](#10-timing-considerations)
11. [Register Access Patterns](#11-register-access-patterns)

---

## 1. Hardware Overview

The Macintosh Plus mouse is an electromechanical pointing device containing:

- A **rubber-coated steel ball** that contacts two perpendicular capstans
- Two **interrupter wheels**, each connected to one capstan
- **Infrared LEDs and phototransistors** for optical encoding
- A **pushbutton switch** for the mouse button

Motion along the X axis rotates one wheel; motion along the Y axis rotates the other. Each wheel has a row of slots through which infrared light shines onto phototransistor detectors.

---

## 2. Quadrature Encoding

The mouse uses **quadrature encoding** to detect both speed and direction of motion along each axis.

### 2.1 Signal Generation

For each axis, there are two signals:
- **Interrupt signal** (X1 or Y1): Connected to SCC DCD inputs
- **Quadrature signal** (X2 or Y2): Connected to VIA data register B

The two phototransistor detectors per axis are offset so that as the wheel turns, they produce two square-wave signals **90 degrees out of phase**.

### 2.2 Direction Detection

When the SCC generates an interrupt on a DCD transition, the interrupt handler reads the corresponding quadrature signal from the VIA to determine direction:

| SCC Interrupt Edge | VIA Quadrature Level | X-Axis Direction | Y-Axis Direction |
|--------------------|---------------------|------------------|------------------|
| Rising (positive)  | Low (0)             | Left             | Down             |
| Rising (positive)  | High (1)            | Right            | Up               |
| Falling (negative) | Low (0)             | Right            | Up               |
| Falling (negative) | High (1)            | Left             | Down             |

The logic is: **XOR the edge polarity with the quadrature level** to determine direction.

---

## 3. Hardware Connections

### 3.1 SCC (Zilog 8530 Serial Communications Controller)

The mouse interrupt signals are connected to the SCC's **DCD (Data Carrier Detect)** pins:

| Signal | SCC Input | SCC Channel | Purpose |
|--------|-----------|-------------|---------|
| X1 (Horizontal interrupt) | DCDA | Channel A | Horizontal motion interrupt |
| Y1 (Vertical interrupt) | DCDB | Channel B | Vertical motion interrupt |

**SCC Base Addresses (Macintosh Plus):**
```
SCCRBase = $9FFFF8    ; SCC read base address
SCCWBase = $BFFFF9    ; SCC write base address
```

**SCC Channel Offsets:**
```
Channel B Control Read:   SCCRBase + 0 = $9FFFF8
Channel B Control Write:  SCCWBase + 0 = $BFFFF9
Channel A Control Read:   SCCRBase + 2 = $9FFFFA
Channel A Control Write:  SCCWBase + 2 = $BFFFFB
Channel B Data Read:      SCCRBase + 4 = $9FFFFC
Channel B Data Write:     SCCWBase + 4 = $BFFFFD
Channel A Data Read:      SCCRBase + 6 = $9FFFFE
Channel A Data Write:     SCCWBase + 6 = $BFFFFF
```

### 3.2 VIA (6522 Versatile Interface Adapter)

The mouse quadrature signals and button are connected to **VIA Data Register B**:

| Signal | VIA Bit | Bit Name | Purpose |
|--------|---------|----------|---------|
| Mouse button | Bit 3 | vSW | Mouse switch (0 = pressed, 1 = released) |
| X2 (Horizontal quadrature) | Bit 4 | vX2 | Horizontal quadrature level |
| Y2 (Vertical quadrature) | Bit 5 | vY2 | Vertical quadrature level |

**VIA Base Address (Macintosh Plus):**
```
VBase = $EFE1FE       ; VIA base address
```

**VIA Register Offsets:**
```
vBufB  = $0000        ; Data Register B (offset 0)
vBufA  = $1E00        ; Data Register A (offset $1E00)
vDIRB  = $0400        ; Data Direction Register B
vDIRA  = $0600        ; Data Direction Register A
```

**Absolute Addresses:**
```
AVBufB = $EFE1FE      ; VIA Buffer B (mouse state)
AVBufA = $EFFFFE      ; VIA Buffer A (VBase + $1E00)
```

**Data Direction for Buffer B (vBOut):**
```
Bit 0 (vRTCData): Output (1)  - RTC data
Bit 1 (vRTCClk):  Output (1)  - RTC clock
Bit 2 (vRTCEnb):  Output (1)  - RTC enable
Bit 3 (vSW):      Input  (0)  - Mouse button
Bit 4 (vX2):      Input  (0)  - Mouse X quadrature
Bit 5 (vY2):      Input  (0)  - Mouse Y quadrature
Bit 6 (vH4):      Input  (0)  - Horizontal sync
Bit 7 (vSndEnb):  Output (1)  - Sound enable
```

---

## 4. Interrupt Mechanism

### 4.1 Interrupt Priority Levels

On the Macintosh Plus, interrupts are organized by autovector levels:

| Level | Source | Purpose |
|-------|--------|---------|
| 1 | VIA | VBL, timers, keyboard |
| 2 | SCC | Serial communications, **mouse interrupts** |
| 4 | Programmer's interrupt switch | User-installed debugging switch |

The mouse generates **Level 2 interrupts** via the SCC. (The interrupt levels
of the compact family are tabulated in
[compact.md](../machines/compact/compact.md) §5.1; on the II-generation
machines the SCC moves to level 4 instead.)

### 4.2 SCC Interrupt Vector Selection

When an SCC interrupt occurs, the 8530 provides a **modified interrupt vector** that indicates which of the 8 possible interrupt sources is active:

| Vector (bits 3-1) | Interrupt Source |
|-------------------|------------------|
| 000 (0) | Channel B: Transmit buffer empty |
| 001 (2) | Channel B: External/status (mouse Y) |
| 010 (4) | Channel B: Receive character available |
| 011 (6) | Channel B: Special receive condition |
| 100 (8) | Channel A: Transmit buffer empty |
| 101 (A) | Channel A: External/status (mouse X) |
| 110 (C) | Channel A: Receive character available |
| 111 (E) | Channel A: Special receive condition |

The **external/status** interrupts (vectors 2 and A) handle mouse movement. The DCD (Data Carrier Detect) transition triggers an external/status interrupt.

### 4.3 SCC Register Configuration

For mouse interrupts, **Write Register 15** controls which external/status conditions generate interrupts:

```
WR15 bit 3: DCD interrupt enable
```

When DCD interrupts are enabled and a DCD transition occurs (mouse movement), the SCC:
1. Sets the DCD bit in Read Register 0
2. Generates an external/status interrupt

---

## 5. Low-Memory Global Variables

The following low-memory locations are used by the mouse subsystem:

### 5.1 Interrupt Dispatch Tables

| Address | Name | Size | Description |
|---------|------|------|-------------|
| $01B2 | Lvl2DT / SccDT | 32 bytes | Level 2 (SCC) interrupt dispatch table |
| $02BE | ExtStsDT | 16 bytes | External/status secondary dispatch table |

### 5.2 SCC Status Storage

| Address | Name | Size | Description |
|---------|------|------|-------------|
| $02CE | SCCASts | 1 byte | Last SCC RR0 status for channel A |
| $02CF | SCCBSts | 1 byte | Last SCC RR0 status for channel B |

### 5.3 Hardware Base Addresses

| Address | Name | Size | Description |
|---------|------|------|-------------|
| $01D4 | VIA | 4 bytes | VIA base address pointer |
| $01D8 | SCCRd | 4 bytes | SCC read base address pointer |
| $01DC | SCCWr | 4 bytes | SCC write base address pointer |

### 5.4 Mouse Position Variables

| Address | Name | Size | Description |
|---------|------|------|-------------|
| $0828 | MTemp | 4 bytes | Low-level interrupt mouse location (V.H) |
| $082C | RawMouse | 4 bytes | Un-scaled ("un-jerked") mouse coordinates (V.H) |
| $0830 | Mouse | 4 bytes | Processed mouse location (V.H) |
| $0834 | CrsrPin | 8 bytes | Cursor pinning rectangle (bounds) |

**Note:** Mouse coordinates are stored as Point structures: vertical (Y) in high word, horizontal (X) in low word.

### 5.5 Cursor Control Variables

| Address | Name | Size | Description |
|---------|------|------|-------------|
| $08CC | CrsrVis | 1 byte | Cursor visible flag |
| $08CD | CrsrBusy | 1 byte | Cursor locked out (semaphore) |
| $08CE | CrsrNew | 1 byte | Cursor position changed flag |
| $08CF | CrsrCouple | 1 byte | Cursor coupled to mouse flag |
| $08D0 | CrsrState | 2 bytes | Cursor nesting level |
| $08D2 | CrsrObscure | 1 byte | Cursor obscured semaphore |
| $08D6 | MouseMask | 4 bytes | V-H mask for ANDing with mouse |
| $08DA | MouseOffset | 4 bytes | V-H offset added after masking |
| $08EC | CrsrThresh | 2 bytes | Delta threshold for mouse scaling |
| $08EE | JCrsrTask | 4 bytes | Address of cursor VBL task |

### 5.6 Mouse Button Variables

| Address | Name | Size | Description |
|---------|------|------|-------------|
| $016E | MBTicks | 4 bytes | Tick count at last mouse button change |
| $0172 | MBState | 1 byte | Current mouse button state (bit 7: 0=down, 1=up) |

### 5.7 Mouse Acceleration

| Address | Name | Size | Description |
|---------|------|------|-------------|

---

## 6. Interrupt Dispatch Tables

### 6.1 SccDT (Lvl2DT) - Primary SCC Dispatch Table

Located at $01B2, this 32-byte table contains 8 long-word vectors:

| Offset | Vector | Purpose |
|--------|--------|---------|
| +$00 | SccDT+0 | Channel B transmit buffer empty |
| +$04 | SccDT+4 | Channel B external/status → **Mouse Y handler** |
| +$08 | SccDT+8 | Channel B receive character |
| +$0C | SccDT+12 | Channel B special receive |
| +$10 | SccDT+16 | Channel A transmit buffer empty |
| +$14 | SccDT+20 | Channel A external/status → **Mouse X handler** |
| +$18 | SccDT+24 | Channel A receive character |
| +$1C | SccDT+28 | Channel A special receive |

### 6.2 ExtStsDT - External/Status Secondary Dispatch

Located at $02BE, this 16-byte table provides secondary dispatch for external/status interrupts:

| Offset | Vector | Purpose |
|--------|--------|---------|
| +$00 | ExtStsDT+0 | Channel B ext/sts non-mouse handler |
| +$04 | ExtStsDT+4 | Mouse vertical interrupt handler |
| +$08 | ExtStsDT+8 | Channel A ext/sts non-mouse handler |
| +$0C | ExtStsDT+12 | Mouse horizontal interrupt handler |

---

## 7. Interrupt Handler Operation

### 7.1 Primary SCC interrupt dispatcher

An SCC interrupt arrives at level 2 (the level-2 autovector handler). The dispatcher reads the SCC
once to synchronise it, selects read register 2 of channel B to fetch the *modified* interrupt
vector, masks it with `$0E` (vector bits 1–3), and uses the result to index the SCC dispatch table:
values 8 and above are channel A's sources, whose register addresses are 2 bytes above channel B's.

### 7.2 External/status interrupt handler

For mouse interrupts (DCD transitions) the external/status handler reads RR0, compares it with
the previous RR0 value it saved for that channel to find the changed bits, masks them with the
enabled external/status sources, issues "Reset Ext/Status Interrupts" (`$10` to WR0) and
dispatches through a secondary table to the mouse handler, with the current RR0 and the changed
bits as its inputs. Channel A carries the horizontal axis, channel B the vertical.

### 7.3 Mouse Interrupt Handler (Decoding Direction)

The mouse interrupt handler determines direction by:

1. Reading the **DCD bit from SCC RR0** (indicates interrupt edge polarity)
2. Reading the **quadrature signal from VIA buffer B**
3. XORing these values to determine direction
4. Incrementing or decrementing the appropriate coordinate in **MTemp**
5. Setting **CrsrNew** to signal the cursor task

The handler reads VIA buffer B — bit 4 (vX2) for the horizontal axis, bit 5 (vY2) for the
vertical — and sets `CrsrNew` from `CrsrCouple` when the cursor is coupled to the mouse.

---

## 8. Cursor Task and Mouse Acceleration

### 8.1 JCrsrTask

The **JCrsrTask** vector ($08EE) points to the routine called during vertical blanking to process
mouse movement. The Plus ROM's cursor task is at `$401E86` (*observed*): if `CrsrNew` is set,
`CrsrBusy` clear and `CrsrCouple` set, it takes ΔX and ΔY from `MTemp` against `RawMouse`; when
`CrsrScale` ($08D3) is set and |ΔX| + |ΔY| reaches `CrsrThresh` ($08EC) it **doubles** both
deltas; then it pins the result to `CrsrPin`, applies the mouse mask and offset, updates `Mouse`
and redraws the cursor. There is no acceleration table on the Plus ROM.

System software installs its own cursor task — under System 6.0.8 on a 2 MB Plus, JCrsrTask points
to `$0000BCEC` in RAM (*observed*) — and later system software's table-driven acceleration
(`MapCode` with the 'mcky' resource and the Mouse control panel) is a property of that software,
not of the Plus ROM.

---

## 9. Mouse Button Handling

The mouse button is **not** interrupt-driven on the Macintosh Plus. Instead, it is polled during:
- Vertical blanking interrupt (VBL)
- GetNextEvent / WaitNextEvent calls

### 9.1 Reading the Button State

```assembly
    MOVE.L  VIA,A0              ; Get VIA base
    BTST    #vSW,vBufB(A0)      ; Test bit 3 of buffer B
    ; Z flag set = button DOWN (bit is 0)
    ; Z flag clear = button UP (bit is 1)
```

Or using the absolute address:

```assembly
    MOVE.B  AVBufM,D0           ; AVBufM = $EFE1FE (VBase+vBufB)
    BTST    #vSW,D0             ; Test bit 3
```

### 9.2 Button Debouncing

The button is naturally debounced by the polling interval (approximately 1/60th second at each VBL). The system also implements additional debounce logic:

A press that comes within 2 ticks of the last button change (`Ticks` − `MBTicks` < 2) is ignored as bounce.

---

## 10. Timing Considerations

### 10.1 Interrupt Latency

- Mouse interrupts occur on **every edge** of the X1/Y1 signals
- At high mouse velocities, interrupts can occur at rates of several hundred per second
- Each interrupt must be serviced before the next edge, or counts will be lost

### 10.2 Critical Timing

1. **SCC Access Timing**: The SCC requires specific timing between register accesses. A dummy read is performed to synchronize the chip.

2. **VIA Access Timing**: The VIA quadrature signals must be read during the SCC interrupt handler while they are still valid relative to the interrupt edge.

3. **Cursor Task Timing**: The cursor task runs at VBL time (approximately 60.15 Hz) and must complete before the next VBL.

### 10.3 Later machines' globals

On a Plus, `$0CEA` and `$0D6A` lie inside the Toolbox trap dispatch table at `$0C00`–`$13FF`,
which the ROM fills at `$400516`–`$40055E` (*observed*); the `TimeVIADB` and `MickeyBytes`
globals later machines keep at those addresses do not exist there.

---

## 11. Register Access Patterns

### 11.1 Reading Mouse Signals

**SCC Status (RR0):**
```assembly
    MOVE.L  SCCRd,A0            ; Get SCC read base
    MOVE.B  (A0),D0             ; Channel B RR0 (dummy read to sync)
    ; or
    MOVE.B  2(A0),D0            ; Channel A RR0
```

**VIA Buffer B (quadrature and button):**
```assembly
    MOVE.L  VIA,A0              ; Get VIA base ($1D4 points to base)
    MOVE.B  vBufB(A0),D0        ; Read buffer B (offset 0)
    ; or directly:
    MOVE.B  AVBufB,D0           ; $EFE1FE
```

### 11.2 Clearing SCC External/Status Interrupt

After reading the status, the interrupt must be cleared:

```assembly
    MOVE.L  SCCWr,A1            ; Get SCC write base
    MOVE.B  #$10,(A1)           ; Channel B: Reset ext/sts interrupt
    ; or
    MOVE.B  #$10,2(A1)          ; Channel A: Reset ext/sts interrupt
```

### 11.3 SCC Register Access Sequence

```assembly
; To read SCC status register:
    MOVE.L  SCCRd,A0
    MOVE.B  (A0),D0             ; Sync read
    MOVE.B  (A0),D0             ; Read RR0

; To write SCC register N:
    MOVE.L  SCCWr,A1
    MOVE.B  #N,(A1)             ; Select register N
    MOVE.B  #value,(A1)         ; Write value to register N

; To read SCC register N (N > 0):
    MOVE.L  SCCRd,A0
    MOVE.L  SCCWr,A1
    MOVE.B  #N,(A1)             ; Select register N
    MOVE.B  (A0),D0             ; Read register N
```

---

## 12. DB-9 Mouse Connector Pinout

The mouse connects to the Macintosh via a DE-9 (DB-9) connector:

| Pin | Signal | Description |
|-----|--------|-------------|
| 1 | GND | Ground |
| 2 | +5V | Power |
| 3 | GND | Ground |
| 4 | X2 | Horizontal quadrature → VIA bit 4 |
| 5 | X1 | Horizontal interrupt → SCC DCDA |
| 6 | - | Not connected |
| 7 | SW | Mouse button → VIA bit 3 (active low) |
| 8 | Y2 | Vertical quadrature → VIA bit 5 |
| 9 | Y1 | Vertical interrupt → SCC DCDB |

---

## 13. Summary


The Macintosh Plus mouse is a sophisticated input device that relies on the coordination of three major system components:

1. **SCC (8530)**: Generates interrupts on mouse movement via DCD inputs
2. **VIA (6522)**: Provides quadrature signals and button state via Data Register B
3. **Software**: Interrupt handlers decode direction, cursor task applies acceleration

The design elegantly reuses the serial communications controller's DCD interrupt capability for mouse tracking, while using simple GPIO lines for direction detection and button state. This architecture was replaced by the unified ADB (Apple Desktop Bus) starting with the Macintosh SE.

---

## 14. Automating the mouse in Granny Smith

The emulator's mouse automation is described in
[internals mouse_control.md](../../internals/core/peripherals/mouse_control.md).

## 15. Open questions

- The quadrature mouse's maximum pulse rate is not recorded.

## References

1. Apple Computer, *Guide to the Macintosh Family Hardware*, 2nd ed., Addison-Wesley, 1990. Ch. 7, "Macintosh Plus Mouse and Keyboard" (Table 7-1 mouse-motion signals, p. 276; Table 7-2 the DB-9 connector, p. 278).
2. Zilog, *Z8530 Serial Communications Controller User's Manual* (the DCD inputs the Plus mouse drives).
3. Macintosh Plus and SE/30 ROM disassembly, at the addresses given in the text (*observed*).
