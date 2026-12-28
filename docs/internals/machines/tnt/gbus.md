# The GBUS island and front panel — Network Server board registers

`src/machines/tnt/gbus.c` (with `gbus.h`, the address map and bit tables)
models the Network Servers' devices on Grand Central's Generic Bus: Board
Register 1's server byte (the keyswitch, the hardwired box identifier,
TwoSuppliesH), Board Register 2 (the environmental halfword), the Ethernet
address PROM with the MP doorbell that shares its chip select, and the
timebase-enable register that shares the LCD's. `lcd.c` models the
front-panel LCD on GBUS device 3. The objects are
`machine.board.pci_bridge[0].gc.gbus` (class `ans_gbus`) and `….gc.lcd`
(class `ans_lcd`), built on `TNT_BOARD_SHINER` boards only. Hardware
reference: [ans.md](../../../reference/machines/ans/ans.md).

## 1. Responsibilities & design

Three properties of the island are silent when wrong, so the model states
them once:

- every bit is active low unless its name ends in `H`: a healthy machine
  reads all-ones;
- Board Register 2 is polled and never interrupts, so a static healthy value
  satisfies the ROM and AIX with no event plumbing;
- Board Register 1 is the register the Macintosh boards call BoxID, at the
  same address (`$F301A000`), read byte-wise with little-endian bit
  numbering; byte +1 is the server byte this file supplies.

The LCD comes first in the board's build order because POST reaches it
before memory: it is the machine's only output while POST runs, and the
rows read it.

## 2. Key types & files

| Name | What it is |
|---|---|
| `tnt_gbus_t` | the island: keyswitch, rear key, environmental faults, supply and parity straps |
| `tnt_gbus_dev3_read8/write8` | GBUS device 3: decodes the timebase-enable register and calls the LCD for its two |
| `gbus.h` | the address map and the bit tables of both board registers |
| `lcd.c` | the HD44780-class controller: DDRAM, cursor, the command set POST uses |

## 3. Behaviour/algorithms

### 3.1 Board registers

Board Register 1's server byte reports the front keyswitch in bits 13/14
and TwoSuppliesH. Bit 8 is the factory-test strap and reads high
([tnt.md](tnt.md) §3.4). Board Register 2 reads `~env_faults`: each
environmental fault bit is an object attribute, writable so a row can
inject it, and POST prints Apple's published string for each.

There are two keyswitches. The rear one gates power and the logic-board
drawer and is a power-on precondition (locked); the front three-position
one is what software reads, unlocked by default. Service position makes
Open Firmware's `diag-device` (the floppy's `diags`) the boot path.

### 3.2 The front-panel LCD

A write-only panel behind two registers: 4 lines × 20 columns (DDRAM
addresses `$80`/`$C0`/`$94`/`$D4`), an HD44780 command set (the ROM's
initialisation is `$30 $30 $30 $38 $08 $0C $06 $38 $01`). `text` returns the
four lines as the panel shows them. AIX uses the panel as its progress
display (three-digit codes from Apple's table), so the rows sample it.

### 3.3 The fail-safe button

`reset_button()` is the red button: the Power Monitor's parameter RAM back
to its defaults and a machine reset, NVRAM kept.

## 4. Object-model / shell surface

| Path | Attributes and methods |
|---|---|
| `….gc.gbus` | `keyswitch` (locked, service, unlocked), `rear_key_locked`, `register1`, `register2`, the environmental bits, `two_supplies`, `parity`, `l2_kb`, `bus_hz`, `doorbell`, `reset_button()`, `clear_nvram()` (deprecated alias of `….gc.nvram.clear()`) |
| `….gc.lcd` | `text`, `line(n)`, `cursor`, `on`, `writes`, `commands` |

## 5. Checkpointing

The island saves its keyswitch, fault and strap state; the LCD saves its
DDRAM and cursor.

## 6. Testing

`ans-rom-ladder`: POST's LCD banners on both servers, both keyswitch
defaults, the active-low environmental register, and the absence of every
published POST failure string for the devices the model has. See
[ans500.md](ans500.md) §3 for the rest.

## 7. Known debts

- No environmental event is ever raised by the model itself; faults exist
  only when a row writes them.

## 8. See also

- [ans500.md](ans500.md) — the Network Server boards
- [grand_central.md](grand_central.md), [tnt.md](tnt.md)
