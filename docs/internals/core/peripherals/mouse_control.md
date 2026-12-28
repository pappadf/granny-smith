# Programmatic Mouse Control on Classic 68K Macs

This document is the single authoritative reference for programmatically
controlling the mouse cursor and simulating clicks in the Granny Smith
emulator (`src/core/host_mouse.c`, over the devices in
`src/core/peripherals/adb.c` and `mouse.c`).  It covers **all ADB-era machines** (SE, SE/30, Mac II family)
and the **Mac Plus** (pre-ADB, quadrature mouse).  For Mac Plus hardware
details (SCC quadrature encoding, VIA signals, connector pinout), see
[mouse.md](../../../reference/hardware/mouse.md).

---

## 1. Responsibilities & design

Classic Mac OS provides **no official API for programmatic mouse control** --
there is no `SetMouse` trap.  Instead, the universal technique is direct
manipulation of three low-memory globals: **MTemp** (`$0828`), **RawMouse**
(`$082C`), and **CrsrNew** (`$08CE`).  Remote-control tools such as VNC
servers for the Macintosh use the same technique.

On the SE/30, the ROM mouse handler at `$408074CE` is remarkably simple:

- It reads 2-byte ADB response data from `ADBBase+$164`/`$165`.
- It extracts 7-bit signed deltas via sign extension.
- It adds those deltas **directly to MTemp** (`$0828`/`$082A`).
- **There is no private position accumulator** -- MTemp IS the accumulator.
- **CrsrThresh is never referenced** -- there is no acceleration in this handler.
- Button state changes trigger `_PostEvent` **before** deltas are applied.

Writing MTemp directly via `mouse.move X Y "global"` is therefore correct
and deterministic, and the position holds by itself: the emulated ADB mouse
reports only motion or a button change, so nothing adds deltas to MTemp that
the user did not cause (§1.2, §3.8).

### 1.1 The Universal Positioning Technique

The technique:

```c
/* Move cursor to (x, y) in global screen coordinates */
*(Point *)0x0828 = newPos;           /* MTemp */
*(Point *)0x082C = newPos;           /* RawMouse */
*(char *)0x08CE = *(char *)0x08CF;   /* CrsrNew = CrsrCouple */
```

If System 7's `LowMem.h` accessors are available:

```c
LMSetMouseTemp(newPos);
LMSetRawMouseLocation(newPos);
LMSetCursorNew(LMGetCrsrCouple());
```

For button simulation, MBState + PostEvent:

```c
*(char *)0x0172 = 0x00;        /* MBState = button down */
PostEvent(mouseDown, 0L);       /* event code 1 */
/* ... hold ... */
*(char *)0x0172 = 0x80;        /* MBState = button up */
PostEvent(mouseUp, 0L);         /* event code 2 */
```

The related `PPostEvent` variant returns a pointer to the queue element for
further modification (e.g., setting the modifier keys field).

---

### 1.2 What Holds a Global Position

After `mouse.move X Y "global"` writes MTemp, RawMouse and Mouse, nothing in
the emulator touches them again.  The position holds because nothing else
moves it: the ROM mouse handler only adds the deltas of a mouse report, and
the emulated ADB mouse only reports when it has something new (§3.8).  Two
things can still change the globals, and both are the guest's doing:

- **A real mouse report.**  A `"hw"`/`"default"` move, or a button change
  through the hardware path, makes the mouse report; its deltas are added to
  MTemp as on a real Mac.  A button change carries zero deltas.
- **Guest code that rewrites the globals.**  The ROM's cursor initialisation
  does, during a boot: it writes `(0,0)`, `(-1,-1)` or `(15,15)` (measured on
  the integration tests that use `"global"`).  A `"global"` move made before
  the ROM has finished initialising the cursor is undone by it, exactly as a
  VNC-style INIT's write would be on a real Mac.  Move once the ROM has set
  the cursor up (at the desktop, or at the question-mark screen of a machine
  with no disk), as the integration tests do.

## 2. Key types & files

| File | Holds |
|---|---|
| `src/core/host_input.c` | the routing of host mouse updates to the machine's mouse (`system_mouse_update`, `system_mouse_move`) |
| `src/core/host_mouse.c` | mouse automation (`mouse.move`, `mouse.click`, the `"global"` positioning, `set_mouse_global`) and the mouse trace |
| `src/core/peripherals/adb.c`, `adb_transceiver.c` | the ADB mouse device, its reply encoding, and the transceiver's idle Talk |
| `src/core/peripherals/mouse.c` | the Mac Plus quadrature mouse and its button hold |

### 2.1 Granny Smith emulator internals

**A ROM-behaviour fact the injection relies on.** When the ROM's ADB mouse
handler runs on a Talk R0 packet, it recomputes MTemp from the packet's
deltas, overwriting anything written to MTemp just before.  An injector that
writes MTemp and then runs the handler on a zero-delta packet loses its write
until the next one.  Granny Smith does not call the handler itself: the ROM
runs it only for a real mouse report, so a one-shot `"global"` write is not
overwritten.

**ADB transceiver** (`src/core/peripherals/adb_transceiver.c`, on the bus in `adb.c`):

- **Auto-poll:** `adb_idle_talk_event()` is the transceiver's idle Talk: it
  repeats the last Talk R0 (`last_poll_addr`), signalling SRQ when another
  device has data.  It runs only when a device has data (new input, or data
  left when the bus goes idle), no sooner than a poll period after the last
  Talk, and completes after the Talk's bus time (`adb_talk_ns`).  A device
  answers only with new data (§3.8).  Egret and Cuda run the same Talks in
  their shared engine (`adb_mcu_service`, `adb_mcu_link.c`), told of new data through the
  ADB's `adb_data` pulse, which the board connects when the machine is
  built ([adb.md](adb.md) §1.2).
