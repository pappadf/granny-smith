// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// web2 e2e: checkpoint save → reload → resume, driven entirely through the
// shipped UI. Replaces the browser-level coverage of the legacy
// tests/e2e/specs/state/ suite (the in-session save/load and log-determinism
// halves of that suite live in tests/integration/checkpoint*).
//
// What only a browser test can pin, and what this spec covers:
//   1. The per-machine checkpoint identity round-trip: machineId.ts mints an
//      id into localStorage, machine.register roots /opfs/checkpoints/<id>-
//      <created>/, and after a reload the SAME identity must be re-registered
//      so checkpoint.probe finds the previous session's state.checkpoint.
//   2. The resume prompt flow: maybeOfferBackgroundCheckpoint → the
//      CheckpointResumePrompt modal → Resume loads the checkpoint and the
//      machine comes back live; Start fresh clears it (and a second reload
//      must NOT re-prompt — checkpoint.clear really cleared).
//   3. The SE/30 profile: restoring after a
//      reload must recreate the machine from the checkpoint's own profile,
//      not a default-model fallback. A Plus-layout restore of SE/30 state
//      (68030, dual VIA, VRAM) corrupts or fails outright, so we assert the
//      restored machine identifies as se30 through the Terminal panel.
//
// Determinism note: we do NOT rely on the ~15 s tick-auto checkpoint or the
// beforeunload handler. The Checkpoints panel's "Create Checkpoint" button
// runs checkpoint.snapshot on the worker, which writes state.checkpoint
// (tmp+rename) before its toast appears — so the reload always finds a
// complete checkpoint, with no timing dependence.

import { test, expect, type Page } from '../helpers/test';
import * as path from 'node:path';
import { gotoWeb2, stageOpfsFile } from '../helpers/web2-fs';
import { gsCallInPage, gsEvalInPage } from '../helpers/web2-eval';
import { uploadRomViaWelcome } from '../helpers/upload';

const PLUS_ROM = path.resolve(__dirname, '../../data/roms/plus-v3-4d1f8172.rom');
const SE30_ROM = path.resolve(__dirname, '../../data/roms/iix-iicx-se30-97221136.rom');
const SE30_VROM = path.resolve(__dirname, '../../data/roms/builtin-se30-video-4f71ff1a.vrom');
const SYSTEM_605 = path.resolve(__dirname, '../../data/systems/System_6_0_5.dsk');
const SYSTEM_OTHER = path.resolve(__dirname, '../../data/systems/System_6_0_3.dsk');

// Open the New Machine dialog, pick a model, and start it.
async function startMachine(page: Page, modelId: string): Promise<void> {
  await page.getByRole('button', { name: 'New Machine...' }).click();
  const model = page.locator('#cfg-model');
  await expect(model.locator(`option[value="${modelId}"]`)).toHaveCount(1, { timeout: 30_000 });
  await model.selectOption(modelId);
  const start = page.getByRole('button', { name: 'Start', exact: true });
  await expect(start).toBeEnabled();
  await start.click();
  await expect(page.locator('.toast .msg').filter({ hasText: 'Machine started' })).toBeVisible({
    timeout: 60_000,
  });
  await expect(page.locator('.welcome-layer')).toHaveCount(0);
  await expect(statusLabel(page)).toHaveText('Running');
}

function statusLabel(page: Page) {
  return page.locator('.gs-statusbar .sb-state .label');
}

// Save a checkpoint through the Checkpoints panel's header button. It
// refreshes the machine's own (autosave) checkpoint -- a
// gsEval('checkpoint.snapshot') that completes before the toast shows, so
// state.checkpoint is durably in OPFS when this returns -- and keeps a
// named, self-contained copy beside it.
async function createCheckpoint(page: Page): Promise<void> {
  const checkpointsTab = page.locator('button.ptab[data-tab="checkpoints"]');
  await checkpointsTab.click();
  await page.getByRole('button', { name: 'Create Checkpoint' }).click();
  await expect(page.locator('.toast .msg').filter({ hasText: /Checkpoint '.*' created/ })).toBeVisible(
    { timeout: 30_000 },
  );
  // The view rescans OPFS after the snapshot — the machine's autosave row
  // and the created checkpoint must both be listed (pins CheckpointsView
  // against real OPFS, not the mock).  A slow save on a loaded runner can
  // trip the page's 3 s stall detector, which switches the panel to the
  // Terminal for its diagnostics; reopen the Checkpoints tab before each
  // count so that switch doesn't hide the rows.
  const rows = page.locator('.checkpoints-view .tbody .tr');
  await expect(async () => {
    await checkpointsTab.click();
    await expect(rows).toHaveCount(2, { timeout: 2_000 });
  }).toPass({ timeout: 20_000 });
  await expect(rows.filter({ hasText: /^\s*Autosave/ })).toHaveCount(1);
}

