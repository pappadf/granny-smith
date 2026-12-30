# Memory Subsystem

The memory subsystem provides address decoding and data access for the emulated
CPU. It maps the guest address space onto host memory (RAM/ROM) and device I/O
handlers through a page table, delivering fast inline access for the common case
while supporting device-mapped regions and cross-page accesses. It is
`src/core/memory/memory.c` (`memory.h`) and its siblings in
`src/core/memory/` (§2).

## 1. Responsibilities & design

The memory map is organized as a flat array of **page entries**, one per 4 KB
page of the guest address space. Each page entry records how accesses to that
page should be handled:

```c
typedef struct page_entry {
    uint8_t *host_rd;            // non-NULL: reads come from this host page
    uint8_t *host_wr;            // non-NULL: writes go to this host page (writable)
    const memory_interface_t *dev; // non-NULL: device-mapped I/O handler
    void *dev_context;           // opaque context passed to device callbacks
    uint32_t base_addr;          // subtracted from addr before calling device
    uint8_t unresolved;          // the claims have not been asked since the decode changed
} page_entry_t;
```

The page table is indexed by `addr >> MEM_PAGE_SHIFT` (where `MEM_PAGE_SHIFT = 12`,
giving 4 KB pages). For a 24-bit address space (Plus), this yields 4,096
entries; for a 32-bit address space (IIcx), up to 1,048,576 entries.

Host memory has two sides.  RAM reads and writes the same page; ROM has no
write side (writes are dropped); a **split page** reads one host page and
writes another -- the PAL compact boards' overlay, ROM read and RAM written.
Every path that turns an entry into a host pointer names its direction:
reading the read side for a write is how a write to an overlaid page once
landed in the ROM image.

The page table is private to `memory.c`.  Everything else reads it through
`memory_phys_page(page)`, which also resolves the entry (below).

### 1.1 Claims: the page table as a cache

A board, card or bus owner declares at construction the range it can ever
decode -- a **claim** (`memory_claim`) -- with a pure `resolve` function that
says what one page decodes to now, for each direction: `DECODE_HOST` (a host
page), `DECODE_DEVICE` (a handler), `DECODE_EMPTY`, or `DECODE_DECLINED` (ask
the level beneath).  Claims stack by level -- 2 an overlay, 1 the board and
the cards, 0 a bus's empty-slot window -- and two claims of one level may
not overlap.  For a page, each level's covering claim is asked highest
first; a declined side falls through, and a side every level declines is
empty.

Registering a claim, and every decode change its owner reports
(`memory_decode_changed`: a register write, an overlay line), marks the
range **unresolved**: entry by entry at the edges, and whole 1 MB chunks by
a summary byte (so marking 2 GB is 2,048 byte writes).  The next lookup of a
page asks the claims again; the accessor's common case is one byte load.  A
marked entry is zeroed, so nothing reads a stale mapping.  A decode change
also drops the device-page descriptors and the fast-path entries of the
range (the four per page for a small range with the MMU off, the tracked
sweep otherwise) and calls the CPU's `decode_changed` hook.  Nothing
resolves during a build and nothing fills the fast-path arrays there: they
fill lazily as the guest touches its pages.

The compact family (Plus, SE, Classic, and the 128K/512K) decodes through
claims: RAM and its images below $400000, the ROM window with its A17
mirrors, the overlay (`m68k_board_overlay_claim`) at level 2, and the PAL
boards' overlay RAM image at $600000.  Every other owner is a claim too:
`memory_map_add` registers a level-1 claim of the pages it covers, resolved
to the device; the PCI bridges claim their windows (`pci_bus_add_window`),
whose interface resolves each page's descriptor through its own decode
table (`memory_interface_t.resolve_page`); ROMs, VRAM apertures and the
overlay are claims.  Nothing writes a page-table entry but the resolution
of the claims, so a `memory_decode_changed` over any range, however wide,
leaves every page decoding what its owners say.

### 1.2 Address Masking

All memory accesses are masked by `g_address_mask` before page table lookup:

- **Plus (24-bit):** `g_address_mask = 0x00FFFFFF` — upper 8 bits discarded
- **IIcx (32-bit):** `g_address_mask = 0xFFFFFFFF` — full 32-bit addressing

A claim's owner can narrow the mask at run time with its `cpu_decode`
(`decode_claim_t`), which also replaces the bus-error window; the memory core
reads it when the claim is registered and on `memory_decode_changed` or
`memory_cpu_decode_changed`.  Two boards switch between a
24-bit and a 32-bit decode with no PMMU in the way: the Macintosh II's AMU
in 24-bit mode ignores the top eight address bits, so the board sets
`0x00FFFFFF` and remaps the pages of the 24-bit window
([amu.md](../../machines/glue/amu.md)); the Macintosh LC's V8 only narrows
the mask, its 24-bit map being the low 16 MB of its 32-bit one
([v8.md](../../machines/v8/v8.md) §3.1).  The mask the page table was built
with stays the map's own (`address_mask`); region registration uses it, so
a region registered while the decode is narrowed still lands at its full
address.

