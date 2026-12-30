// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// web2 e2e: the Debug view against a real machine.
//
// Until this spec there was no e2e coverage of the Debug view at all, and its
// component tests mock the bus functions under test — so register editing
// (sent a shell statement as a gsEval path) and the Breakpoints panel (read a
// path that never resolved, and "removed" by adding a second breakpoint) were
// broken on every model with every test green.  Each case here drives the real
// UI and then asks the core, through the automation-only __gsEvalForTests
// hook, whether the action actually happened.

import { test, expect, type Page } from '../helpers/test';
import * as fs from 'node:fs';
import * as path from 'node:path';
import { gsCallInPage, gsEvalInPage } from '../helpers/web2-eval';

const PLUS_ROM = path.resolve(__dirname, '../../data/roms/plus-v3-4d1f8172.rom');
const PDM_ROM = path.resolve(__dirname, '../../data/roms/pm6100-pm7100-pm8100-9feb69b3.rom');

// Boot a machine from a URL parameter (the ROM fetch is served from disk),
// wait for it to run, then pause it so the Debug view shows state.
async function bootPaused(page: Page, rom: string, model: string): Promise<void> {
  const body = fs.readFileSync(rom);
  await page.route('**/url-machine.rom', (route) =>
    route.fulfill({ status: 200, contentType: 'application/octet-stream', body }),
  );
  await page.goto(`/index.html?rom=url-machine.rom&model=${model}`);
  await page.waitForFunction(() => (window as { __gsReady?: boolean }).__gsReady === true, undefined, {
    timeout: 60_000,
  });
  await expect(page.locator('.gs-statusbar .sb-state .label')).toHaveText('Running', { timeout: 60_000 });
  const cont = page.getByRole('button', { name: 'Continue' });
  if (await cont.isVisible().catch(() => false)) await cont.click();
  await gsEvalInPage(page, 'machine.scheduler.stop');
  await expect(page.locator('.gs-statusbar .sb-state .label')).toHaveText('Paused', { timeout: 15_000 });
  await page.locator('button.ptab[data-tab="debug"]').click();
}

async function bootPlusPaused(page: Page): Promise<void> {
  await bootPaused(page, PLUS_ROM, 'plus');
}

// A register read as a number.  Register attributes carry the hex display
// flag, and the JSON encoding turns a hex-flagged integer into a "0x..."
// string (a bare 0x literal is not JSON), so both shapes are accepted.
async function readReg(page: Page, name: string): Promise<number> {
  const v = await gsEvalInPage(page, `machine.cpu.${name}`);
  if (typeof v === 'number') return v;
  if (typeof v === 'string' && /^0x[0-9a-f]+$/i.test(v)) return parseInt(v, 16);
  throw new Error(`machine.cpu.${name}: not a number: ${JSON.stringify(v)}`);
}

// Open one collapsible Debug section by its title.
async function openSection(page: Page, title: string): Promise<void> {
  const toggle = page.locator('header.header', { hasText: title }).locator('button.toggle');
  if ((await toggle.getAttribute('aria-expanded')) !== 'true') await toggle.click();
}

test('a register edit reaches the core', async ({ page }) => {
  test.setTimeout(120_000);
  await bootPlusPaused(page);
  await openSection(page, 'Registers');

  const d0 = page.getByLabel('D0 register value');
  await expect(d0).toBeVisible({ timeout: 15_000 });
  await d0.fill('00001234');
  await d0.press('Enter');

  await expect.poll(() => readReg(page, 'd0'), { timeout: 10_000 }).toBe(0x1234);
  await expect(page.locator('.toast .msg').filter({ hasText: 'Failed to write' })).toHaveCount(0);
});

