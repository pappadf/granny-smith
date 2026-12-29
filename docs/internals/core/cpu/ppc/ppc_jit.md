# The PowerPC translation tier

Hot PowerPC code runs as WebAssembly generated at run time, compiled by
the host engine and called from the predecoded sprint loop.  It is a third
tier above the predecoded executor ([../predecode.md](../predecode.md)),
in the wasm builds only, behind `jit.enabled` (on by default there).  A translation
runs only where its result is the predecoded tier's; for anything else it
leaves, with the guest state committed, and the predecoded loop goes on.

Source: `src/core/cpu/ppc/ppc_jit.[ch]` (the byte writer, the translator,
the tier manager), `ppc_jit_diag.c` (the diagnostics behind `jit.trace`
and the `jit` node; the tier's dispatcher, FP helper and coherence hook
test the one flag, `jit.trace` nonzero, and call in there),
`ppc_jit_internal.h` (the declarations the two share), the `PPD_JIT_TRY` hook in
`ppc_pd_run.h`, `ppc_pd_classify_word` in `ppc_run.c`, `ppc_t.user_wok` in
`ppc_mmu.c`, the owner bits of the code-page marks in
`src/core/memory/memory.[ch]` and the tier hooks of
`src/core/cpu/predecode.[ch]`.

## 1. Responsibilities & design

### 1.1 What it is, and what it is not

It is a cache of compiled code for pages the predecoded tier already
runs, and it is entered only from the predecoded loop: with
`predecode.enabled = 0` nothing is translated, whatever `jit.enabled`
says.  Both switch at run time, mid-run; turning `jit.enabled` off drops
every translation (`ppc_jit_reset`).  It decides nothing about guest behaviour: every page that has a
translation still has its predecoded block, a translation can be dropped
at any time, and which tier ran an instruction is invisible to the guest.
The guest timeline is identical with and without it (§6).

It is not a tier for every build: native builds run no generated code
(`jit.available` is 0 there, and setting `jit.enabled = 1` fails with "no
code generation in this build").  They compile the translator and the
tier manager all the same, with host bindings that report an engine
running nothing, so the unit suite can emit and validate modules natively
(§6).  They do not pay for the tier's upkeep: `PPD_JIT_TRY` and its
no-progress latch, the `user_wok` upkeep beside the user fills and the call to the tier's
write hook are compiled in under `__EMSCRIPTEN__` only (without that guard
the native bench gate measured +2.34 % host instructions on g3dt-boot
predecoded; with it +0.09 %).  The tunables can be set in every build, so
scripts run anywhere.  It is not a tier for every
instruction: it translates the shapes the predecoded loop specializes
(T0) minus branches to themselves (they take a slot instead of folding;
`isync` is a no-op there unless BAT writes are pending, when it leaves), plus a few the
predecoded loop leaves generic (T1) that it decodes from the raw word
(§3.3).  It does not run in little-endian mode, or with supervisor data
translation unless `jit.supervisor` is set (the default; and then not before the
supervisor-translated SoA exists: every access would take the slow
path), and it is never entered while an interrupt is deliverable.

### 1.2 Design rules

- **Leave, never decide.**  An instruction outside the set, a memory
  access that misses the fast path, a block the budget cannot fit: the
  translation leaves at that instruction with everything before it
  committed, and the predecoded loop runs it.  The JIT raises no
  exception and computes no DSISR.  It calls into C through four
  imported helpers, none of which can raise an exception: `ppc_jit_code_store`
  completes a store only in the case where the switch core would complete
  it through a live write entry (§3.5); `ppc_jit_tb` reads the time
  base; `ppc_jit_fp` runs the interpreter's FP register-to-register
  leaves; `ppc_jit_dcbz` zeroes a block through a live write entry,
  deciding it with a side-effect-free page-table walk (§3.3).
- **The predecoded loop owns the sprint.**  A block runs only with a slot
  to spare after it, so `*instructions` reaches zero, and every sprint
  ends, in the predecoded loop (§3.4).
- **Nothing the guest can observe changes during a call.**  Interrupt
  inputs, MSR, the MMU and the code a translation runs can change only in
  places a translation leaves first.

## 2. Key types & files

### 2.1 Regions, members and chunks

A **region** (`jit_region_t`) is one megabyte of logical address space
under one fetch mode: the key is the base, MSR[IT] and MSR[PR].  Its
**members** (`jit_slot_t`, one per page) are the pages the predecoded tier
has run `jit.threshold` instructions in, each recorded with the host page it was
translated from (`host_adjust`, the fetch window's) and a snapshot of its
words.  The run-time **entry points** seen on a member (`extra[]`, counted
up to `JIT_ENTRY_HOT`) seed the translation.

The region's reachable code is split into **chunks** (`jit_chunk_t`), one
generated function each.  A reached word keeps its chunk (`owner[]`) from
one translation to the next; code reached for the first time goes into
new chunks, whole blocks in address order, at most `jit.chunk_cap`
instructions each (when a region's 255 chunks, `JIT_MAX_CHUNKS`, run out, everything is
assigned afresh).  A chunk holds the words of **steady** pages or of
**churny** ones, never both: a page is churny once its blocks were
invalidated before two translations in a row (`JIT_CHURNY_ON`), and steady
again once that count has decayed to zero: it rises by `JIT_CHURNY_STEP`
(16) at each translation that found the page invalidated and falls by one
at each that did not, so 32 untouched translations from the threshold, up
to 255 after a long churny stretch.  A function is
regenerated when any word of its chunk changes, so a chunk shared with
code that keeps changing would be regenerated with it; a chunk that has
come to hold both kinds gives up the churny pages' words, which are
assigned again as new (§3.2, the DR emulator).  Each chunk records a signature of what it was
translated from (its words, leaders and mappings), and a translation
regenerates only the chunks whose signature changed: new code costs a new
small function, not the retranslation of what was there.  A chunk whose
words and ownership are unchanged and that only gained leaders (new code
branching into the middle of its blocks) keeps its function too, unless
enough translations of the region have passed since its last one (an
interval doubling with each of its translations): the function is still
right, the new entries are only not translated yet (the interval starts
at `JIT_SPLIT_COMPILES`, 16 translations, and doubles up to 2^10 times
that).  A chunk whose signature did not change keeps its function and has
all its blocks revalidated, so a guest rewrite that stores the same words
(the DR emulator rewriting identical `bl` words) invalidates blocks but
costs no compile; a chunk that translated to nothing is remembered and not
retried until it changes.  The
optimizing compile of a function grows faster than linearly with its size
and its live locals (emu-core-bench measured 11 s in V8's TurboFan for a
660 KB function; here a 4096-instruction cap ran slower than 1024 and took
six times longer to optimize), so chunks are small and branches between
them chain (§3.6).

Why a region and not a page: on the real rows a page visit runs only 3.4
(pm6100) to 15.4 (G3) instructions, and 83-100 % of page-to-page
transitions stay inside one megabyte.  In the prototype (an emu68k-shaped
kernel), one function per page, chained pages and lazy-register variants
ran 144-234 MIPS against 291 predecoded; a chunked region ran 344-356.
Dropping a page's whole translation on any store into it lost 16× on the
DR-cache shape (13 MIPS); invalidating only the blocks that translated the
stored words (§3.7) kept parity.  Cutting the reachability walk at the
chunk cap never converged (a storm of about 65 K compiles), hence the
order: reachability over the whole region first, then whole blocks into
chunks.  Per member page and chunk, `maps[]` gives the chunk's
block at each word that leads one; per member word, `owner[]` and `cov[]`
give the chunk and block that translated it.

### 2.2 The generated function

```
(param p budget entry folds) (result budget)
  ;; prologue: CR/XER/LR/CTR, the SoA tables, the address mask, the 601
  ;;           T=1 mask (MSR[DT] clear only)
  block $out
    block $chain
      loop $loop
        block $b(n-1) ... block $b0
          local.get $idx
          br_table $b0 .. $b(n-1) $out
        end   ;; block 0: guard, its GPRs into locals, body, way on
        ...
      end
    end       ;; the chain stub: tail-call another chunk's function (§3.6)
  end
  ;; epilogue: CR/XER/LR/CTR, pc, the fold allowance; return the budget
```

A block loads the GPRs its instructions name into their locals after its
guard and stores the ones it may write on every way out (`jit.regs = 0`),
so live ranges stay inside a block and entering or leaving a function
costs only the registers of the block it passes through.  `jit.regs = 1`
keeps them in locals for the whole function instead (prologue, `$out` and
the chain stub).  A block with loads or stores wraps its body in `$deopt`:
an access that misses the fast path sets the instruction's index and
branches there, and one tail per block gives the slots back and leaves.

A branch to a later block of the chunk is a `br` to that block's label
(`jit.direct`, the default): the labels close in block order right
before each block's code, so block *j* is `(j - b - 1)` levels out from
block *b*'s body, and it lands on the same guard the dispatcher would.
A backward branch, a self-loop and an entry set `$idx` and go through
the `br_table`.  On Quake III's demo 72 of the hottest chunk's 108
dispatcher trips were forward; making them direct measured about +1 %
(two runs each, within the noise).

One module per function, importing the emulator's memory (shared in the
pthreads build), its function table, `ppc_jit_code_store`, `ppc_jit_tb`, `ppc_jit_fp`
and `ppc_jit_dcbz`; the export
goes into the table (a freed slot, or a new one: `-sALLOW_TABLE_GROWTH`,
64 at a time; without the reuse the table grew on every recompile and
smc-burst ran at 101 MIPS instead of 569), and its index is the function
pointer the dispatcher calls.  After instantiation the dispatcher calls it once with a zero
budget on a scratch state, so the engine compiles it now and not at its
first real entry (V8 compiles wasm functions lazily, at their first call).

**Code size.**  That compile is V8's baseline tier at a fixed rate per
byte, about 20 MB/s whatever the function's size (measured on the Mac OS
X scenario, `docs/guide/BENCHMARKS.md`), and it is most of what a
translation costs: generating the module is a tenth of it.  So the
translator keeps bytes down where that costs no run time.  Each module
defines three store helpers after its function (8, 16 and 32 bits, on the
604 and 750): the fast path of a store and, in a user-mode region, its
slow path through `ppc_jit_code_store`, which inline was most of a
store's code.  A helper returns that function's status; the call site
leaves through its block's deopt tail at the store (not stored) or at the
next instruction (stored into translated code).  Loads stay inline: the
same treatment cost more at run time than their smaller code saved, as
did keeping registers in locals for the whole function (`jit.regs = 1`,
21 % fewer bytes, slower code).  On the Mac OS X scenario (cold / warm
round, ms): every access inline 5297 / 3528, every access through helpers
5582 / 3705, stores through helpers and loads inline (kept) 5017 / 3552,
loads through helpers and stores inline 5440 / 3668, `jit.regs = 1`
5272 / 3886.  Before the store helpers a translation averaged 93 bytes per
instruction (126 per access; blocks of 3.9 instructions, so per-block code
was a third of the bytes).  The access test has no T=1 term on the
604 and 750 (their mask is always zero).  `jit.trace = 5` prints the
bytes per guest instruction by what they are for: on the Mac OS X
scenario about 77, of which instruction bodies 43, block guards 12,
deopt tails 9, register loads 7, ways out 4.5, prologue and epilogue 2.

