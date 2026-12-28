# CPU and card ROMs: identity and provisioning

ROM identity and provisioning are `src/core/memory/rom.c` (CPU ROM identity
and loading), `rom_table.c` (the table of known ROMs), `vrom.c` (NuBus
declaration ROMs), `prom.c` (PCI expansion ROMs, [prom.md](prom.md)) and
`offer_registry.c` (the card-ROM offer registry). The ROM layouts and
checksums are [mac-rom.md](../../../reference/formats/mac-rom.md).

## 1. Responsibilities & design

A ROM is identified by content, never by name: by the checksum fields it
carries. The machine profiles say which models a ROM boots, and the caller
picks the model; the machine straps that tell models apart are driven by the
machine code (`src/machines/glue/iix.c`, `iicx.c`, `se30.c` for the
IIx/IIcx/SE/30 ROM).

## 2. Key types & files

| File | Holds |
|---|---|
| `src/core/memory/rom.c`, `rom.h` | CPU ROM identity and loading, the `rom` object |
| `src/core/memory/rom_table.c` | the table of known ROMs |
| `src/core/memory/vrom.c` | NuBus declaration-ROM identity, `catalog.vroms` |
| `src/core/memory/prom.c` | PCI expansion ROMs ([prom.md](prom.md)) |
| `src/core/memory/offer_registry.c` | the card-ROM offer registry |

## 3. Behaviour

This section describes how the emulator obtains the ROMs it runs: the CPU
ROM, NuBus declaration ROMs (vROMs), and PCI expansion ROMs (PROMs). One
rule covers all three. **A path is a handle, not a fact.** Core opens a
path it was given and identifies the bytes; it never builds a path of its
own and never reads meaning into a filename. The platform owns the
filesystem and decides which files core sees.

### 3.1 Identity is content

| Kind | Identity | Gates before the identity is trusted | Catalog |
|---|---|---|---|
| CPU ROM | The ROM's own **stored checksum field(s)**, read verbatim (§3.1.1) | None beyond reading the file. The self-check (`intact`) is reported, and gates naming: a damaged dump keeps its id but is never stored by it (`rom_identify_data`, `src/core/memory/rom.c`) | `rom_table` (`src/core/memory/rom_table.c`): id → family name, size, per-row exceptions; the compatible models are the profiles that name the id (`hw_profile_t.roms`) |
| vROM (NuBus declaration ROM) | The Format Block **CRC**, read from the last 12 bytes of the chip image ([declaration-rom.md §2](../../../reference/hardware/nubus/declaration-rom.md)) | Size 32 KB or 64 KB, and the `$5A932BC7` TestPattern (`vrom_identify_core`, `src/core/memory/vrom.c`) | `VROM_CATALOG` (`vrom.c`): CRC → card-kind id, plus a `preferred` bit |
| PROM (PCI expansion ROM) | The **PCIR vendor and device ids plus the FCode header's own checksum**, `vvvv-dddd-cccc` | Power-of-two size between 2 KB and 256 KB, `$55AA`, a `PCIR` structure, Open Firmware code type, an FCode start token and in-image program length; recognised only when the FCode checksum verifies ([prom.md](prom.md#32-the-gates)) | `PROM_CATALOG` (`src/core/memory/prom.c`): identity → card-kind id, plus `preferred` |

A CPU ROM does not choose the machine. The Universal ROM, for example,
lists `se30`, `iicx` and `iix`, so the caller names the model and the ROM
only has to be compatible with it (`rom.c`, file header).

#### 3.1.1 The CPU ROM id and self-check

Every family the emulator knows carries its own checksum. The id is those
stored field(s) as lowercase hex; `intact` is the same checksum recomputed
over the bytes (`identity_eval`, `rom.c`). The kind is a content rule, so
an unknown ROM gets an id and a verdict too:

| Kind | Rule | `id` | Self-check |
|---|---|---|---|
| `lisa` | 16 KB, first longword `$00000480` (the reset SSP) | the check word at `$3FFE`: `3f7b` | the boot ROM's own first diagnostic: add each word from `$0000` and rotate left one bit, up to `$3FFE`, then add the check word; an intact ROM leaves zero (Lisa Boot ROM source, rev 2H, `ROMTST`) |
| `ppc` | exactly 4 MiB | the header sum at `$00`, a dash, the ConfigInfo 64-bit sum: `9feb69b3-dedc602cfc3b9221` | the header sum over `[4, $300000)` (the 68k half) **and** the 64-bit sum of big-endian doublewords over the whole image except the 40-byte ConfigInfo record |
| `mac68k` | anything else with an even size of at least 8 bytes | the header sum at `$00`: `4d1f8172` | the header sum over `[4, size)` ([mac-rom.md](../../../reference/formats/mac-rom.md) §3) |

The Old World PowerPC ROMs keep, at `$300000 + BE32[$300080]`, a 40-byte
record: eight 32-bit byte-lane sums followed by a 64-bit sum, both over the
entire image. No published Apple document describes it. The header sum covers only the 68k half, so it cannot
tell apart two ROMs whose first 3 MiB agree — three Apple Network Server
ROMs share `962F6C13`, and the ANS 2.26B6 ROM shares `9630C68B` with the
Power Macintosh 9500 v2 ROM — nor see damage in the last megabyte. The
64-bit part of the id does both. When it fails, the reason names the byte
lanes whose recomputed sum differs, which narrows a bad dump to a chip.

Why a *stored* label and not a computed one: a dump either passes its
self-check, and then the recomputed sums equal the stored fields by
definition, or it fails, and then nothing is ever named by its id (the
browser refuses it). Under that gate the two schemes agree on everything
that is stored, and the stored label keeps the one thing a damaged dump
still knows — which ROM it was meant to be — so the refusal can say so.

Two known ROMs need a per-row exception, applied only when the id matches
their row: the Classic, whose header sum stops at 256 KB where its built-in
ROM disk starts (`checksum_span`), and the Bandai Pippin ROMs, whose
ConfigInfo sums cover some other range (`ROM_F_NO_SUM64`: only the 68k half
is verified).

#### 3.1.2 The ROM table

`rom_table.c` lists every CPU ROM the emulator knows about — about 135,
from images verified here, a published list of ROM checksum fields, and
published checksum values alone — with its name, size and checksum
exceptions. Which models a ROM boots is the machine profiles' data: each
profile names the ROMs it boots by content id (`hw_profile_t.roms`), with
its rank among each ROM's models, and `rom_models` (`rom.c`) collects the
profiles that name a ROM, by rank. Rank 0 is the model a caller that names
none gets. A ROM no profile names is a real ROM for a machine that is not
emulated: `rom.identify` reports it `recognised` but not `supported`,
`machine.boot` and headless refuse it by name, and the browser refuses the
upload by name. Adding a machine model means listing its ROMs in its
profile; `rom_table.c` changes only for a ROM it does not have yet. At
start `rom_models_check` checks the profiles' claims: every id is a row of
the model's ROM size, each ROM's ranks run 0, 1, 2, … without a repeat,
and two ROMs of one model carry distinct variant labels. The supported
ROMs (the first model is the default the browser offers):

