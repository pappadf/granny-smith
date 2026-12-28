# The Lisa COPS — keyboard, mouse, clock and soft power

`src/machines/lisa/cops.c` and `cops.h` model the Lisa's COPS, a National COP421-class microcontroller that serves the keyboard, mouse, real-time clock and soft power behind VIA1. Hardware reference: [cops.md](../../../reference/machines/lisa/cops.md) (§2.2 the command byte, §2.3–§2.7 the response streams, §3.5 the clock, §3.6 soft power) and [lisa.md](../../../reference/machines/lisa/lisa.md) §10. The host-side protocol below is verified against the rev-H boot ROM.

## 1. Responsibilities & design

The COPS is not memory-mapped; it lives behind **VIA1**. `lisa.c` hands VIA1's
port-B output to `cops_via_output()` and connects port A's written pulse to
`cops_via_written()`, and the COPS drives VIA1 input pins through its host
side (`cops_host_ops_t`, which `lisa.c` implements with `via_input` and
`via_input_c`) — so the model acts only on real VIA pin traffic, never on
guest memory.

## 2. Key types & files

| Name | What it is |
|---|---|
| `cops_t` | the COPS: the response FIFO, the clock, the mouse accumulator, the supply state |
| `cops_via_output`, `cops_via_written` | VIA1 port B and port A traffic into the COPS |
| `cops_host_ops_t` | how the COPS drives VIA1's input pins (`lisa.c` implements it) |
| `cops_pump`, `cops_host_taken` | the response pacing |
| `cops_mouse_tick` | the mouse-report event |
| `cops_crdy_level` | CRDY computed from CPU time |
| `cops_inject_key`, `cops_inject_mouse` | host input |
| `lisa_keymap.c` | ADB raw keycodes to COPS keycodes |

## 3. Behaviour/algorithms

### 3.1 Command path — `COPSCMD`

1. Host writes the command byte to VIA1 port A (`PORTA1`, reg 15, no handshake).
2. Host polls **VIA1 PB6 = CRDY** waiting for "ready" (low).
3. Host sets **DDRA = $FF** to jam the byte onto the COPS data lines.
4. COPS reads it and raises **CRDY high** (took data); host waits for that.
5. Host sets DDRA = 0 and re-enables CA1.

The model detects the jam in the port-A callback by querying
`via_port_direction(via1, 0) == $FF` and captures `via_port_output` as the
command.

CRDY itself is a free-running toggle (§3.8), never a level the model drives
in answer to the jam.

### 3.2 Response path — `GETDATA` / `ReadCOPS`

The COPS drives port A with a response byte and pulses **CA1** (sets VIA1 IFR
bit 1); the host polls IFR bit 1, then reads ORA (reg 1, whose read clears the
flag). The model presents the byte on the port-A input pins and pulses CA1
(`via_input_c(via1,0,0,…)`). A scheduler pump (`cops_pump`) presents the next
queued byte only when the host holds no unread one, and after presenting it
waits for the host to take it (`cops_host_taken`) rather than polling.

### 3.3 Reset / power-up codes

The host pulses **VIA1 PB0** low (`RSTKBD`) then high (`CLRRST`); on the low→high
edge the COPS emits its reset codes. The model replies `$80` (reset lead-in) +
`$3F` (final-US keyboard id, ≤ $DF ⇒ "connected"), and sends **no** mouse codes
(which `RSTSCAN` reads as "mouse connected"), so the ROM's COPS self-test passes
with no errors.

### 3.4 Mouse

`#111 ennn` (`$78`–`$7F`) enables mouse interrupts at `nnn × 4 ms`. The model
schedules a recurring "mouse" event and, **only when there is accumulated
motion**, enqueues the `$00` marker plus `dx`/`dy` (host-injected via
`cops_inject_mouse`, below). The interval is when the model *checks* for
movement, not a heartbeat.

An idle COPS sends nothing: the mouse reports when it moves (Lisa Hardware
Manual §2.5.4, p. 2-24; [cops.md](../../../reference/machines/lisa/cops.md)).
A stream of idle reports would also break the host's multi-byte decoder —
the `$00` marker re-enters its "expect dx/dy" state, so a keystroke landing
off the three-byte boundary is taken as a coordinate — and nothing in the
ROM or the OS needs a heartbeat: `ReadCOPS` spins on VIA1's IFR with no
timeout.

Unlike the Mac (whose CPU reads raw mouse **quadrature** off the VIA/SCC), the
Lisa mouse plugs into the COPS, which decodes the pulse edges itself and reports
**cooked signed `dx`/`dy` deltas** to the CPU (HM §6.6.3, §11.4). So the
faithful injection point is the delta the COPS would have counted — not
quadrature — which is exactly what `cops_inject_mouse` feeds.

### 3.5 Clock / NMI key / power

The **real-time clock is modelled**: `$02` reads it, and `$2C` +
sixteen `$1n` nibbles + `$25` sets it, with the eleven clock digits taken from
digit 5 onward — the first five are the alarm. It powers up at 1 January 1984
rather than seeding from the host wall clock, because four bits of year reach
only 1995. See [reference lisa.md](../../../reference/machines/lisa/lisa.md) §10.5 for the field layout and its derivation from
the boot ROM, and `tests/unit/suites/cops_clock` for the round-trip.

