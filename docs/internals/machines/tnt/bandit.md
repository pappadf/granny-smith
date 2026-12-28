# Bandit and Chaos — the TNT PCI host bridges

`src/machines/tnt/bandit.c` models the TNT boards' AR-to-PCI host bridges:
Bandit 1 at `$F2000000`, Bandit 2 at `$F4000000` on the two-bridge boards
(9500, 9600, the Network Servers), and Chaos, the display-bus variant at
`$F0000000` on the boards with onboard video. The bridge objects are
`machine.board.pci_bridge[n]` and `machine.board.display_bridge`
(`tnt.c`). Hardware reference:
[bandit.md](../../../reference/machines/tnt/bandit.md).

## 1. Responsibilities & design

`bandit.c` is the family's PCI bridge adapter: it owns the chipset facts
and hands every config cycle to the generic bus controller
([core/peripherals/pci.md](../../core/peripherals/pci.md)). It models:

- the config address and data ports at `+$800000` / `+$C00000`
  (little-endian; zero is idle; `data + (offset & 3)` carries the low
  offset bits), with type-0 one-hot IDSEL decode (`decode_type0`);
- the bridge's own device-11 header (vendor `$106B`, device `$0001`,
  revision 3), registered as an ordinary device, with `$48` address-select
  and `$50` mode-select as its two special registers;
- Chaos's config-space restrictions (reads only `$00`–`$0F`, `$14`, `$18`;
  writes only to its two BAR offsets), applied in the adapter around the
  generic dispatch because they are facts about Chaos, not about the device
  behind it;
- the PCI memory, I/O and pass-through windows (§3.1).

Devices 0–10 and empty IDSELs read all-ones because nothing is registered
there.

## 2. Key types & files

| Name | What it is |
|---|---|
| `tnt_bandit_t` | one bridge: its base, its bus, its config address latch, mode-select and header, the Chaos flag |
| `tnt_bandit_init`, `tnt_bandit_reset` | build and reset of every bridge the board has |
| `tnt_bandit_claim_memory` | the memory-window claims, run once the buses hold their cards (§3.4) |
| `tnt_bandit_tick_vbl` | the slot cards' VBL, from the family's frame tick |
| `bandit_apply_mode` | the lane state from mode-select bit 0 (§3.3) |

## 3. Behaviour/algorithms

### 3.1 Windows

Each Bandit forwards an 8 MB PCI I/O window at its own base, driving only
the low 16 address bits, so the 64 KB I/O space aliases through it 128
times. The next 16 MB (`base + $1000000`) is pass-through memory: Grand
Central decodes the 128 KB at the bottom of Bandit 1's. Chaos claims no I/O
window. The two 256 MB PCI memory spaces are decode windows: an access
reaches whichever seated device's BAR decodes it
([bandit.md](../../../reference/machines/tnt/bandit.md) §3.4).

### 3.2 Unclaimed addresses

An access no device decodes takes a recoverable transfer error, the same
treatment BART gives NuBus on PDM.

### 3.3 The endian bit

Mode-select byte 0 bit 0 is set at power-on (straight byte lanes, every
Macintosh OS) and cleared by the firmware when it enters a little-endian
client. While it is clear the bridge reverses its eight byte lanes for
everything it forwards — the Grand Central island, the PCI memory and I/O
windows, bus-master DMA to host memory (the bus reads the lane state through
`bandit_lane_source`, `pci_bus_set_lane_source`) — and for its own config
ports. A
reversed 32-bit access reads and writes the little-endian config dword as
it is. With the 604's little-endian address munge, the reversal lets a
little-endian client (Windows NT on the 2.26NT firmware) reach every
PCI-side device with plain loads and stores
([bandit.md](../../../reference/machines/tnt/bandit.md) §2.6, §3.5).

### 3.4 Who claims `$90000000`

`$90000000` is Bandit 2's 256 MB on the 9500 and Chaos's VCI window on the
7500/8500; a real 9500 has no Chaos. The model's 9500 carries Chaos only as
the host of a stand-in display (§3.3 of [tnt.md](tnt.md)), so
`tnt_bandit_claim_memory` decides by what seated: with a device on the VCI
bus, Chaos keeps the window; with the bus empty, Bandit 2 takes it. The
`$48` address-select register follows by construction, because a bridge
advertises a range only if it claimed it, and an OS derives the bridge's
ranges from `$48`.

On the Network Servers (`TNT_BOARD_SHINER`) the function also claims each
Bandit's pass-through window for PCI memory, where Open Firmware assigns
the built-in devices' BARs (the two 53C825As at `$F31xxxxx`, a slot-6 card
at `$F51xxxxx`). The Macintosh boards leave that space unclaimed: no
Macintosh ROM row has shown a need for it.

## 4. Object-model / shell surface

`machine.board.pci_bridge[n]` and `machine.board.display_bridge` are the
bridges; their buses' slots and soldered functions are their children
(`pci_bridge[0].gc`, `pci_bridge[0].scsi[n]` on the Network Servers,
`display_bridge.display`).

## 5. Checkpointing

Each bridge object (`tnt.c`) saves its config address latch, its
mode-select register and, for a Bandit, its own PCI header; the seated
devices save their own blocks.

## 6. Testing

`tnt-pci-slots` and `ans-pci-slots` (the slot topology and the raw
config-cycle identities), `tnt-pci-scsi-card` (a card behind Bandit 1),
`ans-nt-installed-boot` and `ans-nt-stock-boot` (the little-endian path).

## 7. Known debts

- Bandit 2's error line (Grand Central 26 on the 9500, `Error_Int` on the
  Network Servers) is never raised: no bus timeout is modelled.

## 8. See also

- [tnt.md](tnt.md) — the family and the slot topology
- [grand_central.md](grand_central.md) — the device behind Bandit 1's pass-through window
- [core/peripherals/pci.md](../../core/peripherals/pci.md) — the generic bus
