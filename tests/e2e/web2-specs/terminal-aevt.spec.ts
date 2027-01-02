// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// gs.aevt typed into the Terminal: the Finder of a running Mac answers, does
// what it is asked, and the Mac runs on.  A script that ran the machine for
// its reply (machine.scheduler.run) would leave the user's Mac stopped.

import * as path from 'node:path';
import { test, expect, type Page } from '../helpers/test';
import { gotoWeb2 } from '../helpers/web2-fs';
import { CONSOLE_OUTPUT, terminalRun } from '../helpers/terminal';
import { startMachine } from '../helpers/av';
import { DATA, ROMS } from '../helpers/paths';
import { gsCallInPage } from '../helpers/web2-eval';

const ROM = path.join(ROMS, 'iici-368cadfe.rom');
const HD = path.join(DATA, 'systems', 'system_7_5_0_77mb_mode32_24ac_linked.img');
// What the upload stores it as: a compact image
const HD_NAME = 'system_7_5_0_77mb_mode32_24ac_linked.dmg';

const output = (page: Page) => page.locator(CONSOLE_OUTPUT);
const running = (page: Page) => gsCallInPage(page, 'machine.scheduler.running');

test('gs.aevt asks a running Mac and leaves it running', async ({ page }) => {
  test.setTimeout(3 * 60 * 1000);
  await gotoWeb2(page);
  await startMachine(page, ROM, 'iici', { file: HD, name: HD_NAME });
  await page.locator('button.ptab[data-tab="terminal"]').click();
  await expect(page.locator('.console')).toBeVisible({ timeout: 15_000 });
  await expect
    .poll(async () => Number(await gsCallInPage(page, 'machine.scheduler.instr_count')), {
      timeout: 120_000,
    })
    .toBeGreaterThan(300_000_000);

  await terminalRun(page, 'f = gs.aevt.app("Finder")');
  await terminalRun(page, 'f.startup_disk.items.every.name:get()');
  await expect(output(page)).toContainText('["System Folder", "Apple Extras", "SimpleText"', {
    timeout: 20_000,
  });
  expect(await running(page)).toBe(true);

  // An error reads as what was asked and why not, without a stop either
  await terminalRun(page, 'f.disks["Nope"].name:get()');
  await expect(output(page)).toContainText('disks["Nope"].name: no such object (error -1728)', {
    timeout: 20_000,
  });

  await terminalRun(page, 'f.startup_disk.items["SimpleText"]:open()');
  await terminalRun(page, 'print("apps", f.processes.every.name:get())');
  await expect(output(page)).toContainText('apps [SimpleText]', { timeout: 20_000 });
  expect(await running(page)).toBe(true);

  // Paused, the Mac is run for the reply and is paused again after it
  await terminalRun(page, 'machine.scheduler.stop()');
  await expect.poll(() => running(page)).toBe(false);
  await terminalRun(page, 'print("disks", f.disks.count)');
  await expect(output(page)).toContainText('disks 1', { timeout: 20_000 });
  await expect.poll(() => running(page)).toBe(false);
});
