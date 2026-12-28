# The Lisa family — Lisa 2 and Macintosh XL

`src/machines/lisa/` models the Lisa 2 and the Macintosh XL: `lisa.c` (the machine, its interrupts, serial wiring and speaker), `src/core/memory/lisa_mmu.c` (the MMU and the Status Register, [mmu.md](mmu.md)), `cops.c` (the keyboard/mouse/clock microcontroller, [cops.md](cops.md)), `lisa_fdc.c` (the floppy controller, [fdc.md](fdc.md)), `lisa_profile.c` (the ProFile hard disk, [profile.md](profile.md)) and `lisa_keymap.c`. Hardware reference: [lisa.md](../../../reference/machines/lisa/lisa.md).

## 1. Responsibilities & design

Two profiles, `lisa` and `macxl`, on one board model; they differ in where RAM sits and in the I/O board identity. The machine aggregates the Lisa's level-1 interrupt sources, derives the Status Register's retrace bit from emulated time, and wires the serial port, the speaker and the chips on their own pages.

Three of the Lisa's chips have no counterpart on any Macintosh: the segment MMU, the COPS and the parallel hard-disk interface. Their models are the Lisa's own, and so is the floppy controller's front end over the shared disk image; the rest reuses the shared models with Lisa wiring:

| Subsystem | Hardware reference | Model |
|---|---|---|
| Segment MMU | [lisa.md](../../../reference/machines/lisa/lisa.md) §4 | **own**: 512-byte pages, four contexts, a route per access, START mode ([mmu.md](mmu.md)) |
| COPS | [lisa.md](../../../reference/machines/lisa/lisa.md) §10 | **own**: the command/response byte protocol on VIA1 port A ([cops.md](cops.md)) |
| Parallel hard disk | [lisa.md](../../../reference/machines/lisa/lisa.md) §13 | **own**: the VIA2 handshake, 6-byte commands, 532-byte blocks ([profile.md](profile.md)) |
| Floppy controller, 6504A | [lisa.md](../../../reference/machines/lisa/lisa.md) §12 | **own** front end at the command-block level, no GCR cells; the media is the shared disk image's blocks ([fdc.md](fdc.md)) |
| Video | [lisa.md](../../../reference/machines/lisa/lisa.md) §7 | the 1-bpp framebuffer in RAM, its base from the `$E800` latch (`lisa.c`) |
| Processor-board control and status | [lisa.md](../../../reference/machines/lisa/lisa.md) §5, §6 | the strobe latches and the status and error registers ([mmu.md](mmu.md) §3.4–§3.5) |
| Two 6522 VIAs | [lisa.md](../../../reference/machines/lisa/lisa.md) §9 | the shared VIA (`via.c`); Lisa wiring only |
| Z8530 SCC | [lisa.md](../../../reference/machines/lisa/lisa.md) §14 | the shared SCC (`scc.c`); Lisa addresses and clocks only |
| 68000 | [lisa.md](../../../reference/machines/lisa/lisa.md) §2 | the shared 68000 core, fed fixed-level interrupts and the MMU's bus errors |

## 2. Key types & files

| File | Holds |
|---|---|
| `lisa.c` | the machine: profiles, interrupt aggregation (`lisa_update_ipl`), serial DSR wiring, the speaker |
| `src/core/memory/lisa_mmu.c` | the MMU, the Status Register, the retrace bit ([mmu.md](mmu.md)) |
| `cops.c` | the COPS ([cops.md](cops.md)) |
| `lisa_fdc.c` | the floppy controller ([fdc.md](fdc.md)) |
| `lisa_profile.c` | the ProFile ([profile.md](profile.md)) |
| `lisa_keymap.c` | the host-key to Lisa-key map |

## 3. Behaviour/algorithms

### 3.1 RAM base

The two profiles differ in where RAM sits.  `lisa_mmu_init` takes a
`ram_high` flag per board (`lisa_mmu_params_t.ram_high`): **`model=lisa`
uses the board-based high base** of [reference lisa.md](../../../reference/machines/lisa/lisa.md) §3.1 — RAM ends at
`$100000` plus the slot-1 board and starts at `$100000` less the slot-2
board, worked out from the configured size — while `model=macxl` keeps RAM
based at 0, because MacWorks XL's framebuffer and boot path live in low
memory.  With RAM at 0, the Office System places its kernel stack on a
non-existent page.