| Id | ROM | Compatible models |
|---|---|---|
| `28ba4e50` | Macintosh-512k ROM | `mac512k`, `mac128k` |
| `28ba61ce` | Macintosh-128k ROM | `mac128k`, `mac512k` |
| `4d1eeae1`, `4d1eeee1`, `4d1f8172` | Macintosh Plus (Rev 2, Lonely Heifers); Macintosh Plus (Rev 1, Lonely Hearts); Macintosh Plus (Rev 3, Loud Harmonicas) | `plus`, `mac512ke` |
| `97221136` | Universal IIx/IIcx/SE/30 ROM | `se30`, `iicx`, `iix`, `maciifdhd` |
| `9779d2c4`, `97851db6` | MacII (800k v2) ROM; MacII (800k v1) ROM | `macii`, `macii_pmmu` |
| `b2e362a8` | Mac SE ROM | `se` |
| `b306e171` | Mac SE FDHD ROM | `sefdhd` |
| `3193670e` | Classic II ROM | `classicii` |
| `350eacf0` | Mac LC ROM | `lc` |
| `35c28f5f` | Mac LCII ROM | `lcii` |
| `368cadfe` | Macintosh IIci ROM | `iici` |
| `36b7fb6c` | Macintosh IIsi ROM | `iisi` |
| `4147dd77` | Macintosh IIfx ROM | `iifx` |
| `a49f9914` | Macintosh Classic ROM | `classic` |
| `3dc27823` | Quadra 950 ROM | `q950` |
| `420dbff3` | Quadra 700/900 ROM | `q700`, `q900` |
| `ec904829`, `ecbbc41c` | LCIII (older) ROM; Mac LCIII ROM | `lciii`, `lciiip` |
| `ecd99dc0` | Color Classic ROM | `colorclassic` |
| `ede66cbd` | Color Classic II & LC 550 & Performa 275,550,560 & Macintosh TV ROM | `lc550`, `colorclassicii`, `lc520` |
| `f1a6f343` | Centris 610,650 ROM | `c650`, `c610`, `q800`, `q610`, `q650` |
| `f1acad13` | Quadra 610,650,800 ROM | `q800`, `q650`, `q610`, `c650`, `c610` |
| `ff7439ee` | Quadra 605 ROM | `q605`, `lc475`, `lc575` |
| `5bf10fd1` | Quadra 840AV/660AV ROM | `q840av`, `q660av` |
| `49b2be8f-5f2aeeb25507b2cb`, `962f6c13-50348b3d0126096b`, `962f6c13-c60da96de537f08a`, `962f6c13-d540b3dd5bcf9caa`, `9630c68b-a71fb907dd180b8a` | Apple Network Server 500/700 ROM (2.0 prototype, Mac OS); Apple Network Server 500/700 ROM (Open Firmware 2.26NT, Windows NT); Apple Network Server 500/700 ROM (Open Firmware 1.1.20.1); Apple Network Server 500/700 ROM (Open Firmware 1.1.22); Apple Network Server 500/700 ROM (Open Firmware 2.26B6) | `ans500`, `ans700` |
| `78f57389-7b8375af2e19914d`, `79d68d63-32d284c61fd4f342` | Power Macintosh G3 ROM (Rev C, 077D.45F2, Open Firmware 2.4); Power Macintosh G3 ROM (Rev A, 077D.40F2, Open Firmware 2.0f1) | `pmg3dt`, `pmg3mt` |
| `960e4be9-949c2c56d07516b7` | Power Mac 7300 & 7600 & 8600 & 9600 (v1) ROM | `pm7300`, `pm7600`, `pm8600`, `pm9600` |
| `960fc647-013bb98cd4ad16c4` | Power Mac 8600 & 9600 (v2) ROM | `pm8600`, `pm9600` |
| `9630c68b-4db4a42fea3b53b3`, `96cd923d-c241cd82bf90797a` | Power Macintosh 7500/8500/9500 ROM (v2); Power Macintosh 7500/8500/9500 ROM (v1) | `pm7500`, `pm8500`, `pm9500`, `pm7600`, `pm7200` |
| `9b037f6f-d20052bd25d88bd6` | Workgroup Server 9150-120 ROM | `wgs9150_120` |
| `9b7a3aad-ed510ac937721e25` | Power Macintosh 7100 ROM (newer, Boot PDM 601 1.1) | `pm7100` |
| `9c7c98f7-e9220fe5992ffdf2` | Workgroup Server 9150-80 ROM | `wgs9150` |
| `9feb69b3-dedc602cfc3b9221` | Power Macintosh 6100/7100/8100 ROM | `pm6100`, `pm7100`, `pm8100` |
| `3f7b` | Apple Lisa 2 Boot ROM (rev H) | `lisa` |
| `d905` | Macintosh XL Boot ROM ("3A") | `macxl` |

