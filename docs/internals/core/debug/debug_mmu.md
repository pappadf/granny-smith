# MMU inspection: translate, walk, map, descriptor

The inspection methods every MMU kind's node answers the same way: the
CPU's `machine.cpu.mmu`, and on the Lisa the board's `machine.board.mmu`. The shared half — result shapes, the `map` sweep, the argument
tables — is
[src/core/debug/debug_mmu.c](../../../../src/core/debug/debug_mmu.c) /
[debug_mmu.h](../../../../src/core/debug/debug_mmu.h). The trace types are in
[src/core/memory/mmu_trace.h](../../../../src/core/memory/mmu_trace.h). The
per-MMU halves live with each MMU:
[mmu.c](../../../../src/core/memory/mmu.c) (68030),
[mmu040.c](../../../../src/core/memory/mmu040.c) (68040),
[ppc_mmu.c](../../../../src/core/cpu/ppc/ppc_mmu.c) (PowerPC 601/604) and
[lisa_mmu.c](../../../../src/core/memory/lisa_mmu.c) (the Lisa's segment
MMU). Their member tables live with each MMU too: the 68030 PMMU's and the
MC68851's (`pmmu030`, `pmmu851`) in `mmu.c`, the 68040's (`mmu040`) in
`mmu040.c`, the PowerPC's in [ppc.c](../../../../src/core/cpu/ppc/ppc.c) and
the Lisa's in `lisa_mmu.c`. The three 68K classes share their translate,
walk, map and peek entries (`MMU68K_METHODS`, `mmu.h`).

## 1. Responsibilities & design

A debugger asks the same four questions of any MMU:

- **translate**: where does this logical address go?
- **walk**: how did the MMU decide that?
- **map**: what is mapped at all?
- **descriptor**: what does this raw table entry say?

Each answer has one shape on all five MMU models. A script or the web Debug
view reads them with no per-architecture code; only the step names and the
descriptor fields differ, because the hardware does.

Two rules keep the answers trustworthy:

- **One translation per MMU.** Each MMU exposes a single side-effect-free
  translation function that fills an `mmu_xlate_t` and, when given one, an
  `mmu_trace_t`. `translate`, `walk` and `map` all call it; the walk is the
  same call with a trace attached.
- **The walker records its own trace.** The trace is written from inside
  the real table walker (`mmu_table_walk`, `m040_walk`, `xlate` /
  `bat_xlate` / `htab_search`, `lisa_resolve_traced`), at the point each
  decision is taken. It is not a second walker reconstructing what the
  first one did, so it cannot drift from the translation it explains. The
  hot paths pass `NULL` and pay one predictable branch per level.

Nothing here changes machine state. The walks run with the U/M (68K) and
R/C (PowerPC) history-bit updates off and fill no SoA entries. A PowerPC
protection failure still resolves, retried with the supervisor key, as
debug reads always have.

## 2. Key types & files