**Asynchronous compiles** (`jit.async`, the default except under Node).
`compile_region` hands each module to `WebAssembly.compile` and records
the chunk as pending (a token).  The promise resolves on the core thread
between its ticks — the browser build's main loop returns to the event
loop — and `ppc_jit_ready` installs the function if the chunk still
waits for that token (a chunk retranslated or dropped meanwhile drops
it).  At most `JIT_PENDING` (512) compiles are in flight; a slot
reused before its compile lands drops that compile, and its chunk is
translated again at the region's next translation (as is a chunk whose
module the engine refused).  A pending chunk's
code runs predecoded, and its entries are not counted.  Under Node a
script's `machine.scheduler.run` never returns to the event loop, so the headless
builds and the differential compile synchronously (unless `jit.async` is
set explicitly).

What `jit.async` does *not* take off the core thread: the translation,
the instantiation, and the engine's real compile.  `WebAssembly.compile`
only validates (about 132 MB/s); V8 compiles each function lazily at its
first call, and that is `install_fn`'s zero-budget call in `ppc_jit_ready`,
on the core thread.  On the Mac OS X scenario the engine's compile is
about 85 % of the measured compile time (583 of 682 ms) and generating the
modules 59 ms.  In Chromium the scenario's 148 modules (7.6 MB) cost 246 ms
with the default flags, 962 ms with `--no-wasm-lazy-compilation` and
5762 ms compiled eagerly without dynamic tiering.  A worker that compiles
each module and makes its first call there, then hands the compiled
module over, would move that cost off the emulator thread; it is not
built.  So the only bound on what translation costs the emulator thread
is the governor's share of wall time (§3.1); there is no per-frame cap.

**Engine tiers.**  A fresh translation runs as V8's baseline (Liftoff)
code, at about the predecoded tier's speed; it gains once TurboFan has
optimized it (about 1.25-1.7× the predecoded tier), and a translation
replaced before that never gains.  This is also why the benchmarks time
the jit executor by wall clock, unpinned: the optimizing compiles run on
the engine's background threads (§6).

## 3. Behaviour & algorithms

### 3.1 Entry and promotion

`PPD_JIT_TRY` runs where the predecoded loop looks a page up, when the
fetch window maps p->pc's page: at the start of `relookup`, and after the
window was refilled there (after a page change, and after every generic
step: about one lookup per three instructions on firmware code).  Two
caches keep the declined lookups cheap, checked inline: the page the
dispatcher last declined (`g_ppc_jit_cold`: the hook adds the budget spent
since to its heat until the heat reaches the threshold) and a
direct-mapped set of declined member words (`g_ppc_jit_skip`: no block
there yet, an entry that runs too short, a volatile page), cleared by
every translation and every 4096 dispatcher calls.

