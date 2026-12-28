# Coding Agent Onboarding Guide

Granny Smith: a browser-based emulator of 68000-, 68020/030/040- and PowerPC-based Macintosh computers and the Apple Lisa (57 machine profiles, from the Lisa 2 to the Power Macintosh G3), compiled to WebAssembly using Emscripten, plus a headless variant compiled with gcc/clang for native host testing.

## Machine-local instructions

**If `AGENTS.local.md` exists at the repository root, read it before doing
anything else.** It is gitignored, so it is not part of this repository and
differs per machine — it describes resources available in that particular
working environment (extra reference material, local mounts, credentials
setup) that this file cannot know about. Absent on a clean checkout, in which
case there is nothing to do.

## Repository Directory Overview

- `src/core/`: Platform-agnostic emulator (cpu/, memory/, peripherals/, scheduler/, debug/, storage/, network/, shell/, object/, vfs/, plus the system and machine-configuration files at its root)
- `src/peeler/`: In-tree archive library (StuffIt/Compact Pro/Zip archives; BinHex/MacBinary/gzip wrappers) over byte sources; its archives are VFS namespaces and it backs the `files.archive` object. See `docs/guide/peeler.md`.
- `src/codec/`: In-tree codec library, the one place for compression, decompression and checksums (DEFLATE/zlib both ways; ADC, bzip2, LZFSE/LZVN, LZMA/xz decode; CRC-32/64, Adler-32), shared by peeler, the image layer (UDIF/NDIF/QCOW2) and the PNG/PDF/UDIF writers; depends on nothing. See `docs/internals/codec/codec.md`.
- `src/platform/`: Platform-specific code (wasm/, headless/)
  - `wasm/`: WebAssembly platform for browser (em_main.c, em_audio.c, em_video.c) — compiled with Emscripten
  - `headless/`: Native command-line platform for testing (headless_main.c)
- `app/web2/`: Browser frontend (Svelte 5 + Vite + TypeScript) — the only UI
- `docs/`: Four classes of content, split by the classification rule in
  `docs/README.md` (the map of the whole tree — read it first):
  `docs/guide/` (dev/process), `docs/internals/core/<area>/` for `src/core/`,
  `docs/internals/machines/<family>/` for `src/machines/` — all granny-smith
  internals; `docs/user/` (end-user docs, no source checkout needed);
  `docs/reference/` (granny-smith-agnostic hardware/protocol/format
  reference: `hardware/`, `machines/<family>/`, `protocols/`, `formats/`,
  `os/`), with one family/machine/device page set per machine
  family — pages not yet written are placeholder stubs, marked
  `<!-- gs-doc-status: stub -->`; `docs/articles/` (curated long-form);
  `docs/notes/` (investigation logs, not reference). `docs/internals/`
  mirrors `src/` (a `src/` file needs no doc, but a doc that exists lives
  at the mirrored path — exceptions are registered in
  `docs/internals/README.md`, enforced by `scripts/check-doc-mirror.py`);
  a family doc may cover
  several sources (`tnt/tnt.md` is the whole TNT family). `src/machines/runtime/`
  is what several families share (the build engine, the board runtime, the
  chips more than one family carries: RBV, DAFB, YANCC, Ariel) and
  `src/machines/ppc/` what the PowerPC families share (the PPC build ops,
  Open Firmware NVRAM, the mac-io DBDMA glue); neither has a doc directory. A PR adding a machine,
  family or device to `src/` also adds its `reference/` page, at least as a
  stub, in the same PR; content rules R1–R6 and the doc templates live in
  `docs/README.md`, linted by `scripts/check-doc-rules.py`.
- `build/`: Generated artifacts — do not edit
- `scripts/`: Tools and helpers
- `tests/unit`: Unit tests (native, suites in `suites/`, infrastructure in `support/`)
- `tests/e2e`: Playwright end-to-end tests (specs in `web2-specs/`, helpers in `helpers/`)
- `third-party/`: External libraries (git submodules, e.g. single-step-tests,
  powerpc-test, m68k-test)

