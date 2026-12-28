# The mac-io core — what Grand Central and Heathrow share

`src/machines/ppc/macio.c` and `macio.h` model the part of a mac-io I/O
controller that Grand Central (TNT, [grand_central.md](../tnt/grand_central.md))
and Heathrow (Gossamer, [gossamer.md](../gossamer/gossamer.md)) have in
common: the interrupt controller, the DBDMA engine's port to memory, and the
cells every mac-io island carries. Two leaf datapaths keep their own files:
`escc_dbdma.c` (the ESCC's DBDMA ports and aperture decode) and
`swim3_dbdma.c` (the SWIM3 byte ring). Hardware reference:
[grand-central.md](../../../reference/machines/tnt/grand-central.md) §2.2,
[g3.md](../../../reference/machines/g3/g3.md) §5.1,
[dbdma.md](../../../reference/machines/tnt/dbdma.md).

## 1. Responsibilities & design

Each chip embeds a `macio_t` as its first member (static-asserted), so a
callback handed the chip — a `board_io` row's owner, an object's instance
data — reaches the shared part by a cast. What differs per chip is data,
given to `macio_init`: the number of interrupt banks (Grand Central one,
Heathrow two), the DBDMA channel count and its channel-to-source map, each
cell's channels and sources, and whether the chip sits behind a bridge that
can reverse its byte lanes (Grand Central behind Bandit).

The core holds:

- the interrupt controller (§3.1) and its `irq_controller` ops;
- the DBDMA memory port: page runs, Bandit's lane reversal when the bridge
  has it, and the scalar single-byte path;
- the SWIM3 cell class (`macio_fdc_class`), the DAVbus sound cell
  (`macio_sound_t`: AWACS on Grand Central, Screamer on Heathrow), MESH's
  interrupt, kicks and channel port;
- the byte rows of the shared island cells (DBDMA byte read, SWIM3 on `$10`
  centres, MESH, ESCC), `macio_take_core`, and the VIA1 and SCC interrupt
  inputs (`macio_via1_irq`, `macio_scc_irq`);
- the programmer's interrupt switch (`macio_interrupt_switch`, source 20).

## 2. Key types & files

| Name | What it is |
|---|---|
| `macio_t` | the shared core: interrupt banks, DBDMA engine, cells, the I/O engine |
| `macio_pic_bank_t` | one bank of Events, Mask, Levels and the mode-1 latch |
| `macio_set_source`, `macio_pulse_event` | a source's level; a one-shot event |
| `macio_pic_read`, `macio_pic_write`, `macio_pic_request` | the register face and the CPU request per bank |
| `macio_pic_save`, `macio_pic_load` | the banks' checkpoint |
| `escc_dbdma.c` | the ESCC's four DBDMA channels and the `+$13000` aperture decode |
| `swim3_dbdma.c` | the 4 KB byte ring between the SWIM3 engine and its DBDMA channel |
| `MACIO_PIC_MEMBERS`, `MACIO_PIC_BANK2_MEMBERS` | the controller's object attributes, for the chips' classes |

## 3. Behaviour/algorithms

### 3.1 The interrupt controller

Per bank of 32 sources: Events latches rising edges whatever the mask says,
and writes to it change nothing; Mask enables; a write to Clear clears the
event bits it covers (bit 31 excepted); Levels is the live picture. A Clear
write that covers bit 31 also selects the clear mode from it:

- **Mode 0** (power-on; MkLinux, Linux, Mac OS X, Rhapsody): the CPU line is
  `events & mask`. A live level is not a term: unmasking a source whose
  level is already high neither sets its event nor requests an interrupt,
  and a source held high requests nothing once its event is cleared. A
  driver that acknowledges through Clear and services the chip later from a
  thread would otherwise livelock; Mac OS X's Heathrow driver stalls in an
  interrupt storm without it.
- **Mode 1** (the NanoKernel, after its `$80000000` acknowledge): the line is
  a latch per source, set by any change of an enabled source — assertion or
  deassertion — by an enabled event edge, or by unmasking a pending source;
  the acknowledge drops it. The deassertion half matters: the NanoKernel's
  handler re-reads Levels after a source goes quiet and lowers the 68k
  emulator's interrupt level from what it sees, so without a latch on the
  deassertion the emulator redelivers a stale level forever.

The mode-1 rules are inferred from the guest: they are what make the TNT
ROM keep its 60.15 Hz tick and reach the desktop.

**DBDMA completions are levels.** A channel whose command interrupts holds
its source asserted until the host writes the source's Clear bit. The
NanoKernel classifies from Levels & Mask and never reads Events, so a
completion raised as a one-shot event never reaches Mac OS; the shipping
sound driver acknowledges channel 8 before starting a program and again in
its completion handler. Mode-0 drivers acknowledge through Clear too, which
drops the level.

Channel and source decouple on Heathrow (ATA 0/1's channels 11/12 complete
on sources 2/3, BMAC's on bank-2 sources 32/33); on Grand Central channel
*n* raises source *n*.

The SCC raises one source per channel (`scc_irq_channels`): channel A and
channel B, each on its own source.

### 3.2 The DBDMA contract the cells rely on

The engine is `src/core/peripherals/dbdma.c`; these are the properties of it
the mac-io cells and their drivers depend on, each unit-pinned in
`tests/unit/suites/dbdma`:

- status transitions are synchronous with the control write, so the stop
  and reset poll loops end on the next read;
- descriptors are refetched, never cached; STOP parks on its descriptor, so
  the overwrite-and-WAKE ring idiom works; a parked channel's CommandPtr may
  be rewritten with RUN set;
- every completed command but STOP writes its result word, interrupt or
  not, before the channel's interrupt — drivers poll the active bit;
- the WAIT modifier is evaluated at command completion, after the command
  has done its work: a held command is not re-run when the wait clears;
- STORE_QUAD and LOAD_QUAD are one bus access of the command's width;
- a device kick raised from inside the channel's own command does not
  re-enter the channel;
- FLUSH on an executing INPUT command writes its result word even when
  nothing has arrived (Mac OS 9's serial driver polls it);
- a port may supply a `stop` hook, called when software clears RUN, to drop
  what the device buffered for the abandoned program.

A channel whose device port is not attached stalls its data commands.

### 3.3 The SWIM3 byte ring

The SWIM3 engine (`src/core/peripherals/swim3.c`,
[swim3.md](../../core/peripherals/swim3.md)) pushes decoded bytes as a
sector passes the head; a DBDMA INPUT command pulls up to *n* bytes from
the device port. `swim3_dbdma_ring_t`, a 4 KB ring saved in the floppy
controller's block, sits between them: reads fill the ring and kick the
channel, writes drain it. The ring is emptied by the port's `stop` hook,
because a write's OUTPUT command is larger than the sector and the channel
tops the ring up past what the chip consumes.

### 3.4 The sound cell

`macio_sound_t` connects the DAVbus codec model
([davbus.md](../../core/peripherals/davbus.md)) to its output and input
channels (8/9 on Grand Central). The input channel records the audio-in
source at the codec rate (davbus.md); the source's state is in the cell's
block. Mac OS 8.6 and 9 stop recording at startup and poll the
channel's status until it reaches STOP. The AWACS face's codec status word
reports revision 2 (`davbus.c`); Mac OS 9's input driver declines a
revision 0 part.

### 3.5 The ESCC aperture

Only `+$00`–`+$3F` of the native ESCC aperture (`+$13000`) reach the cell;
Open Transport's LocalTalk driver writes above that range before a frame.
The legacy aperture (`+$12000`) and the native one share one Z8530 core.

## 4. Object-model / shell surface

The controller's attributes (`events`, `source_levels`, `mask`, `latch`,
`clear_mode`, and the bank-2 set on Heathrow) appear on the chip's object:
`machine.board.pci_bridge[0].gc` on TNT, `machine.board.grackle.heathrow` on
Gossamer. The floppy controller is the chip's `floppy` child.
`machine.interrupt_switch` holds the programmer's switch down.

## 5. Checkpointing

`macio_pic_save` writes the banks (`macio_t.pic`) at the head of the chip's block, then the chip saves its own registers. The SWIM3
ring is in the floppy controller's block.

## 6. Testing

Unit: `tnt_gc` (the MkLinux initialisation and acknowledge, the
NanoKernel's mode-1 latch, DBDMA levels and their acknowledge, NVRAM
banking, BoxID), `dbdma` (the engine). Integration: every TNT and Gossamer
boot row; `tnt-rom-ladder` and `gossamer-rom-ladder` hold the interrupt
switch on source 20.

## 7. Known debts

- The codec's own interrupt (`TNT_INT_AWACS`, `GOS_INT_DAVBUS`) is never
  raised; the cell raises only its DBDMA channels.
- The mode-1 rules are inferred from guest behaviour, not documented.

## 8. See also

- [grand_central.md](../tnt/grand_central.md), [gossamer.md](../gossamer/gossamer.md)
- [core/peripherals/swim3.md](../../core/peripherals/swim3.md),
  [core/peripherals/davbus.md](../../core/peripherals/davbus.md),
  [core/peripherals/scsi.md](../../core/peripherals/scsi.md)