`ppc_jit_enter` finds the region and the member; when the member's fetch
mapping is the window's and its chunk has a valid block at the pc, it
calls the chunk's function.  Otherwise it counts: a page becomes a member
once the predecoded tier has run `jit.threshold` instructions in it (the
budget spent between a declined lookup and the next one); a word that
leads no block becomes an entry point after `JIT_ENTRY_HOT` (8) entries
(one entered rarely is not worth a translation) -- except the word the
last `rfi` returned to (`ppc_t.rfi_pc`), which is not counted
(`jit.rfi_skips`): an interrupt lands on any word of hot code, and
counting its return made a leader of every word of the hottest routines
within seconds of play, splitting them into one-instruction blocks for
good (Quake III's vertex transform ran at 121 wasm operations per
instruction that way).  The loop runs on from an interrupt's return to
the next leader instead.  The region is retranslated
when entry points were added, or invalidated blocks have been quiet for
`jit.quiet` entries, and the region's cooldown has passed: `jit.cooldown`
entries, doubling with every translation of the region up to
`JIT_COOL_MAX` (65536).  `jit.cooldown = 0` removes only the initial
wait: the first translation then sets the cooldown to 1, and every later
one doubles it as before.  An entry whose
runs keep ending within `JIT_POOR_RUN` (8) slots, `JIT_POOR_MAX` (32) more
often than not (a short loop around an untranslated instruction), is not
entered again before the next translation.

The tier is asked only at a relookup: a branch inside the page (the
predecoded `_IN` forms) never reaches `PPD_JIT_TRY`.  A loop entered in
the middle (after an interrupt, or a system call's return) therefore
stays predecoded until it leaves its page.

**The governor.**  Translating and compiling may take at most
`jit.budget` percent of the wall time since translation began (plus a
start allowance, `JIT_BUDGET_START_MS`, 50 ms); a translation due beyond
that is deferred by another cooldown.  Code that keeps changing — a boot — then costs at most that
share, and a working set that settles is translated soon after.  Which
translations exist is invisible to the guest, so a host-time decision is
safe; but what gets translated then depends on the host's speed, and the
translated share of identical guest work varies by a few points from run
to run (87.5-91 % on the Mac OS X warm round), which is benchmark noise.
A budget counted in guest instructions would be deterministic; it is not
built.  More budget does not pay inside an interaction: on the Mac OS X
scenario (5-round medians, cold / warm ms) 3 % gave 5258 / 3437, 10 %
5245 / 3676, 30 % 5474 / 3631, 100 % 5696 / 3613.  The extra code is
lukewarm, and without a limit whole regions recompile as pages join them
(an early run: 414 compiles for 35 regions).

An exit that made no progress (the entry block cannot fit the budget, or
was invalidated) is not retried before the predecoded loop has run an
instruction (`jit_skip_pc`).

### 3.2 Reachability and chunks

`compile_region` walks the direct control flow from the entry points over
the member pages: a block leader is an entry point, a branch target, or
the instruction after a conditional branch, as far as the predecoded tier
has run it: a word whose predecoded entry was never decoded never executed
(the pool decodes at dispatch; a peek at its cache, no lookup), and code
that never ran is not translated.  The continuation after a
call, after an untranslated instruction and off the end of a page is not
followed: the 68K emulator keeps operands after its calls, and data
translated as code turns every store to it into an invalidation.  Those
continuations become leaders once execution enters them (§3.1).  A word
already translated counts as run (its predecoded entry may never be
decoded again).  A word the guest keeps rewriting — stored into
`JIT_UNSTABLE_WRITES` (4) times between two translations of its region;
the 68K emulator toggles some of its own branches — is not translated from
then on: the walk continues after it, and the predecoded loop runs it.
Such a word, and a never-decoded one, is never `reached`, so the walk
marks it `walked` and expands it once: before that, every branch into a
run of them walked the whole run again, quadratic in the run's length (a
Quake III region took 227 M pushes for 9 K instructions, 0.5-9.7 s per
compile on the emulator thread, and the translation budget then deferred
everything after it).
Then it assigns words to chunks (§2.1); new words that continue a run of
a chunk join that chunk.  A word of another chunk, or one not reached,
ends a block (the translator's leader value 2): a block covers only words
its chunk owns, or a store into the others would not invalidate it.  Member words keep their classification
between translations; only changed words are classified again.

A member page whose blocks are invalidated after `JIT_CHURN_MAX` (1)
translation is code being written while it runs: it becomes volatile, is
not translated, and loses the tier's code-page mark.  It is tried again
after `JIT_VOLATILE_LOOKUPS` (2 M) dispatcher calls, an interval doubling
every time it turns volatile again, up to 2^12 times that.

The case that sets the limit at one is the PCI Power Macs' 68K emulator,
the DR (dynamic recompilation) emulator: its translation cache
(`0x69019000` up to `0x6903D060`, 144 KB) is rewritten in bursts -- new
translations at a bump pointer, `bl dispatcher` patched into `b target`
as it chains blocks, evicted blocks unlinked -- and flushed whole when it
fills.  On the System 7.6 desktop with Energy Saver in front that is
every 5 seconds (Energy Saver's `WaitNextEvent` sleep of 300 ticks runs
the Process Manager's `'scod'` code, whose translations overflow the
cache).  Retranslating the cache after each flush cost more than its
translations saved before the next one (Node and browser, measured
against a limit of 3 and against a policy that retranslated sooner); the
predecoded tier runs the cache and the tier the emulator's runtime and
the ROM (PM8500 desktop, 600 M instructions: 53 -> 60 MIPS in Node,
`main` 46; in the browser +0.4 % -> +6 % over the predecoded tier).
The PM6100's emulator, which does not translate, is unaffected.

A time-aware policy was tried and dropped: churn counted only for
invalidations within 4 M instructions of a translation, write and
unstable counts reset after a quiet spell, the cooldown doubled only for
back-to-back translations.  The translated share rose to 90-98 % (from
78-84 %), but the PM8500 desktop ran slower (Node 48-53 MIPS against
54-56; browser 43.7 against 46.3 predecoded): the DR cache is replaced
every 5 seconds, so its translations die before they pay back, although
while they live they run about 1.8× the predecoded tier.  (A 10 % budget
did not help, and `--no-liftoff` showed V8's tier-up was not the cause.)
DR blocks also end in `bl dispatcher`: about 2.3 M exits per 100 M
instructions.

**What that loss was.**  `jit.churn_ok = 1` translates the cache (no page
turns volatile, no word unstable; for experiments), and with it the
PM8500 desktop ran 34-51 MIPS in Node against 91-109 with the cache left
to the predecoded tier, at a 97-99.5 % share and 470-1,330 instructions per
entry, also in windows with no compile at all.  A profile of the same
400 M instructions showed where: the emulator's *runtime* (`69010000`-
`69018000`, never written), 0.41 s translated in the stock run, cost
3.67 s, and every function had been generated 2.2 times in 9 s.  The
runtime and the cache are one megabyte, so one region; new code of both
was assigned to the same chunks in address order, the cache's changes
changed those chunks' signatures, and the runtime's functions were
regenerated with every translation of the region (100 times in 600 M
instructions) and so never left the engine's baseline tier, which runs
slower than the predecoded loop (PM6100 desktop: `--liftoff-only` 58-66
MIPS, predecoded 87).  Not the cost of the stores (the helpers called
from translated code were about 5 %).  With steady and churny pages in
separate chunks (§2.1) the runtime's functions are not regenerated at
all.

The second cause was the cache's own translations: **blocks of one
instruction** (55,564 instructions in 52,646 blocks, 119 bytes each).  A
member page remembered every word that had ever been a run-time entry
point (`extra[]`), through any number of rewrites of the page, so after a
few generations of the cache every word of it led a block.  A store now
clears the entry count of the words it writes (an entry point belongs to
the code that was there), and a page that turns volatile clears them all:
3.0 instructions per block, 83 bytes each, and five times fewer block
invalidations.  With both, `jit.churn_ok = 1` runs the PM8500 desktop at
the stock tier's speed: with the Energy Saver message in front, medians
of 9 windows 106-116 MIPS over four runs against 103-110 stock; at the
idle Finder 115 against 118 (105 with `jit.budget = 100`).  The translated
share is 71-97 % instead of 47 %, and entries into translated code fall
from 2.2 M to 0.6-1.2 M per 100 M instructions.

What did not matter, measured on that configuration: the engine's
baseline tier (`--wasm-tiering-budget=1000`, tier-up at once: medians 112
and 104 against 106 and 108), `--no-liftoff` (slower: the optimizing
compile takes about 0.2 ms per guest instruction, 200 ms for a
1024-instruction function, and 71 s of it ran in the background over one
run before the block fix), smaller chunks (`jit.chunk_cap = 128`: each
module costs about 3 ms on the emulator thread whatever its size, 0.9 s
per translation of the cache), and the translation budget (3 % against
100 %).  Translated cache code is simply about as fast as the predecoded
loop running it, as on the PM6100's interpretive emulator (99.8 %
translated, no gain): its blocks are three instructions long, and the
per-block cost (guard, register loads and stores, the way out) is what
there is left to remove.  So
the cache stays with the predecoded tier by default.  What the cache does,
measured on that desktop: 15.6 stores per 1000 instructions land in it,
99.4 % of them data (83 two-word inline caches of indirect 68K jumps,
each right after a `bl` into the runtime); executed words change 9,750
times per 100 M instructions on average, in a cycle of about 300 M (the
flush): 20-29 K in the first 100 M, about 4.5 K in the next, 100-270 in
the last; a generation's code is not at the last one's addresses.  The
cache is also kept out by the unstable-word rule, not only the volatile
one: every word is rewritten each generation, and unstable is for good.