- **Mouse reply:** `prepare_mouse_reply()` clamps deltas to +-63 (7-bit
  range), encodes into `reply_buf[0..1]`.  Large deltas split across
  consecutive polls via `remain_dx`/`remain_dy`.  In handler `$04` (the
  Apple Extended Mouse, adb.md) the report is 4 bytes, and once the host
  has read Register 1 the deltas run to +-4095, so a frame's motion fits in
  one report: the Cursor Device Manager spreads a second report in the same
  frame over later frames.
- **Byte delivery:** `adb_deliver_next_byte()` feeds reply bytes through
  `via_input_sr()`.  Dummy byte with bit3=LOW signals end-of-transfer.
- **Prompt delivery:** `adb_mouse_event()` with motion or a button change
  asserts SRQ and starts the idle Talk (`device_data_arrived`).

**System wiring** (`src/core/host_input.c`):

- `system_mouse_update(button, dx, dy)` -> `adb_mouse_event()`
- `system_mouse_move(dx, dy)` -> `adb_mouse_move()` (the default `mouse.move`
  path uses it once `system_mouse_pending_adb()` has said the machine is ADB)

**Mouse automation** (`src/core/host_mouse.c`):

- `set_mouse_global(x, y)`: writes MTemp, RawMouse, Mouse, CrsrNew

---

## 3. Behaviour

### 3.1 The Complete Mouse Pipeline: ADB to Cursor

The journey from mouse movement to cursor redraw spans six layers:

```
Layer 1: ADB Bus         Mouse sends 2-byte Talk R0 response (~11ms polling)
Layer 2: VIA1 SR          Shift register fires IFR bit 2 interrupt
Layer 3: ROM State Machine FDBShiftInt reads bytes, manages EVEN/ODD/IDLE states
Layer 4: adb_exit_idle    Dispatches to registered device handler
Layer 5: Mouse Handler    Adds deltas to MTemp, posts button events
Layer 6: CrsrVBLTask      Clips MTemp → writes Mouse → redraws cursor (~60Hz)
Layer 7: Application      Reads Mouse ($0830) or event record where field
```

**Key invariant:** The interrupt-time handler writes MTemp; the VBL task
reads MTemp and writes Mouse.  Applications see the final position via
Mouse or the event `where` field.

---

### 3.2 ADB Bus Protocol

The Apple Desktop Bus is a **single-wire, open-collector, self-clocking
serial bus** pulled up to +5V.  Bit encoding uses a **100μs bit cell**: a '0'
bit holds the line low for 65μs then high for 35μs; a '1' bit holds low for
35μs then high for 65μs.  Effective bandwidth is ~10 kbit/s, with practical
throughput of 100-200 bytes/sec due to protocol overhead.  The host always
initiates; devices never speak unsolicited.

#### 3.2.1 Talk Register 0 Transaction

Every ADB command begins with an 8-bit command byte `AAAA_CCRR` -- four
address bits, two command bits, two register bits.  For the standard mouse
at default address `$3`, Talk R0 is `$3C`.

1. Host pulls bus low 800us (attention), releases 65us (sync)
2. Host clocks out 8-bit command, MSB first, 100us/bit
3. 140-260us gap (Tlt)
4. Device responds with 16 bits + stop bit (~1.9ms), or stays silent (no data)

#### 3.2.2 Mouse Register 0 Data Format

```
Byte 0:  [B1] [Y6..Y0]    B1: button 1 (0=pressed, 1=released, active-low)
Byte 1:  [B2] [X6..X0]    B2: button 2 (always 1 on single-button mice)

Y6-Y0: Y delta, 7-bit two's complement (-64 to +63, negative = up)
X6-X0: X delta, 7-bit two's complement (-64 to +63, negative = left)
```

Deltas represent accumulated motion since the last successful Talk R0.  After
responding, the device clears its internal accumulator.

Handler ID 1 = 100 cpi; handler ID 2 = 200 cpi.  Extended protocol (handler
ID 4) adds bytes for third/fourth buttons (System 7.5+ Cursor Device Manager).

#### 3.2.3 Auto-Poll and SRQ

The ADB transceiver autonomously polls the "active device" (normally the
mouse at address `$3`) every ~11ms (~91 polls/second).  Apple TN HW01 claims
up to 150 polls/second under optimal conditions.

On the **Mac SE**, the transceiver is a PIC16CR54 (512-byte mask ROM); on the
**Mac II/IIcx/SE/30**, a similar ASIC.  Starting with the IIsi/Classic II,
Apple consolidated into the Egret (68HC05E1) and later Cuda chips.

When a non-active device needs attention, it asserts **SRQ** by holding the
bus low for 300us during any transaction's stop bit.  The transceiver signals
SRQ via **VIA1 Port B bit 3** (active low).  The ROM sweeps all known
addresses until the requesting device responds and becomes the new active
device.

---

### 3.3 VIA Interrupt and ROM ADB State Machine

#### 3.3.1 VIA1 Shift Register Interrupt

ADB response bytes transfer through VIA1 SR (external clock mode).  After 8
bits shift in, VIA sets **IFR bit 2**, asserting a **level-1 autovector**
interrupt.  The Lvl1DT dispatch table at `$0192` routes IFR bit 2 to the
ADB handler (`FDBShiftInt`).

#### 3.3.2 VIA1 IFR Bit Assignments

| Bit | Source | Signal |
|-----|--------|--------|
| 0 | CA2 | One-second interrupt (RTC) |
| 1 | **CA1** | **VBlank** (vertical blanking) |
| 2 | **SR** | **ADB data ready** (Shift Register) |
| 3 | CB2 | ADB data line |
| 4 | CB1 | ADB clock line |
| 5 | T2 | Timer 2 |
| 6 | T1 | Timer 1 |
| 7 | IRQ | Composite |