## 2. Key types & files

| File | Purpose |
|------|---------|
| `src/core/memory/memory.h` | Page table types, inline accessors, public API |
| `src/core/memory/memory.c` | Page table allocation, population, slow-path handlers |
| `src/core/memory/memory_class.c` | The `machine.memory` object node and its `peek` / `poke` children |
| `src/core/memory/mmu.h` | 68030 PMMU / MC68851 state struct and API (`mmu.c`), its translation (`mmu_install`) and its `machine.cpu.mmu` classes (`pmmu030`, `pmmu851`) |
| `src/core/memory/mmu_trace.h` | The debugger's translation answer and walk trace, shared by every MMU kind |

---

## 3. Behaviour

### 3.1 Access Paths

#### 3.1.1 Fast Path (Inline)

The most common case — accessing RAM or ROM within a single page — is handled
entirely inline in `memory.h` with no function call overhead:

```c
static inline uint8_t memory_read_uint8(uint32_t addr)
{
    uint32_t masked = addr & g_address_mask;
    uintptr_t base = g_active_read[masked >> MEM_PAGE_SHIFT];
    if (__builtin_expect(base != 0, 1))
        return LOAD_BE8((uint8_t *)(base + masked));
    return memory_read_uint8_slow(masked);
}
```

The fast path reads a **structure-of-arrays** table, not the `page_entry_t`
array: `g_active_read` and `g_active_write` hold one `uintptr_t` per page, and
an entry that is **not a RAM entry means "take the slow path"**: zero for an
unmapped page, a page not yet filled or a page covered by a memory logpoint,
or a device page's descriptor, which the slow path dispatches from. The stored value is a host pointer
pre-biased by the guest address, so the fast path indexes it directly with no
second add.

`g_active_read`/`g_active_write` point at the supervisor or user table
according to the current privilege level; `write_sr` and the exception paths
repoint them. That is what makes a write-protected or supervisor-only page fall
to the slow path without any per-access permission test.

For 16-bit and 32-bit reads, the inline accessor additionally checks that the
access does not cross a page boundary (`(masked & MEM_PAGE_MASK) <= MEM_PAGE_SIZE -
N`); a failing check falls through to the slow path. Instruction prefetch uses
`memory_read_prefetch32`, which is the same fast path but returns only the
opcode word when the 32-bit read would cross into the next page — real hardware
aligns its prefetch DOWN and never reads past the page (MC68030UM §7.2).

There is no write-side test on this path: write protection is expressed by
leaving the page's `g_active_write` entry zero.

#### 3.1.2 Slow Path

The slow-path functions (`memory_read_uint16_slow`, etc.) handle two cases:

1. **Device I/O:** The page has a device handler (`pe->dev != NULL`). The
   device's read/write callback is invoked with the address adjusted by
   `pe->base_addr` so the device sees offsets relative to its own address range.

2. **Cross-page access:** A 16-bit or 32-bit access spans two pages. The slow
   path splits it into two halves (bytes for a word, words for a long) and
   issues each through the inline accessors, so a half that lands on host
   memory takes the SoA fast path and only a half that needs the slow path
   re-enters it.

##### The faulting function code

A slow path that latches a bus error records the function code of the
access in `g_bus_error_fc` (5 supervisor data, 1 user data) so the exception
frame's SSW carries the FC the access was really issued with.  That FC is
read from which SoA pair is active, not from SR.S: `MOVES` points the active
pair at the SFC/DFC's arrays for its one access, so a kernel probing user
space with `MOVES` (A/UX's `copyin` / `copyout` / `copyinstr`) faults with a
user-data FC.  Reporting supervisor-data instead makes the kernel's page-fault
arbiter treat the fault as its own and skip the demand fill.

#### 3.1.3 Byte Order

The emulated Motorola 68000 is big-endian. The `LOAD_BE*` and `STORE_BE*`
macros use `__builtin_bswap*` intrinsics to convert between the host byte order
(little-endian on x86/ARM) and big-endian storage in the guest memory buffer.
They are `common.h`'s `RD_BE*`/`WR_BE*` under a guest-memory name (a
`__builtin_memcpy` load or store plus a byte swap, so any alignment is fine).

### 3.2 Page Table Population

Nothing writes a page-table entry directly: every entry is what the claims
resolve the page to (above), filled the first time the page is looked up.

#### 3.2.1 RAM and ROM