| Type / function | File | Role |
|---|---|---|
| `mmu_xlate_t` | `mmu_trace.h` | one answer: `phys`, `valid`, `via`, `access`, `space`, `span_bits` |
| `mmu_trace_t`, `mmu_trace_step_t` | `mmu_trace.h` | up to 12 steps of up to 16 named fields; header-only recording helpers |
| `mmu_debug_translate` | `mmu.c` | 68030 (and dispatch to the 68040) |
| `mmu040_debug_translate` | `mmu040.c` | 68040: the TT registers (the access kind's pair first), then the walk |
| `ppc_mmu_debug_translate` | `ppc_mmu.c` | 601/604 (`ppc_mmu_translate_debug_ex` is now a wrapper) |
| `lisa_mmu_debug_translate` | `lisa_mmu.c` | the segment MMU |
| `debug_mmu_translate` / `_walk` / `_map` | `debug_mmu.c` | the method bodies over a `debug_mmu_xlate_fn` |
| `debug_mmu_peek`, `DEBUG_MMU_PEEK_ARGS` | `debug_mmu.c` | the peek body (space, then size; a plain `VK_UINT` on every kind) over a `debug_mmu_read_fn` |

`span_bits` is the log2 size of the aligned region around the address that
translates the same way: linear `phys` with the same `via`/`access`, or
equally invalid. It is what lets `map` skip a 68030 early-termination
block, an invalid table branch or a T=1 segment in one step.

## 3. Behaviour

### 3.1 Result shapes

| Method | Arguments | Result |
|---|---|---|
| `translate` | `addr, [supervisor], [fetch]` (the Lisa: `…, [context]`) | `{phys?, valid, via, access?, space?, translation?}` |
| `walk` | `addr, [supervisor], [fetch]` (the Lisa: `…, [context]`) | translate's map plus `steps: [{step, outcome, …}]` |
| `map` | `[start], [end], [supervisor], [fetch], [limit]` (the Lisa: `…, [context]`) | `[{start, size, phys, via, access, space?, translation?}]` |
| `descriptor` | `addr, [count], [format]` (the Lisa: `segment, [count], [context]`) | `[{addr, desc, type, …}]` |
| `peek` | `addr, [size], [space]` (the Lisa: `…, [context]`) | the value |

- `phys` and `access` appear only for a valid translation.
- `via` is `identity` (translation off), `tt` (68K transparent
  translation), `bat`, `segment` (a PowerPC T=1 segment, or the Lisa), or
  `page` (a table walk).
- `access` is what the queried privilege may do: `rw`, `ro` or `none`. A
  68K supervisor-only page reads as `none` for the user. A PowerPC key/PP
  pair that denies the access still translates, and reports `none`.
- `space` is the Lisa's physical space: `ram`, `io`, `rom` or `mmureg`.
- `translation` is `"off"` when the queried side's translation is off (a
  68K MMU that is disabled, PowerPC MSR[DR] clear, or MSR[IR] clear for
  `fetch`), and absent otherwise. `translate`, `walk` and every `map` run
  carry it, so a script can tell a real-mode answer from the OS's mapping
  (see 3.4).
- An omitted `supervisor` means the CPU's current state (68K SR[S],
  PowerPC MSR[PR]). `fetch` selects the instruction side: the 68040's ITT
  registers (consulted before the DTTs), the PowerPC's IBATs and MSR[IT].
  The 68030 and the Lisa accept it and do not distinguish.