Emulator modules (e.g., scsi, cpu) have `.c`/`.h` files in `src/core/*/` and documentation under `docs/internals/core/<subsystem>/` (the model) with their hardware reference pages under `docs/reference/hardware/`; machine/family docs live under `docs/internals/machines/<family>/` (the model) and `docs/reference/machines/<family>/` (the hardware).

Submodules: `git submodule update --init --recursive` fetches the CPU test
corpora under `third-party/` (single-step-tests, powerpc-test, m68k-test);
`src/peeler/` is in-tree and needs none.

## Tools and Environments

**Devcontainer (recommended):**
- Prebuilt image: `ghcr.io/pappadf/granny-smith-dev:ubuntu24-emsdk6.0.7-node22`
- All prerequisites preinstalled: Emscripten 6.0.7, Node.js 22.x, Playwright, build tools

**Manual setup (outside devcontainer):**
1. Install Emscripten 6.0.7:
   ```bash
   git clone https://github.com/emscripten-core/emsdk
   cd emsdk && ./emsdk install 6.0.7 && ./emsdk activate 6.0.7
   source ./emsdk_env.sh
   ```
2. Install Node.js 20.9+ and npm
3. Install Playwright for e2e tests:
   ```bash
   cd tests/e2e && npm ci
   npx playwright install --with-deps chromium
   ```

**Required tools:** `emcc` (6.0.7), `make`, a GCC or Clang host compiler (the C sources use GNU extensions such as `, ##__VA_ARGS__` — see `docs/guide/STYLE_GUIDE.md`, "Compiler Extensions"), `node` (20.9+), `python3`, `git`,
`binutils-m68k-linux-gnu` (2.42+; assembles the generic NuBus declaration-ROM
68K fragments — `src/core/peripherals/nubus/vrom68k/`. Any m68k-targeted
binutils works; override `M68K_AS`/`M68K_OBJCOPY` if yours differ. Shipped in
the devcontainer image.)  
**Local server:** `make run` (builds, then `scripts/dev-server.py` on :8080 — or the next free port if another checkout already holds it; each port is its own browser origin, so parallel instances do not share OPFS, localStorage or service workers). `RUN_PORT=n` to choose.  
**CI:** GitHub Actions workflows in `.github/workflows/`

## Building and Testing

**Build Emscripten (WASM) variant:**
- Clean build: `make clean && make` (~30 sec)
- Debug build: `make debug`
- Output: `build/main.mjs` and its companions; the web page itself is built into `app/web2/dist/`

**Build the headless variant:** `make headless` (= `make -f Makefile.headless`)
→ `build/headless/gs-headless`; `MODE=fast` builds the benchmarking profile
into `build/headless-fast/`.

**Warnings:** every build compiles warning-free; CI passes `WERROR=1`
(`src/build-flags.mk`). The shipped wasm build and `MODE=fast` compile with
`-DGS_FAST -DNDEBUG`, which removes `assert` and `GS_ASSERT`, so a variable
or function used only by them must still compile warning-free there.

**Run tests:**
- Unit tests: `make -j$(nproc) -C tests/unit run` (~1.5 min at -j8; ~6 min serial) — uses the
  `third-party/single-step-tests` (68000, MAME-derived), `third-party/m68k-test` (68000/68020/68030/68040,
  sail model) and `third-party/powerpc-test` (601) corpora; all are submodules, so init them first.
  `CPU_TEST_PREDECODE=1`/`0` routes the CPU suites through the predecoded or the switch executor
