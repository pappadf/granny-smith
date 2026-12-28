# DP83932 SONIC Ethernet Controller

The **National Semiconductor DP83932 SONIC** is the Quadra generation's
NIC, implemented machine-independently in
[src/core/peripherals/sonic.c](../../../../src/core/peripherals/sonic.c) /
[sonic.h](../../../../src/core/peripherals/sonic.h). Ground truth is the
DP83932B datasheet (§3/§4) plus what **Apple's own ROM self-tests** (bit
march, CAM DMA, interrupt, loopback) expect of the chip — the unit suite in
`tests/unit/suites/sonic/` exercises the same behaviour over mock guest memory.
The chip's hardware reference page is
[sonic.md](../../../reference/hardware/sonic.md) (section 2 for the
register file, section 3 for behaviour); this document covers the
emulator's model.

## 1. Responsibilities & design

The chip model is machine-independent: registers, the descriptor lists, the
CAM, loopback and the address filter are in `sonic.c`, and it reaches guest
memory only through a DMA memory port the board gives it. The register
window's byte lanes and its byte-write latch, the interrupt wiring, the MAC
PROM and the cable belong to the board (§3.3): the DP83932 has no
byte-write latch of its own, and a board that spaced the registers
differently would need its own latch.

## 2. Key types & files

| File | Holds |
|---|---|
| `src/core/peripherals/sonic.c`, `sonic.h` | `sonic_t`: registers, CAM, RRA/RDA/TDA management, loopback, the filter, checkpoint |
| `src/core/peripherals/ether_common.h` | `ether_link_t`, the cable shared with MACE and BMAC |
| `src/machines/runtime/quadra040.c` | the Quadra 700/900/950 wiring: the `ethernet` node, the register port and its latch, the interrupt, the MAC PROM, the cable |

## 3. Behaviour

### 3.1 What the model covers

- Full 16-bit register file with the quirks the self-tests pin — e.g.
  TPS reads back inverted, TFS reads back width-shifted, register
  bit-march behaviour, IMR/ISR interrupt gating.
- **CAM load/readback through real descriptor DMA.**
- **MAC / ENDEC / transceiver loopback** through the real RRA/RDA/TDA
  linked-list buffer management, as datasheet §3.4–3.5 has it: a
  re-issued TXP resumes from the last descriptor's link field; the
  receiver keeps the descriptor whose link is EOL (raising RDE, re-reading
  the link at the next reception) and never reads `in_use`; RBE is the
  early warning raised on reading the last RRA descriptor; a looped frame
  carries its real CRC-32 FCS. Loopback frames are not filtered through
  the CAM, and a transmit list longer than 64 descriptors in one pass
  raises TXER.
- **The cable:** a non-loopback transmission goes on the attached link
  (`sonic_attach_wire`); a frame off the cable (`sonic_wire_rx`) passes
  the receiver's enable and the address filter — promiscuous (RCR.PRO),
  broadcast (RCR.BRD), any multicast (RCR.AMC), or an enabled CAM entry —
  and is delivered with PRX (and BC or MC) and its FCS, never LBK
  ([mace.md](mace.md), "The cable"). The Quadra 700/900/950 cable it to
  the AppleTalk network.

### 3.2 Bus mastering

SONIC DMAs descriptors and packet data to/from **guest-physical** memory
(no IOMMU on this family — the CPU MMU is not in the path). The board
gives it a DMA memory port (`sonic_set_memory_port`) — the shared
`dma_mem_port_physical`, which resolves through the page table
(`memory_phys_read*` / `memory_phys_write*`); unit tests install a mock
port over a flat buffer.

### 3.3 Machine wiring (Quadras)

- Register window in the I/O island at `$A000`: the 16-bit register
  value rides the **low half of each 4-byte slot**; byte writes commit on
  byte 3 (the board latches the high byte — that latch checkpoints
  with the board).
- INT (active-high from the chip) wires active-low to VIA2 PA0 through
  the family /SLOTIRQ aggregate. The A/UX level-3 interrupt remap is not
  modeled.
- The **Apple MAC PROM** at island `$8000` carries the Apple
  presentation: each byte is the bit-reversed MAC address byte, and the
  XOR of all 8 bytes is `$FF` (what the driver checks before it uses the address).

### 3.4 Power-on values

Beyond the datasheet's usual zeros, two registers come up non-zero at a
hardware reset and the model sets both: `TCR` gets `NCRS | BCM` (datasheet §4.3.4)
and **`EOBC` gets `$02F8`** (datasheet §4.3.9). EOBC is the word count below which
the receiver stops treating what is left of the RBA as usable; at zero the
"last buffer in the RBA" test never fires, so a driver that relies on the
power-on value would fill past the end of the buffer area instead of
switching.

## 4. Object-model / shell surface

The chip is the `ethernet` child (class `sonic`) of a Quadra 700/900/950
board. It has no attributes or methods; it is a node so that it is built,
destroyed and checkpointed with the machine.

## 5. Checkpointing

`sonic_checkpoint` saves the plain-data prefix of `sonic_t`, up to its first
pointer, and `sonic_load` loads it over the chip as built; the IRQ callback,
its context and the memory port are host pointers and stay out of the save.
INT is a line the board connects once; a load sets the line's level
silently, without calling the receiver. The board's byte-write latch is
saved with the board.

## 6. Testing

`tests/unit/suites/sonic/` runs the behaviour the ROM self-tests expect
(bit march, CAM DMA, interrupt, loopback) over mock guest memory, plus the
descriptor-list and filter cases of §3.1. No integration row targets the
chip.

## 7. Known debts

- The System's `.enet` driver / EtherTalk end-to-end is unexercised (the
  test images carry no Network software).
- The SONIC watchdog timer is static (ST/STP latch only, no TC rollover
  interrupt).

## 8. See also

- [sonic.md](../../../reference/hardware/sonic.md) (reference): the chip.
- [mace.md](mace.md): the shared cable (`ether_common.h`).
- [bmac.md](bmac.md): the G3's MAC on the same link interface.