- The Lisa's methods take one more, trailing argument: `context` (0–3).
  The segment MMU keeps four descriptor sets; supervisor mode always uses
  context 0 (the operating system's) and user mode the one the SEG1/SEG2
  latches select, so `supervisor` alone can only reach the current user
  context. A given `context` reads that set whatever `supervisor` says;
  omitted, the hardware's choice applies as before. `peek` reads through
  it too, and its `physical` space is main memory by physical address
  (the RAM address a segment's origin selects; the I/O and ROM spaces
  have no physical name, so reach them through their segments).

### 3.2 Walk steps

Every step has `step` (what was consulted) and `outcome`:

- `miss`: this did not apply, and the search went on.
- `next`: a table descriptor, and the search followed it.
- `hit`: the translation was resolved here.
- `fault`: the search stopped here without one; `reason` says why.

The common fields are `name`, `index`, `addr` (the physical address
read), `desc` / `desc_lo` (the word or words read), `type`, `next` (the
next table) and `phys`. The steps follow the hardware's own order:

| MMU | Steps |
|---|---|
| 68030 | `tt` (`name` tt0/tt1 on a hit) · `root` (crp/srp: both words, limit) · `level` A–D (index, `addr`, descriptor, `dt`, `wp`/`u`/`s`, then `next`, or `m`/`ci`/`phys`/`size` on a page). `reason`: `invalid`, `limit`, `no page descriptor` |
| 68040 | `tt` (the access kind's pair first, then the other: the software TLB serves both streams, so any matching TTR translates) · `root` (urp/srp) · `level` root, pointer, page, and `indirect` when the page descriptor is indirect (`g`, `cm`, `s` on the page) |
| PowerPC 601 | `segment` (`sr`, `index`, `t`, `ks`, `kp`, `key`, `vsid` or `buid`) · `bat` · `pteg` primary · `pteg` secondary. A T=1 segment prevails over the BATs and ends the walk. |
| PowerPC 604 | `bat` (`dbat`/`ibat`) · `segment` · `pteg` primary · `pteg` secondary |
| Lisa | one `segment` step: `index`, `context`, `sor`, `slr`, `type`, `page`, `limit`. `reason`: `invalid`, `limit`, `empty slot` |

A BAT hit carries `index`, both BAT words, `key`, `pp`, `size` and `phys`.
A PTE group carries its `addr`, `hash` and `api`; on a hit it adds the
`slot`, the two PTE words, `pp`, `wimg`, `r`, `c` and `phys`.

Translation off, the Lisa's START-mode bypass, and a PowerPC fetch with
MSR[IT]=0 resolve as `identity` with no steps. The 601 with MSR[DT]=0
still consults the segment register, because a T=1 segment translates
regardless, so its walk shows that one step.

### 3.3 Map

`map` sweeps `[start, end)` (`end` defaults to the end of the space: 4 GB,
or 16 MB on the Lisa) one region at a time. Each step covers the
answer's `span_bits` region, or one page (4 KB; TC.PS on a 68030 or
MC68851 set to pages under 4 KB; 512 bytes on the Lisa) when the answer
gives none. The sweep merges adjacent valid regions into
a run while `phys` stays linear and `via`/`access`/`space` stay equal,
and lists at most `limit` runs (default 512). To continue, call `map`
again from the last run's end.

The spans are chosen so that a skipped region is truly uniform:

- **68030:** the level at which the walk ended.
- **68040:** 32 MB / 256 KB for an invalid root / pointer entry, else one
  page.
- **TT:** 16 MB, the A31–A24 match granule.
- **PowerPC BAT:** 128 KB. Every BAT block boundary lies on a 128 KB
  boundary, so one granule sees one winning BAT.
- **601 T=1 segment:** the whole 256 MB segment, since T=1 prevails.
- **604 T=1 segment:** only 128 KB, because a BAT elsewhere in the segment
  would win there.

A full 4 GB sweep of a PowerPC page table runs in tens of milliseconds
natively.

The PowerPC map covers the current context, meaning the VSIDs the segment
registers hold. Page-table entries of other address spaces are visible
through `descriptor`, not `map`.

### 3.4 PowerPC: the live translation state

On the PowerPC, `translate`, `walk`, `map` and `peek` follow the CPU's
live MSR[IR]/MSR[DR], as the hardware does. With translation off — the
nanokernel, an exception vector (the decrementer at `0x900`), anywhere
the guest runs in real mode — a logical address IS the physical address:
looking one up gives the same result as looking up that physical address.

- `translate` and `walk` answer `via = "identity"`, `phys` = the address,
  and `translation = "off"`. On the 601 a T=1 segment still translates
  (`via = "segment"`), with `translation = "off"` all the same.
- `map` lists identity runs, each with `translation = "off"`, so a range
  that is only partly resident looks wholly mapped at such an instant.
- `peek` reads the physical address, exactly as `machine.memory.peek` does:
  RAM, ROM and device registers at the access's width, and all ones in
  unbacked space. A low-memory global read this way is physical low
  memory, not the 68k world's copy (which the nanokernel relocates).

To read the operating system's view, stop where translation is on (check
`(machine.cpu.msr & 0x30) == 0x30`, or `translate(addr).translation`), or,
for 68k low-memory globals, use `machine.debug.mac.globals`, which always
resolves through the user mapping with translation forced on. A `peek`
that finds no translation fails with the address asked for and the reason:
`peek: no translation for $C403FD60 (no page-table entry, MSR[DR]=1)`, or
`(T=1 direct-store segment, …)`.

### 3.5 Descriptor formats

