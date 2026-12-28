# MACE Ethernet core

The **MACE** is AMD's Am79C940 Ethernet controller as Apple's Curio ASIC
embeds it. One core serves every machine that carries one — the AV Quadras
(840AV/660AV) and the TNT Power Macs (7500/8500/9500 and their kin) — in
[src/core/peripherals/mace.c](../../../../src/core/peripherals/mace.c) /
[mace.h](../../../../src/core/peripherals/mace.h). What differs between the
machines is around the core: the base address, the DMA engine that feeds it,
the interrupt line, and what is on the cable. Each family supplies those
through a small glue file:

| Family | Glue | DMA | Interrupt | Cable |
|---|---|---|---|---|
| AV | [enet.c](../../../../src/machines/av/enet.c) ([enet.md](../../machines/av/enet.md)) | PSC channels 2 (transmit) and 1 (receive, chain mode) | PSC level 3, bit 0 | the AppleTalk network's Ethernet port (EtherTalk) |
| TNT | [tnt_mace.c](../../../../src/machines/tnt/tnt_mace.c) ([tnt.md](../../machines/tnt/tnt.md) §3.7) | Grand Central DBDMA channels 2 and 3 (receive: `mace_rx_stream`) | Grand Central source 14 | the AppleTalk network's Ethernet port (EtherTalk) |
| PDM | [amic.c](../../../../src/machines/pdm/amic.c), [amic_enet.c](../../../../src/machines/pdm/amic_enet.c) ([amic.md](../../machines/pdm/amic.md)) | the AMIC's Ethernet DMA: two transmit sets and a 192-page receive ring | ICR source 3 | the AppleTalk network's Ethernet port (EtherTalk) |

The hardware page is
[mace.md](../../../reference/hardware/mace.md).

## 1. Responsibilities & design

The core is the chip and nothing else: registers, the transmit and receive
FIFOs, the address filter and loopback. It has no timing and no bus of its
own. A DMA engine drives it through FIFO-direct calls and two hooks, and a
board cables it to the network through the shared link interface of
`ether_common.h`, the one SONIC and BMAC use too. Everything that differs
per machine is in the family glue of the table above.

## 2. Key types & files

| File | Holds |
|---|---|
| `src/core/peripherals/mace.c`, `mace.h` | `mace_t`, the register file, transmit, receive, filter, loopback, `MACE_CP_FIELDS` |
| `src/core/peripherals/ether_common.h` | `ether_link_t` and the shared receive queue `ether_rxq_t` |
| `src/machines/runtime/chip_classes.c` | `mace_class`, the object every board builds the core as |
| `src/machines/av/enet.c`, `src/machines/tnt/tnt_mace.c` | the AV and TNT glue |

### 2.1 Hooks (`mace_ops_t`)

| Hook | Called | AV | TNT |
|---|---|---|---|
| `rx_ready` | a frame waits in the receive FIFO | schedule the ENetRd pump | unbound (the receive port offers nothing) |
| `tx_ready` | the transmitter can take another frame | schedule the ENetWr pump | unbound (DBDMA polls s5 = XMTSV) |

## 3. Behaviour

### 3.1 What the core models

- **The register file**: thirty-two byte registers, register *n* at
  offset *n* × `$10` on Curio, with the data manual's reset values
  (p. 74). The family decodes the stride and calls
  `mace_read/peek/write(m, reg, …)`.
  - CHIPID reads `$0940`, the "B0" Curio.
  - IR is read-to-clear; INTR (`mace_irq`) is `IR & ~IMR`, one = masked.
  - MPC, RNTPC and RCVCC are read-to-clear and wrap (MPC raising MPCO).
  - BIUCC.SWRST resets the core and reads back clear; FIFOCC.XMTFWU /
    RCVFWU reset their FIFO and clear themselves (data manual p. 66);
    UTR.RTRD sticks until reset.
  - IAC: PHYADDR / LOGADDR restart the PADR / LADRF pointers (LS byte
    first) and clear after 6 / 8 accesses; ADDRCHG clears ENRCV and
    completes at once (nothing is ever in flight).
- **Transmit** (`mace_tx_write` + `mace_tx_eof`, the FIFO-direct path a DMA
  engine drives; XMTFIFO writes for programmed I/O). At EOF the frame is
  padded to 60 bytes (APADXMT) and sent, if ENXMT is set — otherwise it is
  held until MACCC turns it on. Completion is immediate and good: XMTFS =
  XMTSV, XMTRC = 0, XMTINT.
- **Curio's one-deep transmit status.** The embedded core buffers one
  status, not the discrete part's two (the PDM driver's `MAX_STAT_PEND 1`,
  "MACE can only buffer 1 status (bug)"). `mace_tx_ready` (TDTREQ in PR) is
  false while a status is unread, a frame ended meanwhile is held, and
  reading XMTFS — the drivers read XMTRC first — sends it and calls the
  `tx_ready` hook so the DMA engine can move the next one.