#### 3.3.3 ROM State Machine

`FDBShiftInt` manages bus state via VIA1 Port B bits 4-5 (ST0/ST1):

| State | Meaning |
|-------|---------|
| CMD (0) | OS writes a command byte to SR |
| EVEN (1) | First reply byte expected |
| ODD (2) | Second reply byte expected |
| IDLE (3) | Transaction complete; transceiver may auto-poll |

After all reply bytes are received and the end-of-transfer dummy byte signals
completion (vADBInt = LOW, port B bit 3), the ROM calls `adb_exit_idle`.

#### 3.3.4 Device Handler Dispatch (`adb_exit_idle` at `$40807376`)

```asm
40807376  MOVEM.L   D0/A0-A3,-(A7)
4080737a  MOVEA.L   $0CF8,A3          ; A3 = ADBBase
4080737e  MOVE.L    $134(A3),D0       ; handler pointer
40807382  BEQ.S     skip              ; no handler → skip
40807384  MOVEA.L   D0,A1             ; A1 = handler function
40807386  MOVEA.L   $130(A3),A0       ; A0 = response buffer pointer
4080738c  MOVE.B    $160(A3),D0       ; byte count received
40807392  MOVE.B    $15C(A3),D0       ; ADB command byte
40807396  MOVEA.L   $138(A3),A2       ; A2 = device data area pointer
4080739a  JSR       (A1)              ; CALL DEVICE HANDLER
```

| Register | Contents |
|----------|----------|
| **A0** | Response buffer pointer |
| **A1** | Handler function |
| **A2** | Handler's private data area (dbDataAreaAddr) |
| **A3** | ADBBase |
| **D0** | ADB command byte |

For mouse (address 3): handler at `$408074CE`.
For keyboard (address 2): handler at `$4080753A`.

The handler at `$134(A3)` was set during the original Talk R0 command setup.
The handler executes at **interrupt time** and must follow interrupt-level
restrictions.

---

### 3.4 SE/30 ROM Mouse Handler Disassembly

Full disassembly verified against the headless emulator using breakpoints and
register inspection.

```asm
; ═══════════════════════════════════════════════════════════════════
; ADB MOUSE DEVICE HANDLER — $408074CE .. $40807538  (106 bytes)
;
; Entry:
;   A3 = ADB globals base (from $0CF8)
;   ADBBase+$164 = byte 0 (button + Y delta)
;   ADBBase+$165 = byte 1 (button + X delta)
;   A2 = device data area pointer (UNUSED by this handler)
;
; Exit:
;   MTemp updated; button event posted if state changed
; ═══════════════════════════════════════════════════════════════════

; ─── Button State Processing ───

408074CE  7001      MOVEQ     #$01,D0           ; D0 = 1 (mouseDown)
408074D0  142B 0164 MOVE.B    $164(A3),D2       ; D2 = byte 0
408074D4  6A02      BPL.S     $408074D8         ; bit 7 clear → pressed
408074D6  7002      MOVEQ     #$02,D0           ; D0 = 2 (mouseUp)

408074D8  1238 0172 MOVE.B    $0172,D1          ; D1 = MBState
408074DC  B501      EOR.B     D2,D1             ; XOR: detect toggle
408074DE  6A28      BPL.S     $40807508         ; no toggle → skip to delta

; ─── Button Toggled → Post Event ───

408074E0  2238 016A MOVE.L    $016A,D1          ; D1 = Ticks
408074E4  92B8 016E SUB.L     $016E,D1          ; D1 -= MBTicks
408074E8  0C81 0001 CMPI.L    #$00000001,D1     ; debounce: skip if < 1 tick
408074EE  6D18      BLT.S     $40807508         ;   → skip to delta
408074F0  D3B8 0156 ADD.L     D1,$0156          ; DoubleTime += delta
408074F4  21F8 016A MOVE.L    $016A,$016E       ; MBTicks = Ticks
                    016E
408074FA  0202 0080 ANDI.B    #$80,D2           ; isolate button bit
408074FE  11C2 0172 MOVE.B    D2,$0172          ; MBState = new state
40807502  2040      MOVEA.L   D0,A0             ; A0 = event code
40807504  7000      MOVEQ     #$00,D0           ; D0 = 0 (message)
40807506  A02F      _PostEvent                   ; *** POST EVENT ***

; ─── Y Delta Processing ───

40807508  707F      MOVEQ     #$7F,D0           ; mask
4080750A  C02B 0164 AND.B     $164(A3),D0       ; D0 = Y delta (7-bit)
4080750E  D000      ADD.B     D0,D0             ; shift left: bit 6→7
40807510  E200      ASR.B     #1,D0             ; sign-extend bit 7→byte
40807512  4880      EXT.W     D0                ; byte → word
40807514  670A      BEQ.S     $40807520         ; zero → skip
40807516  D178 0828 ADD.W     D0,$0828          ; *** MTemp.v += delta ***
4080751A  11F8 08CF MOVE.B    $08CF,$08CE       ; CrsrNew = CrsrCouple
          08CE

; ─── X Delta Processing ───

40807520  707F      MOVEQ     #$7F,D0           ; mask
40807522  C02B 0165 AND.B     $165(A3),D0       ; D0 = X delta (7-bit)
40807526  D000      ADD.B     D0,D0             ; shift left
40807528  E200      ASR.B     #1,D0             ; sign-extend
4080752A  4880      EXT.W     D0                ; byte → word
4080752C  670A      BEQ.S     $40807538         ; zero → skip
4080752E  D178 082A ADD.W     D0,$082A          ; *** MTemp.h += delta ***
40807532  11F8 08CF MOVE.B    $08CF,$08CE       ; CrsrNew = CrsrCouple
          08CE

40807538  4E75      RTS
```

