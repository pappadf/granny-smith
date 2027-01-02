# Playwright End-to-End Tests

Browser-based end-to-end tests for the **web2** Granny Smith UI (Svelte 5 +
Vite, `app/web2/`), driven through the shipped interface — the New Machine
dialog, the Terminal panel, the Filesystem tab, and drag-and-drop — against a
live WASM worker.

All Node dev dependencies (Playwright) live here to keep the repository root
focused on the C/WebAssembly sources.

> The legacy web UI (`app/web-legacy/`) and its Playwright suite were retired;
> the coverage that was unique to it now lives either here or in the headless
> integration tests (`tests/integration/`). See the project history for the
> parity work.

## Directory structure

```
tests/e2e/
├── playwright.web2.config.ts        # Main functional config (testDir → web2-specs/)
├── playwright.prod-smoke.config.ts  # Production-bundle boot smoke (ui-prod-smoke/)
├── playwright.firefox.config.ts     # web2-specs/screen-shows.spec.ts in Firefox (headed)
├── playwright.webkit-local.config.ts# web2-specs/upload.spec.ts on WebKit (macOS)
├── playwright.gallery.config.ts     # UI gallery screenshots (gallery/), Vite dev server
├── package.json                     # Node dependencies (Playwright)
├── tsconfig.json
│
├── web2-specs/                      # Main functional suite (playwright.web2.config.ts)
│   ├── afp-remote.spec.ts               # An archive.org volume of "Internet Archive" mounted, fetched and unpacked on System 6
│   ├── ans-bitblt-repro.spec.ts         # Reproduction (REPRO_E28=1): NT GUI Setup on the ANS 500 drawn in the browser
│   ├── app-states.spec.ts               # The workbench in fixed states, screenshotted in every skin
│   ├── av-boot-no-slots.spec.ts         # A slotless model (q660av) boots after a carded one in the same session
│   ├── av-camera.spec.ts                # AV video-in against Chromium's fake camera
│   ├── av-microphone.spec.ts            # Browser mic → shared-heap ring → guest RAM (no OS)
│   ├── av-sound-record.spec.ts          # Browser mic → the guest's own Sound cdev, record + play
│   ├── av-speech-recognition.spec.ts    # PlainTalk recognition from the browser mic
│   ├── checkpoint-resume.spec.ts        # Checkpoint save → reload → resume (+ SE/30 profile restore)
│   ├── checkpoint-stall.spec.ts         # Measurement: request round trip across the background checkpoint (VITE_GS_MEASURE=1)
│   ├── command-browser.spec.ts          # Terminal command browser: dividers, usage; follows the console and writes to it
│   ├── console.spec.ts                  # Terminal console: value/error entries, Copy as commands → paste → one job
│   ├── debug-panel.spec.ts              # Debug view on a live machine: register edit, breakpoints, repaint while paused
│   ├── display-card-config.spec.ts      # New Machine dialog: card-by-name video config
│   ├── compact-import.spec.ts           # 2 GiB disk via HD=/zip/local file stored as UDIF; origin usage never grows past it, zip heap bounded, cancel/out-of-quota leave nothing
│   ├── copy-jitter.spec.ts              # Measurement: request round trip while a 192 MB files.cp runs (VITE_GS_MEASURE=1)
│   ├── display-drop.spec.ts             # Drag-and-drop onto the Display (ROM/floppy/checkpoint)
│   ├── fd-duplicate-name.spec.ts        # Duplicate floppy names in the image library
│   ├── filesystem-tab.spec.ts           # Filesystem tab: descend image, copy/move/rename/unpack
│   ├── host-state-across-machines.spec.ts # ?speed= reaches the core before a boot; the screen follows each machine built
│   ├── highlight.spec.ts                # Console highlighting: unknown path segments, enums, entry colours; shell.highlight p95 latency under turbo
│   ├── download-transfer.spec.ts        # A core download reaches the page in chunks through a transfer buffer, acked one by one
│   ├── iicx-video-modes.spec.ts         # Post-shader WebGL canvas baselines (per monitor × depth)
│   ├── iifx-aux3-realtime.spec.ts       # A/UX 3.0.1 boot to login under the real RAF scheduler
│   ├── imagewriter-print.spec.ts        # An ImageWriter job, fed to the printer, opens in the print viewer
│   ├── laserwriter-print.spec.ts        # LaserWriter print from System 6 ends as a PDF download (platen worker)
│   ├── lisa-xenix-profile.spec.ts       # Lisa/XL ProFile-vs-SCSI config + boot
│   ├── logs-panel.spec.ts               # Logs panel: SCSI probe records in the table, a text filter, the CSV export, the Timeline
│   ├── mactest-max.spec.ts              # MacTest Pro (68k) on a IIci with a 24AC and an 8•24 GC: all nine tests pass, live at Max speed
│   ├── machine-config-sections.spec.ts  # New Machine dialog: the Storage and Monitor sections build the machine they show
│   ├── machine-restart.spec.ts          # Restart power-cycles the machine; the attached disk survives, same open instance
│   ├── panel-tabs-overflow.spec.ts      # Narrow panel: tabs overflow into a » menu, header actions fold into ⋯ (every skin)
│   ├── pci-prom-ingest.spec.ts          # A 9500 configured on an uploaded PCI display card; the .prom survives a reload
│   ├── pdm-double-boot.spec.ts          # pm6100 + Mac OS 8.1 boots exactly once (PRAM seeding), also on a reused image
│   ├── perf-bench.spec.ts               # Accelerated + turbo throughput (tracked numbers)
│   ├── perf-boot-governor.spec.ts       # Speed governor, MIPS and core counters traced through an 8500 System 7.6 boot (opt-in: PERF_BOOT_GOVERNOR=1)
│   ├── perf-disk-copy.spec.ts           # Finder duplicate of the 8500's System Folder, timed (opt-in: PERF_DISK_COPY=1)
│   ├── perf-headbase.spec.ts            # Head vs base WASM build, alternated (CPU benchmarks; needs PERF_BASE_DIST)
│   ├── perf-jit.spec.ts                 # PowerPC translation tier vs predecoded, alternated in one session (tracked numbers)
│   ├── perf-osx-interactive.spec.ts     # Mac OS X menu, minimize and restore per executor (opt-in: PERF_OSX_INTERACTIVE=1)
│   ├── perf-predecode.spec.ts           # Switch vs predecoded executor, alternated in one session (tracked numbers)
│   ├── perf-quake3-gpu/perf-quake3-gpu.spec.ts # Quake III's demo on the host GPU (WebGPU + JIT), timed; real GPU only (opt-in: GS_Q3_GPU=1; README.md beside it is the runbook)
│   ├── perf-voodoo2-gpu/perf-voodoo2-gpu.spec.ts # Voodoo2 GPU path in Quake's attract demo: texture-resolve and uniform-block counters (opt-in: GS_V2GGPU=1; README.md beside it is the runbook)
│   ├── qcow2-import.spec.ts             # HD= of a QCOW2 image (out-of-order clusters, a deflated one) is staged, converted to a UDIF of its guest disk, staging cleared
│   ├── qd3d-thread.spec.ts              # QuickDraw 3D card's renderer on a Web Worker; frame lands on completion
│   ├── rage128-webgpu.spec.ts           # Rage 128 WebGPU takeover: rage128-3d's equalities read back from the GPU, GPU 2D fills
│   ├── recorder.spec.ts                 # Screen recorder: toolbar record → status bar → stop → the .mkv in OPFS decodes; a hidden page finalises the file, shown again continues in name-2.mkv
│   ├── recorder-export.spec.ts          # Export MP4: disabled with its reason without WebCodecs encoders (toast, context menu); a real export in Chromium (H.264 + Opus) downloaded, probed with ffprobe, played in <video>
│   ├── rom-upload-identity.spec.ts      # A ROM is stored by content id; a damaged dump of it is refused, not stored
│   ├── rom-upload-lisa-chips.spec.ts    # Two Lisa ROM chips upload as one ROM; a lone chip is refused
│   ├── rom-upload-listing.spec.ts       # A Welcome-page ROM upload shows up in an already-open Filesystem tab
│   ├── scheduler-accelerated.spec.ts    # Accelerated mode: faster CPU, real-time timebase
│   ├── screen-keys.spec.ts              # While the screen has the keyboard, F5 / Ctrl-D are suppressed; leaving asks
│   ├── screen-shows.spec.ts             # The Mac's picture reaches the page; also run in Firefox
│   ├── screen-scroll.spec.ts            # A zoomed screen larger than the display scrolls to every edge
│   ├── shell-prompt.spec.ts             # Terminal: prompt state, Tab completion, history across reloads, scrollback, paste
│   ├── system-edit.spec.ts              # SYSTEM tab: edit machine.cpu.d0 (literal / expression / error), echo, Copy path
│   ├── terminal-aevt.spec.ts            # gs.aevt in the Terminal: the Finder answers, a running Mac runs on, a paused one is paused again
│   ├── terminal-jobs.spec.ts            # Terminal lines as jobs: a run waits, a runaway loop costs nothing, Ctrl-C semantics
│   ├── upload.spec.ts                   # Upload picker: streamed staging through the core (Safari regression)
│   ├── url-archive-boot.spec.ts         # ?ROM=…zip/member, archive.org links fetched as given, bare-volume HD boot
│   ├── url-blank-disk.spec.ts           # ?hd0=blank:20mb: a blank disk created, attached, reused on reload
│   ├── url-boot.spec.ts                 # ?rom=… URL-parameter boot
│   ├── voodoo2-thread.spec.ts           # Voodoo2 raster on a second Web Worker; LFB/counter fences
│   ├── voodoo2-webgpu-fallback.spec.ts  # voodoo2_webgpu without WebGPU falls back to the thread backend, and says so
│   ├── voodoo2-webgpu.spec.ts           # Voodoo2 WebGPU takeover: engagement, exact coverage, fallback
│   ├── storage-refused.spec.ts         # Browser storage refused to the emulator only: the app starts in memory and says so
│   └── vrom-offer-ingest.spec.ts        # Mid-session vROM upload is offered to "(auto)"
│
├── gallery/                         # UI gallery screenshots (playwright.gallery.config.ts)
│   └── ui-gallery.spec.ts           # Every story × variant × skin, pixel-compared with baselines
│
├── ui-prod-smoke/                   # Production-bundle smoke (playwright.prod-smoke.config.ts)
│   └── prod-smoke.spec.ts           # dist/ on a subpath w/o COI headers reaches __gsReady
│
├── helpers/
│   ├── recorder.ts                  # boot a Plus, record from the toolbar, wait for frames
│   ├── test.ts                      # the specs' `test`: every page.goto() at max speed
│   └── web2-fs.ts                   # gotoWeb2, OPFS staging, tree/file drag helpers
│
└── test-results/                    # Generated: traces, screenshots, reports
```

