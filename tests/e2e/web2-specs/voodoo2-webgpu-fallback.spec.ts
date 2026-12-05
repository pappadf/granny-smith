// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// web2 e2e: the Voodoo2 WebGPU takeover's FALLBACK.  The same boot as voodoo2-webgpu.spec.ts,
// in a browser launched WITHOUT WebGPU: the "voodoo2_webgpu" kind is not
// offered there (catalog.profile leaves it out), but named anyway it must
// fall back to the thread backend at creation and say so, and the overlay
// must never appear.  A file of its own because launchOptions are per file.

import { test, expect } from "../helpers/test";
import { BASE_ARGS, bootWithCard } from "../helpers/tnt";
import { terminalEval } from "../helpers/terminal";

test.use({ launchOptions: { args: BASE_ARGS } });

test("voodoo2_webgpu falls back to the thread backend, honestly, at creation", async ({
  page,
}) => {
  test.setTimeout(6 * 60 * 1000);
  await bootWithCard(page, "voodoo2_webgpu");
  expect(await terminalEval(page, "machine.board.pci_bridge[0].slot[1].card.regs.raster")).toBe(
    "thread",
  );
  // ...and the dialog would not have offered it: the WebGPU kind is the
  // card's Rendering value, never a card of its own, so the tree lists the
  // Mach64, the Cirrus 54M30, the Voodoo2, the Rage 128, the QuickDraw 3D
  // Accelerator and the Symbios SCSI card alone.
  expect(await terminalEval(page, '#catalog.profile("pm7500").cards')).toBe("6");
  expect(await terminalEval(page, "machine.board.pci_bridge[0].slot[1].card.regs.gpu_engaged")).toBe(
    "false",
  );
  await expect(page.locator("#screen3d")).toBeHidden();
});
