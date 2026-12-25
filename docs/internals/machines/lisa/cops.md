# Lisa COPS microcontroller — implementation notes

`src/machines/lisa/cops.{c,h}` models the Apple Lisa **COPS** (National
COP421-class) microcontroller, which services the keyboard, mouse, real-time
clock, and soft-power through the A-port of VIA1. [reference lisa.md](../../../reference/machines/lisa/lisa.md) §11 is
the hardware reference (family level); the device-level page is
[docs/reference/machines/lisa/cops.md](../../../reference/machines/lisa/cops.md)
(§2.2 the command byte, §2.3–§2.7 the response streams, §3.5 the clock,
§3.6 soft power). This note records the implementation and the host-side
protocol verified against the rev-H boot ROM (`Lisa Boot ROM RM248.{K,S,M}`).

## How it attaches

The COPS is not memory-mapped; it lives behind **VIA1**. `lisa.c` hands VIA1's
port-B output to `cops_via_output()` and connects port A's written pulse to
`cops_via_written()`, and the COPS drives VIA1 input pins through its host
side (`cops_host_ops_t`, which `lisa.c` implements with `via_input` and
`via_input_c`) — so the model acts only on real VIA pin traffic, never on
guest memory.

## Protocol (host ↔ COPS)

### Command path — `COPSCMD`
1. Host writes the command byte to VIA1 port A (`PORTA1`, reg 15, no handshake).
2. Host polls **VIA1 PB6 = CRDY** waiting for "ready" (low).
3. Host sets **DDRA = $FF** to jam the byte onto the COPS data lines.
4. COPS reads it and raises **CRDY high** (took data); host waits for that.
5. Host sets DDRA = 0 and re-enables CA1.

The model detects the jam in the port-A callback by querying
`via_port_direction(via1, 0) == $FF` and captures `via_port_output` as the
command.

> **Corrected 2026-09-21.** This paragraph used to add that the model "drives
> CRDY high, then drops it back to ready on release. CRDY idles low." That
> contradicts the CRDY section of *this same document* below, and the
> implementation: CRDY is a **free-running toggle**, because the COP421 cycles
> through its scan loop becoming ready and busy in turn, and both the boot
> ROM's `COPSCMD` and MacWorks' send routine synchronise to its *edges*.
> `lisa.md` §10 records why holding it at a fixed level is wrong — one sender
> gets through and the other hangs waiting for an edge that never comes, which
> is how MacWorks XL failed.

### Response path — `GETDATA` / `ReadCOPS`
The COPS drives port A with a response byte and pulses **CA1** (sets VIA1 IFR
bit 1); the host polls IFR bit 1, then reads ORA (reg 1, whose read clears the
flag). The model presents the byte on the port-A input pins and pulses CA1
(`via_input_c(via1,0,0,…)`), paced to host consumption by a scheduler "pump"
that only advances when IFR CA1 is clear (so it never overruns an unread byte).

### Reset / power-up codes
The host pulses **VIA1 PB0** low (`RSTKBD`) then high (`CLRRST`); on the low→high
edge the COPS emits its reset codes. The model replies `$80` (reset lead-in) +
`$3F` (final-US keyboard id, ≤ $DF ⇒ "connected"), and sends **no** mouse codes
(which `RSTSCAN` reads as "mouse connected"), so the ROM's COPS self-test passes
with no errors.

### Mouse
`#111 ennn` (`$78`–`$7F`) enables mouse interrupts at `nnn × 4 ms`. The model
schedules a recurring "mouse" event and, **only when there is accumulated
motion**, enqueues the `$00` marker plus `dx`/`dy` (host-injected via
`cops_inject_mouse`, below). The interval is when the model *checks* for
movement, not a heartbeat.

