// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// Quake's attract demo on the Voodoo2's WebGPU takeover, with the
// translator's counters sampled as it plays (README.md beside this file).
//
// The tnt-voodoo2-glide row's scene in the web app: a 7500 with the 8 MB
// Voodoo2 on raster=webgpu boots Mac OS 8.1, launch.lua opens Quake 3Dfx
// from the Finder, and the spec then runs the driver's detection and the
// demo through the object model, writing card.regs.gpu_stats (triangles,
// draws, presents, texture resolves and the cache slots their scans
// visited, uniform compares) with the instruction count and the guest's
// Ticks to samples.txt at every sample.  A measurement, not a gate: opt-in
// with GS_V2GGPU=1.

import { test, expect } from "../../helpers/test";
import * as fs from "node:fs";
import * as path from "node:path";
import { stageOpfsFileStreaming, stageOpfsText } from "../../helpers/web2-fs";
import { gsCallInPage, gsEvalInPage } from "../../helpers/web2-eval";
import { terminalRun } from "../../helpers/terminal";
import { STORED_ROM, storeTntRom } from "../../helpers/tnt";
import { DATA } from "../../helpers/paths";

const ENABLED = process.env.GS_V2GGPU === "1";
const OUT = process.env.GS_V2GGPU_OUT ?? path.join(__dirname, "../../test-results/perf-voodoo2-gpu");
// The demo after the detection: SLICES runs of SLICE instructions, sampled
// at the end of each.
const SLICES = Number(process.env.GS_V2GGPU_SLICES ?? 12);
const SLICE = Number(process.env.GS_V2GGPU_SLICE ?? 100_000_000);
const PRESENT = process.env.GS_V2GGPU_PRESENT !== "0";
const TIMEOUT_MIN = Number(process.env.GS_V2GGPU_TIMEOUT_MIN ?? 240);
const IMG = path.join(DATA, "apps", "quake_8_1_voodoo2.img");
const CARD = "machine.board.pci_bridge[0].slot[1].card";

// A real GPU by default.  For a software adapter in a container, see the
// README: GS_V2GGPU_ARGS replaces these switches.
test.use({
  launchOptions: {
    args: process.env.GS_V2GGPU_ARGS
      ? process.env.GS_V2GGPU_ARGS.split(" ").filter(Boolean)
      : ["--enable-unsafe-webgpu", "--ignore-gpu-blocklist"],
  },
  headless: process.env.GS_V2GGPU_HEADED !== "1",
});

const num = (v: unknown): number =>
  Number(typeof v === "object" && v && "value" in v ? (v as { value: unknown }).value : v);