The production Network Server ROM carries the same version fields as the
9500 v2 ROM, so a ROM is never identified by its version: only the full
id tells these apart.

A vROM that is not an Apple dump can still be recognised structurally: an
image produced by one of the emulator's own generic cards is identified by
its `granny-smith` VendorId and BoardId (`vrom_identify_image`, `vrom.c`). The generic
kinds generate their declaration ROM when the card is built, and they never
consult the registry ([nubus_generic_vrom.md](../peripherals/nubus_generic_vrom.md)).

The identify surfaces answer from content alone. Each returns `VK_ERROR` for
an unreadable path and `recognised: false` for a file that does not
identify:

| Method | Answer |
|---|---|
| `machine.rom.identify(path)` | `{recognised, supported, compatible, name, variant, size, kind, id, intact, reason}` (`rom_method_identify`, `rom.c`). `variant` is the table's short label that tells this ROM apart from other known ROMs booting the same model ("Win NT"), empty when no other known ROM shares a model with it. An unrecognised file still reports `kind`, `id`, `intact` and `reason`; `reason` is empty when intact and otherwise names what does not verify ("PowerPC section does not verify (byte lanes 2)") |
| `catalog.vroms.identify(path)` | `{recognised, card_id?, compatible?, size, crc}`, with `crc` as `0x` plus 8 lowercase hex digits (`vrom_method_identify`, `vrom.c`) |
| `catalog.proms.identify(path)` | `{recognised, card_id?, compatible?, vendor_id?, device_id?, id?, intact?, size, reason?}` (`prom.c`, `prom_method_identify`); `id` is `vvvv-dddd-cccc`: the PCIR vendor and device ids and the FCode header's own checksum, which `intact` says verifies |

### 3.2 What `rom=` resolves

`machine.boot rom=` takes a **filesystem path**. Nothing searches for it
or looks it up in a registry. A relative path resolves against the
process's working directory. The ROM is a construction argument: before
the running machine is touched, the file — or, in the two-chip Lisa form
(`rom2=`), the two chips interleaved — is read and must identify through
`rom_table`, must boot at least one emulated model, must be one of the
ROMs the requested model's profile names, and must be exactly the model's ROM size;
anything else rejects the boot (`boot_rom_read`, `src/machines/machine.c`).
The machine's description names the ROM by its content (`rom-<size>-<crc64>`,
with the file as a hint); the bytes travel beside it
(`machine_resources_t.rom`), `memory_map_init` creates
the ROM region filled, and the CPU starts from its reset vector by the
same path every reset takes. A damaged ROM (not `intact`) still boots,
with a warning naming the part that does not verify: research on damaged
or hand-edited images is a legitimate headless use. The path and the id
are `machine.rom.path` and `machine.rom.id`.

A running machine's ROM is never swapped: a different ROM is a new
`machine.boot`.

`machine.rom.id`, `machine.rom.intact` and `machine.rom.name` describe the
loaded ROM by running the same identification over the ROM region, so
`rom.id` always equals what `rom.identify` said about the file.

The Lisa two-chip loader (`rom_load_lisa_pair`) picks the high/low chip
orientation whose interleave passes the boot ROM's own self-check; the check
covers both chips, so a swapped pair never passes it.

### 3.3 Card ROMs: the offer registry

Declaration ROMs and expansion ROMs are not named in the boot document by
default. The platform **offers** candidate files, and a card factory asks
for the ROM of its card kind unless its slot names one. The registry (`src/core/memory/offer_registry.c`)
has two instances, `vrom.c` and `prom.c`, with the same behaviour:

- **Registration by content.** `offer_registry_add` runs the kind's
  identifier. A file that is not recognised is dropped with a log, since
  strays are expected when a whole directory is offered. The registry
  keeps one entry per content id, and offering the same bytes again
  refreshes the stored path (`offer_registry_add`, `offer_registry.c`).
- **Pick order.** Catalog rows marked `preferred`, then the remaining
  catalog rows in order. No filename ever enters the comparison
  (`offer_registry_find`). A card loader tries the candidates in that order
  and takes the first that lays out cleanly (`declrom_load_vrom_card`,
  `src/core/peripherals/nubus/declrom.c`; `prom_load_card`). A NuBus card
  names its choice: `machine.nubus.slot[N].card.declrom.path` and `.crc`.
- **A slot's own ROM.** A boot document may name the file for a slot:
  `machine.boot slots="9=824gc,rom=<file>"`, or `vrom=`/`prom=` as sugar for
  every slot whose card the file provides. The file is identified and
  checked against the slot's card before teardown, and it is handed to that
  card's constructor as an argument: the loader takes it instead of the
  catalog (`declrom_load_vrom_card(card_id, rom, ...)`,
  `prom_load_card(card_id, rom, ...)`). A boot never writes the registry,
  so a later boot that names no file resolves by catalog order again.