- Integration tests: `make integration-test` (all three tiers: the better part of an hour even with `-j$(nproc)`; `TIER=unit` takes about a minute, `TIER=matrix` about fifteen at -j — see docs/guide/TESTING.md) — builds headless emulator, runs tests in `tests/integration/`
- Single integration test: `make integration-test-<name>` (e.g., `make integration-test-se30-format-hd`)
- List available integration tests: `make -C tests/integration list`
- E2E/UI tests (Playwright, web2):
  ```bash
  make ui2-e2e
  ```
  (requires test data from `scripts/fetch-test-data.sh`)
- In general, no need to run unit tests unless explicitly asked

**What to test locally, and what to leave to CI.** Test what you work
on: the row for the specific use case, and the rows of the specific
machine family whose code you modified (a change to shared machinery —
`core/peripherals/cuda.c`, the SCSI model, the SCRIPTS engine — means the rows of every
family that uses it). Beyond that, broad testing — `make integration-test`
over all rows — is in general left to CI: push the branch and open (or
update) a PR, and CI runs the whole suite while the local machine stays
free for the next piece of work. A full local run blocks the development
container for an hour or more and finds the same failures CI would.
Opening a PR is what triggers CI; it does not mean the branch is to be
merged now. `gh pr checks <n>` reads the result.

### STOP. READ THIS BEFORE RUNNING ANY TEST.

> **ABSOLUTE RULE — NO EXCEPTIONS, EVER:**
> **Every test command MUST write its full output to a file before you filter anything.**
>
> If you find yourself typing `| tail`, `| head`, `| grep`, `| sed`, or
> `| awk` directly after a test command, **STOP**. You are about to
> destroy data you will need 30 seconds from now, and you will be forced
> to re-run a 1–15 minute test suite to get it back. This has happened.
> It will keep happening unless you internalize this rule.

**This applies to:**
- `make integration-test`, `make integration-test-<name>`
- `make -C tests/unit run`, any unit-test binary
- `npx playwright test ...`, any e2e invocation
- ANY command that runs tests, including one-off reproductions

**No exceptions for:**
- "I'll just peek at the tail" — NO. `tee` first, peek second.
- "It's a quick test" — NO. Quick tests are still slower than `cat`.
- "I only need the summary line" — NO. The moment something fails you
  need the 200 lines above it.
- "I'll redirect with `> file` instead of `tee`" — that is fine; the
  rule is that **the full output must exist on disk**, not specifically
  that `tee` be used.

**The only acceptable patterns:**

```bash
# Pattern A — tee (you see live output AND capture)
make integration-test 2>&1 | tee tmp/it.log
grep -E "PASS|FAIL|Error" tmp/it.log

# Pattern B — redirect (silent; capture only)
make integration-test > tmp/it.log 2>&1
grep -E "PASS|FAIL|Error" tmp/it.log

# Pattern C — background task (the harness captures to a file for you)
# Then Read or grep that file.
```

**Forbidden patterns:**

```bash
make integration-test 2>&1 | tail -50          # FORBIDDEN
make integration-test 2>&1 | grep FAIL         # FORBIDDEN
npx playwright test ... | head -100            # FORBIDDEN
make integration-test | tee tmp/it.log | tail  # also FORBIDDEN
                                               # (the tee saves but the
                                               # exit code is tail's, so
                                               # error detection breaks)
```

If you broke this rule and a test failed with information you can't see
anymore, **do not retry the test as the fix**. Instead: apologize, add
a note about it, and capture properly the second time. But the goal is
to not break this rule in the first place.

**Environment-specific Testing Guidelines:**

*When running in a codespace (prepared devcontainer):*
- All prerequisites are preinstalled (node, Playwright, valgrind, etc.)
- All test types available: unit, integration, and e2e tests

*When NOT in a codespace:*
- Focus on headless target and integration tests (`make integration-test`)—these are portable C programs
- Only install valgrind if needed for memory checking
- Avoid e2e tests unless full toolchain is confirmed available
- If builds fail (especially HTTP 403 errors from emsdk), see `docs/guide/COPILOT_ENV_SETUP.md`

