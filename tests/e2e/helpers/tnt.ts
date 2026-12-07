// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// Shared driver for the TNT (Power Macintosh 7500) PCI-card e2e specs.
// The Voodoo2 WebGPU takeover specs (voodoo2-webgpu.spec.ts,
// voodoo2-webgpu-fallback.spec.ts) use all of it: boot a 7500
// with the card under a chosen raster backend through the shipped UI,
// probe the object model through the Terminal panel, and compose the
// aperture-driven script (helpers + bring-up replay + take-monitor +
// the takeover's drawing section) the takeover spec stages into OPFS.
// Two spec files because Playwright takes launchOptions per file, and
// the two need different browsers (with and without WebGPU).
//
// The takeover is a CARD KIND, not an option: "voodoo2_webgpu" is the
// same card with the host GPU as its rasteriser, offered by the New
// Machine dialog only where a WebGPU device exists.

import { expect, type Page } from "@playwright/test";
import * as fs from "node:fs";
import * as path from "node:path";
import { gotoWeb2 } from "./web2-fs";
import { terminalRun as typeLine, terminalEval } from "./terminal";
import { DATA } from "./paths";
import { uploadRomViaWelcome } from "./upload";

// Output is read right after each line: type, submit, then settle.
export const terminalRun = (page: Page, line: string) =>
  typeLine(page, line, { settleMs: 250 });

export const TNT_ROM = path.join(DATA, "roms", "pm7500-pm8500-pm9500-96cd923d.rom");
// Uploads are stored under the ROM's content id (rom.identify): its header
// sum plus the ConfigInfo 64-bit sum.
export const STORED_ROM = "/opfs/images/rom/96cd923d-c241cd82bf90797a";
const ROW = path.resolve(__dirname, "../../integration/tnt-pci-voodoo2");

// Bandit 1's config ports are little-endian and machine.memory.poke is a
// raw big-endian bus view (the tnt-pci-voodoo2 row's idiom), so config
// literals are byte-swapped here, at the spec level.
export function swap32(v: number): number {
  return (
    (((v & 0xff) << 24) | ((v & 0xff00) << 8) | ((v >>> 8) & 0xff00) | ((v >>> 24) & 0xff)) >>> 0
  );
}

// A dword as the shell literal the specs poke: 0x-prefixed, 8 hex digits.
export const hex = (v: number): string =>
  "0x" + (v >>> 0).toString(16).toUpperCase().padStart(8, "0");

// One PCI config-space dword write through Bandit 1's ports: socket A1 is
// device 13, one-hot IDSEL $00200000.
export async function cfgWrite(page: Page, reg: number, value: number): Promise<void> {
  await terminalRun(page, `machine.memory.poke.l(0xF2800000, ${hex(swap32(0x00002000 | reg))})`);
  await terminalRun(page, `machine.memory.poke.l(0xF2C00000, ${hex(swap32(value))})`);
  await terminalRun(page, `machine.memory.poke.l(0xF2800000, 0)`);
}

// The base launch args of playwright.web2.config.ts (software WebGL for
// the app's probe) plus Chromium's software WebGPU adapter.  Flags land
// per file, so the rest of the suite runs untouched.
export const BASE_ARGS = [
  "--use-gl=angle",
  "--use-angle=swiftshader-webgl",
  "--ignore-gpu-blocklist",
  "--disable-dev-shm-usage",
];
export const WEBGPU_ARGS = [
  "--enable-unsafe-webgpu",
  "--enable-features=Vulkan,WebGPU",
  "--use-webgpu-adapter=swiftshader",
];

// Open the page and store the 7500's ROM through Welcome's Upload ROM
// button; it is then at STORED_ROM, for this page and any reload of it.
export async function storeTntRom(page: Page): Promise<void> {
  await gotoWeb2(page);
  await uploadRomViaWelcome(page, TNT_ROM, { toast: true });
}