## Running tests

From the repository root (recommended):

```bash
# The functional web2 suite (Makefile)
make ui2-e2e            # or: make e2e-test  (alias)

# The production-bundle smoke test
make ui2-prod-smoke

# The UI gallery screenshots (no WASM, no test data)
make ui2-gallery

# Via npx directly
npx --prefix tests/e2e playwright test --config=tests/e2e/playwright.web2.config.ts

# A single spec
npx --prefix tests/e2e playwright test --config=tests/e2e/playwright.web2.config.ts url-boot

# Headed (watch the browser)
npx --prefix tests/e2e playwright test --config=tests/e2e/playwright.web2.config.ts --headed
```

Each config's `webServer` block builds `app/web2/dist` (`make ui2`) and serves
it with the COOP/COEP headers `SharedArrayBuffer` needs — no manual server step.
`make ui2` brings the WASM core up to date first (an incremental `make`), so a
run never tests a stale core; when nothing changed it neither recompiles nor
relinks, and the build ID — which checkpoints are matched against — stays the
same across runs. Build with the flags of the core you want served
(`make ui2 MODE=debug` after `make debug`): other flags rebuild the tree.

## Prerequisites

Most functional specs boot real machines and need proprietary test data (ROMs,
disk images) fetched via `scripts/fetch-test-data.sh` — see
[docs/guide/TEST_DATA.md](../../docs/guide/TEST_DATA.md). The prod-smoke test
needs no data.

