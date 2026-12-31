// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// web2 e2e: Display drag-and-drop semantics — ROM auto-boot, floppy
// auto-mount, archive extraction, checkpoint restore, unknown-file
// rejection. Replaces the legacy tests/e2e/specs/drag-drop/ suite (retired
// with the legacy UI); DropOverlay.test.ts covers the overlay state machine
// at component level, but nothing else exercised the real
// processDataTransfer → acceptFiles pipeline against the live worker.
//
// Only the drag GESTURE is synthetic (Playwright/CDP cannot drive native
// HTML5 drag-and-drop) — the DataTransfer carries a real File and the
// document-level DropOverlay handlers, bus/upload staging, C-side probes,
// persist and mount all run for real. Same concession as
// helpers/web2-fs.ts:treeDrag.

import { test, expect, type Page } from '../helpers/test';
import * as fs from 'node:fs';
import * as path from 'node:path';
import { gotoWeb2 } from '../helpers/web2-fs';
import { terminalRun, terminalEcho } from '../helpers/terminal';
import { gsEvalInPage, scratchFiles } from '../helpers/web2-eval';
import { DATA } from '../helpers/paths';

const PLUS_ROM = path.join(DATA, 'roms', 'plus-v3-4d1f8172.rom');
const SYSTEM_FD = path.join(DATA, 'systems', 'System_6_0_5.dsk');
// A StuffIt archive in BinHex holding one 400K Disk Copy 4.2 image (with
// tag data), "MacTest Disk.image".
const ARCHIVE = path.join(DATA, 'apps', 'MacTest_Disk.image_.sit_.hqx');

// Dispatch dragenter/dragover/drop onto the Display area with a real File in
// the DataTransfer. Coordinates target the display's centre so the state
// machine routes Active → Display (isOverDisplay) rather than FsTree.
async function dropOnDisplay(page: Page, fileName: string, hostFile: string | Uint8Array) {
  await dropFilesOnDisplay(page, [[fileName, hostFile]]);
}

// The same, with several files in one drop.
async function dropFilesOnDisplay(page: Page, dropped: Array<[string, string | Uint8Array]>) {
  const files = dropped.map(([name, hostFile]) => ({
    name,
    data: Buffer.from(typeof hostFile === 'string' ? fs.readFileSync(hostFile) : hostFile).toString(
      'base64',
    ),
  }));
  await page.evaluate(
    (files: Array<{ name: string; data: string }>) => {
      const el = document.querySelector('.gs-display-content, .screen-view');
      if (!el) throw new Error('display area not found');
      const r = el.getBoundingClientRect();
      const cx = r.x + r.width / 2;
      const cy = r.y + r.height / 2;
      const dt = new DataTransfer();
      for (const { name, data } of files) {
        const bin = atob(data);
        const buf = new Uint8Array(bin.length);
        for (let i = 0; i < bin.length; i++) buf[i] = bin.charCodeAt(i);
        dt.items.add(new File([buf], name, { type: 'application/octet-stream' }));
      }
      const fire = (type: string) =>
        el.dispatchEvent(
          new DragEvent(type, {
            bubbles: true,
            cancelable: true,
            dataTransfer: dt,
            clientX: cx,
            clientY: cy,
          }),
        );
      fire('dragenter');
      fire('dragover');
      fire('drop');
    },
    files,
  );
}

function toast(page: Page, text: string | RegExp) {
  return page.locator('.toast .msg').filter({ hasText: text });
}

// Read machine.cpu.instr_count through the terminal with a unique key.
async function readInstr(page: Page): Promise<number | null> {
  const m = await terminalEcho(page, '${machine.cpu.instr_count}', '(\\d+)');
  return m ? Number(m[1]) : null;
}

