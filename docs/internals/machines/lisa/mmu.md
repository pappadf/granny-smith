# The Lisa segment MMU

`src/core/memory/lisa_mmu.c` and `lisa_mmu.h` implement the Lisa's custom
segment MMU, the emulator's one non-Motorola memory translator, with the
Status Register, the control strobes and the I/O dispatch. Hardware facts
verified against the rev-H boot ROM source are noted where the model
depends on them; [reference lisa.md](../../../reference/machines/lisa/lisa.md) §4–6 is the hardware reference of
record at family level, and the dedicated device page
[docs/reference/machines/lisa/mmu.md](../../../reference/machines/lisa/mmu.md)
(§2 for the register file, §3 for translation/START, §4 for the software's
use of it) carries the MMU end to end.

## 1. Responsibilities & design

The Lisa MMU is **not** the Motorola PMMU (`mmu.c`). Like every MMU kind it
installs itself as the memory map's translation (`mem_translate_if_t`,
`memory.h`): `lisa_translate_if` answers `translate` (main memory's physical
address; the I/O, ROM and descriptor spaces have none), the debugger's views
by context (`debug_view`), whether MacWorks runs (`mac_world`), and — the
Lisa's alone — the **bus**: a `mem_bus_owner_t` whose read, write and three
side-effect-free debug paths take every access the fast path misses. Each
`memory.c` slow-path function begins with a predicted-not-taken
delegate to the bus owner, and the flag
`MEM_XLATE_NO_PREDECODE` keeps the 68000 on its switch core. For every
Macintosh the map's translation owns no bus and the behaviour is unchanged.
The module's own functions find the selected map's MMU through a pointer the
translation's `selected` hook keeps.

**Page size.** The hot-path page cache hard-codes `MEM_PAGE_SHIFT 12`
(4 KB) and the Lisa's pages are 512 bytes. Rather than parameterise the
cache, which would perturb the tuned 68030 paths, the Lisa leaves its cache
arrays empty: every Lisa access misses the fast path and is translated in the
slow-path delegate (§7).

