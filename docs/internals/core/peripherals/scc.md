# SCC: the Z8530 model

The Z8530 SCC model is `src/core/peripherals/scc.c` (`scc.h`); the IIfx and
Quadra 900/950 reach it through the IOP (`iop_scc.c`). The chip is
[scc.md](../../../reference/hardware/scc.md).

## 1. Responsibilities & design

The model follows the chip's register file, interrupt logic and the
asynchronous and SDLC modes the Macintosh uses; LocalTalk frames leave and
arrive through a frame sink ([appletalk.md](../../../reference/protocols/appletalk.md)
Appendix A). The interrupt rules of the reference page's "Interrupt request"
section are the model's (`rr3_enabled`, `tx_ip_armed`, `tx_eom_callback`,
`rx_special`, `scc_irq_channels`).

## 2. Key types & files

| File | Holds |
|---|---|
| `src/core/peripherals/scc.c`, `scc.h` | `scc_t` and its two `scc_channel_t`: registers, interrupt logic, async and SDLC paths, the frame sink, the SDLC divert, the host taps, checkpoint |
| `src/core/peripherals/iop_scc.c` | the IOP front end the IIfx and Quadra 900/950 reach the chip through |

## 3. Behaviour

### 3.1 Reset values

The model applies the reset table of
[scc.md](../../../reference/hardware/scc.md) except RR0 bit 6: its Tx
Underrun/EOM latch clears on every transmit-buffer write rather than only on
WR0 command 3, and setting the bit at reset without that change fails the
MacTest SE/30 serial loopback test, so the two must change together.

### 3.2 SDLC receive queue

Each channel owns a pending-frame queue (`RX_PENDING_QUEUE_DEPTH` = 8):
`scc_sdlc_send()` copies every injected frame into it and logs an overflow
when it is full, and `scc_schedule_rx_if_ready` drains it whenever the
receiver is enabled, in hunt mode and not already processing a frame — after
an enqueue, when WR3 enables the receiver or enters hunt, and after the
guest consumes a frame. Back-to-back frames (a PAP OpenReply followed at once
by an ATP status request) are serialized rather than overwritten. Delivery
goes through `check_rx()`, so RR0, RR1, RR3 and the interrupt are as for a
single frame. The `scc` log class shows queueing at level 7 and delivery at
level 3.

An LLAP sender follows each frame's closing flag with an abort sequence
(12 to 18 ones), which tells every receiver that the line is free. The model
supplies it: one byte time after the guest reads a frame's end-of-frame
character, RR0 goes back to hunt and Break/Abort (bit 7) rises for another
byte time, each change an External/Status interrupt when WR15 bit 7 enables
it; the next frame's delivery takes its place. The System 7 `.MPP` senses the
carrier by RR0's hunt bit before it transmits, and otherwise waits for the
Break/Abort interrupt with a 665 ms fallback.

### 3.3 A front end in place of the chip: the SDLC divert

On the IIfx and Quadra 900/950 the SCC sits behind an I/O processor whose
downloaded drivers can run a port themselves: the IOP LocalTalk driver runs
channel B's LLAP link, and the serial driver moves a port's bytes, without
the host touching the chip ([iop.md](../../../reference/machines/iifx/iop.md) §15.3,
§15.4). Two calls let such a front end stand where the chip's engines would:

| Call | What it does |
|---|---|
| `scc_set_output(scc, ch, path)` | Opens (creates or truncates) `path` and streams into it every byte the guest writes to WR8 while the channel is in asynchronous mode (WR4 stop bits non-zero), flushed as it is written. `NULL` closes it. An open output counts as a ready device on the cable, so the port's wired ready input goes to its ready level while it is open. SDLC frames are not written; they go to the frame sink. |
| `scc_wire_port_ready(scc, ch, pin, ready_level, driven_empty)` | Machine glue, made when the machine is built: which input a ready device drives, and at which level. With nothing on the cable the input is not driven, unless `driven_empty` (then it reads not ready). The input follows an open output and the port peer's lines. |
| `scc_set_port_peer(scc, peer, ctx)` | Joins the device at the far end of both ports' cables (a printer). Its `tx_byte` hears every byte the guest transmits on a port it is present on; `name` is what `machine.scc.<ch>.device` reports. Towards a device a character takes its time on the line (below). |
| `scc_port_present_in(rx, present)` / `scc_port_ready_in(rx, ready)` | The peer's two lines per port (`rx` = `scc_port_rx(scc, ch)`): it is on this port's cable, and it takes data. The wired ready input follows `ready`. |
| `scc_port_rx_byte(scc, ch, byte)` | Device to guest: the byte lands in the receive FIFO with Rx Character Available and the receive interrupt, as `receive()` delivers it (a full FIFO latches Rx Overrun). |
| `scc_set_input_pin(scc, ch, pin, asserted)` | The primitive underneath: a level a device drives into `/DCD`, `/SYNC` or `/CTS`. RR0 reports it as the chip does, bit set when the active-low pin is asserted: DCD bit 3, SYNC bit 4, CTS bit 5. SYNC is reported only in asynchronous mode, where RR0 bit 4 is the pin; in the synchronous modes it is the receiver's hunt state. |

