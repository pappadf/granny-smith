# Host keyboard input

Host keyboard input is `src/core/host_input.c` (`machine.input.keyboard`)
and `src/core/host_keys.c` (the key-name, DOM-code and character tables). Key
identity across the model is the **ADB raw key code** — what an ADB
keyboard transmits — between the platform frontends and each machine's
keyboard; the keyboards themselves are
[keyboard.md](../../reference/hardware/keyboard.md) (the Plus),
[adb.md](../../reference/hardware/adb.md) and the Lisa's COPS
([cops.md](../../reference/machines/lisa/cops.md)).

## 1. Responsibilities & design

`host_input.c` is the machine's one entry for host input. It owns the
`machine.input.keyboard` object and the pacing of typed keys, which run as
saved scheduler events; it logs key and pointer input; and it routes host
key and mouse updates (`system_keyboard_update`, `system_mouse_update`,
`system_mouse_move`) to whichever keyboard and mouse the machine has, ADB
or not. Mouse automation and the debugger's mouse trace are `host_mouse.c`
([mouse_control.md](peripherals/mouse_control.md)).

### 1.1 ADB raw key codes

They equal the *Inside Macintosh* Vol V virtual key codes for every key except
the arrows (raw `$3B`–`$3E` left/right/down/up, virtual `$7B`–`$7E`) and the
right-hand modifiers (raw `$7B`–`$7D`); names resolve to the raw codes, so
`"left"` is `$3B`.

The Plus keyboard (`keyboard_update()`) accepts ADB key codes (the arrows by
either code) and translates them to Mac Plus raw transition bytes. The Plus
has no Escape key: it sends `$6B` for `$35` as a convenience.

## 2. Key types & files

| File | Holds |
|---|---|
| `src/core/host_input.c`, `host_input.h` | `host_input_t`, the `machine.input` nodes, typed-key pacing, the input log, the routing to the machine's keyboard and mouse |
| `src/core/host_keys.c`, `host_keys.h` | the key-name, DOM-code and character tables |
| `src/core/host_mouse.c` | host mouse automation and the mouse trace |

## 3. Behaviour

### 3.1 The browser host

The web build's keyboard takes the same path on every machine
(`src/core/host_keys.c`): DOM `KeyboardEvent.code` → ADB raw keycode →
`system_input_key` → the machine's own keyboard.  It keeps the set of keys
the host holds, so every down gets its up even when focus or the pointer
lock moved meanwhile; losing either releases everything held except Caps
Lock, which the web frontend owns.  A machine that refuses Control gets
Command instead — the Lisa, whose SCO Xenix reads Apple-D as Control-D.
The mouse moves through `mouse.move`'s `"relative"` mode, which every
machine implements as hardware deltas.

`raw(byte)` is the exception and deliberately not portable: it hands one byte
to the machine's own keyboard encoding, direction bit and all, for rows that
are testing a keyboard wire rather than pressing a key. Only the Lisa
implements it.

`type(text)` walks a US-layout ASCII→keycode table
(`host_keymap_ascii_to_adb()`, the same table), holding Shift for the characters that need it;
a newline in the string types Return and a tab types Tab, so a whole command
line ends itself. The transitions are **paced in guest time**, 4 ms apart
(`KEY_TYPE_SPACING`), continuing after whatever a previous call left in
flight: a real keyboard packs two key transitions into one Talk R0 report
only when both happened inside a poll interval, and a typist's Shift-down
and the key it shifts never do. A guest that takes one transition per report
(the Network Server Diagnostic Utility) would otherwise see Shift go down and
never come up, so every key after a `*` would arrive shifted.