### 3.2 Empty expansion slots

No expansion cards are modelled, so every slot decode bus-errors as an empty
slot does; a decode that read a floating `$FF` would make the OS see a card
with ID `$FFF` in every slot.

### 3.3 Level 1: three sub-sources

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

### 3.4 The Status Register's retrace bit

`lisa_mmu.c` derives bit 2 (vertical retrace, active-low) from the cycle
counter: a `vertical` latch is set on the rising edge into each frame's
~90 µs retrace window (an 84 896-cycle frame at 5.09375 MHz, a 458-cycle
window), and cleared during active scan and by the VTIRDIS strobe
(`$00E018`); `lisa_mmu_set_clock` supplies the cycle source.  The VTIRDIS
clear is what lets the ROM's `VIDTST` pass (it waits for 0, strobes VTIRDIS
and expects 1); a bit that merely toggled per read would run the OS's
retrace-paced software clock far too fast.

While a latched VBL interrupt is pending (`vbl_active`, set by `lisa.c`),
the bit is forced to read 0, so the level-1 handler confirms the VBL even
when it is serviced past the retrace window; the first Status Register read
clears `vbl_active` and drops the IRQ.  `VIDTST` runs with VTMSK off, so it
never sees the override.

### 3.5 Serial A and the printer

The machine declares the Lisa's DSR wiring (the SCC's `/SYNC` input, read as
RR0 bit 4) with `scc_wire_port_ready`, and a host file attached to the port
stands for a ready device on the cable: `machine.serial.a.output =
"/path/file"` raises DSR and streams everything the guest transmits into the
file; `machine.serial.a.output = none` lowers it again.  With the Office
System's device configuration set to "Imagewriter / II DMP" on Serial A
(the LOS 3.1 install default), File/Print writes the document's ImageWriter
command stream into the file — `tests/integration/lisa-imagewriter`.  The
SCC is decoded across the whole `$00D000–$00D3FF` window: the boot ROM uses
`$00D240`, the OS's serial driver other addresses in it.

### 3.6 The speaker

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

### 3.7 I/O board identity

`machine_lisa` presents disk-controller ROM id `$A0` (`iob_sony`, a Lisa
2/5) with its VIAs at the slow-timer rate ÷ 10 ([reference lisa.md](../../../reference/machines/lisa/lisa.md) §9);
`machine_macxl` leaves it at 0 for MacWorks XL compatibility.

### 3.8 VIA2's window

VIA2's chip select ignores A8 ([reference lisa.md](../../../reference/machines/lisa/lisa.md) §9.2), and
the Office System's ProFile driver uses the `$D8xx` half. `machine_lisa` maps
the whole `$D800`–`$D9FF` window to VIA2 (`via2_base`, `via2_len` in
`lisa.c`); a `$D9xx`-only mapping drops the driver's register writes and
the installer never finds the ProFile. `machine_macxl` maps only the `$D9xx`
alias, which is all MacWorks XL uses.

### 3.9 The 24-bit program counter

The Lisa OS jumps through jump-table entries with a tag in the pointer's high
byte and relies on the 68000's 24-bit bus to drop it
([reference lisa.md](../../../reference/machines/lisa/lisa.md) §2). The 68000 core keeps `cpu->pc` masked
to 24 bits on every instruction (`cpu_68000.c`), so the fetch, the fault
address and the instruction PC the bus-error path compares are all 24-bit; a
32-bit PC there mis-delivers a demand-segment fault as a line-F trap.

## 4. Object-model / shell surface

`machine.sound` (the speaker), `machine.serial.a.output` (a host file as a ready device on Serial A); the chips' nodes are on their pages.

## 5. Checkpointing

Each chip saves its own block; see the chip pages.

## 6. Testing

`suite-lisa`, `lisa-vidchk` (the retrace bit), `lisa-imagewriter` (the Office System printing to Serial A), `lisa-appletalk`, `lisa-debugger`, `media-bays-lisa`; the disk rows are on [profile.md](profile.md) and [fdc.md](fdc.md).

## 7. Known debts

- No expansion cards (§3.2).
- The speaker's record side (ENC, PB0) is not modelled (§3.6).

## 8. See also

- [mmu.md](mmu.md), [cops.md](cops.md), [fdc.md](fdc.md), [profile.md](profile.md)
- [reference/os/xenix-lisa.md](../../../reference/os/xenix-lisa.md)
