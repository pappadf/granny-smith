# BMAC Ethernet cell

**BMAC** ("BigMac") is the 10BASE-T Ethernet MAC inside Heathrow, the beige
Power Macintosh G3's I/O controller. It is implemented machine-independently
in [src/core/peripherals/bmac.c](../../../../src/core/peripherals/bmac.c) /
[bmac.h](../../../../src/core/peripherals/bmac.h), on the shared DBDMA engine;
the Gossamer family wires it in
[gossamer_bmac.c](../../../../src/machines/gossamer/gossamer_bmac.c). The
hardware page is [bmac.md](../../../reference/machines/g3/bmac.md).

## 1. Responsibilities & design

The cell is one machine-independent model: register file, serial EEPROM,
frame assembly and the address filter live in `bmac.c`, and it moves its
frames over the shared DBDMA engine and the shared link interface
(`ether_link_t`, the same cable SONIC and MACE use). What depends on the
board — the Heathrow window and its byte lanes, the interrupt source, the
FCR reset bit, the station address and the object node — is in the
Gossamer glue.

## 2. Key types & files

| File | Holds |
|---|---|
| `src/core/peripherals/bmac.c`, `bmac.h` | `bmac_t`: the register file, the EEPROM, transmit assembly, receive, the filter, loopback, checkpoint |
| `src/core/peripherals/dbdma.c`, `dbdma.h` | the DBDMA engine and its `dbdma_port_t`, with the two frame hooks of §3.3.2 |
| `src/core/peripherals/ether_common.h` | `ether_link_t`, the cable between a MAC and the network |
| `src/machines/gossamer/gossamer_bmac.c` | the Heathrow bus edge, interrupt and FCR wiring, the `ethernet` object node |

## 3. Behaviour

### 3.1 What the cell models

- The 16-bit register file on 16-byte centres, `$000`–`$770`. Everything
  is a read/write latch except the registers below.
  - `CHIPID` reads `$B1`.
  - `STATUS` clears when it is read.
  - `TXRST` reads back 0.
  - `MIFCSR` bit 3 reads 0: no PHY drives MDIO.
  - `XCVRIF` bit 8 is the link, 0 = up. It reads 1, no cable, unless
    `machine.board.grackle.heathrow.ethernet.link` is set: with no host network, a link that reads
    up only makes Mac OS X wait for a DHCP answer at "Initializing
    network". Apple's driver finds no PHY and takes the link from this
    bit.
- **The serial EEPROM** behind `SROMCSR`, a 64 × 16 Microwire part.
  - The station address is in words 10–12, each byte bit-reversed.
  - The READ command and sequential reads are modelled; other opcodes are
    ignored.
  - Open Firmware reads it to build `local-mac-address`, and so does
    Apple's Mac OS X driver.
- **Transmit.** Channel 2's `OUTPUT_MORE`/`OUTPUT_LAST` pieces are
  assembled into one frame.
  - At `OUTPUT_LAST` the frame is padded to 60 bytes, `FrameSent` is set,
    and the frame either goes to the wire or loops back.
  - S5, which the drivers' `WAIT_IF_FALSE` tests, is held true: transmission
    is synchronous.
- **Receive.** Channel 3's `INPUT_*` descriptor ends at the end of the
  frame.
  - The descriptor's residual is the unused tail and its status carries S6
    (`$8440` for a Linux slot).
  - The buffer holds the frame, the FCS (when `RXCFG` `$0100` is set) and a
    big-endian 2-byte trailer giving the length including the FCS.
  - Apple's `BRANCH_IF_TRUE(S6)` skips the unused second segment of a slot.
- **The address filter:** our address, broadcast, the multicast hash,
  promiscuous mode, and `RxRejectOwnPackets`.
- **Loopback.** `XIFC` bit 1 or 2 sends a transmitted frame back through
  the filter.
- **The cable.** Any other transmitted frame goes on the attached link
  (`bmac_attach_wire`); a frame off the cable arrives through
  `bmac_wire_rx` ([mace.md](mace.md), "The cable"). The G3 cables the cell
  to the AppleTalk network; its glue keeps the last frame sent as
  `last_tx`, and `machine.board.grackle.heathrow.ethernet.receive(hex)`
  offers a frame as if from the cable.

