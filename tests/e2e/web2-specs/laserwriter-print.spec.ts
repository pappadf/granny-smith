// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// Printing in the browser: the LaserWriter bridge's OPEN / FEED / FINISH go
// over the shared-memory ring to the platen worker, and the finished PDF
// comes back to the page, which shows it in the viewer dialog (downloading
// it from there under its name).  The guest prints twice: the worker keeps
// the machine's printer between the two, so the second print finds the
// PatchPrep procset the first one downloaded with exitserver.  The guest side is the integration
// suite's appletalk-print script (Chooser -> LaserWriter -> Finder Print
// Directory on System 6.0.8), driven here from the terminal.

import { test, expect } from '../helpers/test';
import * as path from 'node:path';
import { gotoWeb2, stageOpfsFile, stageOpfsText } from '../helpers/web2-fs';
import { terminalRun } from '../helpers/terminal';
import { DATA } from '../helpers/paths';

const PLUS_ROM = path.join(DATA, 'roms', 'plus-v3-4d1f8172.rom');
const SYSTEM_HD = path.join(DATA, 'systems', 'system_6_0_8_20mb_8_24gc.img');

// AppleTalk starts inactive, so the Chooser's "LaserWriter requires
// AppleTalk" step this walks through appears.
const PRINT_SCRIPT = `machine.boot{model = "plus", rom = "/opfs/images/rom/4D1F8172", config = "{\\"options\\":{\\"appletalk\\":\\"inactive\\"}}"}
machine.scheduler.stop()
machine.scheduler.mode = "turbo"
machine.scsi.bus.attach_hd("/opfs/images/hd/print-hd.img", 0)
machine.rtc.pram.boot_device = 0
machine.rtc.time = "2026-04-26T21:30:36"
machine.scheduler.run(30000000)
appletalk.printer.enabled = true
assert(appletalk.printer.status == "status: idle", "printer is not idle before printing")
assert(appletalk.printer.documents == 0, "a document exists before any print")
machine.input.mouse.move(25, 10)
machine.scheduler.run(2000000)
machine.input.mouse.click(true)
machine.scheduler.run(4000000)
machine.input.mouse.move(25, 123)
machine.scheduler.run(4000000)
machine.input.mouse.click(false)
machine.scheduler.run(60000000)
machine.input.mouse.move(165, 135)
machine.scheduler.run(2000000)
machine.input.mouse.click(true)
machine.scheduler.run(2000000)
machine.input.mouse.click(false)
machine.scheduler.run(20000000)
machine.input.mouse.move(187, 206)
machine.scheduler.run(2000000)
machine.input.mouse.click(true)
machine.scheduler.run(2000000)
machine.input.mouse.click(false)
machine.scheduler.run(60000000)
machine.input.mouse.move(300, 88)
machine.scheduler.run(2000000)
machine.input.mouse.click(true)
machine.scheduler.run(2000000)
machine.input.mouse.click(false)
machine.scheduler.run(20000000)
machine.input.mouse.move(72, 47)
machine.scheduler.run(2000000)
machine.input.mouse.click(true)
machine.scheduler.run(2000000)
machine.input.mouse.click(false)
machine.scheduler.run(40000000)
machine.input.mouse.move(470, 52)
machine.scheduler.run(2000000)
machine.input.mouse.click(true)
machine.scheduler.run(80000)
machine.input.mouse.click(false)
machine.scheduler.run(80000)
machine.input.mouse.click(true)
machine.scheduler.run(80000)
machine.input.mouse.click(false)
machine.scheduler.run(40000000)
machine.input.mouse.move(53, 10)
machine.scheduler.run(2000000)
machine.input.mouse.click(true)
machine.scheduler.run(4000000)
machine.input.mouse.move(100, 203)
machine.scheduler.run(4000000)
machine.input.mouse.click(false)
machine.scheduler.run(60000000)
machine.input.mouse.move(452, 45)
machine.scheduler.run(2000000)
machine.input.mouse.click(true)
machine.scheduler.run(2000000)
machine.input.mouse.click(false)
machine.scheduler.run(100000000)
machine.scheduler.run(200000000)
machine.scheduler.run(300000000)
assert(appletalk.printer.documents == 1, "the first print produced no document")
assert(appletalk.printer.interpreter_permanent_jobs == 1, "the first print did not download PatchPrep")
machine.input.mouse.move(53, 10)
machine.scheduler.run(2000000)
machine.input.mouse.click(true)
machine.scheduler.run(4000000)
machine.input.mouse.move(100, 203)
machine.scheduler.run(4000000)
machine.input.mouse.click(false)
machine.scheduler.run(60000000)
machine.input.mouse.move(452, 45)
machine.scheduler.run(2000000)
machine.input.mouse.click(true)
machine.scheduler.run(2000000)
machine.input.mouse.click(false)
machine.scheduler.run(100000000)
machine.scheduler.run(200000000)
machine.scheduler.run(300000000)
echo(F"printer: documents=\${appletalk.printer.documents} pages=\${appletalk.printer.last_pages} outcome='\${appletalk.printer.last_outcome}' status='\${appletalk.printer.status}' jobs=\${appletalk.printer.stats.jobs} bytes=\${appletalk.printer.stats.bytes} aborts=\${appletalk.printer.stats.aborts} permanent=\${appletalk.printer.interpreter_permanent_jobs} interpreter_jobs=\${appletalk.printer.interpreter_jobs}")
assert(appletalk.printer.documents == 2, "the second print produced no document")
assert(appletalk.printer.interpreter_permanent_jobs == 1, "the second print downloaded PatchPrep again: the worker's printer forgot it")
assert(appletalk.printer.last_pages == 1, "the printed document is not one page")
assert(appletalk.printer.last_outcome == "ok", "the job did not finish cleanly")
assert(appletalk.printer.status == "status: idle", "the printer is not idle after the job")
assert(appletalk.printer.stats.jobs >= 1, "the finished job was not counted")
assert(appletalk.printer.stats.aborts == 0, "a job was counted as cut off")
assert(appletalk.printer.stats.bytes > 1000, "the job's PostScript was not counted")
echo("done")
`;

