# The Lisa machine (`src/machines/lisa/lisa.c`)

How `lisa.c` and `lisa_mmu.c` model the Lisa 2 and the Macintosh XL. The
hardware is [reference lisa.md](../../../reference/machines/lisa/lisa.md);
this page records the modelling choices behind it.

## RAM base

The two profiles differ in where RAM sits.  `lisa_mmu_init` takes a
`ram_high` flag per board (`lisa_mmu_params_t.ram_high`): **`model=lisa`
uses the board-based high base** of [reference lisa.md](../../../reference/machines/lisa/lisa.md) §3.1 — RAM ends at
`$100000` plus the slot-1 board and starts at `$100000` less the slot-2
board, worked out from the configured size — while `model=macxl` keeps RAM
based at 0, because MacWorks XL's framebuffer and boot path live in low
memory.  With RAM at 0, the Office System placed its kernel stack on a
non-existent page (wild `RTS`/reset and screen-junk writes), which is what
forced the high base.

## Empty expansion slots

No expansion cards are modelled, so every slot decode bus-errors as an empty
slot does.  An earlier decode that read a floating `$FF` there made the OS
see a card with ID `$FFF` in every slot.

## Level 1: three sub-sources

`machine_lisa` aggregates IPL 1 from three tracked sub-sources — the VIA2
IRQ, the video VBL and `l1_floppy` (FDC completion / disk insert / eject) —
recomputed on each change so none clobbers the others (`lisa_update_ipl`).
The FDC's FDIR is therefore both the pollable VIA1 PB4 level the ROM reads
and an IPL-1 interrupt for the OS's blocking Sony driver
([fdc.md](fdc.md)).  This needs a faithful `STOP`: the OS scheduler idles in
`Pause` = `STOP #$2000`, so the CPU must halt there until the floppy (or
timer/COPS) interrupt arrives.  The 68000 core implements `STOP` as a real
halt; the scheduler fast-forwards emulated time to the next event.  A no-op
`STOP` makes the Lisa scheduler spin its idle loop for billions of
instructions.

## The Status Register's retrace bit

`lisa_mmu.c` derives bit 2 (vertical retrace, active-low) from the cycle
counter: a `vertical` latch is set on the rising edge into each frame's
~90 µs retrace window (an 84 896-cycle frame at 5.09375 MHz, a 458-cycle
window), and cleared during active scan and by the VTIRDIS strobe
(`$00E018`); `lisa_mmu_set_clock` supplies the cycle source.  The VTIRDIS
clear is what lets the ROM's `VIDTST` pass (it waits for 0, strobes VTIRDIS
and expects 1).  An earlier active-high, toggle-per-read model passed
`VIDTST` by luck but ran the OS's retrace-paced software clock about 150×
fast.

While a latched VBL interrupt is pending (`vbl_active`, set by `lisa.c`),
the bit is forced to read 0, so the level-1 handler confirms the VBL even
when it is serviced past the retrace window; the first Status Register read
clears `vbl_active` and drops the IRQ.  `VIDTST` runs with VTMSK off, so it
never sees the override.

## Serial A and the printer

The machine declares the Lisa's DSR wiring (the SCC's `/SYNC` input, read as
RR0 bit 4) with `scc_wire_port_ready`, and a host file attached to the port
stands for a ready device on the cable: `machine.serial.a.output =
"/path/file"` raises DSR and streams everything the guest transmits into the
file; `machine.serial.a.output = none` lowers it again.  With the Office
System's device configuration set to "Imagewriter / II DMP" on Serial A
(the LOS 3.1 install default), File/Print writes the document's ImageWriter
command stream into the file — `tests/integration/lisa-imagewriter`.  The
SCC is decoded across the whole `$00D000–$00D3FF` window; an earlier
eight-byte decode at `$00D240` served the boot ROM and dropped every access
the OS's serial driver made.

## The speaker

`machine.sound` is the Lisa's speaker circuit (`lisa.c`, "The speaker"):
VIA1's shift register in SR mode 4 — shift out free-running at the T2
rate, its byte recirculating onto CB2 one bit every 2 (N + 2) φ2 cycles
for T2's low latch N (`via_sr_cb2`) — clocks an MC3417 continuously
variable slope delta decoder. Each bit moves the decoder's level up (1) or
down (0) by its step; three equal bits in a row charge the syllabic filter
toward the maximum step (4,096 on the int16 scale), anything else lets it
relax toward the minimum (128), with time constants of 6 ms (syllabic) and
1 ms (integrator leak), the decoder's typical application values. The level
is held between bits, sampled at 22,050 Hz into the shared audio stream,
and scaled by the volume on VIA1 PB1–PB3 (VC0–VC2, *v* / 7). The ACR
leaving mode 4 (the VIA's `VIA_SR_CB2_STOP` on CB2), or a gap of more than
20 ms between bits, ends a tone: the samples up to its last bit go out and
the decoder rests. The record side (ENC, PB0) is not modelled.

## I/O board identity

`machine_lisa` presents disk-controller ROM id `$A0` (`iob_sony`, a Lisa
2/5) with its VIAs at the slow-timer rate ÷ 10 ([reference lisa.md](../../../reference/machines/lisa/lisa.md) §10);
`machine_macxl` leaves it at 0 for MacWorks XL compatibility.