Pin levels and the output are the cable's, not the chip's: they live
outside the channel state, a channel reset (`WR9`) or chip reset keeps them,
and the pins are re-applied whenever WR4 changes the mode. Leaving
asynchronous mode hands RR0 bit 4 back to the receiver's hunt logic (the
pin's level is cleared from it and the hunt state sets it as usual). A pin
change raises the External/Status interrupt when WR15 enables it for that
input (DCD `$08`, SYNC/HUNT `$10`, CTS `$20`) and WR1 enables
External/Status interrupts. Lines nothing drives are left to the rest of the
model (the loopback-cable mirroring, `scc_dcd`).

**Transmit pacing.** Everywhere else a character written to WR8 leaves at
once: Tx Buffer Empty stays set and the transmit interrupt follows the
write. Towards a device the character takes one character time (ten bits at
the rate WR4 and the BRG give, 9600 baud when the clocks are unknown):
Tx Buffer Empty and All Sent clear, and set again — with the transmit
interrupt — when it has gone (scheduler event `tx` of the SCC object). Without that a
driver that sends from its transmit interrupt never services the
lower-priority External/Status interrupt mid-write, and so never sees a busy
printer drop CTS until its whole buffer has gone.

The output is not checkpointed and does not survive `machine.boot` or a
checkpoint load, both of which build a new SCC: set it again afterwards.

The Lisa wires port A's ready line to `/SYNC`, asserted
([lisa.md](../../../reference/machines/lisa/lisa.md) §14), so the Office System prints
through Serial A only while `machine.serial.a.output` is set or a ready device
is plugged in; with neither, its driver reports the printer not ready. On a
Macintosh nothing is wired until a printer is plugged in: the virtual
ImageWriter then wires HSKi to `/CTS`, not asserted when ready
([imagewriter.md](../../../reference/hardware/imagewriter.md) §2), and the ImageWriter driver holds its
output while CTS is asserted. Bytes written with only an output file
attached go out whatever the line says.

## 4. Object-model / shell surface

Each channel, `machine.serial.a` and `machine.serial.b`, exposes taps that
have no counterpart in the chip. They
exist so a driving script can *be* the terminal on the other end of the cable
— which is how the emulated machines that talk over serial (Copland's debug
loader, MkLinux's `console=ttya`) are driven and asserted.

| Member | Kind | Meaning |
|---|---|---|
| `receive(data)` | method | Deliver a string or a single byte value to the channel's receiver, exactly as if it had arrived on the wire: the bytes land in the RX FIFO, RR0's Rx Character Available latches, and the receive interrupt is raised when the channel has one enabled. Returns the number of bytes accepted (a full FIFO latches RR1 Rx Overrun and drops the rest, as the hardware does). |
| `sent()` | method | Drain and return everything the channel has transmitted since the last call. |
| `sent_pending` | attribute | Bytes waiting in that capture. |
| `sent_dropped` | attribute | Bytes the capture had to discard because it filled before anyone drained it. |
| `output` | attribute | The host file the channel's transmitted bytes stream into, or `none`. `machine.serial.a.output = "/path/file"` opens (creating or truncating) the file; `machine.serial.a.output = none` closes it. Unlike the capture it has no size limit and holds the raw bytes. Setting it also stands for a ready device on the cable (§3.3). |

### 4.1 What the capture is, and is not

Every byte the guest writes to WR8 is copied into a per-channel host-side
buffer (`SENT_BUF_SIZE`, 64 KB) on its way to the transmitter. It is a *wire
tap*, not chip state: it is not checkpointed, and `scc.reset()` leaves it
alone, because a guest resetting its UART does not unprint what it already
printed. In async mode nothing else ever drains `tx.buf` — that path exists
for SDLC framing — so this capture is the only place an emulated serial
console's text survives.

`sent()` returns the drained bytes as text: printable ASCII, tab, CR and LF
pass through, a literal backslash is doubled, and every other byte is escaped
`\xNN`. That keeps the result greppable while still saying exactly which bytes
came off the wire — a capture that silently swallowed control bytes would make
a garbled boot look like clean output.

`sent_dropped` is the loudness rule: if it is nonzero, the script drained too
late and an assertion against the text is missing bytes rather than merely
failing. Assert it is zero alongside whatever you assert about the text.

Raising the SCC's log class (`log.set class=z8530 level=5`) shows the same
bytes as `wr8 ch=0 value=0x..` lines, which is useful for watching a boot
live; `sent()` is what turns the text into a script assertion.

## 5. Checkpointing

`scc_checkpoint`/`scc_load` write one block per channel — the channel's
plain data up to its back-pointer, the baud-rate generator and the SDLC
end-of-frame latch included — then the external loopback cable, a property
of the two ports together, then what the host side was still sending on
each port, so a load mid-line goes on sending where the save stopped. The
transmit capture of §4.1 is a wire tap, not chip state, and is not saved.

## 6. Testing

- `tests/unit/suites/scc_port`, `scc_vector`, `scc_checkpoint` and
  `scc_bad_input` cover the host ports, the interrupt vector, the save and
  load, and malformed input.
- `object-scc` checks the object surface; the LocalTalk rows
  (`appletalk-print*`, `lisa-appletalk`) run the SDLC path under the
  System's drivers.

## 7. Known debts

None recorded.

## 8. See also

- [scc.md](../../../reference/hardware/scc.md) — the chip.
- [iop.md](../../../reference/machines/iifx/iop.md) — the IOP front end.