Install Playwright + Chromium:

```bash
cd tests/e2e && npm ci
npx playwright install --with-deps chromium
```

## Baselines & snapshots

Playwright `toMatchSnapshot` baselines live in a `<spec>.ts-snapshots/`
directory beside the spec (e.g. `web2-specs/iicx-video-modes.spec.ts-snapshots/`).
Regenerate with `--update-snapshots`:

```bash
npx --prefix tests/e2e playwright test --config=tests/e2e/playwright.web2.config.ts \
    iicx-video-modes --update-snapshots
```

### UI screenshots

Two sets pin the look of the UI itself:

- `gallery/ui-gallery.spec.ts` opens the development-only UI gallery
  (`?gallery` on the Vite dev server, `app/web2/src/gallery/`) once per story,
  variant and skin, and compares the page with its baseline at
  `maxDiffPixels: 0`. The baselines are `<story>-<variant>-<skin>`. The
  stories render components against fixture state, so
  this needs neither the WASM build nor test data, and runs in every CI run
  (`make ui2-gallery`). Opened without `&story=`, the gallery is an index
  with a skin / reduced-motion toolbar, a token table (`&view=tokens`)
  and a coverage list (`&view=coverage`) of which story shows each UI element.
- `web2-specs/app-states.spec.ts` screenshots the real workbench (welcome,
  every panel tab, the configuration form, toasts of each severity, the
  print dialog, a URL boot, the Debug view of a paused Plus) with the text that changes on its own masked. It runs with
  the functional suite (`make ui2-e2e`, needs test data).

