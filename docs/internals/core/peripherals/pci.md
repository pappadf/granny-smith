# PCI

`src/core/peripherals/pci/` is the platform-agnostic PCI substrate: the bus
controller, the generic type-0 configuration header, the card-kind
registry, the slot plan and the slot and card objects. It is the PCI sibling of `nubus/`, and deliberately a separate
module — see "Why not one expansion-bus abstraction" below.

## 1. Responsibilities & design

A machine has one `pci_bus_t` per host bridge, owned by the bridge's object.
A **slot** is an entry `slot[N]` of the bridge that decodes it, and the card
in it is the slot's `card` child, an object of the card's own class, both
declared by the family's `children()` (`pci_emit_slots`) from the seat the
build options give each slot (`pci_plan_slots`). The family creates the
buses, hands each one the decode **windows** its bridge forwards, seats its
own builtin devices, and puts each slot's card on its bridge's bus
(`pci_bus_seat_cards`). A **device** answers config
cycles: registered → the generic header plus whatever quirks its ops
claim; unregistered IDSEL → all-ones, which is the entire "empty slot"
model. A device's **regions** are not geographic the way NuBus slot space
was — the guest's Open Firmware sizes the BARs and assigns them at boot,
and the bus routes an access inside a window to whichever seated device
currently decodes that address. Everything a card *is* must be
discoverable through config cycles: **the guest enumerates, we answer** —
there is no side-channel injection into the device tree, so if the tree is
wrong, the registers are wrong.

### 1.1 The two contracts that must not break

Both are inherited verbatim from the hand-rolled Bandit model this
replaced, and both are what let a guest probe safely:

- **An IDSEL with no device registered reads all-ones and swallows
  writes.** A probe must never hang. `pci_bus_cfg_read` is the whole
  implementation.
- **PCI space no device decodes takes a *recoverable* transfer error**
  (`memory_signal_bus_error` — the BART pattern). Open Firmware, NetBSD's
  `badaddr()` and the Slot Manager all probe under a fault catcher, so a
  fault here is a *probe mechanism*, not an error path.

### 1.2 Why not one expansion-bus abstraction

NuBus and PCI differ in kind, not degree, on the things that matter:
geographic identity vs (bus, device) with addresses from BARs; declaration
ROM at a fixed slot address vs config cycles; fixed regions vs firmware
assignment; 68K driver code in the ROM vs an ndrv inside an FCode image. A
shared `expansion_card_t` base would sprout `if (bus_type == PCI)` in
every shared path. Two small parallel modules beat one abstract one; where
behaviour genuinely is identical — the kind/factory/registry idiom,
checkpoint hooks, display presentation — the *pattern* is copied, which
keeps both readable without coupling them.

## 2. Key types & files

The files are under `src/core/peripherals/pci/`.