**Important: Running Playwright Tests**
- A) **Never use the `timeout` command** with Playwright tests (e.g., `timeout 150 npx ...`). Playwright writes test data and logs at the end of tests; premature interruption will lose this data. Use built-in test timeout mechanisms instead (e.g., `test.setTimeout(180_000)` in test files).
- B) **Never pipe Playwright output** through `tail`, `grep`, or similar filters (e.g., `npx ... | tail -10`). Tests can take minutes to run. Instead, run the test once and save all output to a file (e.g., `npx ... 2>&1 | tee output.log`), then filter the saved output as needed without re-running.
- C) **Video recording is disabled by default** to save CPU (avoids ffmpeg overhead). Enable with `PWTEST_VIDEO=1` when debugging test failures.

**CI is kept green.** Never assume a test failure is pre-existing — treat every failure as caused by your changes until proven otherwise.

## Debugging and Tracing

**Debug tools:**
- `tools/disasm/disasm` — standalone 68K disassembler for ROM images and binaries (see `.agents/skills/disasm-tool/`)
- `build/headless/gs-headless` — headless emulator with TCP shell for interactive debugging (see `.agents/skills/headless-debug/`)
- `recorder` — records the screen and sound to a lossless video file, headless (`--record=<path>.mkv`) or in the browser (see `.agents/skills/screen-recording/`)
- `log.set` / the Logs panel — structured records (SCSI, AppleTalk, exceptions, logpoints) to JSON-lines files headless, or drawn as Timeline, Sequence and Pivot in the browser (see `.agents/skills/logging/`)

- Core code prints through the output sink (`out_printf` / `out_puts` / `out_write`, `src/core/out.h`), never `printf`: the text reaches the client whose request it is (a terminal line's output records, a page leaf's answer). `LOG(...)` lines and text printed outside any request land in the **Terminal console** (browser terminal panel), not the JS console
- In E2E tests, artifacts (traces, screenshots) land in `tests/e2e/test-results/<test-name>-<project>/`
- Test specs live in `tests/e2e/web2-specs/`, shared helper in `tests/e2e/helpers/web2-fs.ts`

**Logging (`docs/internals/core/debug/log.md`):**
- Every logging file names the class it logs for: `LOG_CLASS(scsi_bus, .role = "scsi_bus")`, `LOG_USE_CLASS(...)`, or `LOG_SHARED(...)` for code serving several classes; there are no log categories
- Levels: 0 error, 1 warning, 2 state change, 3 one record per transaction, 4+ detail; a site emits when its level is at or below its class's
- Set by class, role or path: `log.set class=scsi_bus level=3`, `log.set role=scsi_controller level=3`, `log.set path=machine.scsi level=3`; `level=inherit` clears a class setting; `log.levels` lists the settings, `log.levels all=true` every class, `log.events` every declared event
- Multi-instance devices log with `LOG_OBJ(obj, level, ...)`; `log.filter machine.via1` keeps only that subtree's records
- Records worth drawing are declared events (`LOG_EVENT`, `log_event`, spans with `log_event_end`); free-text `LOG` sites stay text
- Redirect to a file: `log.set class=scsi_bus level=3 file=tmp/scsi.log` (text) or `format=jsonl` (one JSON object per record)
- The class-and-role test (`tests/integration/log-class-role`, matrix tier) checks every gate against every model's object tree

