// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// web2 e2e: the Voodoo2's WebGPU TAKEOVER.
//
// "voodoo2_webgpu" is the browser's alternative to the software walker: the
// emulator's raster pthread translates the card's command stream into
// records a GPU worker turns into WebGPU render passes, and the GPU's
// own rasteriser draws the guest's triangles onto an overlay canvas.
// Nothing native can see any of it, so this spec boots a 7500 with the
// card in GPU mode on Chromium's software WebGPU adapter (swiftshader),
// replays 3dfx's bring-up through the aperture, takes the monitor (the
// edge that ENGAGES GPU mode), and runs the takeover's drawing section
// (tests/integration/tnt-pci-voodoo2/draw-webgpu.lua): the 120-pixel
// triangle must cover exactly 120 pixels on the GPU — the walker and the
// GPU both test pixel centres with a top-left rule — its complement
// exactly 136 more with no seam, and every pixel value
// comes back through LFB reads, i.e. through readbacks of the GPU's own
// attachments.  The sibling voodoo2-webgpu-fallback.spec.ts runs the
// same boot in a browser WITHOUT WebGPU.
//
// Everything goes through the shipped Terminal panel; the drawing section
// is staged into OPFS and run with `dofile`, so it runs inside the worker at
// full speed instead of one register per terminal line.
//
// The scheduler stays HALTED throughout, deliberately: headless Chromium
// destroys the WebGPU device on the first canvas present (measured on
// both the headless shell and the full binary, worker or main thread),
// so a vblank here would drop the card back to the walker.  Everything
// up to the present pass is exercised; the present itself is a real-
// browser matter (voodoo2.md, "The WebGPU takeover").

import { test, expect } from "../helpers/test";
import * as fs from "node:fs";
import * as os from "node:os";
import * as path from "node:path";
import { stageOpfsFile } from "../helpers/web2-fs";
import { gsEvalInPage } from "../helpers/web2-eval";
import { terminalEval } from "../helpers/terminal";
import {
  BASE_ARGS,
  STORED_ROM,
  WEBGPU_ARGS,
  bootWithCard,
  composeScript,
  storeTntRom,
  terminalRun,
} from "../helpers/tnt";

test.use({ launchOptions: { args: [...BASE_ARGS, ...WEBGPU_ARGS] } });

// The page writes whether a WebGPU device exists to the core before it
// reports ready, so a machine booted the moment the page is ready builds the
// card on the GPU -- even when the adapter's answer is slow.  The GPU
// worker's script is held back here, so the answer lands well after the
// emulator's own start-up; the page waits for it instead of letting the
// boot read the default "no" and fall back to the thread backend.
test("a boot at page-ready gets the GPU backend, even with a slow adapter answer", async ({
  page,
}) => {
  test.setTimeout(5 * 60 * 1000);
  // The route is set before the page first loads: Playwright switches request
  // interception on in every worker and waits for each to answer, which a
  // running emulator's blocked threads may never do.  It holds nothing back
  // until the reload.
  let holding = false;
  let held = 0;
  await page.route("**/assets/voodoo2Gpu.worker-*.js", async (route) => {
    if (holding) {
      held++;
      await new Promise((r) => setTimeout(r, 1000));
    }
    await route.continue();
  });
  await storeTntRom(page);
  holding = true;
  await page.reload();
  await page.waitForFunction(
    () => (window as { __gsReady?: boolean }).__gsReady === true,
    undefined,
    { timeout: 60_000 },
  );
  // At once: nothing between the ready signal and the boot.
  expect(
    await gsEvalInPage(page, "machine.boot", {
      model: "pm7500",
      ram: 32768,
      rom: STORED_ROM,
      pci_card: "voodoo2_webgpu",
    }),
  ).toBe(true);
  // Halted before any vblank: headless Chromium destroys the device on the
  // first present (see the header).
  await gsEvalInPage(page, "machine.scheduler.stop");
  expect(held).toBe(1);
  expect(await gsEvalInPage(page, "machine.board.pci_bridge[0].slot[1].card.regs.raster")).toBe(
    "webgpu",
  );
});

test("the takeover engages when the card takes the monitor, and the GPU covers exactly the walker pixels", async ({
  page,
}) => {
  test.setTimeout(12 * 60 * 1000);
  await bootWithCard(page, "voodoo2_webgpu");

  // The backend the browser build installed: "webgpu" means the page
  // had a device and the GPU worker attached within the create-time
  // wait; "thread" would be the fallback this test exists to catch.
  expect(await terminalEval(page, "machine.board.pci_bridge[0].slot[1].card.regs.raster")).toBe(
    "webgpu",
  );
  expect(await terminalEval(page, "machine.board.pci_bridge[0].slot[1].card.regs.gpu_engaged")).toBe(
    "false",
  );
  await expect(page.locator("#screen3d")).toBeHidden();

  // Stage the composed script and run it inside the worker.
  const tmp = fs.mkdtempSync(path.join(os.tmpdir(), "v2gpu-"));
  const scriptPath = path.join(tmp, "takeover.lua");
  fs.writeFileSync(scriptPath, composeScript());
  await stageOpfsFile(page, "/opfs/upload/voodoo2-takeover.lua", scriptPath);
  await terminalRun(page, 'dofile("/opfs/upload/voodoo2-takeover.lua")');

  // The script's last line, or its first failed assertion.
  let text = "";
  for (let attempt = 0; attempt < 240; attempt++) {
    await page.waitForTimeout(1000);
    text = await page.locator(".console-output").innerText();
    if (text.includes("draw-webgpu: takeover drawing section complete")) break;
    if (/takeover\.lua:\d+:|assert(ion)? failed|error:|Error/.test(text)) break;
  }
  expect(text, text).toContain(
    "draw-webgpu: takeover drawing section complete",
  );
  expect(text, text).not.toMatch(/takeover\.lua:\d+:|assert(ion)? failed/);

  // Engaged — but the overlay is shown only after the first PRESENT, and
  // this spec never presents (headless Chromium would destroy the device),
  // so it stays hidden while the GPU holds the frame.
  expect(await terminalEval(page, "machine.board.pci_bridge[0].slot[1].card.regs.gpu_engaged")).toBe(
    "true",
  );
  await expect(page.locator("#screen3d")).toBeHidden();

  // Release the monitor: GPU mode disengages, reading the frame back,
  // and the overlay hides.  (The script's global functions persist.)
  await terminalRun(page, "vreg_wr(0x210, vreg_rd(0x210) & 0xFFFFFFFE)");
  await terminalRun(page, 'print(F"w=${machine.screen.source.width}")');
  expect(
    await terminalEval(page, "machine.board.pci_bridge[0].slot[1].card.video.drives_monitor"),
  ).toBe("false");
  expect(await terminalEval(page, "machine.board.pci_bridge[0].slot[1].card.regs.gpu_engaged")).toBe(
    "false",
  );
  await expect(page.locator("#screen3d")).toBeHidden();
});