// Reload the app and wait for the module bridge to come back.
async function reloadWeb2(page: Page): Promise<void> {
  await page.reload();
  await page.waitForFunction(() => (window as { __gsReady?: boolean }).__gsReady === true, undefined, {
    timeout: 60_000,
  });
}

const resumeModal = (page: Page) =>
  page.locator('.modal, [role="dialog"]').filter({ hasText: 'Continue from saved checkpoint?' });

test('tick-auto checkpoint: status-bar CP glyph updates, terminal stays silent', async ({
  page,
}) => {
  // The ~15 s tick-auto cadence is the one timing dependence here; the
  // 60 s tooltip poll leaves generous RAF-jitter margin.
  test.setTimeout(180_000);
  await gotoWeb2(page);
  await uploadRomViaWelcome(page, PLUS_ROM);
  await startMachine(page, 'plus');

  // Terminal open from the start so any stray "Checkpoint saved" print
  // would be captured.
  await page.locator('button.ptab[data-tab="terminal"]').click();
  await expect(page.locator('.console')).toBeVisible({ timeout: 15_000 });

  // The CP glyph is present with its idle tooltip before the first save.
  const cp = page.locator('.gs-statusbar .sb-drive', { hasText: 'CP' });
  await expect(cp).toBeVisible({ timeout: 15_000 });
  await expect(cp).toHaveAttribute('title', /none yet this session/);

  // After the first background save the tooltip carries time + duration.
  await expect(cp).toHaveAttribute('title', /Last background checkpoint .+\(\d+(\.\d+)? ms\)/, {
    timeout: 60_000,
  });

  // ...and the old terminal spam is gone.
  const text = await page.locator('.console-output').innerText();
  expect(text).not.toContain('Checkpoint saved');
});