test('drop workflow: ROM auto-boots, floppy auto-mounts, unknown file warns', async ({
  page,
}) => {
  test.setTimeout(240_000);
  await gotoWeb2(page);

  // 1. ROM onto the Welcome display → default machine boots straight away.
  await dropOnDisplay(page, 'plus-v3-4d1f8172.rom', PLUS_ROM);
  await expect(toast(page, 'Started the Macintosh Plus from the loaded ROM')).toBeVisible({ timeout: 60_000 });
  await expect(page.locator('.welcome-layer')).toHaveCount(0);
  await expect(page.locator('.gs-statusbar .sb-state .label')).toHaveText('Running');

  // 2. Floppy image → persisted and auto-inserted into the first empty drive.
  await dropOnDisplay(page, 'System_6_0_5.dsk', SYSTEM_FD);
  await expect(toast(page, 'Inserted into floppy drive 1')).toBeVisible({ timeout: 60_000 });

  // 3. A non-media file → rejected with the classifier warning, not mounted.
  //    (Archive drop-extraction is covered by the peeler integration test and
  //    the web2 filesystem-tab Unpack e2e; auto-mounting an extracted image
  //    into the 2nd drive races the still-booting first floppy, so it isn't
  //    re-tested here.)
  await dropOnDisplay(page, 'readme.txt', new Uint8Array(Buffer.from('just some notes\n')));
  await expect(toast(page, /doesn't look like a ROM, floppy, HD, CD, or archive/)).toBeVisible({
    timeout: 30_000,
  });
});

// An archive dropped on the display: its members are probed in place, through
// the archive's VFS path, and only the medium found is stored -- copied out
// of the archive into the floppy store and inserted.  Nothing is unpacked.
test('drop an archive: the floppy inside is stored and inserted, nothing unpacked', async ({
  page,
}) => {
  test.setTimeout(240_000);
  await gotoWeb2(page);
  await dropOnDisplay(page, 'plus-v3-4d1f8172.rom', PLUS_ROM);
  await expect(toast(page, 'Started the Macintosh Plus from the loaded ROM')).toBeVisible({ timeout: 60_000 });

  await dropOnDisplay(page, 'MacTest_Disk.image.sit.hqx', ARCHIVE);
  await expect(toast(page, 'MacTest Disk.image added')).toBeVisible({ timeout: 60_000 });
  await expect(toast(page, 'Inserted into floppy drive 1')).toBeVisible({ timeout: 60_000 });
  expect(await gsEvalInPage(page, 'files.path_size', ['/opfs/images/fd/MacTest Disk.image'])).toBe(
    419284,
  );
  // Without the AppleDouble sidecar the copy out of the archive writes.
  expect(await gsEvalInPage(page, 'files.path_exists', ['/opfs/images/fd/._MacTest Disk.image'])).toBe(
    false,
  );
  expect(await scratchFiles(page)).toEqual([]);
});

// Several files in one drop: each runs the single-file flow on its own and
// the drop ends with one summary.  The ROM -- the drop's only one -- boots a
// machine and the first floppy goes into its empty drive; the text file is
// rejected with its reason; nothing is left in the scratch area.
test('drop several files: each is stored or rejected, with one summary', async ({ page }) => {
  test.setTimeout(240_000);
  await gotoWeb2(page);
  await dropFilesOnDisplay(page, [
    ['plus-v3-4d1f8172.rom', PLUS_ROM],
    ['System_6_0_5.dsk', SYSTEM_FD],
    ['System_6_0_3.dsk', path.join(DATA, 'systems', 'System_6_0_3.dsk')],
    ['notes.txt', new Uint8Array(Buffer.from('just some notes\n'))],
  ]);
  await expect(
    toast(
      page,
      "3 stored (1 ROM, 2 floppies), 1 rejected: 'notes.txt' doesn't look like a ROM, floppy, HD, CD, or archive",
    ),
  ).toBeVisible({ timeout: 60_000 });
  await expect(toast(page, 'Started the Macintosh Plus from the loaded ROM')).toBeVisible({ timeout: 60_000 });
  await expect(toast(page, 'Inserted into floppy drive 1')).toBeVisible({ timeout: 60_000 });

  const fd = (await gsEvalInPage(page, 'files.list', ['/opfs/images/fd'])) as { name: string }[];
  expect(fd.map((e) => e.name).filter((n) => n.endsWith('.dsk')).sort()).toEqual([
    'System_6_0_3.dsk',
    'System_6_0_5.dsk',
  ]);
  expect(await scratchFiles(page)).toEqual([]);
});