- **Strict resolution.** A card the document names that finds no ROM — its
  slot's file or an offer — fails the boot before teardown
  (`vrom_card_resolvable(card, rom)` / `prom_card_resolvable(card, rom)`,
  checked by `machine_slots_resolve`). A default card degrades to an empty
  slot, and the SE/30's onboard video synthesises a fallback ROM
  (`src/machines/glue/builtin_se30_video.c`). See
  [object-model.md, Boot arguments](../object/object-model.md#36-boot-arguments).
- **Lifetime.** The registries are process-global. Offers survive
  `machine.boot`, `machine.restart` and `checkpoint.load`, and live for the
  process. The card ROMs themselves are not checkpointed; on restore each
  slot's is resolved again from the record's slot entry (its named file) or
  the registry (`system_checkpoint_load`).
- **Hooks.** `catalog.vroms.offer(path)` and `catalog.proms.offer(path)`
  register one file and return `true` only if it was recognised.

### 3.4 Where the files come from

| | Headless (`src/platform/headless/headless_main.c`) | Browser (`app/web2`, `src/platform/wasm/em_main.c`) |
|---|---|---|
| CPU ROM | The `rom=` argument on the command line, which must identify. `model=` picks among the compatible models and otherwise defaults to the first (`headless_main.c`). A script names further ROMs by path in its own `machine.boot rom=`. The integration runner exports the startup path as `$ROM` (`scripts/run-integration-test.sh`). | Stored in OPFS as `/opfs/images/rom/<id>`, named by the content id `rom.identify` reports, and only when the ROM is `intact` and `supported`: a damaged dump or a ROM of an unemulated machine is refused with a message saying which (`app/web2/src/lib/media.ts`, the `rom` descriptor). The configuration dialog lists that directory and identifies each file, offering one Machine Model entry per model/ROM pair, labelled "<model> (<variant>)" whenever the ROM has a `variant` (that is, whenever other known ROMs boot the same model, stored or not). A dropped ROM boots its first compatible model if no machine is running (`maybeBootFromRom`, `app/web2/src/bus/upload.ts`). A URL `?rom=` is fetched, stored, and booted, using the URL's `model=` when it is compatible (`app/web2/src/bus/urlMedia.ts`). |
| vROM | Before the startup boot, every `*.vrom` in the directory of the command-line ROM is offered (`offer_sibling_card_roms`, `headless_main.c`), and `machine_boot_apply` repeats the walk for the directory of every ROM a script boots, through `platform_offer_sibling_card_roms` (platform.h; the browser's implementation is a no-op). | Every file in `/opfs/images/vrom/` is offered at startup, whatever its name (`vrom_offer_dir`, `em_main.c`). An upload is stored as `<crc>`, 8 lowercase hex digits (`media.ts`), and offered at once through `catalog.vroms.offer` (`upload.ts`). |
| PROM | The same offer pass for `*.prom` (`headless_main.c`). | The same, from `/opfs/images/prom/` (`prom_offer_dir`, `em_main.c`; `upload.ts`). |

In the browser, a dropped file is classified by trying the
identifiers in the order `rom`, `vrom`, `prom`, `fd`, `cdrom`, `hd` (`upload.ts`, `probeStaged`).
A descriptor that recognises the file but refuses it (`reject`) ends the
probe with that message, so a refused ROM is never stored as a disk image.
vROM and PROM cannot claim each other's files, because they identify from
opposite ends of the image.

### 3.5 Test-data filenames

The ROM fixtures in `tests/data/roms` (a copy of `gs-test-data`; see
[TEST_DATA.md](../../../guide/TEST_DATA.md)) have readable names such as
`iix-iicx-se30-97221136.rom`, but the names are labels for the people who
write `TEST_ROM :=`: nothing parses them and nothing checks them against a
grammar. What a file is comes from the identify surfaces alone. The
`tests/integration/rom-catalog` row checks that every file there is
recognised, and every CPU ROM intact (one no model uses yet is listed as
not yet emulated); `scripts/rom-manifest.sh`
and `scripts/test-matrix.py` ask `gs-headless` rather than reading
filenames. Only the browser store gives a ROM a canonical name, its id.

## 4. Object-model / shell surface

`machine.rom` has the attributes `path`, `loaded`, `id`, `intact`, `size`
and `name`, and two methods: `identify(path)` (§4.1) and `save(path)`,
which writes the running ROM's bytes as the machine holds them, so the
page can store the ROM a checkpoint opened from a file carried.

### 4.1 Checking a dump

`machine.rom.identify(path)` answers for any file, with or without a
machine: its `kind`, its `id` (the stored checksum field(s): [mac-rom.md](../../../reference/formats/mac-rom.md) §3, [mac-rom.md](../../../reference/formats/mac-rom.md) §4, [mac-rom.md](../../../reference/formats/mac-rom.md) §5),
whether its own checksum verifies (`intact`, with a `reason` naming the
part that does not), and — when the ROM is known — its name and the models
it boots. From the command line, with a two-line Lua script file:

```
$ cat identify.lua
print(gs.str(machine.rom.identify("/path/to/dump.rom")))
quit()
$ build/headless/gs-headless rom=<any bootable ROM> --no-prompt script=identify.lua
```

A verifying checksum does not prove the bytes are in the right order ([mac-rom.md](../../../reference/formats/mac-rom.md) §3),
and a checksum is not a unique fingerprint of a file — two dumps can differ
where a checksum does not look ([mac-rom.md](../../../reference/formats/mac-rom.md) §4). What makes a ROM a *known* ROM is its
id matching a row of the ROM table, whose rows come from dumps verified
here and from published checksum lists.

## 5. Checkpointing

The CPU ROM is named by its path when that path persists and still holds
the same ROM; otherwise the checkpoint carries it, under its content id.
Card ROMs are always carried. A load that needs a ROM neither carried nor
at its path fails and says which ROM it needs. The rules and the
same-file check are in [checkpointing.md](../checkpointing.md).

## 6. Testing

- `tests/unit/suites/rom` and `declrom` check identity and the ROM table.
- `rom-catalog`, `rom-identify`, `rom-siblings`, `rom-from-archive` and
  `vrom-identify` run identity and provisioning on the test data;
  `checkpoint-rom-identity`, `checkpoint-portable-rom` and
  `checkpoint-card-roms` the checkpoint side.

## 7. Known debts

None recorded.

## 8. See also

- [mac-rom.md](../../../reference/formats/mac-rom.md) — layouts and checksums.
- [prom.md](prom.md) — PCI expansion ROMs.
- [declaration-rom.md](../../../reference/hardware/nubus/declaration-rom.md) —
  NuBus declaration ROMs.