// The driver closes the connection the instant its EOF write is acknowledged,
// before the worker's FINISHED comes back (host time, against a guest in
// turbo mode); the bridge keeps the job past that close (appletalk_printer.c,
// the detached job) so the document is counted and shown.
test('a print job from the guest ends as a PDF in the viewer', async ({ page }) => {
  test.setTimeout(12 * 60 * 1000);
  // The viewer path is what a desktop browser takes; headless Chromium may
  // report no inline PDF viewer, which would take the download fallback.
  await page.addInitScript(() => {
    Object.defineProperty(Navigator.prototype, 'pdfViewerEnabled', { get: () => true });
  });
  await gotoWeb2(page);
  await stageOpfsFile(page, '/opfs/images/hd/print-hd.img', SYSTEM_HD);
  await stageOpfsText(page, '/opfs/upload/print.lua', PRINT_SCRIPT);

  await stageOpfsFile(page, '/opfs/images/rom/4D1F8172', PLUS_ROM);

  const logs: string[] = [];
  page.on('console', (m) => logs.push(`[${m.type()}] ${m.text()}`));
  page.on('pageerror', (e) => logs.push(`[pageerror] ${e.message}`));

  await page.locator('button.ptab[data-tab="terminal"]').click();
  await expect(page.locator('.console')).toBeVisible({ timeout: 15_000 });

  // The viewer is the page's side of the finished job; the script's own
  // assertions cover the bridge's side.
  await terminalRun(page, 'dofile("/opfs/upload/print.lua")');
  await expect(page.locator('.console-output')).toContainText(/printer: documents=|failed/, {
    timeout: 10 * 60 * 1000,
  });
  const text = await page.locator('.console-output').innerText();
  const line = text.split('\n').find((l) => l.includes('printer: documents='));
  const platen = await page.evaluate(() => {
    const p = (window as unknown as { __platen?: { memory: WebAssembly.Memory; ctrl: number } })
      .__platen;
    if (!p) return 'no attach';
    const w = new Uint32Array(p.memory.buffer, p.ctrl, 16);
    return `ctrl: ${Array.from(w).join(' ')}`;
  });
  console.log(line, '\n', platen, '\n', logs.filter((l) => /platen|printer|laserwriter|pap|download/i.test(l)).join('\n'));
  expect(line).toContain('documents=2');
  // The terminal wraps the line; read the fields past the wrap from the whole text
  expect(text.replace(/\n/g, '')).toContain('permanent=1');
  expect(line).toContain("outcome='ok'");

  // The document is announced with a notice (E5-14); its Open shows the
  // viewer: the PDF in a frame, and a download under the job's name.
  const notice = page.locator('.toast', { hasText: 'Printed: ' });
  await expect(notice).toBeVisible({ timeout: 60_000 });
  const viewer = page.locator('.modal-card.wide[role="dialog"]');
  await expect(viewer).toBeHidden();
  await notice.getByRole('button', { name: 'Open' }).click();
  await expect(viewer).toBeVisible();
  await expect(viewer.locator('.modal-title')).toHaveText(/^LaserWriter: .+ \(1 page\)$/);
  await expect(viewer.locator('iframe.pdf-frame')).toHaveAttribute('src', /^blob:/);
  const download = page.waitForEvent('download', { timeout: 30_000 });
  await viewer.locator('a[download]').click();
  const dl = await download;
  expect(dl.suggestedFilename()).toMatch(/^\d{5}-.*\.pdf$/);

  // Closed, it stays one click away in the status bar.
  await viewer.getByRole('button', { name: 'Close' }).click();
  await expect(viewer).toBeHidden();
  await page.locator('.gs-statusbar button.sb-printed').click();
  await expect(viewer).toBeVisible();
});