**Logpoints (`src/core/debug/debug.c`):**
- A logpoint emits a record of class `logpoint` (an event named by its `name=`, default `logpoint`) when the CPU executes an address or range, or on a memory access, without stopping; each logpoint is its own source
- `machine.debug.logpoints.add addr=<addr> [mode=pc|read|write|rw] [width=b|w|l] [message="…"] [name=…] [level=<n>] [kind=instant|state|counter field=…] [fields={k="template"}] [sample=n] [call=true]`; a logpoint records as soon as it is added (`log.set class=logpoint level=N` lowers the class to silence the higher ones)
- `message=` and `fields=` are fire-time templates (see `docs/internals/core/lua/lua.md`, "Conditions and templates"): `${machine.cpu.pc}` splices any expression, `${value:08x}` formats; `value`, `addr`, `size` (or `$value`, `$addr`, `$size`) are per-fire bindings; `gs.fourcc`, `gs.pstr`, `gs.cstr`, `gs.mem` read guest structures at logical addresses (through the CPU's translation, on PowerPC too)
- `call=true` on a pc logpoint makes the call a span (a `begin` at the address, an `end` at the return)
- Entries are addressed by id: `machine.debug.logpoints.entries[<id>].remove`, ids from `machine.debug.logpoints.meta.indices('entries')`
- A breakpoint condition (`machine.debug.breakpoints.add addr condition='…'`) is a Lua expression; `$pc`, `&&`, `||`, `!=` are accepted too
- Memory logpoints are implemented without slowing the fast path: covered pages are zeroed in the
  SoA arrays so only logged pages take the slow-path penalty (see `docs/internals/core/memory/memory.md`)
- Bus-error / exception trace ring is always on; dump with `machine.debug.exceptions [filter]`,
  stream live as `exception` events (a 68K bus or address error as a `fault` event, with the access) with
  `log.set class=<cpu class> level=3` (`m68000` … `m68040`, `ppc601`, `ppc604`, `ppc750`; the three PowerPC
  classes share one gate)

**Watchpoints (`machine.debug.watchpoints`):** a memory logpoint that **stops** the machine
after the instruction that makes the access, instead of logging:
- `machine.debug.watchpoints.add addr=<addr> [mode=write|read|rw] [width=b|w|l] [end=<addr>] [space=logical|physical]`
  (mode defaults to `write`); the hit is printed with the address, value, access kind and PC
- Entries carry `addr`, `end_addr`, `mode`, `space`, `enabled` (writable), `hit_count`, `id` and
  `remove()`; the count is `machine.debug.watchpoints.count`; `machine.debug.watchpoints.clear` removes them all
- Same page machinery as memory logpoints, and the same semantics on 68K and PowerPC; a
  watchpoint is never listed under `machine.debug.logpoints`

**In Playwright E2E tests:** Use `await gsCallInPage(page, 'log.set', { class: '<class>', level: <n> })` or `await gsCallInPage(page, 'machine.debug.logpoints.add', { addr: 0x…, message: '…' })` (`tests/e2e/helpers/web2-eval.ts`) to enable logging or set logpoints programmatically.

## Coding Guidelines

- Use `tmp/` (under the project root) for temporary files — avoid `/tmp/` or `/dev/null`, as those paths require individual user approval for shell commands
- Find and fix the root cause: prefer robust fixes over workarounds and fallbacks
- Keep changes small: minimal diffs focused on the problem
- Match existing code style; put prototypes in headers if needed
- Use `snake_case` for identifiers
- Use `//` for short, inline comments
- For each significant statement or calculation, add a concise one-line comment
- Each function and structure needs a one-line comment above describing its purpose
- Do not change or remove existing comments unnecessarily, except history narration ("used to", "previously", issue and finding IDs, bug-fix stories), which comments never carry: state what the code is and why (STYLE_GUIDE.md §1.4; `scripts/check-comment-history.py`)
- Refer to `docs/guide/STYLE_GUIDE.md` for conventions when unsure

## Object model (`object_eval`)

Every emulator subsystem is exposed through a single tagged-union value
type and an opaque `object_t` tree rooted at the implicit `emu` root (never
typed). Emulated hardware nests under one `machine` node
(see `docs/internals/core/object/object-model.md`); the emulator's own services and the
simulated network are its siblings at the root:

- **`machine`** (the emulated computer): `machine.cpu` (+ `.mmu`, `.fpu`;
  every MMU kind — 68030, 68040, PowerPC, the Lisa's segment MMU — answers
  `mmu.translate(addr, [supervisor], [fetch])` → `{phys, valid, via, access}`,
  `mmu.walk` (the same plus every step the MMU took), `mmu.map` (the mapped
  runs), `mmu.descriptor` (raw table entries decoded) and
  `mmu.peek(addr, [size], [space])` the same way —
  `docs/internals/core/debug/debug_mmu.md`),
  `machine.scheduler` (running the machine) and `machine.debug` (+ `.find`,
  `.mac`, `breakpoints`/`logpoints`/`watchpoints`) -- the root has neither,
  `machine.memory`, `machine.rom`, `machine.via1`/`via2`,
  `machine.serial`, `machine.rtc`, `machine.input.keyboard` / `machine.input.mouse`
  (the input path on every machine; the node is *labelled* ADB only where
  there is an ADB bus — "COPS" on a Lisa, "Keyboard & Mouse" on a Plus),
  `machine.floppy.drive[N].image`, `machine.scsi.bus.device[N].image` (each
  drive is named by its bay's path; one
  `image` node under every bay, the medium in it:
  `docs/internals/core/storage/image_kind.md` §3; every bay -- a floppy
  drive, a SCSI or ATA device, the Lisa's `machine.disk` -- is an object
  whether or not a medium is in it, with `label`, `position`, `unit`,
  `type`, `present`, `insert` and `eject`, found by
  `find role=floppy_drive|scsi_device|ata_device|disk`; the images in
  them are `find role=image`, and disks ejected with writes are
  `machine.ejected` / `machine.export_ejected`),
  `machine.sound` (`machine.board.sound` on a Plus), `machine.screen`, the expansion slots under the object
  that decodes them (`machine.nubus.slot[N]` where the glue decodes slot
  space, `machine.board.nubus_bridge.slot[N]` behind a NuBus bridge,
  `machine.board.pci_bridge[n].slot[N]` on PCI; `find role=pci_slot` on any
  model; a node for every declared slot, `empty` true and no `card` child
  when nothing is seated; there is no `machine.pci`);
  the AV machines add
  `machine.dsp` (the DSP3210 aux core), `machine.cuda.i2c.digitizer` and
  `machine.board.psc.sound.audioin` (host camera/microphone source surfaces). (Lisa adds
  `machine.disk` (the ProFile port, `machine.disk.image`) and
  `machine.cops.power`; the G3 desktop adds
  `machine.board.grackle.heathrow.ata.channel[c].device[d].image`.)
- **emulator services** (siblings of `machine`, in this fixed root order):
  `checkpoint`, `pacing`, `predecode`, `jit`, `recorder` (the screen and
  sound to a lossless `.mkv` on the guest's clock: `recorder.start(path)` /
  `recorder.stop()`; `docs/internals/core/record/record.md`), `files`
  (host files, disk images and mounts:
  `files.ls`/`cp`/`create`/…, `files.mounts[N]`,
  `files.archive`), `log` (`log.set`, `log.filter`, `log.levels`, `log.events`),
  `shell`, `catalog` (what the emulator can build or fit: `models`,
  `profile(model)`, `nubus_cards`, `pci_cards`, `vroms`, `proms`).
- **network**: `appletalk` (+ `stats`, `nbp`, `afp` with its `volumes` /
  `sessions` / `stats` subtrees, `printer` with its `stats`, and the
  program-linking layers `adsp`, `ppc` and `aevt`).
- **root verbs**: `objects`, `attributes`, `methods`, `help`, `echo`,
  `find` (`find role=<role>` or `find class=<class>`: the objects that
  match, in tree order), `quit`, `time` (`assert` is a statement keyword).

Every chip is an object at one canonical path: where it sits in the
machine. The paths above are those of most 68K Macintoshes; a chip behind
another chip nests under it. The SCSI
bay at ID 0 is `machine.scsi.bus.device[0]` on a Plus or a IIcx,
`machine.scsi[0].bus.device[0]` on a Quadra 950 (two buses),
`machine.board.amic.scsi[0].bus.device[0]` on a Power Macintosh 6100 and
`machine.board.grackle.heathrow.scsi.bus.device[0]` on the G3; the Lisa has
no SCSI. `find role=…` lists the bays (or slots) of any model, and
`tostring()` of an entry is its path. The `$reg` aliases (`$pc`, `$d0`, …)
resolve to `machine.cpu.*`. On the PowerPC machines (pm6100/
pm7100/pm8100, the TNT pm7500/pm8500/pm9500 and the beige G3 pmg3dt/
pmg3mt) the aliases are the PPC
set instead — `$pc $lr $ctr $cr
$msr $xer $r0..$r31` — and `machine.cpu` exposes the PPC register file
(`pc`, `r0..r31`, `lr`, `ctr`, `cr`, `xer`, `msr`, `srr0/1`, `dec`,
`rtcu/rtcl`, `mq`, `sdr1`, `sr0..15`, `bat0u..bat3l`, `dbat0u..dbat3l`,
`tbu/tbl`, `fpscr`); the 68K-style `$d0`/`$a0` aliases don't exist there.
The `dbat*`/`tbu`/`tbl` members are live on the 604 and 750 models (the
TNT pm8500/pm9500, the G3 — there `rtcu/rtcl` read the timebase halves)
and inert on the 601.

The browser frontend calls into the tree via `gsEval(path, args?)` (see
`app/web2/src/bus/emulator.ts`). It resolves to a value, to `null` only for a
method that returns nothing, or to an `{error}` object on any failure — so
check success with `gsOk(r)` (or `=== true` for a boolean method), never
`r !== null`; write an attribute as `gsEval('machine.cpu.d0', [v])`, never as
a `"path = value"` string (docs/internals/core/object/object-model.md, "The result
contract"). Scripts are Lua (`docs/internals/core/lua/lua.md`): the tree's root
children are globals, and

  machine.cpu.pc                        -- attribute read
  machine.cpu.d0 = 0x1234               -- typed write
  machine.debug.step(1000)              -- method call
  machine.boot{model = "plus", rom = vars.ROM}   -- named arguments: a trailing table
  local t0 = machine.scheduler.host_user_ns
  echo(F"pc=${machine.cpu.pc:08x}")     -- F"…" templates; gs.try, gs.ok, gs.bytes

A tree error is a Lua error (`pcall`, `gs.try`); the first uncaught one
aborts the script. Integration tests are `test.lua` with
`tests/integration/lib/mac.lua`. A terminal or daemon line is either a
command line -- a tree path, a command word or `$alias` with argument-mode
words (`machine.debug.step 1000`, `files.ls /tmp`, `machine.cpu.d0 = 0x10`) --
or a Lua chunk (`docs/internals/core/lua/lua.md`, "The terminal").

A terminal line is a script job (`REQ_SCRIPT` on the mailbox, run as a
coroutine task the drain steps -- `docs/internals/core/job/job.md`;
`gsEvalLine` in `bus/emulator.ts` is its only caller);
everything else on the page goes through `gsEval`. There is no other
JS→C path: no `ccall`, no `Module.on*` callback carrying machine state
(the core's events come back on the mailbox's event ring — see
`docs/guide/web.md`, "Events from the core").

## When AGENTS.md Is Wrong

If instructions in AGENTS.md are incorrect, incomplete, or misleading (e.g., wrong paths, missing build steps, outdated commands), fix AGENTS.md in the same change, and say so in the commit message:

```
AGENTS.md: <what was wrong>
  - Problem: <instruction that didn't work or was missing>
  - Fix: <what you had to do instead>
```

A correction kept anywhere else is invisible to the next reader: `/notes/` at the repository root is ignored by git and exists only on the machine that wrote it.

This is ONLY for documentation gaps in AGENTS.md — not for general code changes or feature work.

---
End of onboarding guide.