test.describe('checkpoint save → reload → resume', () => {
  test('Plus: checkpoint survives a reload and Resume brings the machine back live', async ({
    page,
  }) => {
    test.setTimeout(180_000);
    await gotoWeb2(page);
    await uploadRomViaWelcome(page, PLUS_ROM);
    await startMachine(page, 'plus');

    // Let the ROM run a little so there is real machine state to capture.
    await page.waitForTimeout(2_000);
    await createCheckpoint(page);

    await reloadWeb2(page);

    // The same localStorage machine identity re-registers, checkpoint.probe
    // finds state.checkpoint, and the resume prompt appears.
    await expect(resumeModal(page)).toBeVisible({ timeout: 30_000 });
    await page.getByRole('button', { name: 'Resume' }).click();

    // Snapshot captured a running machine → the restore auto-resumes.
    await expect(
      page.locator('.toast .msg').filter({ hasText: 'Resumed from saved checkpoint' }),
    ).toBeVisible({ timeout: 60_000 });
    await expect(page.locator('.welcome-layer')).toHaveCount(0);
    await expect(statusLabel(page)).toHaveText('Running', { timeout: 15_000 });
  });

  test('a floppy attached at the checkpoint is the same image after a reload', async ({ page }) => {
    // A checkpoint records each image's source key (its file, size and time
    // stamp) and a restore refuses a base that is no longer the same bytes.
    // OPFS files must keep their identity across a reload for that to hold.
    test.setTimeout(180_000);
    await gotoWeb2(page);
    await stageOpfsFile(page, '/opfs/images/fd/System_6_0_5.dsk', SYSTEM_605);
    await uploadRomViaWelcome(page, PLUS_ROM);
    await startMachine(page, 'plus');
    await gsCallInPage(page, 'machine.floppy.drive[0].insert', {
      path: '/opfs/images/fd/System_6_0_5.dsk',
      writable: true,
    });
    expect(await gsEvalInPage(page, 'machine.floppy.drive[0].image.source')).toBe('/opfs/images/fd/System_6_0_5.dsk');
    await page.waitForTimeout(2_000);
    await createCheckpoint(page);

    await reloadWeb2(page);
    await expect(resumeModal(page)).toBeVisible({ timeout: 30_000 });
    await page.getByRole('button', { name: 'Resume' }).click();
    await expect(
      page.locator('.toast .msg').filter({ hasText: 'Resumed from saved checkpoint' }),
    ).toBeVisible({ timeout: 60_000 });
    await expect(statusLabel(page)).toHaveText('Running', { timeout: 15_000 });
    expect(await gsEvalInPage(page, 'machine.floppy.drive[0].image.source')).toBe('/opfs/images/fd/System_6_0_5.dsk');
  });

  test('an ejected floppy outlives its file, and another disk under its name is not mixed with it', async ({
    page,
  }) => {
    // The guest's writes to an ejected floppy are kept with the machine; its
    // file in Images is the user's again.
    test.setTimeout(240_000);
    const FLOPPY = '/opfs/images/fd/System_6_0_5.dsk';
    const OTHER = '/opfs/images/fd/other.dsk';
    const ejected = async () =>
      ((await gsEvalInPage(page, 'machine.ejected')) as { source: string }[]).map((e) => e.source);
    const resume = async () => {
      await reloadWeb2(page);
      await expect(resumeModal(page)).toBeVisible({ timeout: 30_000 });
      await page.getByRole('button', { name: 'Resume' }).click();
      await expect(
        page.locator('.toast .msg').filter({ hasText: 'Resumed from saved checkpoint' }),
      ).toBeVisible({ timeout: 60_000 });
    };
    await gotoWeb2(page);
    await stageOpfsFile(page, FLOPPY, SYSTEM_605);
    await stageOpfsFile(page, OTHER, SYSTEM_OTHER);
    await uploadRomViaWelcome(page, PLUS_ROM);
    await startMachine(page, 'plus');
    await gsCallInPage(page, 'machine.floppy.drive[0].insert', { path: FLOPPY, writable: true });
    // Once the Finder is up, Command-E writes the floppy and ejects it; a
    // press before that does nothing.
    await expect(async () => {
      await gsCallInPage(page, 'machine.input.keyboard.down', ['Command']);
      await page.waitForTimeout(200);
      await gsCallInPage(page, 'machine.input.keyboard.press', ['e']);
      await page.waitForTimeout(200);
      await gsCallInPage(page, 'machine.input.keyboard.up', ['Command']);
      await page.waitForTimeout(2_000);
      expect(await gsEvalInPage(page, 'machine.floppy.drive[0].present')).toBe(false);
    }).toPass({ timeout: 90_000 });
    expect(await ejected()).toEqual([FLOPPY]);
    await createCheckpoint(page);

    // With the file still there the disk stays listed
    await resume();
    expect(await ejected()).toEqual([FLOPPY]);

    // The file goes: Resume and the saves work, and the disk is still there
    await gsCallInPage(page, 'files.rm', [FLOPPY]);
    await resume();
    expect(await gsEvalInPage(page, 'checkpoint.snapshot', ['after'])).toBe(true);
    expect(await ejected()).toEqual([FLOPPY]);

    // Another disk of the same size under its name opens as it is (in the
    // browser a file's key is its path and size alone); the Mac stands still,
    // so it writes nothing to either
    await gsCallInPage(page, 'machine.scheduler.stop');
    await gsCallInPage(page, 'files.mv', [OTHER, FLOPPY]);
    await gsCallInPage(page, 'machine.floppy.drive[0].insert', { path: FLOPPY, writable: true });
    await gsCallInPage(page, 'machine.floppy.drive[0].image.export', ['/opfs/upload/out.img']);
    expect(await gsEvalInPage(page, 'files.path_compare', ['/opfs/upload/out.img', FLOPPY])).toBe(-1);
    expect(await ejected()).toEqual([FLOPPY]);
  });

  test('Start fresh discards the checkpoint and a second reload does not re-prompt', async ({
    page,
  }) => {
    test.setTimeout(180_000);
    await gotoWeb2(page);
    await uploadRomViaWelcome(page, PLUS_ROM);
    await startMachine(page, 'plus');
    await page.waitForTimeout(2_000);
    await createCheckpoint(page);

    await reloadWeb2(page);
    await expect(resumeModal(page)).toBeVisible({ timeout: 30_000 });
    await page.getByRole('button', { name: 'Start fresh' }).click();
    await expect(
      page.locator('.toast .msg').filter({ hasText: 'Starting fresh (checkpoint discarded)' }),
    ).toBeVisible({ timeout: 30_000 });
    // Cold-boot path: the Welcome layer is back.
    await expect(page.locator('.welcome-layer')).toHaveCount(1);

    // checkpoint.clear must have actually removed state.checkpoint: a second
    // reload boots straight to Welcome with no prompt.
    await reloadWeb2(page);
    await expect(page.locator('.welcome-layer')).toHaveCount(1, { timeout: 30_000 });
    await expect(resumeModal(page)).toHaveCount(0);
  });

  // Shut down tears the machine down and discards its autosave: no machine
  // is left, and a reload does not offer to resume it.
  test('Shut down leaves no machine and a reload does not offer Resume', async ({ page }) => {
    test.setTimeout(180_000);
    await gotoWeb2(page);
    await uploadRomViaWelcome(page, PLUS_ROM);
    await startMachine(page, 'plus');
    await page.waitForTimeout(2_000);
    await createCheckpoint(page);

    await page.getByRole('button', { name: 'Shut down' }).click();
    await page.getByRole('dialog').getByRole('button', { name: 'Shut Down' }).click();
    await expect(page.locator('.toast .msg').filter({ hasText: 'Machine shut down' })).toBeVisible({
      timeout: 30_000,
    });
    await expect(page.locator('.welcome-layer')).toHaveCount(1);
    expect(await gsEvalInPage(page, 'machine.created')).toBe(false);
    // The Checkpoints tab drops the autosave row; the created one stays.
    await expect(page.locator('.checkpoints-view .tbody .tr')).toHaveCount(1, { timeout: 10_000 });
    await expect(
      page.locator('.checkpoints-view .tbody .tr').filter({ hasText: /^\s*Autosave/ }),
    ).toHaveCount(0);

    await reloadWeb2(page);
    await expect(page.locator('.welcome-layer')).toHaveCount(1, { timeout: 30_000 });
    await expect(resumeModal(page)).toHaveCount(0);
  });

  test('SE/30: restore after reload keeps the SE/30 profile (regression: Plus fallback)', async ({
    page,
  }) => {
    test.setTimeout(240_000);
    await gotoWeb2(page);

    // The SE/30's onboard video card requires a vROM; stage it before the ROM
    // upload so the config slide's re-scan identifies both in one pass.
    await stageOpfsFile(page, '/opfs/images/vrom/builtin-se30-video-4f71ff1a.vrom', SE30_VROM);
    await uploadRomViaWelcome(page, SE30_ROM);
    await startMachine(page, 'se30');

    await page.waitForTimeout(2_000);
    await createCheckpoint(page);

    await reloadWeb2(page);
    await expect(resumeModal(page)).toBeVisible({ timeout: 30_000 });
    await page.getByRole('button', { name: 'Resume' }).click();
    await expect(
      page.locator('.toast .msg').filter({ hasText: 'Resumed from saved checkpoint' }),
    ).toBeVisible({ timeout: 60_000 });
    await expect(statusLabel(page)).toHaveText('Running', { timeout: 15_000 });

    // The restored machine must identify as an SE/30 — system_checkpoint_load()
    // falling back to the default (Plus) profile is the historical failure
    // this pins (legacy state test 10).
    expect(await gsEvalInPage(page, 'machine.id')).toBe('se30');
  });
});