// Boot a Plus from a dropped ROM, pause it, save a checkpoint through the
// Checkpoints panel and read the checkpoint file's bytes back out of OPFS.
// Returns them with the paused instruction count they restore to.
async function captureCheckpoint(page: Page): Promise<{ bytes: Uint8Array; savedInstr: number }> {
  // Boot a machine via ROM drop, then pause it so the snapshot captures a
  // deterministic instruction count (a paused snapshot restores paused).
  await dropOnDisplay(page, 'plus-v3-4d1f8172.rom', PLUS_ROM);
  await expect(toast(page, 'Started the Macintosh Plus from the loaded ROM')).toBeVisible({ timeout: 60_000 });

  await page.locator('button.ptab[data-tab="terminal"]').click();
  await expect(page.locator('.console')).toBeVisible({ timeout: 15_000 });
  await terminalRun(page, 'machine.scheduler.stop');
  await page.waitForTimeout(500);
  const savedInstr = await readInstr(page);
  expect(savedInstr).not.toBeNull();

  // Save through the Checkpoints panel (checkpoint.snapshot completes
  // before its toast), then pull the state.checkpoint bytes back out of
  // OPFS — the shipped Download action is not implemented yet, and the
  // bytes are only a fixture for the drop below.
  await page.locator('button.ptab[data-tab="checkpoints"]').click();
  await page.getByRole('button', { name: 'Create Checkpoint' }).click();
  await expect(toast(page, /Checkpoint '.*' created/)).toBeVisible({ timeout: 30_000 });
  // Return the checkpoint as base64, not a number[] — a full-RAM snapshot
  // as a per-byte JS Array is ~8× bloat and OOMs the renderer in a
  // memory-constrained container.
  const ckptB64 = await page.evaluate(async () => {
    const root = await navigator.storage.getDirectory();
    const dir = await root.getDirectoryHandle('checkpoints');
    for await (const [, machineDir] of dir as unknown as AsyncIterable<
      [string, FileSystemDirectoryHandle]
    >) {
      if (machineDir.kind !== 'directory') continue;
      try {
        const fh = await machineDir.getFileHandle('state.checkpoint');
        const f = await fh.getFile();
        const buf = new Uint8Array(await f.arrayBuffer());
        let s = '';
        for (let i = 0; i < buf.length; i++) s += String.fromCharCode(buf[i]);
        return btoa(s);
      } catch {
        /* not this dir */
      }
    }
    return null;
  });
  expect(ckptB64).not.toBeNull();
  const bytes = new Uint8Array(Buffer.from(ckptB64 as string, 'base64'));
  // The drop handler detects checkpoints by this signature.
  expect(String.fromCharCode(...bytes.slice(0, 7))).toBe('GSCHKPT');

  return { bytes, savedInstr: savedInstr as number };
}

test('checkpoint drop restores the saved machine state', async ({ page }) => {
  test.setTimeout(240_000);
  await gotoWeb2(page);

  const { bytes, savedInstr } = await captureCheckpoint(page);

  // Advance the machine past the saved state via the toolbar Run button
  // (resume free-run), let it run briefly, then stop and read — reading
  // instr_count through the terminal is only reliable against the stable
  // stopped prompt (the running disassembly prompt redraws the input line).
  await page.getByRole('button', { name: 'Run', exact: true }).click();
  await expect(page.locator('.gs-statusbar .sb-state .label')).toHaveText('Running', {
    timeout: 15_000,
  });
  await page.waitForTimeout(2_000);
  await page.locator('button.ptab[data-tab="terminal"]').click();
  await terminalRun(page, 'machine.scheduler.stop');
  await page.waitForTimeout(500);
  const advancedInstr = await readInstr(page);
  expect(advancedInstr, 'machine should have advanced past the saved state').toBeGreaterThan(
    savedInstr as number,
  );

  // Drop the checkpoint file — the signature short-circuit must restore, not
  // upload-classify.  A machine is on, so the page asks first.
  await dropOnDisplay(page, 'state.checkpoint', bytes);
  const ask = page.locator('.modal, [role="dialog"]').filter({ hasText: 'Load Checkpoint' });
  await expect(ask).toBeVisible({ timeout: 15_000 });
  await ask.getByRole('button', { name: 'Load', exact: true }).click();
  await expect(toast(page, /Checkpoint loaded/)).toBeVisible({ timeout: 60_000 });
  // Restored to the paused snapshot: the instruction counter is back to
  // exactly the saved value.
  await expect
    .poll(async () => await readInstr(page), { timeout: 30_000, intervals: [1_000] })
    .toBe(savedInstr);
});