**Where it differs from the PMMU.** The model takes the place a Motorola PMMU
takes on the other 68K machines, with three differences the bus owner
carries. Pages are 512 bytes (above). A translation answers a **route** as
well as an address (`lisa_resolved_t.route`): `L_RAM` (main memory), `L_IO`
(the device decoder, `lisa_mmu_map_io`'s ranges), or special-I/O, split into
`L_ROM` (the boot ROM and the serial-number PROM) and `L_MMUREG` (the
descriptor RAM); the route comes from the SLR's space code (§3.1). And there
are four context tables, with supervisor mode forcing context 0 for
translation, where the PMMU splits supervisor and user (§3.3). The
descriptor writes, the context and START strobes (§3.2–§3.4) and the
special-I/O decode all live here; the machine (`lisa.c`) only maps its
peripherals' physical I/O ranges.

## 2. Key types & files

| Name | What it is |
|---|---|
| `lisa_mmu.c` / `lisa_mmu.h` | the MMU, the strobes, the Status Register, the I/O dispatch |
| `lisa_translate_if` | the map's translation (`mem_translate_if_t`) and bus owner (`mem_bus_owner_t`) |
| `lisa_mmu_map_io` | a peripheral's physical I/O range |
| `lisa_status_byte`, `lisa_mmu_set_clock` | the Status Register and its cycle source |
| `lisa_logpoint_notify` | the memory-logpoint hook for the Lisa's accesses |
| `lisa_mmu_debug_view_set`, `lisa_mmu_debug_read`, `lisa_mmu_debug_read_phys` | the debugger's views |

## 3. Behaviour/algorithms

### 3.1 Translation model

24-bit logical address = `segment(23-17) | page(16-9) | byte(8-0)`; pages are
512 bytes. Each of 128 segments × 4 contexts has a 12-bit **SOR** (origin
physical page number) and 12-bit **SLR** (bits 11-8 = access/space code, bits
7-0 = length in pages, two's complement).

- **Space codes** (SLR 11-8): `01xx` main memory (bit1=R/W, bit0=non-stack),
  `1001` I/O, `1111` special-I/O (ROM + descriptor RAM), `1100` invalid.
- **Limit check** (non-stack): the hardware adds the page displacement to the
  two's-complement length byte and faults on an 8-bit carry — i.e. valid iff
  `(page + limit_byte) < 256`. `MEMLMT = $0700` → length byte `$00` → all 256
  pages valid (a full 128 KB segment). Stack segments invert the carry sense:
  the *top* `(limit_byte + 1)` pages of the segment are valid and it grows
  downward (limit byte `$00` ⇒ 1 page valid, `$FF` ⇒ all 128 KB) — `lisa_mmu.c`
  tests `(page + limit_byte) >= $FF` (a `>= $100` test was one page too
  strict and faulted a real jump).
  - **The Lisa OS does exercise stack segments.** `superstkmmu = 101`
    (`source-MMPRIM.TEXT:78`, *"mmu used to map the supervisor's stack"*) makes
    **logical segment 101 (`$ca0000–$cc0000`) the supervisor stack**, mapped in
    context 0 (supervisor); the kernel SSP base is `$cc0000` and grows down into
    it. So a wrong stack-limit sense (or an unmapped seg 101) makes every
    supervisor-mode exception-frame push fault — watch this when debugging
    post-mount faults. (The 68000 group-0 exception frame is only 14 bytes; do
    not push the 68030 92-byte Format-$B frame on the Lisa.)
- `physical_page = (SOR + page) & 0xFFF` (high nibble forced to 0);
  `physical = (physical_page << 9) | byte`.

### 3.2 START / setup mode

START is set at power-on and by the board's reset net, so a reset fetches its
vector from the boot ROM. The Office System depends on it: its restart (the
installer's **Start Up**) sets the address-error vector to `$FFFFFFFF` and
accesses an odd address, which halts the CPU, and the halt resets the board.
The descriptor RAM keeps its contents. While START is set, **logical bit 14 is a switch**:

- `bit14 = 0` → special-I/O *directly*, MMU bypassed. Sub-decoded by **bit15**:
  `0` → boot ROM (offset `addr & $3FFF`); `1` → descriptor RAM
  (segment = bits 23-17, SOR if bit3 else SLR).
- `bit14 = 1` → normal segment translation.

The boot ROM programs the descriptor RAM under START via `$xx8000`/`$xx8008`
writes (`SETMMU`), then strobes **SETUP off** at the `START` label to enter
"map land". Its runtime descriptor-write helper `WRTMMU` toggles SETUP on →
write → off.

### 3.3 Contexts

Active context = `(SEG2<<1)|SEG1` from the strobe latches. **Normal translation
forces context 0 in supervisor mode**; **descriptor-RAM access uses the raw
latch context with no supervisor override** — proven by the ROM's `CONCHK`
context test, which strobes `SEG1ON` and expects the descriptor regs to read
back context-1's (unprogrammed) values, not context 0's.

### 3.4 Control strobes ($00E000–$00E01E)

Each is a *strobe*: any access (read or write, value ignored) toggles the latch.
Decoded by `phys & 0x1E`:

| addr | latch | addr | latch |
| --- | --- | --- | --- |
| `$E008` | SEG1 = 0 | `$E00A` | SEG1 = 1 |
| `$E00C` | SEG2 = 0 | `$E00E` | SEG2 = 1 |
| `$E010` | **START = 1** | `$E012` | **START = 0** |
| `$E004` | DG2 = 0 | `$E006` | DG2 = 1 |
| `$E014` | SFMSK = 0 | `$E016` | SFMSK = 1 |
| `$E018` | VTMSK = 0 | `$E01A` | VTMSK = 1 |
| `$E01C` | PAROFF | `$E01E` | PARON |

START is set by `$E010` and cleared by `$E012` — the reverse of the other
latches' polarity, as the boot ROM's `WRTMMU` uses them ([reference
mmu.md](../../../reference/machines/lisa/mmu.md) §3.5, §5).

### 3.5 Status, video and I/O

- `$E800` Video Address Latch (write): holds A15-A20; framebuffer base =
  `latch << 15`.
- `$F800` Status Register (read): bit 2 = vertical retrace, modelled
  cycle-accurately and **active-low** — `lisa_status_byte()` derives it from the
  cycle counter (84896-cycle frame, 458-cycle retrace window; clock supplied by
  `lisa_mmu_set_clock()`), with the `vertical` latch set on the retrace-window edge
  and cleared during active scan **and by the VTIRDIS strobe (`$E018`)**. This
  matches the real hardware the ROM's VIDTST expects (wait bit 2 = 0 → strobe
  VTIRDIS → bit 2 = 1) and gives the OS a real-time retrace cadence
  ([reference lisa.md](../../../reference/machines/lisa/lisa.md) §6.4). The other
  latched bits are active-low too: bit 0 (soft error, not modelled) reads 1;
  bit 1 (hard error) reads 0 from a parity error until the PAROFF strobe; bit 3
  (bus timeout) reads 0 from an empty-slot timeout until the Memory Error
  Address latch is read. Bits 4-7 read 0.
- `$F000` Memory Error Address latch (read): A6-A20 of the last parity
  error's address in bits 1-15, bit 0 = 0 (a CPU access; 1 would be video).
  Reading it resets a latched bus timeout.
- Peripheral devices (VIA/SCC/floppy/Widget) register physical I/O ranges via
  `lisa_mmu_map_io()`; unclaimed on-board I/O floats and reads all-ones, and
  the empty expansion slots bus-error ([lisa.md](lisa.md) §3.2).

### 3.6 Serial-number PROM ($FE8000)

The PROM answers a read in special-I/O space (a segment whose SLR type is
`1111`) with physical bit 15 set, outside START mode; the boot ROM reaches it
in context 0, where segment 127 is special I/O. A context that maps the same
logical address as memory reads its memory.
`RDSERN` reads the machine serial bit-serially from `$FE8000` (sampling bit 15
of each word over two 56-word blocks), finds a sync byte, extracts nibbles, and
validates a decimal checksum. lisa_mmu emits a synthetic stream — an 8-bit sync
at the start of each half, zero elsewhere — whose decoded all-zero nibbles make
the checksum reduce to the four `$0F` sync nibbles (4×$0F = 60) cancelling the
ROM's −60, i.e. 0 == 0. Faithful: a real engraved serial would only change the
displayed/stored number, not the boot outcome.

### 3.7 Parity-error NMI

`PARTST` forces a wrong-parity write (DG2ON) then reads it back expecting a
**level-7 NMI** + the Memory Error Address latch. lisa_mmu marks the
written 64-byte granule (the latch's resolution) "bad" and, on a
parity-detect read of it, latches the address, sets the hard-error status
bit and asserts the level-7 NMI (a scheduled one-shot, since the level-IPL
model would otherwise re-fire). Level 7 is non-maskable on the 68000: the
CPU takes it on its edge even at mask 7 (`cpu_check_interrupt`:
`ipl > mask || (ipl == 7 && nmi_edge)`).

## 4. Object-model / shell surface

Every debugger read goes through `lisa_resolve_traced`, which takes a
`force_ctx` beside the privilege: −1 (`LISA_CTX_CPU`) is the hardware's
choice above, 0–3 reads that context's descriptors whatever the privilege.
The CPU paths always pass −1 (a constant, so the inlined resolver loses
nothing). The Lisa's MMU is board logic, so its inspector is the board's
`machine.board.mmu` (no `machine.cpu.mmu`); its `translate/walk/map/peek` take a trailing
`context` argument and pass it here
([debug_mmu.md](../../core/debug/debug_mmu.md) §3.1), so one stop answers
"where does `$20000` lead?" for all four contexts.

The memory views reach the same choice through a *debug view*
(`lisa_mmu_debug_view_set`): `LISA_VIEW_CPU`, a context 0–3, or
`LISA_VIEW_PHYSICAL` (main memory by physical address, the RAM address a
segment origin selects). `lisa_mmu_debug_read` — and so every
`memory_debug_read_*` caller: `memory.dump`, `memory.peek.bytes`,
`machine.debug.disasm` — reads through it. A method that takes a `context` sets the
view around its reads and restores the previous one before returning
(`debug_view_begin` / `debug_view_end` in `debug.c`), so the setting never
outlives one request. `memory_debug_read_phys` on the Lisa reads main
memory the same way (`lisa_mmu_debug_read_phys`); a debugger read of RAM
never raises the parity NMI, as a bus cycle would.

**Breakpoints in an absent segment.** A process's code segment is loaded on
demand: the first fetch from it takes a bus error, the operating system
maps the segment and returns to the same PC. The debugger checks
breakpoints before an instruction executes, so `check_breakpoints`
(`debug.c`) skips a PC whose translation fails in the context the CPU uses
(`pc_fetch_faults`); the breakpoint fires when the instruction really
runs. The Lisa's MMU makes no instruction/data distinction, so the debug
translation is exact for a fetch.

**Physical logpoints and watchpoints.** The Lisa's accesses bypass
`memory.c`'s slow path, so `lisa_logpoint_notify` calls the memory-logpoint
hook itself. It checks the logical page count and, for an access that
resolved to RAM, the physical page count too; the hook then compares
physical ranges against the RAM address `lisa_mmu_translate` gives. Only
main memory has physical addresses here: an I/O or ROM access never
matches a physical range.

**No Macintosh names under the Lisa's own systems.** The disassembler and
`machine.debug.mac.*` name line-A words and low-memory globals as a Macintosh
does. Under LOS or Xenix those words are not Macintosh traps, so
`machine.debug.mac.mode` (`auto`, `on`, `off`; `debug.c`) decides: in `auto` the
Macintosh views apply on every Macintosh and on a Lisa only while it runs
MacWorks — told apart by ROMBase (`$2AE`, read in context 0) pointing at
the Macintosh ROM image MacWorks loads above `$400000` and the line-A
vector (`$28`) leading into it. Elsewhere `machine.debug.mac.*` refuses, saying
why, and a line-A word disassembles as `LINEA $Axxx`
(`debug_mac_naming_active`, `mac_traps_data.c`). The same test decides
`machine.debug.mac.os` on a Lisa, and with it whether the machine watch's Mac OS
detectors (system error, `Ticks` frozen; `watch.c`) apply: under LOS and
Xenix `$16A` and `$AF0` are ordinary memory.

## 5. Checkpointing

The MMU's block is one field list (`LISA_MMU_CP_FIELDS`, shared by save, restore and the block's check): the SOR and SLR files of all four contexts, START and the segment latches, the video latch, the retrace state, the serial-PROM counter, the parity state (`bad_par_gran`, the error latch, `hard_error`), the bus-timeout flag and the pending NMI.

## 6. Testing

`lisa-vidchk` (the retrace bit), `lisa-debugger` (the context views, breakpoints in absent segments), `suite-lisa` and the OS boot rows.

## 7. Known debts

- Every Lisa access takes the slow path (§1). Filling the page cache would be legal — a 4 KB logical page always lies within one 128 KB-aligned segment and maps to a contiguous physical run — and is a performance optimisation not taken.
- The soft-error status bit (bit 0) is not modelled.

## 8. See also

- [lisa.md](lisa.md)
- [core/memory/memory.md](../../core/memory/memory.md) — the translation and bus-owner interfaces