`memory_map_init()` allocates the flat RAM+ROM image (RAM uncleared: a new
machine's `power_on` clears it and a restore's load reads it into place), the
page table and the SoA arrays, all of them empty.  A board with the plain
layout declares it with `memory_populate_pages()`, as claims
(`memory_claim_host`):

- **RAM pages:** both host sides point into the RAM buffer
- **ROM pages:** the read side points into the ROM area (mirrored), no write side

A board with its own decode claims its RAM and ROM windows itself.

#### 3.2.2 Device Regions

`memory_map_add()` registers a level-1 claim of the pages a device covers
(the `mapping_t` it keeps is the claim's owner, and what `memory_map_print`
lists).  Each page it resolves to has:

- no host sides (not direct-mapped)
- `dev` = pointer to the device's `memory_interface_t` (read/write callbacks)
- `dev_context` = opaque device pointer
- `base_addr` = the device's base address (subtracted from absolute addresses
  before invoking callbacks)

#### 3.2.3 Slot Space

A NuBus card declares what it answers in slot space — its VRAM and
declaration ROM, mirrors of them, register windows — as regions
(`nubus_card_ops_t.regions`); it maps nothing itself.  The object that holds
the slots (`machine.nubus`, or the board's NuBus bridge) claims each slot's
standard and super slot space at level 1 (`nubus_decode_claim`) and resolves
a page through the slot to the card's regions: host memory over a register
window, a register window over a mirror.  A page no card answers is
declined, so the level beneath — a bridge's empty-slot window, level 0 (the
PDM's BART) — or the board's bus-error window says what it does.  The
68020/68030 NuBus boards' Mode-24 slot window (`$00s00000`, the first
megabyte of slot s's frame buffer above installed RAM) is a level-2 claim
of the same holder (`nubus_decode_claim_mode24`); on the Macintosh II the
AMU's claim answers it ([amu.md](../../machines/glue/amu.md)).

#### 3.2.4 The decode dump

`machine.memory.decode_dump(path)` (`memory_decode_dump`) writes what every
physical page decodes to: runs of pages that decode alike, named by what
backs them and never by host address — RAM and ROM by their offset in the
map's image, other host memory (`hostN`) and devices (`devN`, with the
offset the handler sees) by the order they are first met going up the
address space, an empty page with `berr` where the bus-error window covers
it — under a header with the CPU's mask and window.  Two builds' dumps of
one machine, configuration and point in time compare line for line, which
is how a change to the decode is shown to move nothing (or exactly what it
says it moves).  Resolving is pure, so a dump changes nothing a guest sees.

#### 3.2.5 Device-Signalled Bus Errors

A device region can answer an access with a bus error instead of data by
calling `memory_signal_bus_error()`: the PDM's BART windows use it so an
empty NuBus slot faults a Slot Manager probe the way the bridge's bus
timeout does (docs/internals/machines/pdm/bart.md; the hardware fault and
timeout behavior is carried by [bart.md](../../../reference/machines/pdm/bart.md)
section 3.5).  The fault is latched and
delivered by the CPU seam at the sprint boundary, exactly like the unmapped
faults the slow paths raise.

#### 3.2.6 Inspection reads: `peek_*`