### 3.3 Translation

`compile_region` classifies each member page's words (cached in the
slot until they change) and `translate()` builds the chunk's blocks from
them.  The classifier is the predecoded tier's, plus the translator's own shapes (`ppc_jit_classify.h`, the
decode tree's fourth instantiation: its leaves return the translator's
ids, so a form the interpreter rejects -- an invalid BO, a reserved field
set on a row that checks it -- is never translated; the hand classifier
it replaced translated `bc`/`bclr`/`bcctr` with an invalid BO and the
`addme`/`addze`/`subfme`/`subfze`/`neg` forms with rB set): every
`bc` form the T0 ids leave out (linking, decrementing with a condition),
conditional, decrementing and linking `bclr`/`bcctr`, the X-form loads and
stores, the XO-form carrying, extended and OE add/subtract family, the
D-form accesses with rA = 0, `lmw`/`stmw` (one test for the whole transfer: word-aligned, inside one page, the page's SoA entry present -- anything else leaves at the instruction for the C forms), `mcrxr`, and `mfspr`/`mtspr` of the plain
supervisor SPRs (DSISR, DAR, SRR0/1, SPRG0-3, the `PPC_SPR_JIT` rows of
`ppc_spr.h`, which a static assertion holds to supervisor-only, every model
and a plain field both ways: fields of `ppc_t` with no side effect; in a user-mode region they raise a program interrupt, so
they stay in C there).  For a kernel that runs translated (Mac OS X):
`mfmsr`; `mtmsr` when only bits nothing translated depends on change
(EE, RI, FP, ME, PM) and no BAT write is pending -- any other
change (FE0/FE1 included: enabling them with FPSCR[FEX] set raises a
program exception), or POW, leaves for C, and setting EE with an interrupt pending
leaves after it so the predecoded loop takes the interrupt (the first
build tested that bit with a 0/1 flag, so the exit never fired and the
interrupt came late: the Mac OS X checkpoint compare caught it, and
switching instruction groups off one at a time isolated it); `mftb`
(TBL/TBU; not on the 601, which has no time base) through an imported
helper (`ppc_jit_tb`) that brings the scheduler's burndown up to the
instruction and reads `ppc_tb_now`; `lwarx`/`stwcx.` on the word-aligned fast path (the
reservation flag and `reserve_addr`, the EA, as C keeps them; unaligned
or missing accesses leave); the non-OE `divw`/`divwu` (zero for a zero
divisor and for `0x80000000 / -1`, as C), `mulhw`/`mulhwu`, `eqv` and
`sraw` (CA as `ppc_do_sraw`); `lwbrx`/`stwbrx`.  On the 604 and 750
(not the 601: its T=1 segments and boundary rules stay in C), floating
point: `lfs`/`lfsu`/`lfd`/`lfdu`/`stfs`/`stfsu`/`stfd` and their X forms
inline on the fast path with MSR[FP] set, MSR[LE] clear and the EA
word-aligned (what the 604 and 750 require; a doubleword need not be
8-aligned, and one crossing a page leaves) -- `lfs` widens exactly
(bitwise for inf/NaN, `ppc_f32_to_f64`), `stfs` is the bit selection and
leaves when it would denormalize, `stfd` is two words through the store
helper; `fadd`/`fsub`/`fmul` and the madd family, single and double, inline:
`ppc_softfp.c`'s host fast path step for step (round to nearest, the
operands, product and result inside its exponent envelope, a product of
two short significands, which is exact so no fma is needed -- wasm has
none) with FPSCR[XE] clear, so only FR, FI, XX (FX on its rise) and FPRF
change; zeros inline as well, which the C fast path leaves to its slow
one: a zero operand (a zero factor's product is an exact ±0, a sum with a
zero term is the other term, rounded as any result) and an exact zero
result (cancellation, or a product with a zero factor: FR and FI clear,
FPRF ±zero), with IEEE's signed-zero rules, which round to nearest shares
with the kernel (a product of two nonzero factors that underflows to zero
still leaves); any check that fails, and every other arithmetic or move with
Rc clear, and `fcmpu`/`fcmpo`, call an imported helper (`ppc_jit_fp`)
that runs the interpreter's own leaves (`ppc_execute_fp`, the decode tree
with only the FP register-to-register leaves of `ppc_ops_fp.h` live), so
results and FPSCR are the predecoded loop's either way; it declines (leave at the instruction)
when FP is unavailable or an FP exception is enabled, and a compare
returns its CR field for the translation's CR local.  A compare with
ordered operands (no NaN) runs inline instead, as `ppc_fcmp`'s ordered
path does: c from the comparison (-0 == +0) into the CR field and
FPSCR[FPCC], nothing else changing (FPCC is no exception bit, so the
summary bits stay derived); a NaN operand takes the helper.  The moves
(`fmr`, `fneg`, `fabs`, `fnabs`) and `fsel` (frA >= 0, -0 included, a NaN
frA picking frB), which change no FPSCR bit, run inline once MSR[FP] is
set; `fctiwz` of a finite value whose truncation fits 32 bits runs inline
with FP exceptions off and FPSCR[XE] clear (`ppc_sf_fctiw`'s in-range
path: FR and FI cleared, FI and XX -- FX on its rise -- when inexact,
FPRF unchanged); the rest of `fctiwz` (VXCVI, the saturations) takes the
helper.  On Quake III's demo these took the helper's calls from 427 M to
303 M, and the zeros from 315 M to 69 M (+2.4 % MIPS over the demo, +4 %
in its second half; zero operands were two thirds of the calls, `fmadds`
with one 39 %).  What is left: `fdivs` (40 %), double-precision
arithmetic with long significands, whose product is not exact in a
double (35 %), `frsp` (17 %) and `frsqrte` (5 %).  `jit.trace = 17`, set
before the code is translated, checks every inline arithmetic word
against the kernel (the helper computes the kernel's result and FPSCR
before it, restoring the state, and compares them after); `jit.trace =
18` prints the totals (695 M words checked over the demo, none
different).
Mode changes (`rfi`, `sc`, traps), DEC (its reads depend on time), the
segment registers, the FP record forms and FPSCR moves stay in C.
`dcbz` (not the 601's) calls an imported helper (`ppc_jit_dcbz`) with its
EA: it zeroes the block through the live write entry when
`ppc_dcbz_host` (ppc_mmu.c) finds the block plain memory — the data
cache on, no T=1 segment, W and I clear, not a device's block, the page
in the active write table, decided with a side-effect-free walk — and
otherwise declines, leaving the instruction to the predecoded loop (the
alignment exception, the no-op, the held line, the fill).  A page with
translated code has no RAM write entry, so it never zeroes a translation.
Untranslated, it was 29 % of all exits on the Quake III demo.  The kernel runs translated only
with `jit.supervisor` set, the default.  When it was introduced the
kernel was a net loss translated: on the Mac OS X 10.1 boot to the
Finder (Node, 6.1 G instructions) 89 % of instructions ran translated,
but the boot took 92 s against 86 s user-only and 82 s with the JIT off,
the kernel leaving translated code every 60-85 instructions in its
busiest stretches.  Since then (chains across regions, §3.6; the store
helpers; the 300 K threshold) the Mac OS X 10.0.3 boot to the settled
Finder (Node, 6.1 G instructions) takes 66-67 s with it, 77-79 s
user-only and 86-92 s with the JIT off.  (History: before the floating
point below was translated, what left translated code most per Mac OS X
warm round, JIT with supervisor code, was `lfd` 264 K, `mfspr` (DEC, HID0) 241 K, `stfd`
120 K, `lfs` 104 K, `dcbz` 93 K, `rfi` 90 K, `mtsr` 59 K.  Translating
`lfd`/`lfdu`/`stfd`/`stfdu` alone was tried for Mac OS X and reverted:
with a doubleword-alignment guard one hot access deopted 190 K times a
round (Darwin aligns doubles in structures to 4); with the word alignment
the 604 and 750 actually require, there was no measurable gain (share
87.5-91 % against 89.2-89.6 %, 2950-3351 ms against 3013-3256); those
loads and stores are translated now, for Quake III.)  Quake
III on the G3 is the other extreme: half its instructions ran in the
predecoded loop, leaving translated code at `lfs` (618 K exits in 10 s),
`lfd` (489 K), `stwbrx` (291 K), `stfd` and `lfsx`, and behind them
`fcmpo` (1.29 M).  With the floating point above translated, in a Q3DM0
browser checkpoint (WebGPU takeover, draws not rasterised so the
software GPU is not the limit) the share went from 49 % to 97 % and the
throughput from 38 to 77 MIPS, twice the frames.  Inlining the fast path
then took the C kernel from 16 % of the emulator thread to 6 % and the
helper call from 8 % to 3 %: 81 to 92 MIPS (alternated pairs, 79-83
against 87-98), 2.4 times the first throughput.  The checkpoint compare
(Node, from an in-game checkpoint, 3 G instructions, eager translation)
finds the guest state identical to the predecoded loop's.  What left
translated code most after that was `dcbz` (167 K exits a second), which
is translated now too.  The way
to find what to translate next is `jit.trace = 3`, the untranslated exits
summed by opcode: `mcrxr` led on the PM6100 desktop (331 K exits per
150 M instructions), and translating it took the row from 68 to 79 MIPS.

It emits each block's instructions from the
entry fields: registers as wasm locals, immediates and masks as
constants, CR0 records and compares with XER[SO], XER[CA] and XER[OV] as
bits of the XER local, the 601's `mtxer` mask.  A forward branch to a
block of the chunk is a direct `br` to its label (`jit.direct`, §2.2); a
backward one, or any with `jit.direct = 0`, is `idx = b; br $loop`; `blr`
and `bctr` look the target up in the chunk's maps (`jt_ref_t refs[]`,
skipping the fetch-TLB probe for a target on the instruction's own
logical page); anything else goes to the chain stub.
Blocks lay out in address order inside one loop; a block falls into the
next when it starts right after it.