4 ms is still inside one ADB poll period (11 ms by default under Cuda,
Egret and the transceivers' auto-poll), so on an ADB machine the spacing
alone would let a report carry two typed transitions and the line run ahead
of the polls, with the pairing depending on the poll phase. Mac OS takes both transitions
of a report, in either order, and so does Quake III on Mac OS 9; Windows
NT's ADB path and the Network Server Diagnostic Utility act on the first
only. So a typed transition that comes due while the keyboard still holds
one the host has not read — queued, or in a prepared Talk R0 reply not yet
fetched (`adb_keyboard_report_waiting`) — waits, and the rest of the line
waits with it (`scheduler_delay_events`, rechecked every 1 ms,
`KEY_TYPE_RECHECK`). Each typed transition gets a report of its own
whatever the poll rate, as a typist's would; a typed character costs about
two poll periods (four when shifted). The Plus's M0110A and the Lisa's COPS
send one byte per transition and are not held.
`press(key)` is a tap paced the same way: the key goes down at once (behind
any typing still in flight), and its up follows one spacing later and, on
ADB, only once the host has read the report carrying the down, so the two
are separate reports, as a person's tap is. `down` and `up` act at once and
are not paced.

"Whatever a previous call left in flight" is read off the scheduler
(`scheduler_last_event_ns`) rather than remembered in a field, so there is
nothing to go stale and the answer survives a checkpoint restore for free —
the events are restored, so the instant is too.

A call **refuses** a line longer than the machine's keyboard queue can hold,
rather than letting the queue's overflow policy eat part of it (both queues
keep releases and refuse presses when full, so a long line would lose
characters).
The budget is **per machine**, declared by its input controller as
`key_queue_bytes` (`host_input_ops_t`; 0 for the default): the ADB ring and
the Plus's M0110A queue are both 128 bytes and a character costs two of
them (four when shifted), so 96; the Lisa's COPS takes the default too,
since the OS drains its 32-byte FIFO as the paced transitions arrive. Type a line at a time and let the guest run; a line of *n* characters
has landed after roughly 8·*n* ms of guest time.

A guest may not agree with the ADB keycode a name resolves to; when it
disagrees, press the keycode.

## 4. Object-model / shell surface

### 4.1 `machine.input.keyboard`

`machine.input.keyboard` is a **per-machine object** (`src/core/host_input.c`),
built by `system_create` and torn down with the machine. It has to be: `type`
paces its key transitions as scheduler events, and a scheduler source must be
constructed with the machine, registered as an event type at construction
so a checkpoint with typing in flight can restore, and
forgotten in the machine's teardown. It works the same on every machine:
ADB Macs, the Plus and the Lisa.

It exposes five methods:

| Method | What it takes |
|---|---|
| `press(key)` | one tap (down + up) |
| `down(key)` / `up(key)` | the two halves, for chords that hold a modifier |
| `type(text)` | a short line of text on a US layout |
| `raw(byte)` | one byte in the machine's own keyboard encoding |

`key` is either a **name** — `"return"`, `"tab"`, `"space"`, `"escape"`,
`"delete"`, `"up"`/`"down"`/`"left"`/`"right"`, `"command"`, `"shift"`,
`"option"`, `"control"`, `"capslock"`, `"forwarddelete"`, `"help"` — any
DOM `KeyboardEvent.code` matched case-insensitively (`"f8"`, `"pagedown"`,
`"home"`, `"numpad5"`), or an **ADB keycode integer** (`0x2E` for `m`), and a
single character (`"m"`, `"7"`, `";"`) resolves to its key. `"delete"` is
the Mac's Delete key (Backspace, `$33`), not the DOM's forward Delete. The
names, the DOM codes and the typed characters all come from one table in
`src/core/host_keys.c` (`host_keymap_name_to_adb()`), so any key the web UI
can press, a script can name.

An integer means **the same key on every machine**: key identity across the
model is the ADB raw keycode (`system_input_key`), names
are resolved once above the machine, and each machine translates from
there — the Plus to M0110A wire codes, the Lisa to COPS keycodes
(`lisa_keymap.c`). A key this keyboard has not got is an error rather than a
substitution, so pressing `"control"` on a Lisa says so.

## 5. Checkpointing

Typing in flight is scheduler events, restored with the machine's
scheduler; the pacing reads the last pending instant off the scheduler
(`scheduler_last_event_ns`), so nothing else needs saving.

The input object's `typed` event is saved; the debugger's mouse `trace`
event is not.

## 6. Testing

- `tests/unit/suites/host_keys` checks the tables; `keyboard`,
  `lisa_keymap` and `mouse_button` the machines' devices behind them.
- `keyboard-arrows`, `input-node-label` and `mouse-trace` drive the
  object surface on running machines.

## 7. Known debts

None recorded.

## 8. See also

- [mouse_control.md](peripherals/mouse_control.md) — host mouse input.
- [adb.md](peripherals/adb.md) — the ADB devices the keys reach.