> **Corrected 2026-09-21.** This section previously said the COPS reports
> `$00 dx dy` every interval "even when idle", and that those periodic reports
> "are what keep the boot/monitor loop alive". Both halves are wrong, and the
> implementation has said so at length since the behaviour was changed — see
> the comment on `cops_mouse_tick`.
>
> Streaming idle reports corrupts the host's multi-byte COPS decoder: the `$00`
> mouse marker repeatedly re-enters the "expect dx/dy" state, so a keystroke
> landing off the 3-byte boundary is consumed as a coordinate. **That made the
> keyboard unusable at the Xenix boot-loader prompt.** Restoring "the
> documented behaviour" would reintroduce that bug, which is precisely why the
> doc is being corrected rather than the code.
>
> The causal claim is unsupported too: `ReadCOPS` (`RM248.M.TEXT`) is an
> unbounded spin on VIA1 IFR with no timeout, and every `WT4INPUT` caller is a
> menu state machine with nothing to do until input arrives. Nothing needs a
> heartbeat to stay alive; the loop is *supposed* to block.
>
> Honest limit: no primary source we hold states what the real COPS does when
> idle. `lisa.md` §11.4 says only that deltas "accumulate in the COPS until the
> host reads them, then reset", and the Lisa Hardware Manual section the code
> cites is in neither the library nor `projects/Lisa`. So this is an empirical
> result from a real guest, not a datasheet fact, and is recorded as such.

Unlike the Mac (whose CPU reads raw mouse **quadrature** off the VIA/SCC), the
Lisa mouse plugs into the COPS, which decodes the pulse edges itself and reports
**cooked signed `dx`/`dy` deltas** to the CPU (HM §6.6.3, §11.4). So the
faithful injection point is the delta the COPS would have counted — not
quadrature — which is exactly what `cops_inject_mouse` feeds.

### Host input injection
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
`mouse.click`) route to the Lisa COPS (via `system_input_*` in `system.c`)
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

### Clock / NMI key / power
The **real-time clock is modelled**: `$02` reads it, and `$2C` +
sixteen `$1n` nibbles + `$25` sets it, with the eleven clock digits taken from
digit 5 onward — the first five are the alarm. It powers up at 1 January 1984
rather than seeding from the host wall clock, because four bits of year reach
only 1995. See `lisa.md` §11.5 for the field layout and its derivation from
the boot ROM, and `tests/unit/suites/cops_clock` for the round-trip.

The alarm itself is not modelled — those five digits are accepted and
discarded — and the clock does not tick: it answers with the instant it was
last set to. Nothing in the corpus reads it twice expecting movement, and a
guest that did would see a stopped clock.

A `$2x` mode byte with `p = 0` (`$20`, `$21`, `$23`: the OS's `PowerDown`,
the boot ROM's `PowerOff`) **switches the machine off**: the COPS drops the
ON line (`supply_off`, checkpointed with the COPS) and pulses its power-off
output (`cops_power_off`), which `lisa.c` connects to `lisa_power_down`; that
holds the CPU
(`cpu_power_off`: stopped, levels 1–6 masked), ends the run in progress and
emits a `power` state event; the web UI's status bar then says "Powered
off". `machine.cops.power.state` reads `on`/`off`; `machine.cops.power.on` (or
`machine.restart`) power-cycles the machine, keeping parameter memory and
media, and the COPS's power-on (`lisa_cops_life_power_on`) tells it the
supply is back (`cops_power_restored`). The `$23`
wake-up alarm is not modelled: the machine stays off. Before this the CPU
went on looping in the OS with a black screen.

Other set-modes and NMI-key nibbles (`$5n`/`$6n`) are accepted today;
key-driven NMI lands with the input work.

### CRDY (VIA1 PB6) — free-running ready/busy toggle
The host hands a command byte to the COPS in sync with `CRDY` (VIA1 **PB6**),
which the COP421 drives as a **free-running ready/busy line** — it toggles
continuously as the COPS cycles its scan loop, *not* a static level. A sender
(the boot ROM's `COPSCMD`, or MacWorks XL's own bit-bang driver) presents the
byte, spins for a CRDY **edge**, drives port A to clock it in, then waits for
the next edge and releases. We therefore toggle CRDY on a fixed period
(`cops_crdy_tick`) rather than deriving it from `DDRA`: a static level satisfied
the boot ROM but hung MacWorks, which waits for a high edge before driving the
bus. See [reference lisa.md](../../../reference/machines/lisa/lisa.md) §11.

## Bring-up status

With the COPS attached, the rev-H boot ROM completes the **entire** power-on
self-test — ROM checksum → MMU register/context tests → memory sizing →
preliminary memory test → VIA timer test → video test → **COPS keyboard/mouse
self-test (`RSTSCAN`)** — and reaches the boot/monitor idle loop, where it
processes periodic mouse reports and waits for a bootable disk or a keypress
(verified headless: the boot loop's `MouseMovement` handler is reached
repeatedly). Booting an OS from here needs the floppy controller (Step 5).