### 3.2 The DBDMA frame hooks

DBDMA's device port moves a byte stream. Ethernet needs the frame edges,
so `dbdma_port_t` has two optional hooks; no other port sets them.

| Hook | Called | BMAC's use |
|---|---|---|
| `out_last` | When an `OUTPUT_LAST` has delivered its last byte. It runs before the branch decision and the result write-back. | Sends the assembled frame. |
| `in_end` | When `in` comes back short, and again when an `INPUT_*` fills exactly. It answers whether the input stopped at a frame end, and consumes that boundary. | Ends the descriptor at the end of the frame. |

`in` returns 0 while a boundary is pending. A frame that ends on a
descriptor's last byte therefore ends that descriptor only, and the next
one waits for the next frame.

### 3.3 Machine wiring (Gossamer)

**The bus edge.** Heathrow's `+$11000` window, registers little-endian:

- A halfword cycle is the byte-swapped register (`lhbrx`/`sthbrx`).
- A longword cycle carries the register in the low half of the
  little-endian word, as Open Firmware's `rl@-flip` reads it.
- A byte cycle reads one byte lane. DBDMA's `LOAD_QUAD` of `STATUS` after
  a transmit arrives this way, and reading `STATUS` clears it.

**Interrupts.** The cell is source `$2A` (bank 2), a level that is
`STATUS & ~INTDISABLE`. Its DMA channels complete on bank-2 sources 32/33.

**FCR.** A rising edge on bit 31 resets the cell: the registers return to
their power-on values and the EEPROM keeps its contents. Bits 29–30 (the
enable) are logged, not gated.

**Station address.** `00:05:02:47:53:01`: Apple's OUI with a fixed tail,
the same on every run.


## 4. Object-model / shell surface

`machine.board.grackle.heathrow.ethernet`:

- Attributes: `mac`, `link` (read/write), `tx_frames`, `rx_frames`,
  `last_tx`.
- Method: `receive(hex)` offers a frame as if from the cable.

## 5. Checkpointing

`bmac_checkpoint`/`bmac_load` save the plain-data prefix of `bmac_t` up to
its first host pointer (`CHECKPOINT_PREFIX(bmac_t, irq)`): registers,
EEPROM, the frame being assembled and the receive queue. The load
restores the interrupt level the consumer last heard, so the next edge is
filtered exactly as before the save. The node is saved and loaded through
`OBJECT_LIFE_SAVE_LOAD` in `gossamer_bmac.c`.

## 6. Testing

- `tests/unit/suites/bmac`:
  - the EEPROM read, edge for edge, as Apple's driver clocks it;
  - the register semantics;
  - Apple's transmit slot with its S5 wait;
  - Linux's and Apple's receive slots;
  - an exact-fill boundary;
  - the filter, loopback with the self-addressed warm-up frame,
    overflow, and a checkpoint round trip.
- `tests/unit/suites/dbdma` `test_frame_boundaries`: the two hooks on the
  engine alone.
- `tests/integration/gossamer-bmac` runs Open Firmware 2.4's own BMAC
  package:
  - the EEPROM address as `local-mac-address`;
  - receive with `setrxdma`/`poll?`, and transmit with `xmt1`;
  - loopback set from Forth;
  - the BOOTP request `boot enet` broadcasts.

## 7. Known debts

- **No host network.**
- **Mac OS 9 networking is unexercised.** No row opens Apple Enet or Open
  Transport over Ethernet.
- **Not modelled:** the collision and error counters (they never move),
  the MII management frames (no PHY), and the hash filter's exact register
  order. Either of the two orders the drivers write admits a frame.

## 8. See also

- [bmac.md](../../../reference/machines/g3/bmac.md) (reference): the hardware.
- [mace.md](mace.md) and [sonic.md](sonic.md): the other two MACs on the same link interface.
- [gossamer.md](../../machines/gossamer/gossamer.md): the board that carries the cell.