Both allow a per-pixel colour difference of `threshold: 0.05` in every
skin, still with no pixel beyond it: anti-aliased edges (even a button's
rounded corners, or a control's edge over Midnight's translucent glass),
gradients and translucency come out up to about ten levels apart depending
on Chromium's compositing history (the same page, shot twice, can differ),
which an exact comparison turns into flakes. A real colour change, such as
a text colour moving by a step, is well beyond it.

`web2-specs/appearance.spec.ts` checks the skin plumbing without
screenshots: a persisted skin is on the page before any of the app's
JavaScript runs, and a skin switch restyles the console input at runtime.

A styling change that claims to change nothing must pass both unchanged. An
intentional change regenerates the affected baselines and lists them in its PR.

Both sets are font- and antialiasing-sensitive, so their baselines are
recorded **in the CI image only** (`ghcr.io/pappadf/granny-smith-dev`, with
Playwright's Chromium dependencies installed as CI installs them):

```bash
docker run --rm -v "$PWD":"$PWD" -w "$PWD/tests/e2e" <ci-image-with-chromium-deps> \
    npx playwright test --config=playwright.gallery.config.ts --update-snapshots
```

`GS_GALLERY_SNAPSHOTS=<dir>` points the gallery's baselines at a scratch
directory: record a set before a change and compare against it after.

Framebuffer-level pixel oracles (raw `machine.screen.save` PNGs, monitor × depth
matrices, boot baselines) live in the headless integration tests
(`tests/integration/`); the web2 specs pin the *post-shader canvas* and UI
behaviour that only a browser exercises.

## Speed and parallelism

Specs import `test` from `helpers/test.ts`, not from `@playwright/test`. Its
`page` fixture appends `speed=turbo` to every URL `page.goto()` loads (unless
the URL names a speed): web2 paces machines in real time by default, and a
spec waiting for a guest only needs it to get there.  A spec whose point is
the pacing, or that feeds real-time media into the guest, opts out with
`test.use({ gsSpeed: null })`.

`playwright.web2.config.ts` has two projects.  `serial` holds the specs that
must not share the machine with another running emulator (its `SERIAL`
list, `serial-specs.json`: pacing, wall-clock jitter, real-time media) and
runs one at a time;
`parallel` holds the rest and runs `GS_E2E_WORKERS` specs at once (default
1; CI uses 3).  Each test has its own browser context, so its own OPFS.
CI runs `--project=parallel` and then `--project=serial` on each shard, so
the serial specs never overlap anything.

## Driving the emulator from a spec

Read and call the object model with `gsEvalInPage` / `gsCallInPage`
(`helpers/web2-eval.ts`): under automation (`navigator.webdriver`) web2 installs
`window.__gsEvalForTests`, the same `gsEval` the UI uses, so a probe is one
request with a typed answer (`true`, `32768`, `{ enum, index }`) — no
keystrokes, no scraping the console, no sleeps for the render to settle.
`gsCallInPage` fails the spec on a refusal (`{ error }`). Named arguments go
as an object (`gsCallInPage(page, 'machine.boot', { model: 'iicx', ram: 8192,
rom })`), positional ones as an array. Type into the Terminal panel
(`helpers/terminal.ts`) only when the console itself is what the spec tests;
its `terminalEval(page, expr)` reads a value back by echoing it behind a
fresh key, the one copy of the terminal-scrape probe.
The machine auto-runs after boot, so `machine.scheduler.stop` before any bounded
`machine.scheduler.run`. See `helpers/web2-fs.ts` and the existing specs for the
OPFS-staging and drag-gesture patterns (only the HTML5 drag *gesture* is
synthesised; the handlers, worker, and OPFS run for real).

## Notes

- CI runs the functional suite in the `ui-e2e` jobs, split three ways by
  spec file (gated on test data): `scripts/e2e-shard.py K/3 <project>` picks
  each shard's specs from their measured durations
  (`tests/e2e/e2e-weights.json`), and each shard runs the two passes above.
  From `tests/e2e`, `GS_E2E_WORKERS=3 npx playwright test
  --config=playwright.web2.config.ts --project=parallel
  $(python3 ../../scripts/e2e-shard.py K/3 parallel)` and then the same with
  `serial` reproduce one shard.  Each shard uploads a JSON report
  (`web2-e2e-report-shard-K`) with every test's duration.  The always-on
  prod-smoke runs in the `ui` job and the gallery in `ui-gallery`; see
  `.github/workflows/tests.yml`.
- Devcontainers mount a small `/dev/shm`; the web2 config passes
  `--disable-dev-shm-usage` so the renderer doesn't crash under memory-heavy
  specs.
