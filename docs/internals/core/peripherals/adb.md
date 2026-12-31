# ADB: the bus model and the VIA-side transceiver

The ADB bus and its devices are `src/core/peripherals/adb.c` (`adb.h`): the
keyboard and mouse, their registers and the bus-level command dispatch. The
II family's VIA-side transceiver is `adb_transceiver.c`; Egret and Cuda reach
the bus through `adb_mcu_link.c` ([cuda.md](cuda.md)). The bus and the
transceiver as hardware are [adb.md](../../../reference/hardware/adb.md).

## 1. Responsibilities & design

### 1.1 Keyboard handler ID

The keyboard answers as `$01` while sending the Extended Keyboard's key
codes, and adopts `$01` or `$02` from Listen Register 3; it refuses `$03` (it has no
right-hand modifier codes) and any other ID. Listen Register 2 sets its LED bits,
which Talk Register 2 reports.

### 1.2 Auto-poll: Talks driven by data, paced by the poll period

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
  [adb.md](../../../reference/hardware/adb.md) Table 8-14 (~3.7 ms for a 2-byte reply, ~5.3 ms for the extended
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
   The ROM's SR handler picks up from its saved continuation and fetches actual
   reply bytes via EVEN/ODD transitions (starting from `reply_index` 0).
5. **SRQ path**: If `last_poll_addr` device has no data but another device does,
   fires IFR_SR with bit3=LOW (SRQ). The ROM's SRQ handler then sends explicit
   Talk R0 commands to each registered device slot. Idle devices return no-reply
   (timeout), so the scan advances until it finds the device with data.
6. **Silence**: If no device the transceiver would hear from has data, nothing
   fires and nothing is rescheduled — new data schedules the next Talk.

Egret and Cuda auto-poll in firmware and are modelled the same way
(`adb_mcu_service`, their shared engine): the bus's `adb_data` pulse tells them when a
device gets data; with auto-poll on, they run a Talk (`*_adb_talk_event`, timed
by `adb_autopoll_talk_ns`) paced by the host's own poll period
(`SetAutoPollRate`, $14, in milliseconds; read back with $16; 11 ms by
default).  The finished Talk's packet waits in one slot until the link to the
host is free — the moment the previous packet's exchange ends — and the next
Talk starts only after it has gone.

### 1.3 Device choices

- **Held keys.** `adb_reset()` keeps every key still held, and
  `kbd_rereport_held()` re-reports them as fresh key-downs after a reset and
  after a Flush, as the reference page's Caps Lock section requires.
- **Held mouse button.** The same for the button (`mouse_input_drop()`): held
  while the Mac starts, it is reported after the ROM's reset and Flush, and the
  ROM ejects the floppies.
- **Extended mouse.** The mouse accepts handler `$04` and then always sends
  the 4-byte report (buttons 1-5 up). A delta stays within −64…63 although
  the report has room for 13 bits, because Linux selects `$04` and decodes
  only bits 6-0 of each delta; longer motion takes several reports.
- **Bit 3 per phase** (`adb_deliver_next_byte`): always high at CMD
  completion; low on the first EVEN byte for `reply_len == 0`; low on the
  first ODD byte only if a device with data has R3 bit 13 set; low with the
  end-of-transfer dummy. `set_adb_int()` drives it.
- **Phase 2 replay.** The EVEN/ODD transitions of the manager's data replay
  are not delivery requests; byte delivery is suppressed during the replay
  (§3.4).

## 2. Key types & files

| File | Holds |
|---|---|
| `src/core/peripherals/adb.c`, `adb.h` | `adb_t`: the bus, the keyboard and mouse devices, their registers and queues, the command dispatch, the `adb_bus` class |
| `src/core/peripherals/adb_transceiver.c`, `.h` | `adb_xcvr_t`: the II family's VIA-side transceiver (ST1:ST0 state machine, shift-register link, Listen accumulation, idle Talk, port-B filter), the `adb_transceiver` class |
| `src/core/peripherals/adb_mcu_link.c`, `.h` | the Egret/Cuda/IOP side: the microcontroller transport and its auto-poll device selection ([cuda.md](cuda.md)) |

## 3. Behaviour

### 3.1 Entry points

The ADB controller is driven primarily by the port B output callback:

1. **No `shift_cb` at all.** On the SE/30, VIA1 SR operates in mode 7 (shift
   out under external clock). The ROM sometimes writes SR during interrupt
   handling while ACR is still mode 7, triggering spurious
   `sr_shift_complete` callbacks, so the ADB module reads SR directly at each
   port B state transition instead. The machines register `NULL` for it, and
   `via.c` tolerates that.

2. **`adb_xcvr_port_b_output` (output_cb)**: The main entry point. Called by the
   machine layer on **every** VIA1 port B write — not only on an ST change.
   The ST-transition filter is here, in `adb_transceiver.c`, not in the machine glue:
   PB0–PB2 are the RTC's bit-banged serial lines and the ROM drives them
   constantly, so a write whose PB5:PB4 do not change is not an ADB event. The shadow it compares against, `last_port_b`, is part of the
   transceiver's checkpointed state and starts at `$30` (ST idle). Handles all four
   states:

   - **State 0 (CMD)**: Read the command byte directly from `via_read_sr()`.
     Decode the command, prepare the reply buffer, and schedule a deferred
     completion event (`adb_shift_complete_deferred`) that fires IFR_SR after a
     realistic ADB bus delay.

   - **State 1/2 (EVEN/ODD)**: If a Listen command is active, read the data
     byte from SR. Otherwise, schedule deferred delivery of the next reply byte
     (or dummy) via `adb_deliver_next_byte_deferred`; a delivery past the
     end of the reply is the end-of-transfer dummy (or, for a no-reply
     Talk's ODD byte, the SRQ status — see [adb.md](../../../reference/hardware/adb.md), "No-reply scenario").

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

### 3.2 Port B change filtering

The machine layer (`se30.c`) forwards **every** VIA1 port B write to
`adb_xcvr_port_b_output`; the ST-transition filter lives in `adb_transceiver.c`, which compares
each write against its `last_port_b` shadow and ignores writes whose PB5:PB4 do
not change. The ROM frequently writes port B to update other bits (sound
volume, overlay control, the RTC's bit-banged serial lines) without changing
ST, and treating those writes as ADB events would cause spurious command
decodes.

### 3.3 Deferred events

| Event | Delay | Purpose |
|-------|-------|---------|
| `adb_shift_complete_deferred` | `ADB_SHIFT_DELAY` (~800 us) | Fires IFR_SR after command byte shift-out completes. Simulates the real ADB bus timing. |
| `adb_deliver_next_byte_deferred` | `ADB_BYTE_DELAY` (~2.64 ms) | Delivers the next reply byte to VIA SR. Ensures the ROM ISR has time to finish before the next IFR_SR fires. |
| `adb_idle_talk_event` | the rest of the poll period + `adb_talk_ns`, when a device has data | The transceiver's idle-state Talk completing. Prepares a Talk R0 reply and fires IFR_SR to wake the ROM. Scheduled only when there is data; never reschedules itself. |

### 3.4 The `dummy_sent` guard

After the end-of-transfer dummy byte is delivered, the ROM's completion handler
may enter a **data replay phase** (Phase 2) where it writes processed data back
to VIA SR and toggles EVEN/ODD on port B. These port B transitions trigger the
EVEN/ODD handler, which would normally schedule another `deliver_next_byte`.

The `dummy_sent` flag records this:
- Set to `true` when the dummy byte is delivered in `adb_deliver_next_byte()`
- Cleared when a new command is decoded in `xcvr_decode_command()`
- The IDLE handler uses it to tell an aborted Talk (reply prepared, nothing
  fetched, no dummy sent) from a completed one

### 3.5 The command byte must not complete itself

The ROM writes the command to SR (`$40807406`, ACR already in mode 7) about
120 CPU cycles *before* it writes ST1:ST0 = CMD to port B (`$408073DC`), with
interrupts masked in between. A 6522 in mode 7 has no clock of its own — CB1
belongs to the transceiver — so `via.c` schedules no completion timer for a
mode-7 SR write on a VIA with no shift-out device registered (the SE/30, IIx,
IIcx, IIci and Q700 pass `via1_shift_out = NULL`). A generic 8-VIA-cycle
completion there would win the race on the wrong E-clock phase: the ROM would
take it as the command's completion, read the command byte back as the
reply's first data byte, and the mouse service routine would post a phantom
button-down. The Plus keyboard, Egret and Cuda machines register a shift-out
device, and for them the timer remains the modelled external clock.

### 3.6 Null responses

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

### 3.7 The order of the user's input

A real ADB mouse reports the button's level and the motion since its last
report, the keyboard up to two transitions, and neither knows of the other.
That tells the host the right story because it polls every ~11 ms, faster than
a hand moves. Here host events can arrive many to a poll, when the guest's
time runs slower than the user's, so the model keeps the order itself:

- **A mouse report never says a button change ahead of the motion before it,
  nor motion after it.** Whatever follows an unreported button change waits in
  `mouse_queue`, and so does a button change that follows more motion than one
  report carries (`adb_mouse_event`, `mouse_queue_advance`).
- **A button change and the keys keep their order.** Each change remembers how
  many queued key transitions were made before it (`keys_ahead`).
  `adb_next_input` names the device with the older input, and `autopoll_pick`
  (Egret, Cuda, the IIfx's IOP) polls that one first; two transitions with a
  button change between them do not share a keyboard report. Motion alone is
  not ordered against the keys.
- On the machines with a VIA-side transceiver the ROM chooses which device to
  poll, so there the order between the two devices is the ROM's.

### 3.8 Timing constraints

- Do NOT call `via_input_sr()` during shift-out mode (ACR bits 4-2 = 111).
  `via_input_sr` in mode 7 sets IFR_SR only (does not change SR contents).
- The ROM switches ACR to shift-in mode (mode 3) in the ISR before reading SR.
- Reply bytes are delivered via deferred events, not synchronously from the
  port B handler. This ensures the ISR has finished and RTE'd before the next
  IFR_SR fires. Without this delay, the ROM reads uninitialised continuation
  pointers.
- Cancel `adb_shift_complete_deferred` and `adb_deliver_next_byte_deferred`
  in the IDLE handler. When the ROM transitions CMD→IDLE without fetching
  reply data (aborted Talk during SRQ scan), these stale events would fire
  spuriously and confuse the ROM's ADB state machine. The CMD handler's
  shift-complete fires IFR_SR before IDLE is reached in normal transactions,
  so cancelling on IDLE entry is safe and only catches the orphaned case.

### 3.9 Register 3

- **Listen R3's handler byte is a command** ([adb.md](../../../reference/hardware/adb.md),
  section 7): `$FE` and `$00` move the device and keep its handler ID, and
  only a plain ID the device implements is adopted.
- **Bit 13 is `srq_enabled`** in `adb_device_t`, set at reset and written
  only by the `$00` form. A device with it clear still answers a poll, but
  neither the VIA transceiver's idle Talk (`adb_idle_talk_event`) nor the
  microcontrollers' shared `adb_autopoll_next` counts it as another device
  asking.
- **Talk R3 answers `$6X`** for an idle device: bit 14 set, bit 13 the
  Service Request enable, bits 11–8 the address.

## 4. Object-model / shell surface

- The bus is an `adb_bus` object (role `adb`), the child `adb` of the
  machine's ADB controller. It carries the devices' state; the devices are
  driven from host input ([host_input.md](../host_input.md)).
- On the families with a discrete transceiver, the transceiver is an
  `adb_transceiver` object with three saved events: `deliver` (a reply's
  delivery), `idle_talk` (the idle auto-poll) and `shift_done` (a byte's
  shift).

## 5. Checkpointing

Each object saves the plain-data prefix of its state up to its first host
pointer, as its own block:

- **The bus** (`adb_checkpoint`/`adb_load`): the reply buffer, the keyboard
  queue and pressed-key tracking with the LED state, the mouse deltas,
  button and event queue, the device addresses and handler IDs, and the
  consumed reply kept for an abort.
- **The transceiver** (`adb_xcvr_checkpoint`/`adb_xcvr_load`): its state,
  the reply buffer and index, the Listen state, `dummy_sent`, the last
  polled address and command, the idle-Talk state and the port-B shadow.

The VIA link, the scheduler and the object pointers are wiring, not
saved.

## 6. Testing

- `tests/unit/suites/adb` and `adb_kbdqueue` drive the bus and the
  transceiver; `keyboard` and `mouse_button` the devices.
- `iicx-adb-noreply-talk` (a Talk to an empty address), `keyboard-arrows`,
  `mouse-trace` and `input-node-label` run them under the ROM and the
  System.

## 7. Known debts

None recorded.

## 8. See also

- [adb.md](../../../reference/hardware/adb.md) — the bus, the transceiver and
  the ROM's use of them.
- [keyboard.md](../../../reference/hardware/keyboard.md),
  [mouse_control.md](mouse_control.md) — the devices and host input.
- [cuda.md](cuda.md) — the microcontroller transceivers.