`memory_interface_t` carries `peek_uint8/16/32` beside the guest's
`read_*`.  A peek returns what the matching read would return now and changes
nothing in the device.  The debugger's reads (`memory.peek`, `find.*`,
`machine.cpu.mmu.peek`, the Mac-globals and disassembly views — everything on
`memory_debug_read_*`) dispatch to `peek_*`, falling back to `read_*` where it
is NULL, and a missing width composes from the narrower peek.  So **a device
whose read has any side effect implements `peek_*`**: a VBL toggle, a RAMDAC
RGB phase or auto-incrementing index, a FIFO pop, a flag cleared on read, and
signalling a bus error (`memory_signal_bus_error`) all count.  The usual shape
is one register-read function taking `bool peek`, with each side effect
guarded by `if (!peek)`, so the two paths cannot drift apart (#159).

`memory.peek` and `memory.poke` take an optional space: `"physical"` reads
or writes the physical page table past any translation
(`memory_debug_read_phys`, `memory_debug_write_phys`), which is how a script
reaches a card register whatever the guest's MMU maps at that address;
`"logical"` goes through the CPU's translation.  Omitted, a 68K machine's
access is logical and a PowerPC machine's physical.

An I/O island that fronts several chips (the board_io island engine, PDM's
AMIC, TNT's Grand Central, Gossamer's Heathrow) has a peek of its own that
routes an inspection to each chip's peek: `memory_iface_read8` for a chip
behind a `memory_interface_t`, the chip's `_peek` sibling function
(`scsi_53c96_peek`, `mesh_peek`, `swim3_peek`, ...) otherwise, and on the
board_io engine a handler row's `peek_fn`, set wherever its `read_fn` has a
side effect, and a register row's port with its `peek` flag.

#### 3.2.7 Register ports

A chip's register interface is in the chip's own terms (`reg_port.h`): a
`reg_port8_t` reads and writes a register by the number its datasheet gives
it (`via_reg_read(via, rs, peek)`, RS3..RS0), and has DMA-acknowledge
entries for a /DACK cycle.  The chip knows no address, byte lane or board.
The object that decodes it owns those: on a board_io island a `BOARD_IO_REG`
row carries the register field (`reg_shift`/`reg_mask`, and a second field
`reg_shift1`/`reg_mask1` for select pins wired out of order), the lane policy
(`lane_mask`, `lane_sel`, and `lane_idle` for the other lane), a direction
mask (`dir`) and the row's penalty or E-clock sync; a `BOARD_IO_DACK` row calls
the port's `dack_read`/`dack_write`.  The island binds a chip and its port
together (`board_io_bind_port`).  A board with no island maps a single row
through `board_io_row_iface` (the compacts' VIA at `$E80000`), so its
aperture is decoded by the same code.  The Lisa decodes its two VIAs with its
own strides and calls `via_reg_read`/`via_reg_write`; `lisa_mmu`'s debugger
read routes I/O to a device's `peek_uint8`, so the VIA can be inspected there
too.

The SCC's port takes its two select pins as `reg`: bit 0 is A/B̄ (1 = channel
A), bit 1 is D/C̄ (1 = data); `scc_reg_read(scc, channel, data, peek)` is the
typed form.  The 68K boards and the PowerPC legacy windows wire A/B̄ to A1 and
D/C̄ to A2 (one field, shift 1, mask 3); the MacRISC ESCC aperture has A/B̄ on
bit 5 and D/C̄ on bit 4 (`escc_aperture_read`); the IIfx and Quadra 900 SCC
IOP's bypass reaches the chip at `$20`–`$26` only (`iop_set_bypass_port`); and
the DMA engines (DBDMA, the AMIC, the AV's PSC) write the data register by
channel.  The compacts and the Lisa decode the SCC through one row with wide
cycles reading open bus (`board_io_row_dev_t.wide_open_bus`), as the chip's
own wide handlers did.

`memory.poke` is a real write, with the write's effect on the device, but it
is not a guest bus cycle: a transfer error the device answers it with is
discarded rather than delivered to the guest.

#### 3.2.8 Cache lines held over devices: `write_line`

No CPU here models a data cache: RAM is always current and a device sees each
store as it is made.  The exception is a line the cache allocates without
reading it, a PowerPC `dcbz` on a cacheable (W=0, I=0) mapping of a device.
On the hardware that line is zeroed in the cache, filled there by the guest's
stores, and reaches the device whole at a `dcbst` or `dcbf` or when it is
evicted.  ATI's Rage Pro driver streams host data this way: one `dcbz` of a
HOST_DATA line, then `stmw` and `dcbst` for every line of the transfer (a
`dcbst` leaves the line valid).  Written through, the zeros would reach the
card as pixels.

So the PowerPC core owns a small fully-associative set of held lines
(`mem_lines_t`, `MEM_LINES` = 8, LRU), kept in `ppc_t` so a checkpoint carries
it; `g_mem_lines` points at it while any line is held, and the device dispatch
(`dev_desc_read/write`, `dev_read_n/dev_write_n`) checks it with one pointer
test.  An access that falls in a held line is served from it, and a store
makes it dirty.  `dcbst` writes a dirty line and keeps it, `dcbf` writes and
releases it, `dcbi` releases it unwritten, and a line left idle through two
sprint ends is flushed, standing in for eviction.

A dirty line goes out as one call to the device's optional
`write_line(device, addr, bytes)`: `MEM_LINE_SIZE` (32) bytes at a
line-aligned address, in the interface's address order, as the castout's
burst is on the bus.  A PCI window forwards it to the BAR that decodes the
whole line, reversing each 8-byte lane when the bridge reverses lanes; a
handler without `write_line` gets the eight `write_uint32` calls the stores
would have made.  The Rage Pro's register aperture implements it, feeding a
line of HOST_DATA to the draw engine with its state gathered once.

#### 3.2.9 Per-Instance Ownership

One map is active at a time, by design: the fast path reads globals rather
than taking a `memory_map_t *`, because threading a context pointer through
every guest access would cost the hot path for a use — two maps live at
once — that nothing needs.  Each map owns its arrays, and
`memory_map_select` points the globals at the selected one:

- The aliases every access reads are plain globals: `g_address_mask`,
  `g_page_count`, the four SoA tables (`g_supervisor_read`,
  `g_supervisor_write`, `g_user_read`, `g_user_write`) and the active pair
  (`g_active_read`, `g_active_write`).  The CPU decode rewrites the mask
  while the map stays selected, and the CPU picks the active pair.
- `g_mem_active` (a `mem_active_t`) holds the rest: the logpoint counts,
  the chunk table and the CPU hooks' fields.  `memory_map_select` assigns
  it whole from the map (`mem_active_of`), so a selection cannot leave one
  of them behind.

The hot aliases stay outside the struct for speed.  With them inside, GCC
keeps the struct's address in a register across the CPU loops and spills
for it: +1.6 to +1.9 % host instructions per guest instruction on the
68030 and 68040 rows of the CPU benchmark (switch core), +0.3 % on the
PowerPC rows (predecoded executor).

Each `memory_map_t` instance stores its own `page_table` and `page_count`.
There is one machine at a time, so there is one map: a boot or a restore
destroys the running machine, map included, before it builds the new one.
`memory_map_init()` selects the map it makes, so the machine under
construction builds into its own; `system_install` selects it again when the
machine is installed, and `memory_map_delete()` deselects a map only if it is
the selected one.

### 3.3 MMU Integration (IIcx / 68030)

For the Macintosh IIcx, the 68030's built-in PMMU translates logical addresses
to physical addresses. The page table serves as the translation layer:

- When the guest OS writes to MMU registers via `PMOVE` or executes `PFLUSH`,
  the emulator **invalidates** the affected SoA entries. It does **not** rebuild
  them: walking the guest's tables eagerly on every invalidation would cost
  about **37% of an SE/30 boot**. Entries are refilled lazily, one
  page per fault. The invalidation zeroes only the entries populated since the
  last one: the memory map, which owns the SoA arrays, keeps that list
  (`tlb_track_page`, `memory_soa_invalidate`), growing it on demand and
  falling back to zeroing the whole arrays only past 128K tracked pages. The
  list starts overflowed, because the layout fills write entries before
  anything tracks them.
- The fault path is `mmu_handle_fault`: a zero SoA entry takes the slow path,
  which walks the guest's translation tables, maintains the architectural U/M
  history bits in them, and fills the entry. A page becomes writable through
  the SoA only once its descriptor is marked modified, so the first write to a
  clean page deliberately re-faults — that is the hardware's modified-bit
  protocol, and it is what a guest's VM dirty-page accounting depends on.
- During normal execution, a translated access uses the same inline fast path
  with **zero additional overhead** — the translation is baked into the SoA
  entry.
- **With the MMU enabled, the slow path dispatches device I/O on the
  *physical* page from the table walk, never the logical page-table entry.**
  A user-virtual address whose upper byte coincides with a host MMIO range
  (e.g. virtual `$47F01000` landing in the IIfx ROM window
  `$40000000`–`$4FFFFFFF`) must fault, not silently return the device's
  value — A/UX's `copyin` depends on that fault to demand-page user pages. A
  transparent-translation (TT) match means logical == physical, so there the
  logical entry is the right dispatch and the walk is skipped. Cross-page
  accesses split into byte halves, each of which goes through this path.
- **A device page is walked once, not per access.** When the walk ends on a
  physical page with no host memory but a device behind it,
  `mmu_fill_soa_page` plants that device's descriptor (`mem_dev_desc_t`, as
  the PowerPC fills do) in the logical table, for the privilege and
  directions the walk allowed. Later accesses take the slow path's first
  branch, which dispatches from the descriptor to the physical device at its
  physical offset with no walk. The installation is recorded, so a TLB
  invalidation or a decode change clears it. In 24-bit mode, where every I/O
  access is a translation onto a mirror (logical `$50F0xxxx` → physical
  `$500xxxxx`), the device therefore sees its physical offset.
- **A 68030 TT register can match one direction.** R/W is bit 9 and RWM
  bit 8 (MC68030 User's Manual §9.7.3); with RWM = 0 only reads (R/W = 1) or
  only writes (R/W = 0) are transparent, and a match fills only that direction
  of the fast-path table, so the other goes to the tables. On the hardware a
  reset clears TT0.E and TT1.E and the II-family ROMs either never load them
  (IIx/IIcx/SE/30, IIci, IIfx) or load zero (IIsi), so their tables govern
  slot space. No board presets
  one.
- **A table walk onto nothing inside the bus-error window times out.** A read
  the tables send to a physical page with no host memory and no device inside
  the board's bus-error window takes a bus timeout with skip semantics
  (`mmu_fault_epilogue`), as with the MMU off or through a TT register: the
  Slot Manager's probe of an empty slot in 32-bit mode is such a read.
- **Transparent translation does not tell fetches from data.** The fast path has
  one read table for instruction fetch and data, so the 68030's TT match treats
  every access as data (FC 1 or 5) and the 68040 consults all four TTRs for any
  access. Mac OS programs ITTx = DTTx; a guest that maps data transparently but
  keeps code translated is not modelled.
- For the Plus (no MMU), the SoA is populated lazily from the identity map and
  changes only when a device window or logpoint is installed.

The 68030 PMMU is `src/core/memory/mmu.c` (with `mmu.h`, a full interface, not
a stub); the 68040's on-chip MMU is `mmu040.c`; the Lisa's segment MMU is
`lisa_mmu.c` (the Lisa's segment MMU hardware is carried by
[mmu.md](../../../reference/machines/lisa/mmu.md)); and the PowerPC BAT/HTAB translation is `ppc_mmu.c`. The 68030
walker also caches early-termination descriptors in a small block cache that
models the real ATC's residency — see the comments around `atc_record`. An
early-termination page frame is aligned only to the page size, not to the
range the descriptor covers: the physical address is the frame *plus* the
unwalked logical bits (MC68030UM 9.5.3.1). The IIci ROM relies on this — its
level-A descriptor `$00050019` places logical 0 at physical `$50000`, past
the RBV's in-RAM screen buffer.

#### 3.3.1 One translation interface for every MMU kind

Whoever owns the machine's MMU installs its translation on the memory map:
`mmu_install` (`mmu.c`) for the 68030 PMMU, the MC68851 and the 68040's MMU,
`lisa_translate_if` for the Lisa's segment MMU, `ppc_translate_if` for the
PowerPC MMU (`memory_map_set_translate`, a `mem_translate_if_t`, aliased while
the map is selected). The rest of the core asks the interface
(`memory_translate_if`, `memory_translate`, `memory_paging_on`) instead of
testing which MMU global is set:

| Member | What it answers | 68K PMMU / 040 | Lisa | PowerPC |
|---|---|---|---|---|
| `translate` | logical → physical for a privilege, the instruction side for a fetch; side-effect-free | the table walk, TT first (the 040's ITTs for a fetch) | segment translation; I/O, ROM and descriptor spaces have no physical address | the current context (MSR, BATs, page table) |
| `paging_on` | a paged translation the guest switches is on (the debugger shows L:/P: pairs and watches the physical pages behind a logical logpoint) | TC.E | — | — |
| `translate_world` | the Macintosh world's mapping whatever the CPU's context | — | — | the 68K emulator's user data context |
| `debug_view` | the context the debugger's reads use | — | contexts 0-3, physical | — |
| `mac_world` | whether the machine has a Macintosh world now | — | under MacWorks | — |
| `bus` | the MMU owns the bus: the slow paths and debug reads go to it | — | yes | — |
| flags | `MEM_XLATE_DEBUG_READS_PHYSICAL`, `MEM_XLATE_NO_PREDECODE` | — | no predecode | debug reads physical |

`g_mmu` stays: it is the PMMU state the fast and slow paths below drive
directly (`memory_map_set_pmmu`), not a question other modules ask.

Each of these MMUs also answers the debugger's `machine.cpu.mmu.translate` /
`walk` / `map` / `descriptor` through one side-effect-free translation
function (`mmu_debug_translate`, `mmu040_debug_translate`,
`ppc_mmu_debug_translate`, `lisa_mmu_debug_translate`) that fills an
`mmu_xlate_t` and, for `walk`, records its steps into an `mmu_trace_t`
(`mmu_trace.h`) from inside the real walker — see
[debug_mmu.md](../debug/debug_mmu.md).

### 3.4 Memory Logpoints (Fast-Path-Preserving)

The shell command `machine.debug.logpoints.add addr=<addr> mode=read|write` installs a memory logpoint
that records every access to a range without halting execution;
`machine.debug.watchpoints.add` installs the same hook with a stop after
the accessing instruction (a watchpoint). The implementation must not slow
down unrelated accesses, so the design is:

- A per-page reference-count array `g_mem_active.logpoint_page_count[]` (one 16-bit
  counter per 4 KB page) tracks how many memory logpoints currently cover each page.
  Allocated alongside the SoA arrays; zeroed when no memory logpoints are set.
- When a logpoint is installed, every page it covers has its reference count
  incremented and **its SoA fast-path entries (`g_supervisor_read`,
  `g_supervisor_write`, `g_user_read`, `g_user_write`) zeroed**. Subsequent
  accesses to those pages take the slow path.
- `mmu_fill_soa_page()` (every 68K MMU fill from a TLB miss goes through it)
  checks the same refcount and skips the fill, so the page stays slow-path even
  after the MMU re-walks.
- **Physical-space logpoints** (`memory_logpoint_install_phys`) count the
  physical pages they cover in `g_mem_active.logpoint_phys_page_count[]`; a fill whose
  physical page is counted is skipped the same way, so a physical watch fires
  whichever logical address (or MMU context) reaches the page.
- The slow-path functions detect this case (the page has host memory and the
  refcount is non-zero), perform the access directly through the side the access takes, then
  invoke the registered logpoint hook. The hook lives in `debug.c` and walks
  the memory-logpoint list: a logpoint emits its own declared log event (a
  logpoint is a log source, `log.md`), a watchpoint prints the hit and ends
  the sprint after the accessing instruction so the machine stops there.
- When a logpoint is removed, `memory_logpoint_uninstall()` decrements the
  refcount; if it reaches zero, the SoA entry is rebuilt from the cold-path
  page entry (or left zero so the next access re-fills via MMU).
- **Device pages are covered too.** A page that dispatches to a device has no
  host backing, so the route above — which goes through a host side —
  cannot see it. The device dispatch sites therefore go through the
  `dev_read8/16/32` / `dev_write8/16/32` wrappers, which notify the hook with
  the value the device answered (or was given), as the descriptor dispatch
  (`dev_desc_read/write`) does for a device page planted in a table; a
  device entry is never a RAM entry, so the inline fast path never takes it.
  This costs the nothing-armed load and nothing more.
  Without it a logpoint on an I/O register reported zero events forever, which
  reads exactly like "the guest never touches this register".
- **The host side comes from the page entry, and only from it.** With the MMU
  on, the route translates the address and reads the physical page's entry
  (`memory_phys_host`); with it off, the entry itself. A device page's entry
  has no host side, even where the device's window sits inside host memory
  (the 8•24 GC's command block inside its frame-buffer mirror), so the access
  falls through to the device's handler and the logpoint only observes it.
  When the route asked the MMU's host-region list instead, that list still held
  the mirror: a write logpoint on the GC's doorbell stored into VRAM, the card
  never saw the write, and the guest hung (#469;
  `tests/integration/iicx-824gc-logpoint`).

The fast-path inline accessors in `memory.h` are unchanged — there are no extra
branches or memory loads on the hot path. Only pages with active logpoints
incur the slow-path cost. Nor does the CPU run probed for them: the hook needs
no per-instruction probe, because every executor stores the PC before an
instruction that can reach the slow path, and the PowerPC JIT leaves an access
that misses the fast path to the predecoded loop with its state committed. So
the sprints keep their length and the JIT stays on. A watchpoint ends the
sprint once the accessing instruction completes (`memory_end_sprint_after`). An
enabled breakpoint or a PC logpoint does need the probe, at the instructions it
covers (`debug_active`, `debug.c`; `scheduler.md` §3.4.5); a disabled entry
costs nothing.

Hooks and helpers:
- `g_mem_active.logpoint_page_count` — per-page refcount (in `memory.h`)
- `g_mem_logpoint_hook` — function pointer set by debug.c (`debug_memory_logpoint_hook`)
- `memory_logpoint_install(start_page, end_page)` / `..._uninstall(...)` — page refcount helpers
- `dev_read8/16/32`, `dev_write8/16/32` (memory.c) — device dispatch + hook notify

### 3.5 Code-Page Coherence

The predecoded executors (`docs/internals/core/cpu/predecode.md`) cache decoded
instructions per host page; the memory layer keeps those caches coherent
without a check on the fast path.

- **Marks.** `memory_code_page_mark(host)` sets a per-page mark for the
  host page (the selected map's flat RAM+ROM image is region 0 of
  `g_mem_code_regions`, re-registered by `memory_map_select` whenever a
  different map is selected; a card's host-backed window may register as
  another) and zeroes the
  page's write entries in every SoA table it has aliases in.  Aliases are
  found by a reverse scan over the 256-page chunks flagged in
  `g_mem_active.soa_chunk` (the selected map's chunk table), and in the CPU's
  extra logical write table when it has one (`g_mem_extra_write`, the
  PowerPC MMU's supervisor-translated fills).  `memory_code_page_unmark` clears the mark; the
  entries come back on the next refill.
- **One planter.** Every site that plants a write entry —
  `rebuild_soa_page` (the lazy identity install),
  `mmu_fill_soa_entry` (68030), `soa_fill` (PowerPC, `ppc_mmu.c`) — goes through `memory_write_fill(page, host, adjusted)`, which
  sets the chunk flag and **declines on a marked page** (the store then
  takes the slow path).  Do not write `g_*_write[]` directly.
- **Refused writes stay cache hits.**  On the switch core a page that
  predecode marked would still hold its write entry, so a store there never
  walks the 68K PMMU tables; a walk sets the descriptor's U/M bits and
  MMUSR, which the guest can see (A/UX ages its pages by U).  The
  refused-write record (`memory_write_refused_*`, one bit per page and
  write table, per map) notes exactly the entries the marks took away --
  every refusal in `memory_write_fill(..., tables)` and every entry
  `memory_code_page_mark` zeroes -- and drops them where the switch core
  loses its entry too (`mmu_invalidate_tlb`, the 68040's, a physical
  logpoint install, a fill that leaves the page read-only).  The MMU slow
  path completes a store whose bit is set through the page's read entry,
  without the walk, and re-plants the write entry once the page is no
  longer code.  With predecode off nothing ever sets a bit.
- **Slow-path notification.** The 8/16/32-bit slow write paths call
  `memory_host_written(host, len)` when the target is marked (before the
  store lands, so a block executing the page is invalidated before the
  new word can be fetched).
- **Direct host writers** — anything that writes the image without going
  through the guest store paths — call `memory_host_written` themselves.
  The inventory:

| Writer | Where | Hook call |
|---|---|---|
| `memory.poke.b/w/l` (debug pokes) | `memory_debug_write_*` (memory.c) | after the store |
| ROM installation | `memory_map_init` (memory.c), before the map's first instruction | a new map is a new code region (`memory_map_select`) |
| Checkpoint restore of the image | a restore builds a new map (`memory_map_init`), selected when the machine is installed | generation bump (`g_mem_map_generation`) resets the pool |
| PowerPC HTAB R/C write-back | `ppc_mmu.c` | `memory_host_written` |
| AMIC DMA (SCSI, SCC, sound, floppy) | `amic.c` byte writers | `memory_host_written` |
| DBDMA channels | `grand_central.c` (TNT), `heathrow.c` (G3) memcpy paths | `memory_host_written` |
| 53C8xx SCRIPTS engine | `scripts53c8xx.c` | `memory_host_written` |
| IOP DMA (IIfx floppy) | `iop_swim.c` | `memory_host_written` |
| Mac II / 030 glue mirrors | `glue.c`, `m68k_board.c` | `memory_write_fill` for the aliases; stores notify |

- **PowerPC user mode.** The user SoA tables are filled *logically*
  (`soa_fill` with the user set), and a store whose write fill the marks
  refuse falls back to a physical address that the inline accessor then uses
  to index those logically-filled tables.  `soa_phys_fallback` (ppc_mmu.c) keeps
  the slot at that physical index empty — on the walk and on the
  translation-TLB hit — so the access takes the physical slow path instead
  of landing in whatever logical page sits at that index.  The evicted
  page refills on its next slow access.

A new device that DMA-writes guest memory through a host pointer must
call `memory_host_written(host, len)` after the copy.  The debug-build
audit in the executors (`PD_AUDIT_*`) traps on the first stale entry a
missing call would leave behind.

Counters: `g_mem_code_write_count` (stores that reached a marked page;
an attribute of the predecode node), and `g_mem_slowpath_count` (every
slow-path access; the elision level-2 guard), which `machine.memory` shows
as `slowpath_count`, beside the per-address-bucket `slowpath_hist`.

## 4. Object-model / shell surface

`machine.memory` (`memory_class.c`): `ram_size`, `rom_size`,
`slowpath_count` and `slowpath_hist`; the methods `read_cstring`, `dump`,
`translate` and `decode_dump` (§3.2.4); and the `peek` and `poke` children
with `b`, `w`, `l` and `bytes`, which take an address space and do not
disturb the machine (§3.2.6).

## 5. Checkpointing

The memory map's block is the RAM image and nothing else
(`memory_map_checkpoint`/`memory_map_load`): the page table, the claims and
the SoA arrays are rebuilt by the build, and the ROM's bytes travel with the
description ([checkpointing.md](../checkpointing.md)).

## 6. Testing

- `tests/unit/suites/memory`, `memory_codepage`, `mmu`, `ram_banks` and
  `dma_mem` cover the page table, code-page coherence, the PMMU, banked RAM
  and the DMA ports.
- `overlay-rom-write`, `mmu-inspect`, `watchpoints`, `debug-peek-inert` and
  `framebuffer-base` run them on machines.

## 7. Known debts

None recorded.

## 8. See also

- [compact.md](../../../reference/machines/compact/compact.md) (reference) sections 2.5 and 2.8, and [plus.md](../../../reference/machines/compact/plus.md): the Plus's ROM construction and overlay decode.
- [mmu040.md](mmu040.md): the 68040 MMU.
- [debug_mmu.md](../debug/debug_mmu.md): the inspection methods every MMU kind shares.
- [timing.md](../scheduler/timing.md): the I/O penalties the slow path charges.