test("Quake's demo on the Voodoo2 WebGPU takeover, translator counters", async ({ page }) => {
  test.skip(!ENABLED, "opt-in: GS_V2GGPU=1 (see web2-specs/perf-voodoo2-gpu/README.md)");
  test.skip(!fs.existsSync(IMG), `test data missing: ${IMG} (scripts/fetch-test-data.sh)`);
  test.setTimeout(TIMEOUT_MIN * 60_000);
  fs.mkdirSync(OUT, { recursive: true });
  const samples = path.join(OUT, "samples.txt");
  const browserLog = path.join(OUT, "browser-console.log");
  fs.writeFileSync(samples, "");
  fs.writeFileSync(browserLog, "");
  const out = (l: string) => {
    fs.appendFileSync(samples, l + "\n");
    console.log(`V2GGPU ${l}`);
  };
  page.on("console", (m) => fs.appendFileSync(browserLog, `${m.type()}: ${m.text()}\n`));

  // Two page constants a software adapter on a loaded host outlasts: the
  // 2 s the page gives the WebGPU adapter to answer (a later answer counts
  // as no adapter, and the card falls back to the thread backend), and the
  // 3 s heartbeat watch (the emulator blocks on GPU acknowledgements while
  // SwiftShader compiles a pipeline).  Lifted in the served bundle.
  await page.route(/assets\/index-[^/]*\.js$/, async (route) => {
    const r = await route.fetch();
    const text = await r.text();
    const body = text
      .replace(/(\w)>=3&&\((\w)\(`emulator not responding/, "$1>=600&&($2(`emulator not responding")
      .replace(/setGpuAvailable\((\w+)\(await (\w+)\(\w+\)\)\)/, "setGpuAvailable($1(await $2(60000)))");
    fs.appendFileSync(browserLog, `bundle patched: ${body !== text}\n`);
    await route.fulfill({ response: r, body });
  });
  await storeTntRom(page);
  const adapter = await page.evaluate(async () => {
    const g = (
      navigator as unknown as {
        gpu?: { requestAdapter(): Promise<{ info?: Record<string, unknown> } | null> };
      }
    ).gpu;
    const a = g ? await g.requestAdapter() : null;
    return a ? { ...(a.info ?? {}) } : null;
  });
  out(`adapter ${JSON.stringify(adapter)}`);
  expect(adapter, "a WebGPU adapter").not.toBeNull();

  const OPFS_IMG = "/opfs/upload/quake.img";
  await stageOpfsFileStreaming(page, OPFS_IMG, IMG);
  // The row's card: the 8 MB board (texture memory size moves Glide's
  // texture placement, so the command stream).
  await gsCallInPage(page, "machine.boot", {
    model: "pm7500",
    ram: 65536,
    rom: STORED_ROM,
    pci_card: "voodoo2",
    pci_option: "raster=webgpu,memory=8m",
  });
  await gsEvalInPage(page, "machine.scheduler.stop");
  await gsEvalInPage(page, "checkpoint.auto", [false]);
  expect(await gsEvalInPage(page, `${CARD}.regs.raster`), "the WebGPU backend").toBe("webgpu");
  if (!PRESENT) await gsCallInPage(page, `${CARD}.regs.gpu_present`, [false]);

  // The launch, as a terminal job (a bounded scheduler.run inside a job
  // holds the job until it ends).
  const lua =
    `V2GGPU_IMG = "${OPFS_IMG}"\n` + fs.readFileSync(path.join(__dirname, "launch.lua"), "utf8");
  await stageOpfsText(page, "/opfs/upload/perf-voodoo2-gpu.lua", lua);
  await page.locator('button.ptab[data-tab="terminal"]').click();
  await expect(page.locator(".console")).toBeVisible({ timeout: 15_000 });
  await terminalRun(page, 'dofile("/opfs/upload/perf-voodoo2-gpu.lua")');
  for (;;) {
    await page.waitForTimeout(5000);
    const term = await page.locator(".console-output").innerText().catch(() => "");
    if (term.includes("V2GGPU launched")) break;
    if (/perf-voodoo2-gpu\.lua:\d+:/.test(term)) throw new Error(`launch failed: ${term.slice(-2000)}`);
  }

  // The rest through the object model: a terminal job's later output is
  // not reliably readable from the page.
  const sample = async (tag: string): Promise<number> => {
    const instr = num(await gsEvalInPage(page, "machine.scheduler.instr_count"));
    const ticks = num(await gsEvalInPage(page, "machine.debug.mac.globals.read", ["Ticks"]));
    const stats = await gsEvalInPage(page, `${CARD}.regs.gpu_stats`);
    out(`${tag} t=${Date.now()} instr=${instr} ticks=${ticks} :: ${typeof stats === "string" ? stats : JSON.stringify(stats)}`);
    return instr;
  };
  // Run `n` more instructions, sampling every `every` ms of host time too.
  const runFor = async (n: number, tag: string, every: number) => {
    const start = await sample(`${tag}-start`);
    await gsCallInPage(page, "machine.scheduler.run", [n]);
    let last = Date.now();
    for (;;) {
      await page.waitForTimeout(2000);
      const running = await gsEvalInPage(page, "machine.scheduler.running");
      const i = num(await gsEvalInPage(page, "machine.scheduler.instr_count"));
      if (!running || running === "false" || i >= start + n) break;
      if (Date.now() - last > every) {
        await sample(`${tag}-mid`);
        last = Date.now();
      }
    }
    await sample(`${tag}-end`);
  };
  // glide_play's detection budget, then the demo.
  await runFor(3_500_000_000, "detect", 120_000);
  for (let k = 1; k <= SLICES; k++) await runFor(SLICE, `slice${k}`, 600_000);
  expect(String(await gsEvalInPage(page, `${CARD}.regs.gpu_engaged`)), "still on the GPU").toBe("true");
  await page.screenshot({ path: path.join(OUT, "final.png") });
});