// Welcome's "Open Checkpoint...": the same checkpoint, picked from disk on a
// fresh page, restores the machine it came from.
test('Open Checkpoint on the Welcome page restores a saved state', async ({ page }) => {
  test.setTimeout(240_000);
  await gotoWeb2(page);
  const { bytes, savedInstr } = await captureCheckpoint(page);

  // A fresh page: no machine, the Welcome view up.  The store's own
  // checkpoint offers a resume first -- decline it, so the restore below is
  // the picked file's doing.
  await page.reload();
  const resume = page
    .locator('.modal, [role="dialog"]')
    .filter({ hasText: 'Continue from saved checkpoint?' });
  await expect(resume).toBeVisible({ timeout: 60_000 });
  await page.getByRole('button', { name: 'Start fresh' }).click();
  await expect(resume).toHaveCount(0);

  const [chooser] = await Promise.all([
    page.waitForEvent('filechooser'),
    page.getByRole('button', { name: 'Open Checkpoint...' }).click(),
  ]);
  await chooser.setFiles({
    name: 'saved-state.bin',
    mimeType: 'application/octet-stream',
    buffer: Buffer.from(bytes),
  });
  await expect(toast(page, /Checkpoint loaded/)).toBeVisible({ timeout: 60_000 });
  await expect
    .poll(async () => await readInstr(page), { timeout: 30_000, intervals: [1_000] })
    .toBe(savedInstr);
  // The page shows the restored machine, not Welcome.
  await expect(page.locator('.welcome-layer')).toHaveCount(0);
});

// Save State of a machine with a disk, re-opened with Open Checkpoint: the
// consolidated checkpoint carries every disk block inline, and restoring
// them took longer than the page's 3 s stall watchdog, which declared the
// healthy core dead ("The emulator stopped").  The block I/O now
// proves the core alive.
test('Save State with a floppy re-opens through Open Checkpoint', async ({ page }) => {
  test.setTimeout(300_000);
  await gotoWeb2(page);
  await dropOnDisplay(page, 'plus-v3-4d1f8172.rom', PLUS_ROM);
  await expect(toast(page, 'Started the Macintosh Plus from the loaded ROM')).toBeVisible({ timeout: 60_000 });
  await dropOnDisplay(page, 'System_6_0_5.dsk', SYSTEM_FD);
  await expect(toast(page, 'Inserted into floppy drive 1')).toBeVisible({ timeout: 60_000 });
  await page.waitForTimeout(5_000);

  const [download] = await Promise.all([
    page.waitForEvent('download', { timeout: 120_000 }),
    page.getByRole('button', { name: 'Save State' }).click(),
  ]);
  const saved = await download.path();
  expect(saved).toBeTruthy();
  const bytes = fs.readFileSync(saved as string);
  expect(bytes.subarray(0, 7).toString('latin1')).toBe('GSCHKPT');

  // A fresh page; decline the resume offer if the store has a checkpoint.
  // The offer comes up only after the page's own checkpoint.probe returns,
  // which can be after the Welcome view is up: ask the same probe, and when
  // it finds a checkpoint wait for the offer instead of racing it.
  await page.reload();
  const openCheckpoint = page.getByRole('button', { name: 'Open Checkpoint...' });
  await expect(openCheckpoint).toBeVisible({ timeout: 60_000 });
  await page.waitForFunction(() => '__gsEvalForTests' in window, undefined, { timeout: 60_000 });
  if ((await gsEvalInPage(page, 'checkpoint.probe')) === true) {
    const resume = page
      .locator('.modal, [role="dialog"]')
      .filter({ hasText: 'Continue from saved checkpoint?' });
    await expect(resume).toBeVisible({ timeout: 60_000 });
    await page.getByRole('button', { name: 'Start fresh' }).click();
    await expect(resume).toHaveCount(0);
  }

  const [chooser] = await Promise.all([page.waitForEvent('filechooser'), openCheckpoint.click()]);
  await chooser.setFiles({ name: 'saved-state.bin', mimeType: 'application/octet-stream', buffer: bytes });
  await expect(toast(page, /Checkpoint loaded/)).toBeVisible({ timeout: 120_000 });
  await expect(page.getByText('The emulator stopped')).toHaveCount(0);
  await expect.poll(() => gsEvalInPage(page, 'machine.id'), { timeout: 30_000 }).toBe('plus');
});