test('breakpoints are listed, and Remove removes', async ({ page }) => {
  test.setTimeout(120_000);
  await bootPlusPaused(page);
  await openSection(page, 'Breakpoints');

  // Add through the section's own row.
  await page.locator('.add-btn[title="Add breakpoint"]').click();
  const addr = page.getByLabel('Breakpoint address');
  await addr.fill('0x400100');
  await addr.press('Enter');

  const rows = page.locator('.bp-row');
  await expect(rows).toHaveCount(1, { timeout: 10_000 });
  await expect(rows.first()).toContainText('00400100');
  expect(await gsEvalInPage(page, 'machine.debug.breakpoints.count')).toBe(1);

  // Adding the same address again must not stack a second entry.
  await page.locator('.add-btn[title="Add breakpoint"]').click();
  await addr.fill('0x400100');
  await addr.press('Enter');
  await expect
    .poll(() => gsEvalInPage(page, 'machine.debug.breakpoints.count'), {
      timeout: 10_000,
    })
    .toBe(1);
  await expect(rows).toHaveCount(1);

  // Remove through the row's context menu: gone from the list and the core.
  await rows.first().click({ button: 'right' });
  await page.getByRole('menuitem', { name: 'Remove' }).click();
  await expect(rows).toHaveCount(0, { timeout: 10_000 });
  expect(await gsEvalInPage(page, 'machine.debug.breakpoints.count')).toBe(0);
});

test('watchpoints are listed, and Remove removes', async ({ page }) => {
  test.setTimeout(120_000);
  await bootPlusPaused(page);
  await openSection(page, 'Watchpoints');

  // Add through the section's own row: a long-word write watchpoint.
  await page.locator('.add-btn[title="Add watchpoint"]').click();
  const addr = page.getByLabel('Watchpoint address');
  await addr.fill('0x16A');
  await addr.press('Enter');

  const rows = page.locator('.wp-row');
  await expect(rows).toHaveCount(1, { timeout: 10_000 });
  await expect(rows.first()).toContainText('0000016A-$0000016D');
  await expect(rows.first()).toContainText('write');
  expect(await gsEvalInPage(page, 'machine.debug.watchpoints.count')).toBe(1);

  // Remove through the row's context menu: gone from the list and the core.
  await rows.first().click({ button: 'right' });
  await page.getByRole('menuitem', { name: 'Remove' }).click();
  await expect(rows).toHaveCount(0, { timeout: 10_000 });
  expect(await gsEvalInPage(page, 'machine.debug.watchpoints.count')).toBe(0);
});

// A paused machine repaints after a request that changes the screen.
// Before, video was refreshed only while the scheduler ran, so a poke into the
// framebuffer (or a step) stayed invisible until the next resume.
test('a paused machine repaints after a framebuffer poke', async ({ page }) => {
  test.setTimeout(120_000);
  await bootPlusPaused(page);
  const screen = page.locator('#screen');
  const before = await screen.screenshot();

  // Half of a band of the Plus framebuffer black, half white: 40 rows x 64
  // bytes, as one shell.run so it is one request.  (Not the band inverted: the
  // gray desktop, once the boot has drawn it, inverts to the same gray at the
  // scale shown.)  The Plus video scans from the top of RAM minus $5900
  // whatever the boot has reached (ScrnBase may not be set yet).
  const ramKb = (await gsEvalInPage(page, 'machine.ram')) as number;
  const band = ramKb * 1024 - 0x5900 + 64 * 100;
  const script = `for i = 0, 639 do machine.memory.poke.l(${band} + i * 4, i < 320 and 0xFFFFFFFF or 0) end`;
  await gsEvalInPage(page, 'shell.run', [script]);

  await expect
    .poll(async () => Buffer.compare(before, await screen.screenshot()) !== 0, {
      timeout: 10_000,
    })
    .toBe(true);
  // Still paused: the repaint did not come from resuming.
  await expect(page.locator('.gs-statusbar .sb-state .label')).toHaveText('Paused');
});

// The Debug view on a PowerPC machine (D2/D4).  Before, machine.debug.frame failed on
// every PPC model and the Registers pane said "No machine running" while it
// was paused.
test('a PowerPC machine shows its own register file', async ({ page }) => {
  test.setTimeout(150_000);
  await bootPaused(page, PDM_ROM, 'pm7100');
  await openSection(page, 'Registers');
  const r1 = page.getByLabel('R1 register value', { exact: true }); // not SRR1
  await expect(r1).toBeVisible({ timeout: 15_000 });
  const core = await readReg(page, 'r1');
  await expect(r1).toHaveValue(core.toString(16).toUpperCase().padStart(8, '0'));
  await expect(page.getByLabel('D0 register value')).toHaveCount(0);
});

