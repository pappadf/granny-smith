// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// A terminal line is a job -- a task the drain steps in time slices -- not
// a call the drain waits on: `machine.scheduler.run N` inside it waits for N, a
// script that computes forever leaves the machine running and Ctrl-C
// cancels it, and Ctrl-C with nothing to cancel stops only a run the
// terminal itself started.

import { test, expect, type Page } from '../helpers/test';
import { gotoWeb2 } from '../helpers/web2-fs';
import { focusTerminal, consoleLine, terminalRun as typeLine } from '../helpers/terminal';
import { bootSE30 } from '../helpers/machine';
import { gsCallInPage, gsEvalInPage } from '../helpers/web2-eval';

// Real pacing, not web2's default Faster: the bounded run must still be
// going half a second in, which a 20 M-instruction run only is at real-time
// speed.
test.use({ gsSpeed: 'paced' });

const terminalRun = (page: Page, line: string) => typeLine(page, line, { settleMs: 250 });

type Ev = { kind: string; event: string; data: Record<string, unknown> };
const coreEvents = (page: Page) =>
  page.evaluate(() => (window as unknown as { __gsCoreEvents?: Ev[] }).__gsCoreEvents ?? []);

const lastTermLine = consoleLine;

async function bootSE30AtPrompt(page: Page): Promise<void> {
  await bootSE30(page);
  await page.locator('button.ptab[data-tab="terminal"]').click();
  await expect.poll(() => lastTermLine(page), { timeout: 15_000 }).toMatch(/^gs se30>$/);
}

test('a terminal line waits for the run it starts, and Ctrl-C cancels a runaway script', async ({
  page,
}) => {
  test.setTimeout(5 * 60 * 1000);
  await gotoWeb2(page);
  await page.locator('button.ptab[data-tab="terminal"]').click();
  await expect(page.locator('.console')).toBeVisible({ timeout: 15_000 });
  await bootSE30AtPrompt(page);

  // --- machine.scheduler.run N as a line means "run N": the line's own result
  // (the prompt) arrives after the run stopped -- 20 M instructions is a
  // couple of seconds at 1x -- and the machine is then stopped.
  await terminalRun(page, 'machine.scheduler.stop');
  await expect.poll(() => lastTermLine(page), { timeout: 15_000 }).toMatch(/^gs se30 @[0-9A-F]{8}>$/);
  const before = (await coreEvents(page)).filter((e) => e.event === 'mode_ended').length;
  const startedBefore = (await coreEvents(page)).filter((e) => e.event === 'mode_started').length;
  await typeLine(page, 'machine.scheduler.run 20000000');
  // The mode opens; while it runs the line has not returned (no prompt).
  await expect
    .poll(async () => (await coreEvents(page)).filter((e) => e.event === 'mode_started').length, {
      timeout: 15_000,
    })
    .toBe(startedBefore + 1);
  const t0 = Date.now();
  await page.waitForTimeout(500);
  expect(await lastTermLine(page)).not.toMatch(/^gs se30( @[0-9A-F]{8})?>$/);
  await expect
    .poll(() => lastTermLine(page), { timeout: 60_000 })
    .toMatch(/^gs se30 @[0-9A-F]{8}>$/);
  expect(Date.now() - t0).toBeGreaterThan(1000);
  await terminalRun(page, 'print("after-run " .. tostring(machine.scheduler.running))');
  await expect(page.locator('.console-output')).toContainText('after-run false', { timeout: 15_000 });
  const ended = (await coreEvents(page)).filter((e) => e.event === 'mode_ended');
  expect(ended.length).toBe(before + 1);
  expect(ended[ended.length - 1].data.reason).toBe('budget');
  expect(ended[ended.length - 1].data.owner).toBe(2);

  // --- A runaway script on a running machine: the machine keeps running
  // (the script's task runs in time slices between frames), Ctrl-C cancels
  // the script within its next slice, and the prompt comes back.
  await terminalRun(page, 'machine.scheduler.run');
  await expect.poll(() => lastTermLine(page), { timeout: 15_000 }).toMatch(/^gs se30>$/);
  await terminalRun(page, 'n = 0');
  await typeLine(page, 'while true do n = n + 1 end');
  await page.waitForTimeout(1500);
  await page.keyboard.press('Control+C');
  await expect.poll(() => lastTermLine(page), { timeout: 15_000 }).toMatch(/^gs se30>$/);
  // The job was the foreground and took the Ctrl-C; the run it did not
  // start stays.
  await terminalRun(page, 'print("running " .. tostring(machine.scheduler.running))');
  await expect(page.locator('.console-output')).toContainText('running true', { timeout: 15_000 });

  // --- Ctrl-C with nothing to cancel stops the run the terminal started.
  await page.keyboard.press('Control+C');
  await expect.poll(() => lastTermLine(page), { timeout: 15_000 }).toMatch(/^gs se30 @[0-9A-F]{8}>$/);
  const stopped = (await coreEvents(page)).filter((e) => e.event === 'mode_ended');
  expect(stopped[stopped.length - 1].data.reason).toBe('stop_request');
  expect(stopped[stopped.length - 1].data.owner).toBe(2);

  // --- A run started elsewhere (the toolbar) is not the terminal's to stop.
  await page.getByRole('button', { name: 'Run', exact: true }).click();
  await expect.poll(() => lastTermLine(page), { timeout: 15_000 }).toMatch(/^gs se30>$/);
  await focusTerminal(page);
  await page.keyboard.press('Control+C');
  await expect(page.locator('.console-output')).toContainText('nothing to interrupt', { timeout: 15_000 });
  await terminalRun(page, 'print("still " .. tostring(machine.scheduler.running))');
  await expect(page.locator('.console-output')).toContainText('still true', { timeout: 15_000 });
});

// shell.run and shell.eval asked for by the page are jobs too: the request
// answers when the script has ended, each run in it having run its budget,
// so a script written for the headless emulator does the same here.
test('a script the page runs with shell.run waits for each run it starts', async ({ page }) => {
  test.setTimeout(5 * 60 * 1000);
  await gotoWeb2(page);
  await bootSE30(page);
  await gsCallInPage(page, 'machine.scheduler.stop');
  // A budget is armed as cycles at the CPI in force: with the governor kept
  // from slowing the guest on a busy host, each run is exactly N * cpi.
  await gsCallInPage(page, 'machine.scheduler.min_speed', [1]);
  const cycles = async () => Number(await gsCallInPage(page, 'machine.scheduler.cycles'));
  const BUDGET = 1_000_000;
  const RUN_CYCLES = BUDGET * Number(await gsCallInPage(page, 'machine.scheduler.cpi'));

  for (const method of ['shell.run', 'shell.eval', 'shell.lua']) {
    const before = await cycles();
    const answer = await gsCallInPage(page, method, [
      `for i = 1, 5 do machine.scheduler.run(${BUDGET}) end`,
    ]);
    // shell.run answers the prompt, the others nothing.
    if (method === 'shell.run') expect(answer).toMatch(/^gs se30/);
    else expect(answer).toBeNull();
    expect((await cycles()) - before, method).toBe(5 * RUN_CYCLES);
    expect(await gsCallInPage(page, 'machine.scheduler.running')).toBe(false);
  }

  // A script that fails is the request's error, once its first run is over.
  const before = await cycles();
  const failed = await gsEvalInPage(page, 'shell.run', [
    `machine.scheduler.run(${BUDGET}); error("on purpose")`,
  ]);
  expect(failed).toEqual({ error: 'command failed' });
  expect((await cycles()) - before).toBe(RUN_CYCLES);
});