**Blocks that run through a branch** (`jit.inline`, 8 by default).  A
block ends at its first branch, and code shaped like an interpreter is
mostly branches: on the PM6100 at the System 7.6 desktop, where 99.8 % of
the instructions run translated, blocks average 2.5 instructions, half of
them end in an unconditional `b` (the 68K emulator's dispatch table is
two-instruction stubs, an operation and a `b` to the handler), a quarter
because the next word leads another block, 16 % in a conditional branch
and 10 % in `blr`/`bctr`.  At that length the block's fixed cost (the
guard, the registers in and out, the way on) is most of it, and the tier
ran no faster than the predecoded loop (86 against 87 MIPS).

With `jit.inline = n` (0 or 1 ends every block at its first branch), a block that ends in an unconditional direct `b`
goes on with a **copy** of the code at the branch's target, up to that
code's next branch, and again from there: up to *n* stretches and 64
instructions (`JIT_INL_LEN`).  The words copied are words some chunk of
the region translates (reached, and not left to the predecoded loop); the
block the target leads stays, for everything else that goes there.  The
branch itself costs nothing in the generated code but, on another page in
instruction-translation mode, the fetch-mapping check of §3.6.  The
block's guard takes the slots and folds of all its stretches at once; a
deopt tail gives back what was not used and finds the instruction's
address from its position (one compare per stretch and per branch, in the
tail only).

What it gives, Node, medians of 9 windows of 100 M instructions:

| | `inline` 0 | 4 | 8 | 16 |
|---|---:|---:|---:|---:|
| PM6100 desktop (interpretive emulator) | 86-95 | 136-141 | 148-160 | 149-153 |
| PM8500 desktop (DR emulator; three alternated pairs at 8) | 103-111 | | 107-117 | |
| Mac OS X scenario, cold / warm ms (3 runs) | 1902 / 1227 | | 1862 / 1201 | |