// Step Over runs a call to its return: a small program poked into RAM calls a
// subroutine that sets a register; one press stops on the instruction after
// the call with the register set, and no breakpoint is left behind.
const CALLS = [
  {
    arch: '68K', rom: PLUS_ROM, model: 'plus',
    // $2000: JSR $2010; NOP ... $2010: MOVEQ #42,D3; RTS
    pokes: { 0x2000: 0x4eb82010, 0x2004: 0x4e714e71, 0x2010: 0x762a4e75 },
    regs: { sr: 0x2700, a7: 0x4000, d3: 0, pc: 0x2000 },
    after: 0x2004, reg: 'd3',
  },
  {
    arch: 'PowerPC', rom: PDM_ROM, model: 'pm7100',
    // $2000: bl $2010; nop ... $2010: li r3,42; blr
    pokes: { 0x2000: 0x48000011, 0x2004: 0x60000000, 0x2010: 0x3860002a, 0x2014: 0x4e800020 },
    regs: { msr: 0, r1: 0x4000, r3: 0, pc: 0x2000 },
    after: 0x2004, reg: 'r3',
  },
];
for (const c of CALLS) {
  test(`Step Over runs over a ${c.arch} call`, async ({ page }) => {
    test.setTimeout(150_000);
    await bootPaused(page, c.rom, c.model);
    for (const [addr, value] of Object.entries(c.pokes))
      await gsCallInPage(page, 'machine.memory.poke.l', [Number(addr), value]);
    for (const [name, value] of Object.entries(c.regs)) await gsCallInPage(page, `machine.cpu.${name}`, [value]);
    expect(await readReg(page, 'pc')).toBe(0x2000);

    await page.getByRole('button', { name: 'Step Over' }).click();
    await expect.poll(() => readReg(page, 'pc'), { timeout: 15_000 }).toBe(c.after);
    await expect(page.locator('.gs-statusbar .sb-state .label')).toHaveText('Paused');
    expect(await readReg(page, c.reg)).toBe(42);
    await expect.poll(() => gsEvalInPage(page, 'machine.debug.breakpoints.count')).toBe(0);
  });
}

// The MMU section reads the core's machine.cpu.mmu on a PowerPC machine: the
// Translate tab shows the walk's steps, Map lists runs the core reports, a
// run's row walks its start, and Descriptors decodes page-table entries.
test('the MMU tabs read the live translation', async ({ page }) => {
  test.setTimeout(150_000);
  await bootPaused(page, PDM_ROM, 'pm7100');
  await openSection(page, 'MMU');
  const tab = (name: string) => page.locator('.tab', { hasText: name });

  // Translate: one row per step, and the head agrees with the core.
  await tab('Translate').click();
  await page.getByRole('button', { name: 'PC' }).click();
  const steps = page.locator('.steps .step');
  await expect(steps.first()).toBeVisible({ timeout: 15_000 });
  await expect(steps.first()).toContainText('SEGMENT'); // the 601 consults the segment register first
  const pc = await readReg(page, 'pc');
  const walk = (await gsEvalInPage(page, 'machine.cpu.mmu.walk', [pc])) as { phys: string; steps: unknown[] };
  await expect(steps).toHaveCount(walk.steps.length);
  // The head shows the physical address the core reports (a hex-flagged
  // field, which arrives as a "0x..." string).
  const phys = parseInt(walk.phys, 16).toString(16).toUpperCase().padStart(8, '0');
  await expect(page.locator('.trans-body .ok')).toContainText(`P:$${phys}`);

  // Map: as many rows as the core lists; a row click walks the run's start.
  await tab('Map').click();
  const runs = (await gsEvalInPage(page, 'machine.cpu.mmu.map', { limit: 512 })) as { start: string }[];
  const rows = page.locator('.map-row');
  await expect(rows).toHaveCount(runs.length, { timeout: 15_000 });
  await rows.first().click();
  await expect(tab('Translate')).toHaveAttribute('aria-selected', 'true');
  await expect(page.getByLabel('Logical address to translate')).toHaveValue(
    parseInt(runs[0].start, 16).toString(16).toUpperCase().padStart(8, '0'),
  );

  // Descriptors: decoded rows appear for the PC's walk.
  await tab('Descriptors').click();
  await expect(page.locator('.desc-row').first()).toBeVisible({ timeout: 15_000 });
});