| MMU | `format` | Decoded |
|---|---|---|
| 68030, MC68851 | `short` (default), `long` | `dt`, `type` (`page` / `table`; at the last level a table type means indirect), `wp`, `u`, `s` (long), `m`, `ci`, `phys`, or `next` (bits 31:4) + `indirect` (bits 31:2, the address if this is an indirect descriptor) + `next_format`; `limit` and `lower_limit` (long table and long page descriptors). On the MC68851 also `g` and `l` (page) and `ral`, `wal`, `sg` (long). The page-address mask follows TC.PS. |
| 68040 | `page` (default), `pointer`, `root` | the level decides how a 4-byte word reads: `table` + `next`, or `page` (`wp`, `u`, `m`, `s`, `g`, `cm`, `phys`), or `indirect` + `next` |
| PowerPC | `pte` | `vsid`, `h`, `api`, `phys`, `r`, `c`, `wimg`, `pp`, and `ea` (see below) |
| Lisa | — (third argument is the `context`) | `segment`, `context`, `base`, `sor`, `slr`, `type`, `limit`, `stack`/`ro` (memory segments), `phys` (the segment's first page), `first_page` and `pages` (the valid page window the limit decodes to: `[0, B]` growing up, `[B, 255]` for a stack, `B = $FF − limit`) |

The PowerPC decoder also reverses the hash. A PTE group's address holds
the low ten bits of the hash, complemented for a secondary entry, and
hash = VSID ⊕ page index. So the page index is those bits ⊕ the VSID's
low ten bits, under the API's top six. When a segment register currently
holds the entry's VSID, the entry gets `ea`, the effective page address
it maps.

## 4. Object-model / shell surface

At the terminal, as command lines: a walk at the CPU's current privilege
and one at user privilege, a supervisor map, 68030 short descriptors, one
PowerPC PTE group, then the Lisa's context 2 map, a context 1 peek and a
physical peek of main memory:

```
machine.cpu.mmu.walk 0x40800000
machine.cpu.mmu.walk(0x2000, false).steps
machine.cpu.mmu.map supervisor=false limit=32
machine.cpu.mmu.descriptor 0x40800050 4
machine.cpu.mmu.descriptor 0x004e0000 8
machine.board.mmu.map context=2
machine.board.mmu.peek 0x20000 4 context=1
machine.board.mmu.peek 0x3f400 4 physical
```

And from Lua (a script, or the same lines typed at the terminal):

```lua
-- The Lisa: one logical address in each of the four contexts
for c = 0, 3 do
    local t = machine.board.mmu.translate(0x20000, {context = c})
    print(F"ctx ${c}: ${t}")
end

-- Which level stopped the walk?
local w = machine.cpu.mmu.walk(0x11004000)
local s = w.steps[#w.steps]
print(s.step, s.outcome, s.reason)
```

The web Debug view's MMU section has four tabs, each reading these
methods through `app/web2/src/bus/mmu.ts`:

- **State:** the MMU's registers. It is the one tab that keeps reading
  while the machine runs (four times a second, `MmuSection.svelte`), so a
  register that changes — the Lisa's context latch — can be watched live;
  the other tabs walk tables and ask for a pause.
- **Translate:** `walk`, one line per step.
- **Map:** `map`; clicking a run walks its start.
- **Descriptors:** `descriptor`, seeded from the PC's walk.

On the Lisa the S/U toggle gives way to a context selector — **Now** (the
CPU's own choice), **0 OS**, **1**, **2**, **3**, the latch's context marked
with a dot — that Translate, Map and Descriptors pass as `context`.
Translate adds **All four contexts**: the address translated in each, one
row per context (valid or not, physical address, RAM/I/O/ROM, access).
Descriptors shows a segment table in words (number, logical base, type,
length in pages and bytes, physical base, then the raw SOR/SLR). The
Memory section shares the selector for its logical reads and offers
Physical (main memory).

## 5. Checkpointing

Nothing to save: the methods read live state and keep none.

## 6. Testing

- Unit suites:
  - `tests/unit/suites/mmu/`: the 68030 trace, side-effect-freedom,
    `access`, TT, and the `map` sweep over a stand-in MMU.
  - `tests/unit/suites/mmu040/`: every 040 level including the indirect
    hop, and the ITT/DTT split.
  - `tests/unit/suites/ppc_mmu/`: the 601 and 604 step orders, a secondary
    PTE group hit, BAT and T=1 traces, and R/C left untouched.
- Integration row `mmu-inspect` boots a 68030, 68040, 601, 604 and Lisa
  machine. On each it checks against live guest tables that `walk`
  answers what `translate` answers, that every `map` run translates
  linearly to its last byte, and that `descriptor` reads the word the walk
  read. On the 604 it also checks that a PTE's reversed `ea` translates
  back to its page. On the 601 at reset (MSR[IR]/MSR[DR] clear) it checks
  that `translate` and `map` say `translation = "off"`, that `peek` reads
  what `machine.memory.peek` reads at the same address, and, once the ROM
  has turned translation on, that a failed `peek` names its address and
  reason. Then it finds a mapped address whose logical and physical bytes
  differ and checks that `gs.mem`, `gs.pstr`, `gs.cstr` and
  `machine.memory.peek.l(addr, "logical")` read `peek`'s logical bytes
  while a plain `machine.memory.peek.l` stays physical (#506).

## 7. Known debts

- The PowerPC `map` lists only the current context. A scan of the whole
  page table, grouping entries by VSID, would map every address space.
- The 68030 decoder cannot tell a table descriptor from an indirect one
  without knowing the level; `walk` can, since it knows the level.

## 8. See also

- [memory.md](../memory/memory.md): the 68030 PMMU and the SoA fast path.
- [mmu040.md](../memory/mmu040.md): the 68040 walker.
- [ppc.md](../cpu/ppc.md): the PowerPC MMU front end.