#### 3.4.1 Key Findings

1. **No private accumulator.** The handler never references A2 (data area
   pointer).  Deltas are added directly to MTemp.  MTemp IS the accumulator.

2. **No acceleration.** CrsrThresh (`$08EC`) is never referenced.  The
   `ADD.B D0,D0` / `ASR.B #1,D0` sequence is standard 7-bit to 8-bit sign
   extension: shift bit 6 into the sign position, then arithmetic shift right
   to propagate it.

3. **PostEvent fires before deltas.** `_PostEvent` at `$40807506` runs before
   the delta block at `$40807508`.  This means PostEvent reads Mouse (`$0830`)
   while it still reflects the pre-delta position -- so `event.where` is
   the position before this report's motion.

4. **Handler reads `$164(A3)` twice.** Once at `$408074D0` for button state,
   again at `$4080750A` for Y delta.  PostEvent executes between the two reads
   but in the same interrupt context, so no buffer modification risk.

5. **Debounce via MBTicks.** At `$408074E4`, the handler subtracts MBTicks
   from current Ticks.  If the difference is < 1 tick, the button event is
   skipped.  On the Mac Plus VIA path, this same mechanism is exploited by the
   "MBTicks hack" (see [Section 13](#310-mac-plus-mbticks-hack-and-quadrature-mouse)).

---

### 3.5 Low-Memory Globals Reference

#### 3.5.1 Mouse Position Globals

All Point-typed globals are 4 bytes: 16-bit vertical in the high word, 16-bit
horizontal in the low word (big-endian).

| Address | Name | Size | Role |
|---------|------|------|------|
| `$0828` | **MTemp** | 4 (Point) | Interrupt-level cursor position -- the "input" to CrsrVBLTask.  On the SE/30, the ROM mouse handler adds deltas directly here. |
| `$082C` | **RawMouse** | 4 (Point) | Raw/unprocessed mouse position (written by handler alongside MTemp on some ROMs; on SE/30, only MTemp is updated by the handler) |
| `$0830` | **Mouse** | 4 (Point) | Final processed position.  Written only by CrsrVBLTask after clipping to CrsrPin.  What `GetMouse` and `_PostEvent` read. |
| `$0834` | **CrsrPin** | 8 (Rect) | Cursor bounding rectangle.  Single-monitor: screen bounds.  Multi-monitor: gray region. |

#### 3.5.2 Cursor Control Globals

| Address | Name | Size | Role |
|---------|------|------|------|
| `$08CC` | CrsrVis | byte | Cursor visibility flag |
| `$08CD` | CrsrBusy | byte | Reentrance guard for cursor drawing |
| `$08CE` | **CrsrNew** | byte | Set by handler to signal VBL: cursor moved |
| `$08CF` | **CrsrCouple** | byte | Normally `$FF`; cursor coupled to mouse |
| `$08D0` | CrsrState | word | Hide/show nesting counter |
| `$08D2` | CrsrObscure | byte | Cursor obscured (typing hid it) |
| `$08D6` | MouseMask | long | AND mask for grid snapping |
| `$08DA` | MouseOffset | long | Offset added after masking |
| `$08EC` | **CrsrThresh** | word | Acceleration threshold -- **NOT used by SE/30 handler** |
| `$08EE` | **JCrsrTask** | long | VBL cursor task vector |

#### 3.5.3 Mouse Button Globals

| Address | Name | Size | Role |
|---------|------|------|------|
| `$0172` | **MBState** | byte | `$00` = button down, `$80` = button up (bit 7) |
| `$016E` | **MBTicks** | long | Tick when button last changed; debounce timer |
| `$0156` | DoubleTime | long | Double-click interval accumulator |

#### 3.5.4 ADB Globals (offsets from ADBBase at `$0CF8`)

| Offset | Name | Description |
|--------|------|-------------|
| `$130` | Response buffer ptr | Points to `ADBBase+$164` |
| `$134` | Handler pointer | Current device handler function |
| `$138` | Data area pointer | `dbDataAreaAddr` for current device |
| `$15C` | Command byte | Last ADB command |
| `$15D` | ADB flags | Bus-busy, queue-full, low-line |
| `$15F` | Pending-work flags | State machine mode bits |
| `$160` | Byte count | Bytes received in current transaction |
| `$163` | Expected length | Expected byte count |
| `$164` | Response byte 0 | **Shared ADB response buffer** (Y delta + button) |
| `$165` | Response byte 1 | **Shared ADB response buffer** (X delta + button) |

**ADBBase** is typically `$24B0` on a booted SE/30 with MacTest.

#### 3.5.5 ADB Device Table Entry (ADBDataBlock, 10 bytes)

Each device in the ADB device table is described by a 10-byte `ADBDataBlock`:

| Offset | Size | Field | Description |
|--------|------|-------|-------------|
| +0 | 1 | devType | Device handler ID (1 or 2 for mouse) |
| +1 | 1 | origADBAddr | Original/default ADB address |
| +2 | 4 | dbServiceRtPtr | Pointer to device handler routine |
| +6 | 4 | dbDataAreaAddr | Pointer to handler's private data area |

A custom handler can be installed via `SetADBInfo` to fully intercept the
input path -- receiving raw ADB data, processing it, and controlling what
reaches MBState and the event queue.

#### 3.5.6 VIA Register Addresses

| Machine class | VIA1 base | VIA2 base |
|---------------|-----------|-----------|
| Compact Macs (SE, Classic) | `$EFE1FE` region | N/A |
| Mac II-class (II, IIx, IIcx, SE/30) | `$50F00000` | `$50F02000` |

Registers are spaced `$200` apart on Mac II-class (e.g., Shift Register at
VIA1+`$1400`, IFR at VIA1+`$1A00`).  Low-memory globals: VIA at `$01D4`
points to VIA1 base; VIA2Base at `$0CEC` points to VIA2.

---

### 3.6 CrsrVBLTask: The VBL Cursor Task

#### 3.6.1 How the VBL Fires

On **compact Macs** (SE, Classic), VBlank from built-in video connects to
VIA1 CA1 (IFR bit 1) at ~60.15 Hz.  On **NuBus Macs** (II, IIci, etc.), the
cursor task is a slot-based VBL task synchronized to the display's retrace
(VIA2 CA1, level-2 interrupt).  On the **SE/30**, the internal video slot E
fires via VIA2 CA1.

On **multi-monitor setups**, the cursor VBL fires on whichever display
currently contains the cursor.  When the cursor crosses monitors, the system
migrates the VBL task to the new display's slot.  The global **CrsrDevice**
(`$089C`) tracks which GDevice handle owns the cursor.

#### 3.6.2 Cursor Jump Vector Block

Cursor routines are accessed through jump vectors in low memory:

| Address | Vector | Called when |
|---------|--------|-----------|
| `$0800` | JHideCursor | HideCursor removes cursor, decrements CrsrState |
| `$0804` | JShowCursor | ShowCursor displays cursor, increments CrsrState |
| `$0808` | JShieldCursor | ShieldCursor hides if cursor overlaps a given rect |
| `$080C` | JScrnAddr | Computes framebuffer address from screen coordinates |
| `$0810` | JScrnSize | Returns screen dimensions |
| `$0814` | JInitCrsr | InitCursor resets to arrow, sets CrsrState to 0 |
| `$0818` | JSetCrsr | SetCursor changes current cursor image (writes TheCrsr at `$0844`) |
| `$081C` | JCrsrObscure | ObscureCursor hides cursor until next mouse movement |
| `$08EE` | **JCrsrTask** | **CrsrVBLTask -- the VBL cursor update routine** |

JCrsrTask is the only vector called automatically at interrupt time.  The
others are called by Toolbox routines or application code.  JShieldCursor is
called by QuickDraw before drawing to screen regions that might overlap the
cursor -- this prevents cursor "turds".

#### 3.6.3 CrsrVBLTask Sequence

Invoked through `JCrsrTask` (`$08EE`):

1. Check CrsrNew -- if zero, return (no update)
2. Check CrsrBusy -- if non-zero, defer (reentrance guard)
3. Set CrsrBusy = `$FF`
4. Read MTemp
5. Clip to CrsrPin bounding rect
6. Write Mouse (`$0830`) -- the official application-visible position
7. Apply MouseMask and MouseOffset (optional grid snapping)
8. Compute cursor image origin (subtract hotspot from Mouse)
9. Erase old cursor (restore save-behind buffer)
10. Save new background
11. Composite cursor image using mask+data algorithm
12. Update CrsrRect (`$083C`) and CrsrAddr (`$0888`)
13. Handle CrsrObscure (make cursor visible if it was obscured and mouse moved)
14. Clear CrsrNew
15. Clear CrsrBusy

**Mouse (`$0830`) is never written by the interrupt handler** -- only by
CrsrVBLTask.  This is the value that applications see via GetMouse and that
PostEvent reads for event.where.

The JCrsrTask vector can also be called directly by software for immediate
cursor updates (third-party tablet drivers do this), but no standard Apple
ROM code does so.

---

### 3.7 Framebuffer Compositing

#### 3.7.1 B&W Cursor Drawing

The classic Mac cursor is a 16x16 pixel image defined by a Cursor record
(32 bytes image, 32 bytes mask, 4-byte hotspot).  The mask+data compositing
algorithm:

| Mask | Data | Screen result |
|------|------|---------------|
| 1 | 0 | White (forced) |
| 1 | 1 | Black (forced) |
| 0 | 0 | Unchanged (transparent) |
| 0 | 1 | Inverted (XOR) |

Erasure restores the save-behind buffer -- no XOR artifacts.

#### 3.7.2 Color Cursor Drawing

Color Macs use CCrsr records (crsrType `$8000` = B&W, `$8001` = color).
At depth >2 bpp, pre-expanded color pixel data from crsrXData replaces mask
pixels directly.  Pre-expansion at SetCCursor time ensures the VBL draw is a
fast block transfer.

#### 3.7.3 CrsrBusy Semaphore

CrsrBusy (`$08CD`) prevents reentrant corruption.  CrsrVBLTask sets it before
touching the framebuffer and clears it after.  Any other code (SetCursor,
HideCursor, spinning cursors) checks CrsrBusy first and defers if set.

---

### 3.8 ADB Mouse Reporting

A real ADB mouse answers Talk Register 0 only when it has new data: motion
since its last report, or a change of button state.  Otherwise it does not
drive the bus, and the host's poll times out.  `adb.c` models exactly that:

- `adb_mouse_event()` accumulates deltas and records the button level.  Motion
  or a button **change** sets `mouse_data_pending`; a call that changes
  nothing does not.
- `device_has_pending_data()` (Talk R0 to the mouse, the transceiver's
  auto-poll, and `adb_autopoll_next()` for the IOP, Egret and Cuda machines)
  is `mouse_data_pending` alone.  A button held still is reported once, by the
  report of the press; every later report (on motion) carries the level, and
  the release is one more report.
- `prepare_mouse_reply()` clears `mouse_data_pending` once the accumulated
  motion has been sent (large deltas take several reports) and no queued
  event is waiting.
- **Button changes are never merged.**  A button change no report has carried
  yet (`mouse_button_unreported`) holds the line: a host event that arrives
  behind it -- the release of a click quicker than the poll, or anything after
  it -- waits in `mouse_queue` (16 entries; more motion at the same level
  merges into the newest), and each later Talk R0 takes the next one.  So a
  press and release between two polls reach the guest as a press report and
  then a release report, as a real mouse's microcontroller reports every
  transition; with the single state alone the release overwrote the press and
  the click was lost.  When the host polls faster than the input changes (every
  script that waits between press and release) the queue stays empty and the
  reports are exactly the single-state ones.  A Flush drops the queued motion
  but leaves the switch at the level the last queued event set.
- **An aborted Talk** (the ROM goes CMD → IDLE without fetching a byte, as it
  does during its SRQ scan) restores exactly what the Talk consumed: the
  keyboard queue tail for a keyboard Talk R0, the deltas and the pending flag
  for a mouse Talk R0 (and whether its button change was still unreported).
  A register Talk (R2, R3) consumed nothing and restores
  nothing; in particular it does not make the mouse answer the next poll.

`tests/unit/suites/adb` covers each of these.

---

### 3.9 Click Mechanism: PostEvent and Applications

#### 3.9.1 WaitNextEvent-based Code (Standard Event Loop)

1. `machine.input.mouse.click(true)` → ADB event → ROM handler → `_PostEvent(mouseDown, 0)`
2. `_PostEvent` reads Mouse (`$0830`) → `event.where` = current position
3. Application calls `WaitNextEvent` → gets the event record
4. Application calls `FindWindow(event.where)` → identifies target window
5. Application calls `FindControl(event.where)` → identifies target control
6. Application calls `TrackControl(control, event.where)` → tracks mouse
7. TrackControl reads Mouse in a loop until button release
8. If Mouse is inside control at release → action fires

Holding the button sends no reports (§3.8), so after a `"global"` move Mouse
stays at the target through step 7 and the release lands inside the control.

#### 3.9.2 ModalDialog-based Code

ModalDialog runs its own event loop using GetNextEvent internally.  It needs:
- A mouseDown event in the queue (from PostEvent via ADB path)
- Mouse inside the button's Rect during TrackControl

Same mechanism as above.

#### 3.9.3 Why a "global" Button Alone Is Insufficient

A button set in `"global"` mode (`machine.input.mouse.click(true, "global")`)
writes MBState but does **not** post a mouseDown
event.  WaitNextEvent-based code never sees a click.  MBState alone only
works for ModalDialog (which polls MBState directly in tight loops).

#### 3.9.4 PostEvent's `where` Field

`_PostEvent` (trap `$A02F`) reads the Mouse global (`$0830`) for the event's
`where` field.  A `"global"` move writes Mouse directly (alongside MTemp and
RawMouse), so a click after it carries the target as `where`.

#### 3.9.5 Event Queue Internals

The Event Manager queue starts at **EvQHdr** (`$014A`):

```
$014A + 0: QFlags   (2 bytes)
$014A + 2: QHead    (4 bytes, ptr to first EvQEl)
$014A + 6: QTail    (4 bytes, ptr to last EvQEl)
```

Each `EvQEl` is 22 bytes:

| Offset | Size | Field | Description |
|--------|------|-------|-------------|
| +0 | 4 | qLink | Pointer to next element (or NULL) |
| +4 | 2 | qType | Entry type (5 = OS event) |
| +6 | 2 | evtQWhat | Event code (1=mouseDown, 2=mouseUp, 7=diskEvt) |
| +8 | 4 | evtQMessage | Event message (0 for mouse events) |
| +12 | 4 | evtQWhen | TickCount at event time |
| +16 | 4 | evtQWhere | Point (v.h) -- mouse position |
| +20 | 2 | evtQModifiers | Modifier key state |

The Event Manager pre-allocates a fixed pool (typically `evtBufCnt` entries,
default 20).  Posting an event takes a free slot (`qType == 0`) from this
pool and links it at the tail of EvQHdr.

---

### 3.10 Mac Plus: MBTicks Hack and Quadrature Mouse

#### 3.10.1 The Mac Plus Button Problem

On the Mac Plus, the VIA interrupt handler **continuously overwrites MBState**
with the physical button state every VBL tick.  On ADB-era Macs (SE, II), the
handler only writes MBState when new ADB data arrives (~11ms), so direct
writes "stick" between polls.

#### 3.10.2 The MBTicks Hack

Discovered by Marcio Teixeira (MiniVNC) through ROM disassembly.  The VIA
handler implements a 3-tick debounce: when a button change is detected, it
reads MBTicks and waits until `Ticks - MBTicks >= 3` before committing.

By periodically writing MBTicks to a value in the future, the debounce timer
never expires, and the handler **never overwrites MBState**:

```c
/* Freeze VIA from overwriting MBState (critical on Mac Plus) */
*(long *)0x016E = TickCount() + 100;   /* MBTicks = far future */
*(char *)0x0172 = 0x00;                /* button down */
PostEvent(mouseDown, 0L);

/* Periodically refresh MBTicks during drag */
*(long *)0x016E = TickCount() + 100;

/* Release */
*(long *)0x016E = TickCount() + 100;
*(char *)0x0172 = 0x80;               /* button up */
PostEvent(mouseUp, 0L);
```

On ADB-era Macs, this hack is technically unnecessary but harmless.

#### 3.10.3 The button hold (`mouse.c`)

The same debounce means a level on PB3 that lasts under 3 ticks is never
committed, so a host press and release quicker than that would be no click
at all.  The quadrature mouse therefore holds every button level at least 4
VBL periods and a millisecond (`MOUSE_BUTTON_HOLD_NS`): a change that comes
sooner waits in a 16-entry queue and applies when the hold ends, so a quick
click reaches the ROM as a press and then a release, as the ADB queue (§3.8)
does with reports.  A change after the hold applies at once, so input
slower than that behaves exactly as before.  `tests/unit/suites/mouse_button`
covers it.

#### 3.10.4 Mac Plus Mouse Positioning

On the Mac Plus (non-ADB), the mouse uses SCC DCD interrupts with quadrature
encoding through VIA port B.  `mouse.move` in default mode on the Plus writes
low-memory globals directly (identical to `"global"`), since there is no ADB
subsystem to inject deltas through.  See [mouse.md](../../../reference/hardware/mouse.md) for full
hardware details.

Relative motion (`"hw"` / `"relative"`, the browser's pointer) goes through the
quadrature model in `src/core/peripherals/mouse.c`, which plays it the way the
wheels would: every edge marks a fixed distance, so edges come as fast as the
mouse moves.  Each host batch (scaled 2:1 to counts) is spread evenly over the
time the motion took -- the interval since the previous batch, at most one
frame -- so a batch has been played out by the time the next one arrives and
the cursor stays a frame behind the hand at any speed.  Each axis is a pulse
train (counts still to go, gap between edges, one event); a new batch joins
what is left and re-spreads it.  Edges on one axis stay at least 128 us apart
(~1,000 cycles), the most the ROM's interrupt handler is given: closer edges
would toggle DCD again before the handler had read the last one.

---

### 3.11 End-to-End Timing

#### 3.11.1 Three Latency Components

| Component | Min | Avg | Max |
|-----------|-----|-----|-----|
| ADB polling wait | 0 ms | ~5.5 ms | ~11 ms |
| VBL wait (MTemp → Mouse) | 0 ms | ~8.3 ms | ~16.7 ms |
| Cursor draw (framebuffer ops) | ~0.7 ms | ~0.8 ms | ~0.9 ms |
| **Total** | **<1 ms** | **~14.6 ms** | **~28.6 ms** |

The ~60 Hz VBL rate is the true bottleneck for perceived cursor responsiveness.

#### 3.11.2 Interrupt Architecture

| Level | Mac II / SE / SE/30 | IIfx (OSS) | Quadra (A/UX map) |
|-------|---------------------|------------|-------------------|
| 1 | VIA1 (ADB SR, VBlank, timers) | ISM IOP (ADB) | Unused |
| 2 | VIA2 (NuBus, SCSI, ASC) | SCSI | VIA2 |
| 4 | SCC (serial) | SCC IOP | SCC |
| 6 | Power switch | VIA1 | VIA1 (elevated) |
| 7 | NMI (programmer's switch) | NMI | NMI |

On standard VIA-based machines, ADB interrupts arrive at **level 1** -- the
lowest maskable priority.  Any level 2+ interrupt preempts ADB processing.
On the IIfx and Quadras, VIA1 is elevated to level 6 for better interrupt
latency.

---

## 4. Object-model / shell surface

The mouse is `machine.input.mouse` (`src/core/host_mouse.c`); the sections below
name its members by their short form, `mouse.<member>`.

### 4.1 `mouse.pending`

True while host mouse input waits for the guest: on ADB, motion or a button
change no report has carried yet, or events queued behind one (§3.8); on the
quadrature mouse, motion counts still being played out, or a button level
still inside its hold (§3.10).  A script that clicks
can run until it reads false (`wait_mouse_taken` in
`tests/integration/lib/mac.lua`) instead of guessing a tick count.

### 4.2 `mouse.move`

```
mouse.move X Y [mode]
```

| `mode` | Behaviour |
|--------|-----------|
| `"global"` | Writes MTemp, RawMouse, Mouse to (X, Y).  Sets CrsrNew = CrsrCouple.  Recommended for test scripts. |
| `"hw"` / `"relative"` | Injects relative deltas (X, Y) through the hardware path — ADB on ADB machines, the quadrature encoder on a Plus.  The guest may scale them (A/UX: §4.4.6). |
| `"aux"` | A/UX MAE routing: the position is stored in the Toolbox globals of the address space that ran in user mode last, and only if every one of them is user-writable there. A Unix program has write-protected text at those addresses; a move that would land in one is reported as skipped and writes nothing. |
| `"default"` (or omitted) | Computes the delta from the current MTemp to (X, Y), less any motion still queued at the ADB mouse, and injects it.  Closed-loop: the guest moves the cursor, so the result lands once the guest has consumed the reports. |

**Coordinate convention:** `mouse.move X Y` where X = horizontal (column),
Y = vertical (row).  Origin (0, 0) = top-left of screen.  The Mac Point struct
stores (v, h) = (Y, X), but the method uses the more natural (X, Y) order.

**Known MacTest SE/30 button coordinates:**
- Commencer button: `mouse.move 100 121 "global"`
- Floppy dialog OK: `mouse.move 370 185 "global"`

### 4.3 `mouse.click`

```
mouse.click down [mode]
```

`down` is a boolean: `true` presses, `false` releases.

| `mode` | Behaviour |
|--------|-----------|
| `"global"` | Writes MBState directly.  No event posted.  Only works for code that polls MBState (ModalDialog).  On Mac Plus, also sets MBTicks to a future value (the MBTicks hack). |
| `"hw"` / `"default"` / `"aux"` | Routes through the hardware path: `adb_mouse_event(button, 0, 0)`.  The ROM handler writes MBState and calls `_PostEvent`, so this works for both ModalDialog and WaitNextEvent code.  (`"aux"` has no MAE-specific button path — it falls through to the same hardware route.) |

On the Lisa, `mouse.click` reaches the COPS and the mode is not consulted —
the Lisa button is a single COPS key code with no Toolbox-versus-hardware
distinction to make. `mouse.move` refuses `"global"` there: the COPS takes
only deltas, and placing the cursor is the command line's `gs.lisa.mouse_to`
([lua.md](../lua/lua.md)), which reads where the running system keeps its
cursor and moves by deltas until it arrives.

### 4.4 Quick Reference for Test Authors

#### 4.4.1 Place cursor at exact coordinates

```
machine.input.mouse.move X Y "global"
machine.cpu.step 5000000   # allow VBL to update cursor image on screen
```

MTemp, RawMouse, and Mouse are set immediately, and stay until a mouse report
or guest code moves them.  Do it after the boot has reached the desktop: the
ROM's cursor initialisation rewrites the globals (§1.2).

#### 4.4.2 Click a button

```
machine.input.mouse.move X Y "global"
machine.cpu.step 20000000   # settle + cursor redraw
machine.input.mouse.click true    # posts mouseDown event via ADB
machine.cpu.step 2000000   # app processes click
machine.input.mouse.click false   # posts mouseUp event via ADB
machine.cpu.step 20000000  # app responds
```

#### 4.4.3 Verify cursor position

```
machine.debug.mac.globals.read("Mouse")
```

The globals read back one at a time: `Mouse`, `MTemp`, `MBState`, `CrsrNew`,
`CrsrCouple`, `Ticks`.  A `Point` global such as `Mouse` reads as
`pos=(v, h)` = `pos=(Y, X)`.

#### 4.4.4 Coordinate system

- Origin `(0, 0)` is the top-left pixel of the screen
- X increases rightward, Y increases downward
- SE/30 screen: 512 x 342 pixels.  Valid range: X in [0, 511], Y in [0, 341]
- `mouse.move` takes `(X, Y)` order; the Mac `Point` globals store `(Y, X)` order

#### 4.4.5 Post a synthetic Mac OS event

There is no command for it.  Drive the input devices instead (`machine.input.mouse`,
`machine.input.keyboard`), which reach the ROM's own event posting.  (The
event codes, for reading a trace: 1=mouseDown, 2=mouseUp, 3=keyDown,
7=diskEvt.)

#### 4.4.6 Relative motion lands where the guest's tracking puts it

A `"hw"` delta reaches the guest whole: the ADB mouse splits a large one over
several reports and drops nothing.  What the cursor does with it is the
guest's choice.  The A/UX kernel adds up the units of one cursor frame and
scales the sum by a speed threshold table (the Mouse Tracking setting), so the
distance in pixels depends on how the units are spread over the frames.
Measured on an A/UX 3.0.1 IIci (one tick is about 104 000 instructions),
400 units along one axis (399 in steps of 3):

| Units per move | Instructions between moves | Units the kernel summed | Cursor moved |
|---|---|---|---|
| 1 | 100 000 and more | all | all, 1:1 |
| 1 | 50 000 | all | 281 |
| 1 | 20 000 | all | 322 |
| 2 | one tick or more | all | 200 |
| 3 | one tick or more | all | 266 |
| 4, 8, 16 or 40 | one tick or more | all | 300 |

One unit per cursor frame is exact.  Where `"global"` is not available (A/UX:
the kernel owns the cursor), push into the top-left corner and walk one unit
per tick or slower: `mac.walk_cursor(x, y)` in
`tests/integration/lib/mac.lua`, used by the `iici-aux3-8bpp` row.

## 5. Checkpointing

The mouse's state is its device's: the ADB mouse's deltas, button and
event queue are in the ADB bus block ([adb.md](adb.md) §5), the Plus
mouse's in its own. Automation in flight is scheduler events, saved with
the scheduler; the debugger's mouse trace is not saved
([host_input.md](../host_input.md) §5).

## 6. Testing

- `tests/unit/suites/mouse_button` and `adb` cover the devices.
- `mouse-trace` drives the trace; the machine suites use `mouse.move` and
  `mouse.click` to work the Finder on every family.

## 7. Known debts

None recorded.

## 8. See also

- [mouse.md](../../../reference/hardware/mouse.md) (reference): the Plus mouse hardware.
- [adb.md](adb.md): the ADB bus and devices.
- [host_input.md](../host_input.md): host keyboard and mouse input.

## Appendix A. Approaches that do not work

### A.1 WRONG: "ROM handler maintains a private position accumulator"

The handler never references A2 (data area pointer).  Deltas go directly to
MTemp.  The observed "overwrite" was guest code rewriting the globals (the
ROM's cursor initialisation during a boot, §1.2), not a separate accumulator.  Verified by disassembly: no instructions in
`$408074CE`-`$40807538` read or write through A2.

### A.2 WRONG: "CrsrThresh doubles deltas when |delta| > threshold"

The SE/30 handler never reads CrsrThresh (`$08EC`).  The `ADD.B D0,D0` /
`ASR.B #1,D0` sequence is 7-bit sign extension, not doubling.  The
"CrsrThresh trick" (inflating the threshold to disable acceleration) was
unnecessary.

**Note:** CrsrThresh-based acceleration MAY exist in other ROM versions
(Mac II, Mac Plus VBL task via MickeyBytes).  The Mac Plus's cursor task
at JCrsrTask does implement MickeyBytes-based acceleration.  But the SE/30's
interrupt-time handler does not reference CrsrThresh.

### A.3 Failed approaches (for button simulation)

| Approach | Why it fails |
|----------|-------------|
| Patching the `Button` trap | Drag routines (DragGrayRgn, Drag Manager) read MBState directly |
| jGNEFilter (GetNextEvent filter) | Drag loops never call GetNextEvent |
| Journaling mechanism | Broken under System 7 -- `journalRef` cleared within seconds |

On ADB-era Macs, direct MBState writes combined with PostEvent (via the ADB
handler) are the approach that works.
