// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// web2 in-browser timing of a large Finder copy: a Power Macintosh 8500
// boots System 7.6 (the pm8500-boot-desktop scenario's machine and disk,
// or the copy PERF_HD names -- a UDIF of it, say), and at the desktop the
// Finder duplicates the System Folder (37 MB in 326 files): every file read
// from the disk image and written back to the disk's delta, the disk-heavy
// work the image cache is for (docs/internals/core/storage/source.md §3.7).
//
// Turbo pacing, so the host's cost is what the wall clock shows.  The keys
// are typed through the terminal: Return (the Energy Saver message), "m"
// and Cmd-O (open Macintosh HD), "sy" (select System Folder), Cmd-D.  The
// result is the wall time from Cmd-D to the guest's last write to the disk
// (the hard disk's image's writes), the copy counted done once the guest has run
// 100 M instructions without one.  `PERFCOPY ...` lines on stdout -- a
// trace, not a gate -- with the image cache's counters.
// Opt-in: PERF_DISK_COPY=1.  PERF_LABEL names the run.

import { test, expect, type Page } from "../helpers/test";
import * as path from "node:path";
import { gotoWeb2, stageOpfsFileStreaming } from "../helpers/web2-fs";
import { terminalRun as typeLine, terminalEval, terminalEcho } from "../helpers/terminal";
import { DATA } from "../helpers/paths";
import { probeSample } from "../helpers/perf";

test.skip(!process.env.PERF_DISK_COPY, "opt-in: PERF_DISK_COPY=1");
test.use({ gsSpeed: "turbo" });

const terminalRun = (page: Page, line: string) => typeLine(page, line, { settleMs: 250 });

const ROM = path.join(DATA, "roms", "pm7500-pm8500-pm9500-96cd923d.rom");
const HD = process.env.PERF_HD ?? path.join(DATA, "systems", "system_7_6_170mb_24ac.img");
const LABEL = process.env.PERF_LABEL ?? "unlabeled";
const QUIET_INSTR = 100_000_000; // no write for this long: the copy is done
const DESKTOP_INSTR = 4_000_000_000; // the boot reaches the desktop by here

// Wait until the guest has retired `instr` instructions.
async function untilInstr(page: Page, instr: number, timeoutMs: number) {
  await expect
    .poll(async () => (await probeSample(page)).instr, { timeout: timeoutMs, intervals: [500] })
    .toBeGreaterThanOrEqual(instr);
}

// Press a key (an ADB code), optionally with Command held, then let the
// guest run `after` more instructions.
async function key(page: Page, code: number, cmd = false, after = 30_000_000) {
  if (cmd) await terminalRun(page, "machine.input.keyboard.down(0x37)");
  await terminalRun(page, `machine.input.keyboard.press(${code})`);
  if (cmd) await terminalRun(page, "machine.input.keyboard.up(0x37)");
  await untilInstr(page, (await probeSample(page)).instr + after, 120_000);
}

// {instructions, the core's wall clock, the disk's write count}, in one expansion
async function sample(page: Page): Promise<{ instr: number; wallNs: number; writes: number }> {
  for (let attempt = 0; attempt < 30; attempt++) {
    const m = await terminalEcho(
      page,
      "${machine.cpu.instr_count},${machine.scheduler.host_wall_ns},${(function() for _, i in ipairs(find{role = 'image'}) do if i.kind == 'hd' then return i.writes end end end)()}",
      "(\\d+),(\\d+),(\\d+)",
    );
    if (m) return { instr: Number(m[1]), wallNs: Number(m[2]), writes: Number(m[3]) };
  }
  throw new Error("sample probe never answered");
}

async function counters(page: Page): Promise<string> {
  const names = ["image_hits", "image_misses", "image_direct_bytes", "image_memory_bytes"];
  const out: string[] = [];
  for (const n of names) {
    try {
      out.push(`${n}=${await terminalEval(page, `files.cache.${n}`, { attempts: 3 })}`);
    } catch {
      return ""; // (the shell did not answer)
    }
  }
  return out.join(" ");
}

test("perf-disk-copy: pm8500 duplicates its System Folder (turbo, tracked numbers)", async ({ page }) => {
  test.setTimeout(30 * 60 * 1000);
  await gotoWeb2(page);
  await stageOpfsFileStreaming(page, `/opfs/images/hd/${path.basename(HD)}`, HD);
  const [romChooser] = await Promise.all([
    page.waitForEvent("filechooser"),
    page.getByRole("button", { name: "Load ROM..." }).click(),
  ]);
  await romChooser.setFiles(ROM);
  await page.getByRole("button", { name: "New Machine..." }).click();
  const model = page.locator("#cfg-model");
  await expect(model.locator('option[value="pm8500"]')).toHaveCount(1, { timeout: 30_000 });
  await model.selectOption("pm8500");
  await page.locator("#cfg-opt-memory").selectOption({ label: "32 MB" });
  await page.locator('[data-device-type="hd"] [id^="cfg-media-"] >> nth=0').selectOption({ label: path.basename(HD) });
  await page.getByRole("button", { name: "Start", exact: true }).click();
  await expect(page.locator(".toast .msg").filter({ hasText: "Machine started" })).toBeVisible({ timeout: 60_000 });
  await page.locator('button.ptab[data-tab="terminal"]').click();
  await expect(page.locator(".console")).toBeVisible({ timeout: 15_000 });
  for (const line of (process.env.PERF_SETUP ?? "").split(";").map((l) => l.trim()).filter(Boolean))
    await terminalRun(page, line);

  // The desktop, then the Finder's keys
  await untilInstr(page, DESKTOP_INSTR, 20 * 60 * 1000);
  await key(page, 0x24, false, 300_000_000); // Return: the Energy Saver message
  await key(page, 0x2e, false, 50_000_000); // "m": Macintosh HD
  await key(page, 0x1f, true, 400_000_000); // Cmd-O
  await key(page, 0x01, false, 3_000_000); // "s"
  await key(page, 0x10, false, 50_000_000); // "y": System Folder
  await page.screenshot({ path: test.info().outputPath("selected.png") });
  console.log(`PERFCOPY label=${LABEL} before ${await counters(page)}`);

  // Cmd-D, then until the writes stop: the time to the last one
  await terminalRun(page, "machine.input.keyboard.down(0x37)");
  await terminalRun(page, "machine.input.keyboard.press(0x02)");
  const a = await sample(page);
  await terminalRun(page, "machine.input.keyboard.up(0x37)");
  let last = a;
  const deadline = Date.now() + 15 * 60 * 1000;
  for (;;) {
    await page.waitForTimeout(200);
    const s = await sample(page);
    if (s.writes !== last.writes) last = s;
    else if (s.instr - last.instr >= QUIET_INSTR && last.writes > a.writes) break;
    if (Date.now() > deadline) throw new Error("the copy did not finish");
  }
  const secs = (last.wallNs - a.wallNs) / 1e9;
  console.log(
    `PERFCOPY label=${LABEL} copy_secs=${secs.toFixed(2)} instr=${last.instr - a.instr} writes=${last.writes - a.writes} ${await counters(page)}`,
  );
  await page.screenshot({ path: test.info().outputPath("after.png") });
});