| File | What it holds |
|---|---|
| `pci.h` / `pci.c` | bus controller: buses, devices, decode windows, config dispatch, slot table, kind registry, slot plan, interrupts and bus mastering |
| `pci_card.h` | `pci_device_t` / `pci_device_ops_t` / `pci_card_kind_t` — the only header a card driver under `cards/` needs |
| `config_space.h` / `config_space.c` | the generic type-0 header: IDs, class, command/status, BAR latch + sizing, expansion-ROM BAR, interrupt line |
| `pci_class.c` | the slot and card objects the build engine makes (`machine.board.pci_bridge[b].slot[N]` and its `card` on TNT, `machine.board.grackle.slot[N]` on Gossamer) |
| `cards/` | pluggable card drivers: the mach64 family (`mach64gx.c`, the core and the GX card; `mach64_engine.c`, the draw engine; `rgb514.c`, the GX's IBM RGB514 RAMDAC; `ragepro.c`, the 3D Rage Pro personality; `mach64_priv.h` between them); the Rage 128 family (`rage128.c`, `rage128_2d.c`, `rage128_cce.c`, `rage128_raster.c`, `rage128_gpu.c`); `voodoo2.c` with `voodoo2_lfb.c`, `voodoo2_fifo.c`, `voodoo2_display.c` (`voodoo2_priv.h`) and `voodoo2_raster.c` / `voodoo2_gpu.c`; the QuickDraw 3D card (`qd3d.c`, `qd3d_raster.c`); `scripts53c8xx.c` / `sym53c825.c`; `cirrus54m30.c`; the 3D rasterisers' shared `raster_queue.c` (command ring and worker) and `raster_float.h` (defined float conversions); and `gpu_link.c`, the emulator's side of the WebGPU worker transport both GPU-backed cards use (the op ring, the control words, the deadline-bounded waits and the lost-worker path; each card keeps its op encoders and its `on_lost` cleanup). Per-card pages: [`pci/cards/`](pci/cards/) |

Host **bridges** are chipset, so they live with their family
(`machines/tnt/bandit.c`). The core never includes a machine header; the
`core-layering` CI row enforces it.

## 3. Behaviour

### 3.1 Config space

`config_space.c` is one implementation for every device — bridges, builtin
pseudo-devices, and every future card. It assembles reads from the static
`pci_config_decl_t` plus the live latches, and it is where the universal
BAR-sizing idiom works with zero per-device code: a BAR latches whatever
is written and masks on **read-back**, so a `$FFFFFFFF` probe reads back
`~(size-1)` with the BAR's type bits in the low nibble.

Details worth knowing:

- A register the device does not implement reads **zero**. Only absent
  *devices* read all-ones.
- Writes arrive one byte lane at a time — the bridge's data port carries
  the low two offset bits on the port address — so a multi-lane BAR
  assignment decodes at each intermediate base, exactly as hardware does.
- `command_writable` masks what the command register accepts;
  `command_reset` names bits that are **hardwired on**. Control needs the
  latter: the Chaos bus swallows config writes outside its two BAR
  offsets, so software can never set its command register and the device
  must decode unconditionally.
- `ops->cfg_read` / `ops->cfg_write` intercept first and return `true` to
  claim a register — that is where Bandit's `$48`/`$50` and Grand
  Central's all-ones presence live.
- `cap_ptr` is the capabilities pointer `$34` reads back (read-only, low
  two bits zero); the block it points at lives beyond the header and is
  the device's own, answered through `ops->cfg_read`. A device that
  declares one also sets `PCI_STATUS_CAP_LIST` in `status_reset`, as the
  silicon does. The ATI Rage 128 is the first card with one: its FCode
  reads the pointer before anything else, so it must exist and terminate.

### 3.2 Region backing and the overlay question

A device declares **what** backs each BAR; the bus decides **where and
when** it appears (`pci_bar_backing_iface`, and `pci_device_regions_changed`
as the single transition point). This is the region-registration helper
NuBus never had — no card repeats `base + offset` arithmetic against
`cfg->memory_map`.

The backing is the device's own `memory_interface_t`, dispatched by the
owning bridge window, whose decode is cached per page
(`window_resolve_page`), so a handled access finds its device without a
search. It buys correct fault semantics and support for non-linear
apertures — Control's banked VRAM view has a *hole* between its banks that
the sizing probe depends on, which no flat host mapping can express.

#### 3.2.1 Host-backed frame-buffer pages

A frame-buffer aperture adds `pci_bar_backing_host(dev, bar, host_page)`.
The bridge window is a memory claim (`memory_claim`), and its `resolve`
asks, page by page: when one BAR decodes the whole page linearly, the BAR
has a `host_page`, and the bridge's byte lanes are straight, the page is
the host bytes `host_page` returns (`DECODE_HOST`), and the CPU's loads
and stores run on the memory fast path. Every other page stays on the
window's handlers. `host_page` answers only for a page the device shows as
its memory byte for byte, in PCI byte order, in its current mode:

| Card | Host pages | Handler pages, and why |
|---|---|---|
| Control (`tnt/control.c`) | both banks, and the 4 MB linear layout | the hole between the banks (decodes nothing) |
| Mach64 GX | the aperture's VRAM | the register block in its last page; past the fitted VRAM |
| Rage Pro | the big-endian aperture; the little-endian one while `MEM_PIX_WIDTH` swaps nothing | the register blocks; the little-endian view at 16/32 bpp (it swaps within each pixel) |
| Rage 128 | an aperture half whose `CONFIG_CNTL` swap is off | a swapping half; every page while the WebGPU copy must see each access (`r128_vram_access`) |
| Cirrus 54M30 | the fitted DRAM | the legacy window and the BLT registers; all of it while a system-to-screen BLT takes every write as its source |
| Voodoo2 | none | its linear frame buffer converts pixel formats and feeds the pipeline: no aperture byte is a stored byte |

Why lanes matter: Bandit and Grackle reverse the eight byte lanes for a
little-endian client (CPU byte *a* is PCI byte *a* ^ 7, `pci_bus_lane_reverse`).
A host page holds bytes in the CPU's order, so the composition of the lane
map and the card's aperture map must be the identity, byte for byte: with
straight lanes it is exactly the cards' no-swap modes above; with reversed
lanes no card's mode makes it so (none swaps within eight bytes), and every
page stays on the handlers.

What `host_page` answers depends on the header (the BAR, the command
register) and on the card's registers, so it is resolved again whenever
either changes: `pci_device_regions_changed` and a lane change resolve a
window again (only if it mapped a host page since), and the card calls
`pci_bar_host_changed(dev)` when a mode `host_page` reads changes (it
resolves only the device's own host BARs). A host-mapped page is outside
the card's sight, so the frame's dirty rows come from the memory layer's
write watch (`display.h`), and the handler paths report their own stores
(`display_host_written`).

#### 3.2.2 The beam

A slot card's `on_vbl` runs from the machine's VBL (`pci_tick_vbl`), and
its register-visible raster is framed by that same VBL: the bus stamps
each card with the scheduler cycle of its last VBL and the period between
the last two (`pci_device_t.vbl_at`, `vbl_period`, saved with the card's
header as `pci.frame`), and `pci_card_frame_pos` gives the cycles since
then. Each card maps it onto its own timing: the Mach64 and Rage 128
current-line and vertical-blank bits through `display_beam` (the blank
first, from the VBL, then the active lines; the same model as the NuBus
cards' `nubus_card_beam`), the Voodoo2's line count from its vertical sync
and its in-line phase, and the Cirrus 54M30's Input Status 1 from a
640 × 480 raster, display enable going inactive in every line's horizontal
blank as well as the vertical one. A guest that takes the VBL interrupt and
reads the beam finds it at the start of the blank, at any refresh the VBL
keeps. A soldered function the machine names (the G3's built-in Rage Pro,
the TNT's Control) is seated as a slot record too, so the same VBL ticks
it and frames its beam (`tests/integration/g3-ragepro-beam`). A device no
VBL ticks would read a raster that runs freely from cycle zero at the
machine's 60 Hz.

### 3.3 Topology, attachment, and computed fit

The same three-party split NuBus uses:

- **Machines declare topology** — `hw_profile_t.pci_slots`, a
  sentinel-terminated `pci_slot_decl_t[]` naming each socket's bus, IDSEL
  and interrupt line. One pointer feeds both `catalog.profile` and the
  build (`pci_emit_slots`), so the configuration view and the runtime
  cannot drift.
- **Cards declare attachment** — `PCI_ATTACH_PCI` for a real card,
  `PCI_ATTACH_BUILTIN` (the conservative zero default) for a soldered-down
  device only a `BUILTIN` slot entry can name.
- **Compatibility is computed** — `pci_card_fits_socket()`, the one
  predicate shared by the profile encoder and boot validation. Nobody
  enumerates (machine, card) pairs; adding a driver offers it on every
  compatible machine.

`decode ≠ population ≠ fit` is the rule behind that split: what a *bridge*
decodes is chipset truth owned by the family, which *sockets* exist is
topology owned by the profile, and which *cards* fit is computed. Three
parties, three files.

### 3.4 Slot configuration

What each socket seats is the configuration's: the document's `cards`
(`machine.boot config=`, [object-model.md](../object/object-model.md#361-the-configuration-document))
names a card per slot (`pci_1` … by the slot's index) with its options,
and the slot's `connected` display entry says whether the monitor is on
it.  `machine.boot slots=` is the older per-slot grammar the document is
translated into, and `pci_card=` / `pci_option=` / `prom=` are sugar for
the first socket (and, for `prom=`, every slot whose card the file
provides).  A pass-through 3D card (`card_class` `"3d"`, the Voodoo2) takes
the screen while it holds the output, whichever device the monitor is
connected to (`card_slots_display`).
`machine_slots_resolve` validates every entry before the running machine
is touched — the card fits (`pci_card_fits_socket`), the kind accepts each
option (`pci_card_accepts_option`), the entry's monitor is one of the card's
(`card_monitor_check`), the PROM identifies as the card's — and puts the
result in the machine's description. The resolver then settles each slot
(`machine_slots_settle`): `pci_plan_slots` seats each socket from its
entry, else its `default_card`, and a card that runs its own FCode has its
PROM read now (`prom_load_card`); the description's `slots` holds each
definite seat and its card's ROM by content, which the build -- of a boot
as of a restore -- takes as it stands, reading no file.

#### 3.4.1 The monitor

A display card's monitor reaches it one way, as on NuBus: the slot entry's
`monitor` (`slot_opts_t.monitor`), the id of one of the kind's monitor rows
(`pci_card_kind_t.monitors`, `nubus_monitor_t`) or `none`. A row's id is the
`monitor_catalog` id it names, and the row carries what the card's sense
hardware answers: the 3-bit `sense_code`, Apple's 6-bit extended code
(`ext_sense`, derived from the strap when 0 — `card_monitor_ext_sense`) and
whether the monitor answers DDC (`ddc`). A configuration plugs a monitor in
with `displays.<slot>.monitor` (a catalogue id), which `apply_displays` turns
into the card's row and its sense; one check, shared with NuBus
(`card_monitor_check`), refuses a monitor the card does not drive; and the
bus gives every display card a definite monitor before it is built (its
first row when the entry names none). A card reads its row with
`card_monitor_row`. There is no `monitor=` card option.

The built-in video of a PCI machine (Control, the beige G3's Rage Pro, the
Network Server's 54M30) takes its monitors from its kind's rows the same
way (`builtin_video_desc_t.slot_monitors`): the build resolves the
document's monitor to a row (the description's `builtin_monitor`, with
its `builtin_sense`) and the bus copies both into the built-in slot's entry.
A `BUILTIN_FALLBACK` stand-in that seats (the 9500's Control) takes its own
row for the monitor of the card it stands in for.

The bus builds the device (`pci_card_construct`), the way NuBus builds its
cards: a kind declares its vtable (`ops`), its config-header declaration
(`decl`), the size of its private state (`priv_size`) and an `init` hook.
The bus allocates the `pci_device_t` and `priv_size` zeroed bytes of `priv`,
sets `ops`, `decl`, `slot_index` and `bus`, resets the generic header, and
only then calls `init` -- so a card is a whole device while it is built and
can raise its slot interrupt. A failing `init` frees only what it
allocated; the bus drops the device. On teardown the bus frees the `priv`
it allocated (`pci_device_free`), so a card's `teardown` releases only its
own buffers. A kind whose state the bus does not allocate (Control, whose
state is the machine's; the 53C825A, whose engine allocates its own) leaves
`priv_size` 0 and sets `priv` in `init`.

Card-specific views are declared by the kind (`views`, `card_view.h`), and
unadvertised options go through `accepts_option()`, so the generic layer never
learns a card's identity — the two places `nubus.c` had to include card
headers.

Each seated card names its kind (`<slot>.card.id` -- a slot is under the bridge that decodes it --, and
a NuBus slot's on the other bus), and the machine's description carries the
slot entries it seated, which a checkpoint restore -- a build from the saved
description -- builds the slots from. (`machine.restart` builds nothing: the
cards it power-cycles are the ones already seated.)

A power cycle (`system_machine_power_cycle` → `card_slots_power_cycle`, each
slot's `power_cycle` op) runs each device's `power_on`, or, for a device
without one, the bus default over its `vram` hook (`pci_card.h`): reset, zero
the VRAM, blank the raster, so a card does not keep showing the last
session's frame -- the NuBus default's twin.

### 3.5 Interrupts

One line per slot: `/INTA`-`/INTD` are strapped together on these
machines, so there is no swizzle and a multi-function card collapses onto
one line. `pci_assert_irq` / `pci_deassert_irq` drive the slot's `irq`
line (`card_slots.h`), which the family's connect joins to its interrupt
controller (`card_slots_connect_irq`); the family owns delivery and the
bus keeps no aggregate. There is no umbrella edge (unlike NuBus's CA1 pulse) because each slot has its
own source bit in the machine's interrupt controller.

### 3.6 Regions that have no BAR

Parts that predate BAR-based I/O decode at **strapped** addresses instead.
`pci_device_add_fixed_region()` declares one: it answers a PCI address in
`[base, base+span)` whose masked bits equal `match_value`, and hands the
device `pci_addr - base` so the card does its own sub-decode.

The match is a mask/value pair rather than a plain range because the first
such device decodes **sparsely**. A mach64 GX compares only the low bits of
an I/O address against its strapped base and uses the upper bits as a
register select, so it answers 64 scattered dwords out of the 64 KB I/O
space and nothing else; a contiguous claim would have it swallow addresses
it does not drive. For the mach64 that is `match_mask $3FC`, `match_value
$2EC`, `span $10000` — `$3FC`, not `$3FF`, because each selected register
is 32 bits wide and `base+0..base+3` are byte lanes of the same register.
A mask of 0 makes the match vacuous, which is an ordinary contiguous claim.

Fixed regions are gated by the command register's space-enable bit exactly
as BARs are, so a card software has not enabled decodes nothing. The gate
is derived from `cfg.command`, so there is no new checkpointed state.

Faking an I/O BAR instead would be worse, not simpler: a BAR the card's own
`reg` property does not mention is one Open Firmware sizes, finds and
assigns — inventing an address the card does not decode, and consuming I/O
space the card's firmware expects to own outright.

### 3.7 Endianness at a card's edge

The family rule (`TNT_LE32`) is a *TNT* rule. A pluggable card is not a TNT
device: it can be seated in any PCI machine, so it must not reach for a
family macro. A card whose registers are little-endian applies its own swap
at its own edge and says so in its header comment.

The Voodoo2 (`cards/voodoo2.c`) is the second worked example, and the
richer one: on top of the physical little-endian edge sit three
*guest-controlled* swizzle paths — the register file's per-access byte
swizzle (`fbiInit0[3]` enables it, register **address bit 20** selects it,
so a big-endian driver picks swizzled or raw per write by choosing an
aliased address), the LFB's independent write and read swizzle/word-swap
bits whose transform order *reverses* between directions, and the texture
path's own pair in `tLOD`. The model honours the bits rather than
assuming a big-endian host, because Mac Glide drives them from the
application (`grLfbWriteColorSwizzle`).

#### 3.7.1 Bridge byte-lane reversal for a little-endian client

A host bridge can be told to reverse its eight byte lanes so that a CPU
running in little-endian mode sees PCI as byte-address-invariant. The bus
reads the bridge's register through the lane source the bridge gives it
(`pci_bus_set_lane_source`), keeping no copy, and the bridge says when the
register changed (`pci_bus_lane_changed`); a bus master consults
`pci_bus_lane_reverse(bus)`. When it is on, the window dispatch applies the
reversal once, before decode: an N-byte access at window offset `o` reaches
PCI offset `o ^ (8 - N)` with its bytes reversed, so no device model ever
sees anything but plain PCI byte addresses and values. This is the
hardware counterpart to the classic PowerPC little-endian *address munge*
(the CPU XORs an access's low address bits by `8 - size` rather than
reordering bytes); the two cancel, so a little-endian guest reaches every
device behind the bridge with plain loads and stores. Anything that
bypasses the CPU — bus-master DMA, and a family's direct mapping of a
pass-through region — must apply the same `^7` byte reversal itself while
the flag is set, because it never went through the window. The Apple
Network Server's Bandit is the first user: its `$50` mode-select bit 24
drives the flag (`machines/tnt/bandit.c`), and clearing it is how the
2.26NT firmware brings the bridge into agreement with a little-endian
Windows NT client.

### 3.8 Bus mastering

`pci_dma_read` / `pci_dma_write` move bytes between a seated device and
host memory with the device as bus master. Three rules:

- **Gated on `BUS_MASTER_EN`.** A device whose command register has
  `PCI_CMD_MASTER` clear moves nothing: both calls return 0 and a refused
  read leaves the buffer all-ones (a master abort floats high), with a
  log line naming the device — a driver that forgets the bit otherwise
  hangs with no diagnostic. A transfer that works with the bit clear would
  be a fidelity bug.
- **No IOMMU, no CPU MMU.** A PCI address is a guest-physical address on
  these machines (the DBDMA rule). RAM moves through the backing store
  directly; anything else — a device register, unmapped space, a range
  straddling the end of RAM — takes the bus's slow path byte by byte.
  A write resolves each device page once (`memory_write_bytes_slow`) and
  hands the device its bytes in order, exactly as the per-byte path would.
- **The bridge's lane reversal applies** (above): while it is on, PCI byte
  `n` of the transfer is host byte `n ^ 7`.

The calls are synchronous. *Pacing* is the card's business, not the bus's:
a command processor that must show progress rather than completion
schedules its own fetches. The Rage 128's CCE is the first card on the API: it
fetches its ring and indirect buffer and writes its read pointer back
through it, completing each fetch inside the guest's `WPTR` write. The 53C8xx SCRIPTS engine predates the API
and still masters through its own copy of the same path
(`cards/scripts53c8xx.c`), which does not consult `BUS_MASTER_EN`.

### 3.9 Slot kinds

`PCI_SLOT_SOCKET` is a user-populatable connector; `PCI_SLOT_BUILTIN` is a
soldered device the machine names.

`PCI_SLOT_BUILTIN_FALLBACK` is a builtin that stands in **only while no
socket supplies a card of the same class**. The Power Macintosh 9500
shipped with no onboard video at all, so the emulated machine fakes a
Control/Chaos display purely so a cardless boot has somewhere to draw;
seating a real display card retires the fake, because otherwise the guest
sees two monitors where the hardware has one. The test is by `card_class`,
resolved in a first pass over the sockets, so the generic layer never
learns any card's identity and declaration order does not matter.

### 3.10 Expansion ROMs, ROM-less cards and bus masters

For a kind with `requires_prom` the card's object resolves the expansion ROM
before the card is built (the image the checkpoint's description carries on
a restore, else `prom_load_card` for `pci_card_rom_id(kind)`) and the device
owns it as `dev->rom` from the start, which `init` sees as its `rom`
argument; the slot plan leaves a slot empty, with a log, when nothing
resolves. A device that declares a ROM BAR
(`decl->rom_size`) and backs it with nothing of its own gets the bus's
default face over `dev->rom`: big-endian bytes, `$FF` past the image, writes
logged and ignored.

A ROM-less socket card (`rom_size = 0`, `requires_prom = false`; the 3dfx
Voodoo2, [voodoo2.md](pci/cards/voodoo2.md)) is sized and assigned by the
guest's Open Firmware, which builds a generated `pciVVVV,DDDD` node, loads
no driver, and leaves Memory Space Enable clear for the disk-loaded driver
to set. A card that must never be the machine's display declares
`card_class = "3d"` so the 9500's `PCI_SLOT_BUILTIN_FALLBACK` Control is not
retired by it.

The generic bus-master path (`pci_dma_read`/`pci_dma_write`, §3.8), the
capabilities pointer and 64 MB prefetchable BARs are in the core. The ATI
Rage 128 GL ([rage128.md](pci/cards/rage128.md)) uses all three (its CCE
masters the bus), and has a BAR its FCode leaves out of `reg` yet needs
assigned: it probes through its I/O BAR.

### 3.11 card that brings its own SCSI bus

A SCSI host adapter is wired to no bus of the board's, so it brings one. A
kind that does says so (`pci_card_kind_t.brings_scsi_bus`): the card
object's `children()` declares the bus as its own child `bus`, an object
with its own block, and the card's `connect` hands it to the device
(`pci_card_kind_t.connect_scsi_bus`).  The Network Server's two 53C825A
channels are no different, except that they are soldered functions of
Bandit 1, `machine.board.pci_bridge[0].scsi[0]` and `scsi[1]`
(`pci_slot_decl_t.function`), not cards in sockets.

The bus is an ordinary one from there on:

- **object** `machine.board.pci_bridge[0].slot[1].card.bus` (the bridge
  that decodes the slot, `hw_profile_t.pci_bus_places`), with the usual
  `attach_hd`, `attach_cdrom` and `device[N]`;
- **storage** bus `machine.board.pci_bridge[0].slot[1].card.bus` in the
  configuration document (its bays `….card.bus.device[N]`),
  `drive=machine.board.pci_bridge[0].slot[1].card.bus.device[0]:hd`,
  its `attach_hd` / `attach_cdrom`, and each device's own `eject`.
  `machine_storage_bay_find()` answers the card's bus for any socket of the model
  (a narrow bus: IDs 0-6, the card is 7, hard disks and CD-ROM drives), and
  the configuration is refused when a device sits on a card's bus with no
  card that brings one in that slot (`check_card_buses`, run once the
  slots are resolved, since storage is read before the cards);
- **bays** named by path like every other bus's, so the attach and eject
  verbs reach a drive on the card's bus through its bay object;
- **catalog**: `catalog.profile` lists each socket's potential card bus
  with `card_slot` set to the slot id, and each such card kind with
  `scsi_bus: true`. The web configuration dialog shows a card's bus only
  while its slot holds such a card (`visibleBuses`), and removing the card
  drops the devices on its bus (`removeCard`).

The one kind today is `sym53c825`, the Symbios 53C825A as a PC SCSI card
(the same model as the Network Server's soldered channels, whose own kinds
stay `sym53c825_0` / `sym53c825_1`). It has no FCode PROM: Open Firmware
builds its generic `pci1000,3` node and the Mac OS ignores it, and an
operating system with a 53C8xx driver -- Windows NT's `symc810.sys` -- drives
it. `tnt-pci-scsi-card` puts one in an 8500 beside a Cirrus 54M30.

`pci_bus_is_populated()` exists for one caller: a family that has to pick
between two bridges claiming the same physical range, where the tie is
broken by which bus actually seated something.  See the TNT doc for the
`$90000000` case.

## 4. Object-model / shell surface

A slot node (`machine.board.pci_bridge[b].slot[N]` on TNT, `machine.board.grackle.slot[N]` on Gossamer: under the bridge that decodes it) carries `number`, `empty`, `label`, `firmware_name`,
`bus`, `device` and `irq`. A node exists for **every declared socket and
builtin, populated or not** — the board's topology, built by the slot
collection both buses share (`card_slots.c`; `machine.nubus.slot[N]` is made
the same way). It configures nothing: a different card is a different
`machine.boot`. An empty slot reads `empty` true and has no `card` child; a
populated slot reads `empty` false and grows a `card` subtree with the identity attributes and a `config` child
(Advanced) exposing the live header and one `bar[i]` node per declared BAR
plus the expansion-ROM BAR. `catalog.pci_cards` lists the registry.

Every seated device whose ops have a `display` hook also gets a
`framebuffer` child — the node `display_class.c` shares with NuBus and the
built-in chips, attached here so no card builds its own — and the one
`machine.screen.source` resolves to while that device is the primary
display. Its `base` is the device's optional `fb_base` op: the guest
physical address of the first displayed byte (the aperture BAR's base plus
the scan offset), or 0 when the displayed frame is not in guest memory (a
blanked scanout; the Voodoo2's converted pass-through frame). Card-specific
views are the ones the kind declares (`views`); the card's chip state is
the card's, so its events are named by the card's path.

### 4.1 Card options

`machine.boot`'s `pci_option="key=value[,key=value]"` carries options to
the card `pci_card=` names (a `slots=` entry carries them for any slot).
The generic layer only splits them; each pair is checked before the boot
begins (`pci_card_accepts_option`), and one the card does not accept
rejects the boot, so no card identity reaches the boot path and a typo is
never silently the default. The card reads its options from its slot's
entry (`slot_opts_option`), or, for an option whose values carry a
`payloads` row (a VRAM size), `pci_card_option_payload`, which also
resolves the option's default.

A kind also DECLARES the options a user should be offered
(`pci_card_kind_t.options`), and `catalog.profile` publishes them, so a
frontend can render a control per option without knowing which card it is.
The declaration is also the validation: a value an advertised option lists
is accepted with no card code. Only what the card does not advertise goes
to the kind's `accepts_option()` hook (the Rage 128's `gpu=`; the Voodoo2's
hidden `raster=sw|null` and `memory=`; the QuickDraw 3D card's
`raster=thread|sw|null`). The monitor is not an option (see
"The monitor", above).

A **variant** kind (`rage128_webgpu`, `voodoo2_webgpu`) is a stored id for
one of its base card's option values, not a card of its own: it names the
base (`variant_of`) and the options that make it the variant
(`variant_defaults`, `raster=webgpu`), and has no `init` or options. The
bus validates its options against the base card and builds the base kind
with the defaults merged into a copy of the slot's entry wherever the entry
does not name the option itself; the slot keeps the variant's kind, so a
checkpoint stores the same id.

A PCI display card's video MODE is a different matter and still has no
path: `video_mode=` is NuBus sugar and a PCI slot entry takes no `mode=`
(the boot is rejected), so the web UI hides the Video Mode row for a PCI
pick and the card uses the mode its driver programs.

## 5. Checkpointing

A card's block is its configuration header, its slot's interrupt request
(`card_slot_save_irq`), the raster's frame (`vbl_at`, `vbl_period`), then
the card's own state through its `checkpoint_save`/`checkpoint_restore`
hooks. The decode is a function of the header, so a load reads the header
and recomputes the regions (`pci_device_regions_changed`) before the card
restores itself. The slot plan is not state: a load builds the slots from
the saved description, as §3.4 describes, and a card's expansion ROM is
the image the checkpoint carries ([prom.md](../memory/prom.md) §5).

## 6. Testing

- `tests/unit/suites/pci` pins the core: config space and BAR sizing, the
  bus-master path, the capabilities pointer, 64 MB prefetchable BARs.
- `tnt-pci-slots`, `gossamer-pci-slots` and `ans-pci-slots` check the slot
  topology and plan; `tnt-pci-mach64`, `tnt-pci-rage128`, `tnt-pci-voodoo2`,
  `tnt-qd3d` and `tnt-pci-scsi-card` seat each card kind; the per-card
  pages list their own rows.
- `g3-ragepro-beam` checks that the VBL ticks the G3's soldered Rage Pro and
  that its current line reads the blank's first line when the VBL latches.

## 7. Known debts

- **No PCI-to-PCI bridges.** Type-1 configuration cycles return all ones;
  none of the modelled machines has a subordinate bus.

## 8. See also

- `docs/internals/core/peripherals/pci/cards/` — per-card documents (the NuBus
  `cards/` convention, adopted for PCI with the Voodoo2)
- `docs/internals/machines/tnt/bandit.md` — the bridge adapter;
  `docs/internals/machines/tnt/tnt.md` — the slot tables and the interrupt map
- `docs/reference/hardware/pci/pci.md` — the PCI bus hardware reference:
  the address spaces, the config header, cycle types and the Open Firmware
  programming model
- [prom.md](../memory/prom.md) — expansion-ROM identity and
  provisioning, the FCode path's half of the story
- `docs/reference/hardware/nubus/declaration-rom.md` — the declaration-ROM sibling the
  PROM path mirrors
- `tests/unit/suites/pci/` — the config-cycle contract, pinned