The alarm itself is not modelled — those five digits are accepted and
discarded.  The clock ticks: `cops_clock_advance` advances it from emulated
time on every read, so a guest that reads it twice sees it move.

A `$2x` mode byte with `p = 0` (`$20`, `$21`, `$23`: the OS's `PowerDown`,
the boot ROM's `PowerOff`) **switches the machine off**: the COPS drops the
ON line (`supply_off`, checkpointed with the COPS) and pulses its power-off
output (`cops_power_off`), which `lisa.c` connects to `lisa_power_down`; that
switches the machine off as every soft-power machine is (`system_power_off`): it holds the CPU
(`cpu_power_off`: stopped, levels 1–6 masked), ends the run in progress and
emits a `power` state event; the web UI's status bar then says "Powered
off" and its Run button becomes Power on (`machine.restart`). `machine.cops.power.state` reads `on`/`off`; `machine.cops.power.on` (or
`machine.restart`) power-cycles the machine, keeping parameter memory and
media, and the COPS's power-on (`lisa_cops_life_power_on`) tells it the
supply is back (`cops_power_restored`); the power cycle emits the `power`
`on` event. The `$23`
wake-up alarm is not modelled: the machine stays off.

Other set-modes and NMI-key nibbles (`$5n`/`$6n`) are accepted and have no
effect: key-driven NMI is not modelled.

### 3.6 CRDY (VIA1 PB6)

The host hands a command byte to the COPS in sync with `CRDY` (VIA1 **PB6**),
which the COP421 drives as a **free-running ready/busy line** — it toggles
continuously as the COPS cycles its scan loop, *not* a static level. A sender
(the boot ROM's `COPSCMD`, or MacWorks XL's own bit-bang driver) presents the
byte, spins for a CRDY **edge**, drives port A to clock it in, then waits for
the next edge and releases. The model computes CRDY as a square wave of CPU
time when the host reads it (`cops_crdy_level`, half-period
`COPS_CRDY_HALF_CYCLES`), well under the senders' ~10 ms timeout, rather
than deriving it from `DDRA`: a static level would satisfy the boot ROM but
hang MacWorks, which waits for an edge before driving the bus. See
[reference lisa.md](../../../reference/machines/lisa/lisa.md) §10.

## 4. Object-model / shell surface

`cops.h` exposes two entry points so the host can drive the guest:
- `cops_inject_key(code)` — queue a raw COPS scancode (a keyboard key, or the
  mouse-button keycode `$86` down / `$06` up) onto the same response FIFO the
  COPS delivers through (CA1 + port A).
- `cops_inject_mouse(dx, dy, button)` — accumulate `dx`/`dy` (reported on the
  next mouse tick, as the real COPS reports counted edges) and, on a button-state
  change, queue the button keycode.

These are wired generically: the cops class has the role
`input_controller`, and its `host_input_ops_t` (`host_input.h`, the class's
role operations: `key`, `key_raw`, `mouse_move`, `mouse_button`) let the
standard `keyboard` / `mouse` object methods (`keyboard.press`, `mouse.move`,
`mouse.click`) route to the Lisa COPS (via `system_input_*` in `host_input.c`)
instead of the default Mac ADB/Toolbox path — which is untouched, so Mac
machines are unaffected.
Those objects sit at `machine.input.keyboard` / `machine.input.mouse`, the path
they have on every machine; a Lisa has no ADB, so the COPS's
`host_input_ops_t` (`label` / `doc`) make the node read **COPS** in the device list
("COPS microcontroller: keyboard and mouse") rather than "ADB".
`key` takes an **ADB raw keycode**, the model's universal key
identity; `lisa_keymap.c` translates it to a COPS keycode. `key_raw`
carries a COPS wire byte verbatim for the rows that are testing the wire
(`keyboard.raw`); a Mac has no input controller.  Verified:
keycodes and `[$00,dx,dy]` reports are delivered to and consumed by the OS's
COPS state machine, and `MouseMovement` updates the OS cursor globals.  (Note: the
Lisa boot **menu** is mouse-driven — its input loop watches for the mouse-button
code, not keyboard.)

## 5. Checkpointing

The COPS's block is the plain-data prefix of `cops_t` (`checkpoint_save_prefix`): the FIFO, the clock, the mouse state and `supply_off`. The restore refuses FIFO indices and digit counts out of range. Its events travel in the scheduler's queue.

## 6. Testing

With the COPS attached, the rev-H boot ROM completes its whole power-on
self-test, the COPS keyboard/mouse self-test (`RSTSCAN`) included, and
reaches its boot loop. `tests/unit/suites/cops_clock` round-trips the clock;
`suite-lisa` and the Lisa boot rows drive the keyboard and mouse through
`machine.input`.

## 7. Known debts

- The clock's alarm and the `$23` wake-up are not modelled.
- Key-driven NMI (`$5n`/`$6n`) is not modelled.

## 8. See also

- [lisa.md](lisa.md) — the machine
- [core/peripherals/mouse_control.md](../../core/peripherals/mouse_control.md) — host input