- **Receive.** A frame from the cable (`mace_wire_rx`) or the loopback
  passes ENRCV, the loopback state and the address filter — PADR, broadcast
  (unless DRCVBC), multicast by the LADRF hash, everything in promiscuous
  mode — and is queued with its FCS appended (CRC-32, as on the wire).
  With ASTRPRCV, a frame whose 802.3 length field is below 46 has its pad
  and FCS stripped; every other frame, Ethernet II included, is delivered
  unmodified. Eight frames fit; more are missed
  (MPC). `mace_rx_take` hands the head frame and its four RFS bytes to a
  DMA engine and raises RCVINT; RCVFIFO/RCVFS reads do the same for
  programmed I/O.
- **The LADRF hash** is the top six bits of the complemented, reflected
  CRC-32 of the destination address — the data manual's "high order 6 bits
  of the FCS", the drivers' `DoCRC`/`mace_crc`, and bmac.c's hash. The unit
  suite checks it against a bit-serial reference.
- **Loopback** (UTR bits 2:1). INTLPB and MENDECLPB return the frame
  through the receiver and keep the cable out of it both ways; EXTLPB also
  puts it on the cable. With RCVFCSE clear the looped frame carries the
  transmitter's FCS — the AV driver's 79-byte self-test frame comes back 83
  bytes long.
- **No timing.** A frame completes when the DMA engine ends it and arrives
  when the cable offers it; the AV glue adds the wire time.
  `mace_rx_stream` is the same FIFO-direct read as a byte stream, for a
  DBDMA channel: the frame's bytes from the read cursor, then RFS0-RFS3
  through the FIFO location; the frame's last status byte ends it, once
  (`mace_rx_stream_end`), and the cursor is the core's checkpointed state.

### 3.2 The cable

Every NIC model (MACE, BMAC, SONIC) is cabled the same way
(`ether_common.h`): one transmit hook, an `ether_link_t {tx, ctx}` the
board attaches (`mace_attach_wire`, `bmac_attach_wire`,
`sonic_attach_wire`), into which the chip puts each frame it sends
(destination address first, no FCS, never in a loopback mode); and one
receive entry, `X_wire_rx(chip, frame, len)`, offered as a link by
`X_rx_link(chip)`. The board joins the two ends to the other side of the
cable — the AppleTalk network's EtherTalk port (`atalk_conn_ether_link`
for the direction into the network, `atalk_conn_attach_ether` with the
chip's receive link for the other) — or to another NIC. The AV Quadras'
MACE, the PDM and TNT boards' MACE, the Quadra 700/900/950's SONIC and
the G3's BMAC are all cabled to the network this way:

```c
ether_link_t to_net = atalk_conn_ether_link(atalk), to_nic = mace_rx_link(mace);
mace_attach_wire(mace, &to_net);
atalk_conn_attach_ether(atalk, &to_nic);   // and atalk_conn_attach_ether(atalk, NULL) before the chip is freed
```

The chips that hold received frames for their DMA engine (MACE, BMAC)
keep them in the shared `ether_rxq_t` (eight 1,536-byte slots and a read
cursor). A chip's interrupt level is never saved: a load restores the
registers and then the level they ask for (`line_restore`), the one
interrupt-restore rule of the three.

## 4. Object-model / shell surface

The core is a `mace_class` object (`ethernet` under the AV glue and under
Grand Central), role `ethernet`. It has no attributes or methods; it declares
the two scheduler events `rx` and `tx` a board paces the engines with, and
it is the core's checkpoint block (§5).

## 5. Checkpointing

`MACE_CP_FIELDS` in mace.c is the one list for both directions
(checkpoint.h, "Field lists"): every register, the address RAM and its
pointers, the counters, the last RFS and its read index, the frame in the
transmit FIFO, the receive queue and the INTR level. On both boards the
MACE is an object of its own (`mace_class`, `src/machines/runtime/chip_classes.c`;
the AV glue's and Grand Central's `ethernet`), and that list is its block.
The hooks and the INTR line are connected once when the machine is built;
`mace_restore` restores INTR's level from the registers silently
(`line_restore`), without calling the receiver.

## 6. Testing

`tests/unit/suites/mace/` drives the core as Apple's AV driver does: the
reset values and chip ID, the self-clearing bits, the IAC protocol, the
one-deep transmit status with a held second frame, ENXMT holding a frame,
the open-time self-test frame in all three loopback modes, the address
filter and LADRF hash, ASTRPRCV, FIFO overflow into MPC, programmed-I/O
receive, and a checkpoint round trip. The AV wiring is covered end to end
by `av-ethertalk-afp`; the register map by `av-mace-regs`.

## 7. Known debts

- **No timing** in the core: the AV and PDM glue add the wire time.

## 8. See also

- [mace.md](../../../reference/hardware/mace.md) (reference): the chip.
- [enet.md](../../machines/av/enet.md): the AV glue and its PSC DMA.
- [bmac.md](bmac.md) and [sonic.md](sonic.md): the other MACs on the same link interface.
