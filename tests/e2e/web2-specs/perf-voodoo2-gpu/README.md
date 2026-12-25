# perf-voodoo2-gpu — Quake's demo on the Voodoo2 WebGPU takeover, counted

The spec, `perf-voodoo2-gpu.spec.ts`, plays the `tnt-voodoo2-glide` row's
scene in the web app with the card on `raster=webgpu`: a Power Macintosh
7500 with the 8 MB Voodoo2 boots Mac OS 8.1, `launch.lua` opens Quake 3Dfx
from the Finder, and the spec runs the Glide driver's detection and then
Quake's attract demo, sampling `card.regs.gpu_stats` as it goes. It is a
measurement, not a gate: opt-in with `GS_V2GGPU=1`.

It was written for V2G-028 (the translator's per-command overhead): the
counters it reads are the translator's own work per triangle, which does
not depend on the GPU, so a software adapter counts them correctly. It
cannot time the GPU.

## Inputs

```
tests/data/roms/pm7500-pm8500-pm9500-96cd923d.rom     the 7500's ROM
tests/data/apps/quake_8_1_voodoo2.img                 Mac OS 8.1 + Glide + Quake 3Dfx (from .7z)
```

`scripts/fetch-test-data.sh` fetches both; build with `make ui2` first, and
`cd tests/e2e && npm ci`.

## Run

On a machine with a real GPU (Chrome or Chromium with WebGPU), from
`tests/e2e`:

```sh
GS_V2GGPU=1 npx playwright test -c playwright.web2.config.ts --project=serial perf-voodoo2-gpu
```

In a Linux container with no GPU, SwiftShader is the only WebGPU adapter,
and Chromium's default switches do not survive the first canvas present:
the WebGPU swap chain finds no shared-image backing ("Could not find
SharedImageBackingFactory ... WebgpuSwapChainTexture") and the GPU process
loses both the WebGL screen and the WebGPU device. ANGLE on Vulkan, with
Mesa's lavapipe as the Vulkan driver, gives the swap chain a backing (WebGPU
itself still runs on SwiftShader):

```sh
VK_ICD_FILENAMES=/path/to/lvp_icd.json \
GS_V2GGPU=1 GS_V2GGPU_ARGS="--enable-unsafe-webgpu --ignore-gpu-blocklist \
  --enable-features=Vulkan,VulkanFromANGLE,DefaultANGLEVulkan --use-angle=vulkan \
  --use-vulkan=native --disable-dev-shm-usage" \
npx playwright test -c playwright.web2.config.ts --project=serial perf-voodoo2-gpu
```

There, the translator's 5 s deadline for the GPU worker's acknowledgement
(`V2GPU_ACK_MS`, `voodoo2_gpu.c`) is too short: SwiftShader compiling a
pipeline blocks for minutes on a loaded host, and the card falls back to
the walker ("the GPU worker stopped consuming the op ring"). Build the
wasm core with a longer one: `make ui2 EXTRA_CFLAGS=-DV2GPU_ACK_MS=600000`.
Expect one to two hours on a software adapter.

| Variable | Default | Meaning |
|---|---|---|
| `GS_V2GGPU` | unset | `1` runs the spec |
| `GS_V2GGPU_ARGS` | `--enable-unsafe-webgpu --ignore-gpu-blocklist` | Chromium's switches, replacing the default |
| `GS_V2GGPU_HEADED` | unset | `1` runs headed |
| `GS_V2GGPU_SLICES`, `GS_V2GGPU_SLICE` | 12, 100000000 | The demo after the detection: slices of this many instructions |
| `GS_V2GGPU_PRESENT` | `1` | `0` sets `regs.gpu_present = false` (no canvas present; the LRU clock then never ticks) |
| `GS_V2GGPU_OUT` | `test-results/perf-voodoo2-gpu` | Where `samples.txt`, `browser-console.log` and `final.png` go |
| `GS_V2GGPU_TIMEOUT_MIN` | 240 | The test's timeout |

## Reading samples.txt

Each line is a tag, the host time, `instr`, the guest's `Ticks` and the
whole `gpu_stats` line. The counters are cumulative: difference two lines.
Per present (one per vblank while the card drives the monitor):

- `tris`, `draws`: triangles and the DRAW records they were batched into.
- `resolves`: texture resolves (one per triangle and textured TMU);
  `resolve_memo` of them answered by the TMU's last resolve;
  `resolve_steps / (resolves - resolve_memo)` is the mean cache scan;
  `resolve_miss` the scans that found nothing (a new texture);
  `resolve_pages` the texture-RAM pages checked for staleness.
- `uniform_build`: uniform blocks built (a triangle on an unchanged
  snapshot with unchanged inputs reuses the last); `uniform_cmp`,
  `uniform_eq`: blocks compared against the open draw, and how many
  matched.
- `tex_live`: cache entries alive now.