The guest timeline is the same (the differential's `jit-inline` runs, §6;
the scenario's instruction counts).

The bench rows (`scripts/bench/run.py`, metric B by wall clock, the jit
executor, alternated rounds; head a build with `-DJIT_INLINE_DEFAULT=8`,
base the same sources without it) and the browser
(`perf-jit.spec.ts` with `PERF_JIT_INLINE=8`, headless Chromium, turbo,
four alternated rounds, where the modules compile asynchronously):

| Row | Base MIPS | `inline` 8 | Ratio (95 % CI) |
|---|---:|---:|---|
| `pm6100-68kemu` | 100.6 | 157.9 | 1.570 (1.459-1.622) |
| `pm8500-finder` | 109.8 | 110.7 | 1.008 (0.976-1.052) |
| `g3dt-boot` (11 rounds) | 120.6 | 121.3 | 1.006 (0.969-1.034) |
| `pm7500-of` (11 rounds) | 59.6 | 55.1 | 0.923 (0.889-1.025) |

| Browser, median MIPS | predecoded | tier | tier, `inline` 8 |
|---|---:|---:|---:|
| PM6100 at the System 7.6 desktop | 61.4 | 84.0 | 133.1 |
| PM6100, media-free | 88.8 | 112.7 | 164.7 |
| PM8500 at the System 7.6 desktop | 73.4 | 81.0 | 81.6 |

The one row that may lose is the 7500's Open Firmware, where the tier
already loses to the predecoded loop (§4).  Quake III's demo `four`
(`g3-rage128-quake3-demo`'s script, Node, the software rasteriser) plays
to its end with it and without, the same either way: 3,233 frames,
16,046,175 primitives, 96 % of the instructions translated.  Its host
time does not tell them apart (two runs each: 774 and 702 s with it, 690
and 712 s without).

Measured again once the script language had changed under the benchmarks
(Node; the tier on; this tree against the one it branched from, both
before and after that change, which itself moved none of these numbers):

| | without | with |
|---|---:|---:|
| `pm6100-68kemu`, MIPS | 98-106 | 156-163 |
| PM6100 at the System 7.6 desktop, MIPS | 60 | 104-112 |
| `pm8500-finder`, MIPS | 108-109 | 107-117 |
| `g3dt-boot`, MIPS | 123 | 123-127 |
| `pm7500-of`, MIPS (rounds from 48 to 66 either way) | 56-60 | 55-61 |
| `pm8500-boot-desktop`, whole boot, s | 47.6-48.8 | 46.3-48.5 |
| Mac OS X scenario, cold / warm ms (nine runs, `jit-noinline` against `jit`) | 2689 / 1806 | 2660 / 1882 |

What was measured and left out, because Mac OS X paid more for the
compiles than it got back (cold / warm ms, against 1775 / 1190 and 1902 /
1227 in their batches): running through a call as well (`bl`: the
callee's first block copied at every call site) and on into the block
that follows one ending without a branch, 2170 / 1312 together, and
1919 / 1450 for the second alone, although the PM6100 liked them (152
against 144 MIPS); a conditional branch's fall-through staying in its
block (up to four per block: the PM6100 unchanged at 88-91, blocks 17 %
longer, Mac OS X 2331 / 1503 on top of the above).

### 3.4 Budget and folding

The predecoded loop's rule: every instruction takes a budget slot, except
a branch, which folds (takes none, uses one of the sprint's fold
allowance) unless it is on the sprint's last slot or branches to itself.
A block of n instructions ending in a branch costs n - 1 slots and one
fold.  Its guard requires `budget > n` (and a fold left): at least two
slots remain when the branch retires, so it always folds, and a block
never takes the sprint's last slot.  An indirect branch that turns out to
branch to itself trades the fold back for a slot at run time.  A block
of several stretches (`jit.inline`) has a branch at the end of each: n
instructions with k branches cost n - k slots and k folds, its guard
requires `budget > n` and k folds, and whatever leaves it early (a deopt,
the fetch check of a branch it runs through) gives back the slots and
folds of what did not run.  So the
slots a translated block consumes are exactly the predecoded loop's,
events land on the same instructions, and the tail of every sprint (less
than one block) runs predecoded.

### 3.5 Memory accesses and exits

A load or store is inlined when the active SoA table has an entry for its
page, it is outside a 601 T=1 segment (MSR[DT] clear), and it does not
cross a page (a big-endian misaligned access within a page is an ordinary
access on both models: `ppc_check_align_scalar`, the 604's scalar gate).  The masked address, the entry, the big-endian
access.  Otherwise the function leaves **at** the access
(`PPC_JIT_EXIT_DEOPT`): it gives back the block's unspent slots and fold,
stores the registers, and the predecoded loop runs that one instruction
on the generic step — the slow path, a device, a DSI, an alignment
exception — and looks the next pc up again.  (An instruction a debugger
instrument may fire at is not translated; [predecode.md](../predecode.md)
§3.17.)  Calling the slow path in
place instead, spilling every register at every access, matched deopt on
io-mixed but was 2-2.6× slower on dispatch-stress, from the extra code; a
later version would spill only the registers the block has written.

One miss is common enough to complete in place: a store into a code page,
whose write entry the code-page marks took away (the 68K emulator's own
variables sit next to its code).  `ppc_jit_code_store` completes it when
the active tables are the user tables, the page's read entry is set and
`ppc_t.user_wok` (the write entry the fill that planted it would have
planted, kept in step with the user fills by `ppc_mmu.c`) equals it, the
page is still a code page, and on the 604 and 750 only: the coherence
hooks, then the bytes.  When the page's user entries are gone it asks the
translation TLB (`ppc_mmu_user_store_host`), as `ppc_dxlate_slow` would
without a walk.  When the store invalidated translated code the function
leaves right after it (an update form's rA updated first).  On the PM8500
desktop it cut the store deopts from 5.7 M to 56 K.

### 3.6 Fetch mapping and chaining

A region is entered only through the fetch window, for the mapping the
member was translated under.  Inside a function, a crossing into another
member page (a branch, or running off a page) re-checks, in
instruction-translation mode, that the fetch TLB maps the target page for
this privilege to the same host page; otherwise it leaves to the target.
In real mode the mapping is the memory map's, and every translation is
dropped when the memory map changes (`g_mem_map_generation`).

A transfer to an address the chunk has no block for goes to the
function's chain stub, which looks the address up at run time: the
target's region in `g_rdirect` (every region by mode and logical
megabyte, so a chain reaches the translations of any region of the same
MSR[IT]/MSR[PR] mode, not only its own), the member slot, the word's
owner chunk, that chunk's function and map, and (in
instruction-translation mode) the fetch TLB against the slot's mapping.
On a hit it stores CR/XER/LR/CTR and tail-calls the other function
(`return_call_indirect`) with the budget and the fold allowance;
otherwise it leaves.  The tables outlive the code that reads them: a
remapped member or a reset drops the region's functions first, and
regions themselves live until `ppc_jit_reset`, which clears `g_rdirect`.
On the Mac OS X scenario's warm round, chaining across regions cut the
exits to other regions from 995 K to 275 K (all exits from 3.05 M to
2.44 M; the rest are targets on pages that have not joined their region)
without a wall-time change measurable through the scenario's run-to-run
noise (about 7 %; two A/Bs of 5 and 7 runs disagreed in sign): an exit and
the entry after it cost less than the counts suggested.  Before it, the
3.05 M exits split into another region 995 K, the same chunk 928 K, no
block 713 K, another chunk 590 K and deopts 452 K.

### 3.7 Coherence

A member page carries the tier's own code-page mark (`MEM_CODE_JIT`), so
every store into it takes the slow path (or `ppc_jit_code_store`) and
reaches the predecode pool's invalidation hook, which tells the tier
first (`g_pd_tier_written_hook`).  The hook finds the page through
`memory_code_region_of`, because the RAM image is not 4 KB-aligned on the
host (an earlier `host & ~0xFFF` left DR-cache translations stale and made
the PM8500 diverge).  It runs before the store lands, so it cannot tell a
same-value store apart, and it counts `writes[]` for every word written.
The tier clears the valid flag of
exactly the blocks that translated the stored words: a store next to code
(a data word, a link field) invalidates nothing.  The region is
retranslated once the writes have been quiet for `jit.quiet` entries.

What a stale block does depends on the chunk's history.  A chunk that
has never been written is translated without the per-block flag test
(its blocks' guards are the budget and fold compares alone): the first
write that hits one of its blocks stops the whole chunk -- its function
index moves from `fn` to `fn_dead`, so the dispatcher (`region_entry`)
and every chain stub, which read `fn`, decline it until the retranslation
revalidates it (same words: `fn` is restored) or regenerates it.  A
chunk regenerated after a write is `guarded`: its blocks test their flag
and a stale block leaves at its start, as every block did before.  The
flag test was a byte load and a compare per block of 2.5-4 instructions;
on Quake III's demo (9 invalidations in 80 s) emitting none measured
about +3 % (291 / 293 against 278 / 284 MIPS while running).

A block of several stretches (`jit.inline`) holds copies of words that
belong to other blocks, of its chunk or another.  Each member page
records which of its words were copied and into which chunks (`copied[]`,
`deps[]`); a store into such a word stops those chunks, as a dead chunk
is stopped, and marks them for regeneration whatever their own words (the
page's bits are cleared with them, so a stale bit costs a regeneration at
most); a page that turns volatile, whose stores no longer reach the tier,
does the same first.  No copies are made in a guarded chunk (its blocks
are invalidated one by one, each by the stores into its own words) nor
from or into a churny page.  A write that
lands while the chunk's function is on the stack is the function's own
`ppc_jit_code_store`, after which it leaves; a write during an
asynchronous compile makes the function land dead.  A pool reset resets the tier
(`g_pd_tier_reset_hook`), as do a memory map change and a model change.

### 3.8 Where the time goes, and what was tried

Each module carries a name section that names its function
`ppc_<address>` after its first block, so a CPU profile tells the
translations apart.  On Quake III's demo (20 s of the core thread in
Chrome) translated code is spread thin: 476 functions, the hottest 4.8 %,
the top 20 about 40 %; the FP helper and its kernel were 11 % before the
inline zeros.

On the Mac OS X scenario's warm round (Node `--cpu-prof` with a
`--profiling-funcs` relink, JIT with supervisor code): `ppc_pd_run` 39 %,
translated code 26 %, `ppc_jit_enter` 6 %, and `ppc_set_sr`,
`htab_search`, `window_locate`, `region_entry`, `ppc_fetch_fill` and
`install_fn` 1-2 % each.  87-90 % of the instructions run translated, yet
the 10-13 % left to the predecoded tier cost more than all the translated
code (about 55 against 280 MIPS).  Of those 80 M interpreted instructions,
74 % are user code at `0x7xxxxxxx` and 7 % kernel vector code; they are
mostly `lwz`, `addi`, `or`, `stw` and branches (floating point is about
5 %).  Eleven pages run more than 1 M each interpreted, up to 13.8 K per
visit.  Why they are not translated: 66 % are on member pages at pcs that
lead no block, 22 % a tail of 1,145 pages under the threshold, 10 % poor
entries.  There are about 9 M `ppc_jit_enter` calls per round, more than
half of them declined.

Tried against that remainder, each measured on the warm round and
dropped:
- call return addresses as block leaders: the share unchanged (about
  90 %), the time within noise (the §3.2 rule stands);
- an untranslated instruction's exit handed back as one generic step, so
  the next instruction becomes an entry point: the share unchanged;
- looser regeneration throttles (the cooldown ceiling, the chunk-split
  gate): the share unchanged, the cold round worse;
- a **back-edge retry**, the predecoded loop asking the tier at a taken
  in-page backward branch: asked at every back edge it was about 5 %
  faster on Mac OS X but cost a relookup per iteration of every declined
  loop (pm8500-finder ×0.92, pm6100-68kemu ×0.85, g3dt-boot ×0.90); asked
  once per page visit the rows were neutral and the share rose a point,
  with no time gain;
- `jit.threshold` 100 K / 300 K / 1 M (cold / warm ms 5492 / 3885,
  5157 / 3722, 5340 / 3692): 300 K stays.

**Long sessions.**  A short window overstates the gain where the guest
keeps writing code.  On the PM8500 desktop, 600 M instructions after a
4.2 G boot, the tier gave +20 % over the predecoded tier when it was
introduced; per 100 M window it fell from 83 to 43 MIPS and the translated
share from 98 % to 53 %, with thousands of block invalidations per window.
The churn limit (§3.2) is what that measurement set.

### 3.9 Integration

| Where | What |
|---|---|
| `ppc_pd_run.h` | `PPD_JIT_TRY` at relookup; a deopt continues at `t2_step` |
| `ppc_run.c` | `ppc_pd_classify_word`: the classifier, for the translator |
| `ppc_mmu.c` | `ppc_t.user_wok`, beside the user SoA fills |
| `predecode.[ch]` | `g_pd_tier_written_hook`, `g_pd_tier_reset_hook` |
| `memory.[ch]` | code-page marks per owner (`MEM_CODE_PREDECODE`, `MEM_CODE_JIT`) |
| `object/root.c` | `ppc_jit_object_install` (the `jit` node, the hooks) |
| `Makefile`, `Makefile.headless` | `-sALLOW_TABLE_GROWTH` in the wasm builds |
| `src/platform/wasm/em_main.c` | the `perf` event's `engine` (`interpreter` / `predecoded` / `jit`), `jit_pct`, `jit_sup`, `jit_regions`, `jit_kb` and `ppc`, from `ppc_jit_status()` (`docs/guide/web.md`); the web UI's status bar shows it and switches the engine |

The generated code needs wasm tail calls (Chrome 112, Firefox 121,
Safari 18.2, Node 20).  The first entry probes the engine
(`WebAssembly.validate` of a module ending in `return_call_indirect`);
without them the tier turns itself off with one log line, and so it does
after `JIT_FAILURES_MAX` (8) modules the engine refused.

## 4. Object-model / shell surface

The defaults (`enabled` and `supervisor` on) against the predecoded
executor, Node, metric B with `--clock wall`, unpinned: `pm8500-finder`
61 -> 94 MIPS, `pm6100-68kemu` 67 -> 93, `g3dt-boot` 72 -> 72, and the
Mac OS X 10.0.3 boot 86-92 s -> 66-67 s.  The one loss is the 7500's
Open Firmware (`pm7500-of`, 58 -> 50 MIPS): a few seconds at power-on.

| `jit.` | |
|---|---|
| `enabled` | 1 = run translations (wasm builds; the default there) |
| `available` | 1 when the build can generate code and the engine runs it (wasm tail calls, probed once) |
| `threshold` | instructions the predecoded tier runs in a page before it joins its region (300000: against 100000, 13 % faster on the PM6100 row, the PM8500 row unchanged within its noise, and better on the Mac OS X scenario) |
| `budget` | the share of wall time, in percent, translating may take (3; 100: no limit) |
| `cooldown` | entries between two translations of a region, doubling per translation (64) |
| `quiet` | entries after a code write before its region is retranslated (64) |
| `supervisor` | 1 = also translate supervisor code running with data translation on, once the supervisor-translated SoA exists (the default: the Mac OS X boot is about 15 % faster with it than user-only, §3.3) |
| `chunk_cap` | the most instructions one function translates (1024; 64..65536) |
| `inline` | the most stretches of code a block runs through, past unconditional direct branches (§3.3); 0 or 1 ends every block at its first branch (8; 0..16; a build sets another default with `-DJIT_INLINE_DEFAULT=<n>`).  Setting it drops every translation |
| `churn_ok` | experiments: 1 = code that keeps changing is translated like any other (no volatile pages, no unstable words, §3.2); setting it drops every translation (0) |
| `async` | 1 = compile through `WebAssembly.compile` off the call path (§2.2; the default except under Node) |
| `regs` | 0 = guest GPRs in locals per block, 1 = per function; setting it drops every translation |
| `trace` | debugging: 1 every entry and exit; 2 a histogram of exit pcs, 3 prints it with the untranslated exits summed by opcode; 4 writes every module to the working directory; 5 the bytes per instruction, and per instruction by what they are for; 6 every region translation and what it regenerated, and every word promoted to a leader with the word before it and how the loop arrived; 7 where translation time goes; 8 every block invalidation; 9 every code-page write; 10 why `ppc_jit_code_store` declined; 11 collects per-word and per-writer statistics of the writes reaching translated pages (invalidating or not, value changed or not, CPU / translated code / DMA, and a timeline of invalidations), 12 prints them (and the hook's calls per code page); 13 appends a snapshot of every translated page to `jitsnap.bin`; 14 counts `ppc_jit_fp`'s calls by opcode, 15 prints them; 17 checks every inline FP arithmetic word translated from then on against the C kernel, printing mismatches, 18 prints the totals |
| `regions`, `compiles`, `functions`, `bytes` | regions created, region translations, functions generated, bytes of WebAssembly |
| `calls`, `deopts`, `block_invals`, `compile_us`, `instructions` | entries into translated code, exits at a missed access, blocks invalidated by code writes, time spent translating and compiling, budget slots consumed inside translated code |
| `lookups`, `deferred` | calls into the dispatcher, translations the governor put off |
| `rfi_skips` | entries not counted because the word is where the last `rfi` returned (§3.1) |
| `reset()` | drop every translation |

`ppc_jit_status()` reports on, supervisor, instructions run translated,
regions and bytes for the `perf` event (all zero in native builds).

## 5. Checkpointing

Nothing. Regions, modules and the tier's counters are host state derived
from guest memory; none is saved, and a load starts with an empty tier
that translates again as code gets hot.

## 6. Testing

**One instruction at a time** (`tests/unit/suites/ppc_jit`, through the
seam `ppc_jit_test_translate` / `ppc_jit_test_run` in `ppc_jit.h`).  A
sweep over every primary and extended opcode, with pseudo-random other
fields, finds the words the translator takes on the 601, 604 and 750, and
translates each as a block of its own (the word, then `sc`, which is
never translated).  Natively every module is validated: its sections,
the control structure of each function, every branch's label depth, and
the local, function, type and table indices.  In the wasm32 unit run
(`make -C tests/unit run-wasm32`, under Node) each module also runs from
random states, and what it leaves -- registers, FPRs and FPSCR, the
machine state, the reservation, the bytes of the data window its loads
and stores reach -- is compared with the interpreter's after the same
instruction; a run that leaves at the word (a deopt) is counted and not
compared.  That puts the FP emitters and the inline FP arithmetic's
differential (`jit.trace = 17`'s check) in CI.

The predecode differential (`tests/integration/predecode-diff`) runs each
PowerPC row (the 6100 and 7500 ROM boots, and `dr`: the 8500 booting
System 7.6 on the DR emulator, whose cache is written while it runs) a
third time with the tier on and `jit.inline = 0`, and a fourth with `jit.inline = 8` (the default), eagerly (`jit.threshold = 1`,
`jit.cooldown = 16`, `jit.budget = 100`), when the build has it (`jit.available`), and
compares the checkpoints with the switch core's.  Build the Node wasm
build (`make -f Makefile.headless TARGET=node`) and run the test with it;
the build is single-threaded, so it needs `--io=sync`.

Two runs compare only when they split the run into the same
`machine.scheduler.run` calls: a branch folds or not by where the sprint ends.
With `jit.supervisor` on by default, the differential's tier runs
translate supervisor code too.

**Mac OS X.**  The kernel tier has no differential row; each change to it
was checked by booting Mac OS X to a checkpoint at 3 G instructions with
the tier on (supervisor code included) and off, in the Node build with
`--io=sync`, and comparing them: they must be identical but
for the disk image's file name.  Compare 2 GB checkpoints with a streaming
block-at-a-time compare (`cmp-checkpoints.py` holds both in memory); a
checkpoint is tied to its build, so every rebuilt binary needs a fresh
one, and native default I/O timing differs from Node's.  Build with
`Makefile.headless`; the wrong makefile silently tests an old binary.

**Benchmarks** (`docs/guide/BENCHMARKS.md`).  The bench rows time the jit
executor by wall clock (`--clock wall`: user CPU time includes V8's
background compiles) and unpinned: pinning metric B to one core starved
the engine's compile threads (g3dt-boot 41 MIPS pinned, 72 unpinned).
Run-to-run noise is 5-10 % (a 3-run A/B once showed a false 15 % gain),
so take medians of 5 or more, run configurations one after another (four
concurrent Node runs: 73 MIPS against 85 alone), and compare only within
one batch, since baselines drift between sessions.  `scenario.py` fails a
run whose guest instruction count differs.  An arm meant as "predecoded
only" must set `jit.enabled = 0`.  Row caveats: `pm6100-68kemu` is a
diskless SCSI-scan loop, the tier's best case (about 257 instructions per
call); a diskless pm8500 spends half its time in real-mode nanokernel
code.  The interactive scenario (`tests/bench/osx-interactive.lua`:
menus, minimizing a window to the Dock and restoring it), not the boot,
decided `jit.supervisor`: the boot runs mostly once-only code.  Its
baseline before the kernel tier's later work (3-run medians, cold / warm
ms): native predecoded 3985 / 3473, Node predecoded 6362 / 5761, Node JIT
5695 / 4059, with supervisor code 5927 / 3886.  The browser rows are
`tests/e2e/web2-specs/perf-jit.spec.ts` and `perf-osx-interactive.spec.ts`.

## 7. Known debts

- **The translator and the decoder keep separate tables** of what each
  instruction is; one descriptor per translatable instruction, shared by
  both, is granny-smith issue #546.

## 8. See also

- [predecode.md](../predecode.md): the tier below, which every translation is verified against.
- [ppc.md](../ppc.md): the PowerPC core.
- [cores.md](../cores.md): the core contract and why generated code is allowed.