// Boot the 7500 with the requested card kind seated ("voodoo2" draws
// exactly, "voodoo2_webgpu" on the host GPU) and halt the guest, leaving
// the Terminal live.  The aperture is driven from there.
export async function bootWithCard(page: Page, cardId: string): Promise<void> {
  await storeTntRom(page);
  await page.getByRole("button", { name: "New Machine..." }).click();
  const model = page.locator("#cfg-model");
  await expect(model.locator('option[value="pm7500"]')).toHaveCount(1, {
    timeout: 30_000,
  });
  await model.selectOption("pm7500");
  await page.getByRole("button", { name: "Start", exact: true }).click();
  await expect(
    page.locator(".toast .msg").filter({ hasText: "Machine started" }),
  ).toBeVisible({
    timeout: 60_000,
  });
  await page.locator('button.ptab[data-tab="terminal"]').click();
  await expect(page.locator(".console")).toBeVisible({ timeout: 15_000 });
  await terminalRun(
    page,
    `machine.boot model="pm7500" ram=32768 rom="${STORED_ROM}" pci_card="${cardId}"`,
  );
  await page.waitForTimeout(1500);
  // Halt whatever the boot left running: the guest's own Open Firmware
  // would otherwise enumerate the bus underneath the config pokes.
  await terminalRun(page, "machine.scheduler.stop");
  expect(await terminalEval(page, "machine.scheduler.running")).toBe("false");
  expect(await terminalEval(page, "machine.board.pci_bridge[0].slot[1].card.regs.fb_size")).toBe(
    "4194304",
  );
}

// The composed script: the row's own helpers, Memory Space and the BAR,
// the bring-up replay, the take-monitor sequence of the display row, and
// the takeover's drawing section.
export function composeScript(): string {
  const helpers = `
function swap32(v)
    return ((v & 0xFF) << 24) | ((v & 0xFF00) << 8) | ((v >> 8) & 0xFF00) | ((v >> 24) & 0xFF)
end
function swap16(v)
    return ((v & 0xFF) << 8) | ((v >> 8) & 0xFF)
end
function cfg_wr(reg, val)
    machine.memory.poke.l(0xF2800000, swap32(0x00002000 | reg))
    machine.memory.poke.l(0xF2C00000, swap32(val))
    machine.memory.poke.l(0xF2800000, 0)
end
function cfg_rd(reg)
    machine.memory.poke.l(0xF2800000, swap32(0x00002000 | reg))
    local v = swap32(machine.memory.peek.l(0xF2C00000))
    machine.memory.poke.l(0xF2800000, 0)
    return v
end
cfg_wr(0x10, 0x81000000)
cfg_wr(0x04, 0x0002)
BAR = machine.board.pci_bridge[0].slot[1].card.config.bar[0].base
function vreg_wr(off, val)
    machine.memory.poke.l(BAR + off, swap32(val))
end
function vreg_rd(off)
    return swap32(machine.memory.peek.l(BAR + off))
end
function idle3()
    local ok = 0
    local polls = 0
    while ok < 3 do
        polls = polls + 1
        assert(polls < 50, "idle contract: status[9] must clear within a bounded number of polls")
        if (vreg_rd(0x000) & 0x380) == 0 then
            ok = ok + 1
        else
            ok = 0
        end
    end
end
`;
  // The bring-up replay, minus its one clock-dependent step: the beam-
  // counter check runs the scheduler, which this spec keeps halted (the
  // guest's firmware would otherwise enumerate the bus underneath us).
  const glideInit = fs
    .readFileSync(path.join(ROW, "glide-init.lua"), "utf8")
    .replace(
      /-- The beam advances:[\s\S]*?assert\(L0 ~= L1, "the beam counters must advance"\)\n/,
      "",
    );
  if (glideInit.includes("the beam counters must advance"))
    throw new Error("beam step not stripped");
  const takeMonitor = `
-- --- Take the monitor: the edge that engages GPU mode. ---------------------
vreg_wr(0x220, (704 << 16) | 96)
vreg_wr(0x224, (523 << 16) | 2)
vreg_wr(0x208, (25 << 16) | 38)
vreg_wr(0x20C, (480 << 16) | 639)
vreg_wr(0x214, (vreg_rd(0x214) & 0xFFFFEEFF) | 0x1E000)
vreg_wr(0x210, vreg_rd(0x210) | 0x1)
assert(machine.board.pci_bridge[0].slot[1].card.video.drives_monitor, "the card drives the monitor")
-- Reading the screen re-resolves the display chain, which is where the
-- card sees the edge (the scheduler is halted, so no frame would).
local W = machine.screen.source.width
assert(W == 640, "the screen is the card's")
`;
  const drawGpu = fs.readFileSync(path.join(ROW, "draw-webgpu.lua"), "utf8");
  return [helpers, glideInit, takeMonitor, drawGpu].join("\n");
}
