# PCI expansion ROMs (PROMs)

The PCI expansion-ROM module is `src/core/memory/prom.{c,h}`: it identifies
card ROM files by content, picks one for each PCI card, and hands it to the
card model. The ROM format itself is specified in
[expansion-rom.md](../../../reference/hardware/pci/expansion-rom.md).

## 1. Responsibilities & design

A PCI expansion ROM is the firmware a card carries on board: a `$55AA`
signature, a PCI Data Structure describing the image, and — on a Macintosh
card — an IEEE 1275 **FCode** program that Open Firmware executes at probe
time to build the card's device-tree node, plus usually a PowerPC **ndrv**
published as `driver,AAPL,MacOS,PowerPC` so Mac OS can drive the card with
nothing installed from disk.

The emulator does not interpret any of it. The card's ROM is served to the
guest through the expansion-ROM BAR at config `$30`, and the **guest's own
firmware** runs it. That is the whole point of the FCode path: what the
device tree says about a card is what the card said about itself.

### 1.1 Why this is a sibling of `vrom.c`, not a generalisation of it

Both modules answer the same question — "which file provides this card?" —
with the same architecture: **a path is a HANDLE, not a fact.** Core may
open a path it was handed and identify the bytes; it never fabricates a
path and never interprets a filename. The platform, which owns the
filesystem, enumerates candidates and *offers* them; core identifies each
by content and matches among the offers.

What they do not share is everything else. A vROM is identified by a NuBus
Format-Block CRC in its **trailing** bytes and comes in two fixed sizes. A
PROM is identified from a PCI Data Structure near its **head**, comes in the
eight power-of-two sizes from 2 KB to 256 KB, and has to tell an Open Firmware image apart from an x86 VGA
BIOS. The validation gates, the size classes and the identity spans
genuinely differ, so they are written out twice rather than parameterised
into one thing that serves neither well.

## 2. Key types & files

| File | Holds |
|---|---|
| `src/core/memory/prom.c`, `prom.h` | `prom_id_t`, identity (`prom_identify_card`, `prom_identify_detail`), the offers (`prom_offer`, `prom_offer_dir`, `prom_offer_find`), the pick (`prom_card_resolvable`, `prom_load_card`), the `catalog.proms` node (`prom_init`) |
| `src/core/memory/offer_registry.c` | the offer registry shared with the NuBus declaration ROMs |
| `src/core/memory/vrom.c` | the NuBus sibling (§1.1) |

## 3. Behaviour

### 3.1 Identity

The key is made only of fields the standards define — the same kind of
intrinsic content identity `rom.c` takes from a main ROM's checksum word
and `vrom.c` from the Format-Block CRC. No emulator-invented hash, and no
filename ever enters the comparison:

- the PCI Data Structure's **vendor and device ids** say which card the ROM
  is for;
- the IEEE 1275 **FCode header's own checksum** (the 16-bit sum of the
  program bytes after the 8-byte header, §6.2.2.4) says which programming
  of that card's ROM it is. The two catalogued Mach64 GX dumps share the
  card (`1002`/`4758`) and even the PCIR code revision (0); only the FCode
  checksum tells them apart.

Written `vvvv-dddd-cccc` (lowercase hex), e.g. `1002-4758-c6e8`. The
checksum is also a self-check: `intact` reports whether it verifies, and a
dump whose identity is catalogued but whose program does not verify is
reported as damaged and never recognised.

### 3.2 The gates

All of these must pass before the identity is trusted. An unrecognised blob is
**dropped with a log**, never guessed at:

1. the file is a power of two, 2 KB … 256 KB (a plausible chip);
2. bytes `$00-$01` are `55 AA`;
3. the little-endian halfword at `$18` points inside the image at a `PCIR`
   signature;
4. the PCI Data Structure's **code type is `$01`** (Open Firmware);
5. the byte at the FCode offset is a `start0`/`start1`/`start2`/`start4`
   token (`$F0`–`$F3`), and the program length its header declares lies
   inside the image;
6. the identity matches a `PROM_CATALOG` row, and the FCode checksum
   verifies.

Gate 4 is reported separately from "this is not a ROM", because a code-type-0
x86 option ROM is the **predictable user error** — "I flashed the ROM off a
PC Mach64" — and deserves to be told what it actually has:

```
prom.identify → { "recognised": false,
                  "reason": "an expansion ROM, but its code type is not Open
                             Firmware (a PC/x86 option ROM cannot drive a
                             Macintosh card)", ... }
```

A structurally valid Open Firmware ROM that simply is not catalogued reports
its vendor/device ids and its identity, so a future catalog row (or the user)
can identify it.

### 3.3 The catalog

One row per known programming: the identity (vendor, device, FCode checksum),
the **pci card-kind id** the blob provides, and a `preferred` bit picking the
default where a card has several dumps. Adding a card ROM is one row.

```c
{0x1002, 0x4758, 0xC6E8, "mach64_gx", true },  // 113-32900-104 (and -004)
{0x1002, 0x4758, 0xD71A, "mach64_gx", false},  // 113-32900-101
{0x1002, 0x5245, 0xBBB8, "rage128",   true },  // Xclaim VR 128, 113-57406-108
{0x1002, 0x5245, 0x7935, "rage128",   false},  // Nexus 128, 113-57502-103
```

### 3.4 Recognised and refused

A second, smaller table names genuine Macintosh Open Firmware ROMs for a card
close enough to a modelled one to be mistaken for it, but whose silicon no
card kind emulates. Such a ROM is **not** recognised, is never offered and is
never loaded — and its `reason` says what it is rather than "no catalog row
claims it", because seating it on the wrong model would boot far enough to
mislead:

| Identity | What it is |
|---|---|
| `1002-5046-8b43` | ATI Rage 128 Pro AGP ROM, 113-63001-110 (FCode 1.70) |
| `1002-5046-4f8a` | ATI Rage 128 Pro AGP ROM, 113-72701-136 |

Only an intact program is named: a refused ROM whose checksum fails is just
an unknown one.

### 3.5 Pick order

`prom_offer_find()` yields candidates in this order, all content-based:

1. catalog rows carrying `preferred`;
2. the remaining catalog rows, in order.

A slot whose boot-document entry names a file (`slots="N=card,rom=<file>"`,
or `machine.boot prom=` for every slot whose card the file provides) takes
that file instead; `prom_load_card(card_id, rom, ...)` is handed it.

### 3.6 Serving the ROM to the guest

A card factory calls `prom_load_card()`, hangs the buffer on
`pci_device_t.rom` / `.rom_size`, declares `rom_size` in its
`pci_config_decl_t`, and registers a backing on `PCI_ROM_BAR_INDEX`:

```c
pci_bar_backing_iface(dev, PCI_ROM_BAR_INDEX, &priv->rom_if, priv);
```

`config_space.c` already gates the ROM BAR on both its own enable bit and
`PCI_CMD_MEM_SPACE`, and `pci_device_regions_changed()` maps it wherever the
firmware assigns it. The declared `rom_size` is the **physical chip size**,
which also covers a shorter declared image; reads past the image return
`$FF`.

See §4 for checkpointing.

### 3.7 Boot validation

A card kind that sets `requires_prom` and is **explicitly picked** by the
user fails the boot when nothing resolves, before the running machine is
touched:

```
machine.boot: card 'mach64_gx' (PCI slot 1) needs a PCI expansion ROM but no
offered .prom file provides it
```

The asymmetry is deliberate and mirrors the vROM rule: only *explicit*
picks fail. A slot resolving its own declared default degrades to an empty
slot with a log, so a machine whose default card has no ROM offered still
boots.

### 3.8 Where the files come from

* **headless** — `offer_sibling_card_roms()` enumerates the directory of
  the ROM file it was given and offers every `*.vrom` and `*.prom`. A test script's
  `rom = vars.ROM` therefore makes the card ROMs discoverable with no path
  knowledge anywhere in core.
* **web2** — `/opfs/images/prom/` is created at startup beside the other
  media stores, and every file already in it is offered then, exactly as
  the vROM store is: without that pass a `.prom` that persisted in an
  earlier session is invisible after a reload and its card looks
  uninstallable. A dropped file is probed against the media types in order
  (`rom`, `vrom`, `prom`, `fd`, `cdrom`, `hd`; `app/web2/src/bus/upload.ts`),
  stored under `/opfs/images/prom/` named by its identity, and offered through
  `prom.offer(path)` — the same hook `vrom.offer` provides, so a file
  uploaded mid-session is visible to the next boot without a reload.  vROM
  and PROM cannot claim each other's files even though both are commonly
  32 KB: a vROM is keyed on a Format-Block CRC in its trailing bytes, a
  PROM on a PCI Data Structure near its head.

  The New Machine dialog's Display picker unions the machine's built-in
  video, its NuBus video cards, and every **display-class PCI card** whose
  expansion ROM is present; picking one sends `pci_card=` and `prom=` in
  the boot document.  A machine with no built-in video and no NuBus video
  slots — the Power Macintosh 9500 is the first — says so explicitly
  ("requires a display card in a PCI slot") when no `.prom` has been
  uploaded, rather than offering an empty picker.

Fixtures live in `gs-test-data`'s flat `roms/` directory, e.g.
`mach64-gx-104-437584e0.prom`. The names are labels only: what a file is
comes from `prom.identify`, and the `rom-catalog` integration row checks
that every file there is recognised. ROMs kept *because* they must be
refused (the two Rage 128 Pro ROMs, the PC Rage 128 GL VGA BIOS) live in
`roms/refused/`, outside that walk; the `rage128-prom` row checks each is
refused with its own reason.

## 4. Object-model / shell surface

`catalog.proms` (beside `catalog.vroms`):

| Member | Meaning |
|---|---|
| `offer(path)` | register a candidate; `true` iff recognised |
| `identify(path)` | `{recognised, card_id?, compatible?, vendor_id?, device_id?, id?, intact?, size, reason?}` |

## 5. Checkpointing

A ROM image is not part of the card's block. The checkpoint carries each
card's ROM as an embedded file under its content id
(`rom-<size>-<crc64>`, the seat's `rom_content`), and a load serves the card
from that copy, so a checkpoint opens on a host that has never offered the
ROM ([checkpointing.md](../checkpointing.md)); `checkpoint-card-roms`
checks it.

## 6. Testing

The `rom-catalog` integration row checks that every file in `gs-test-data`'s
`roms/` directory is recognised; the `rage128-prom` row checks that each ROM
in `roms/refused/` is refused with its own reason.

## 7. Known debts

None recorded.

## 8. See also

- [expansion-rom.md](../../../reference/hardware/pci/expansion-rom.md) — the
  expansion-ROM format and how Open Firmware probes it.
- [pci.md](../peripherals/pci.md) — the bus, the config header, region backing.
- [pci.md](../../../reference/hardware/pci/pci.md) — the PCI bus's hardware
  reference page; the cards' reference pages live in
  [cards/](../../../reference/hardware/pci/cards/) (e.g.
  [mach64.md](../../../reference/hardware/pci/cards/mach64.md), whose Apple
  Accelerated PCI Graphics Card ROM is the catalog's `mach64_gx`).
- [declaration-rom.md](../../../reference/hardware/nubus/declaration-rom.md) —
  the NuBus declaration-ROM sibling.
- `scripts/fcode/detok.py` — detokenizes an FCode image, so what a card's ROM
  *does* can be read before its device model is written
