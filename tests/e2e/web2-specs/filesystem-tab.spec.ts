// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// End-to-end coverage of the web2 Filesystem tab — every operation this branch
// added — exercised as a real user would. No emulated machine is booted: the
// Filesystem tab, the object-model shell and OPFS are all live at module-ready.
//
// Everything is driven through the real UI (tab switch, twistie expands,
// shift/ctrl selection clicks, context menu, rename + confirm dialogs, host
// downloads). The only synthetic step is the drag *gesture* (treeDrag /
// dropFileOnRow) — Playwright/CDP cannot drive native HTML5 drag-and-drop — but
// the handlers, bus/fsOps, the worker and OPFS it triggers are all real.

import { test, expect, type Download } from '../helpers/test';
import * as path from 'node:path';
import {
  gotoWeb2,
  stageOpfsFile,
  stageOpfsText,
  mkdirOpfs,
  openFilesystemTab,
  row,
  expand,
  collapse,
  treeDrag,
  dropFileOnRow,
} from '../helpers/web2-fs';
import { terminalRun } from '../helpers/terminal';
import { gsEvalInPage } from '../helpers/web2-eval';

const IMAGE_HOST = path.resolve(__dirname, '../../data/systems/System_6_0_5.dsk');
const ARCHIVE_HOST = path.resolve(__dirname, '../../data/apps/MacTest_Disk.image_.sit_.hqx');
const PLUS_ROM_HOST = path.resolve(__dirname, '../../data/roms/plus-v3-4d1f8172.rom');
// The 400K Disk Copy 4.2 image inside ARCHIVE_HOST (a StuffIt archive in
// BinHex), tag data included.
const ARCHIVE_MEMBER = 'MacTest Disk.image';
const IMAGE = 'System_6_0_5.dsk';
const FD = `/opfs/images/fd/${IMAGE}`;
const UPLOAD = '/opfs/upload';

// Real files at the HFS root of System_6_0_5.dsk. "System Folder" is the lone
// directory; the rest are files with data forks. The view sorts directories
// first then files alpha, so the file run is: Apple HD SC Setup, Desktop,
// Installer, Installer Script, Read Me, TeachText.
const FILE_A = 'TeachText';
const FILE_B = 'Read Me';

// Descend /opfs → images → fd → the image. A floppy has no partition map, so
// the view collapses its synthetic single partition and the HFS root entries
// appear directly under the image node. (/opfs is expanded by default.)
async function descendIntoImage(page: import('@playwright/test').Page): Promise<void> {
  await expand(page, 'images', 'fd');
  await expand(page, 'fd', IMAGE);
  await expand(page, IMAGE, FILE_A);
}

test.beforeEach(async ({ page }) => {
  await gotoWeb2(page);
});

test('descend image, ctrl-multi-select, copy out, delete, copy again', async ({ page }) => {
  await stageOpfsFile(page, FD, IMAGE_HOST);
  await openFilesystemTab(page);
  await descendIntoImage(page);
  await expect(row(page, 'System Folder')).toBeVisible();

  // The Size and Date modified columns: the image's own size from OPFS, and
  // a file inside it with both forks' size (data 4.4 KB + resource 352 B,
  // each in the hover text) and HFS (1904-epoch) date.
  await expect(row(page, IMAGE).locator('.tree-col-0')).toHaveText('800 KB');
  await expect(row(page, FILE_B).locator('.tree-col-0')).toHaveText('4.8 KB');
  await expect(row(page, FILE_B).locator('.tree-col-0')).toHaveAttribute('title', 'data fork 4.4 KB, resource fork 352 B');
  await expect(row(page, FILE_B).locator('.tree-col-1')).toHaveText(/^19\d\d-\d\d-\d\d \d\d:\d\d$/);
  await expect(row(page, 'System Folder').locator('.tree-col-0')).toHaveText('');

  // Multi-select two files inside the (read-only) image with ctrl-click.
  await row(page, FILE_A).click();
  await row(page, FILE_B).click({ modifiers: ['ControlOrMeta'] });

  // Copy them out of the image into fd (the OPFS folder holding it).
  await treeDrag(page, row(page, FILE_A), row(page, 'fd'));
  await expect(page.locator('.toast .msg').filter({ hasText: 'Copied 2 items' })).toBeVisible();
  await expect(row(page, FILE_A)).toHaveCount(2); // inside the image + the copy under fd
  await expect(row(page, FILE_B)).toHaveCount(2);

  // Collapse the image so only the copies (direct children of fd) remain.
  await collapse(page, IMAGE);
  await expect(row(page, FILE_A)).toHaveCount(1);
  await expect(row(page, FILE_B)).toHaveCount(1);

  // Delete the two copies via the context menu + styled confirm dialog.
  await row(page, FILE_A).click();
  await row(page, FILE_B).click({ modifiers: ['ControlOrMeta'] });
  await row(page, FILE_A).click({ button: 'right' });
  await page.locator('.context-menu .item').filter({ hasText: 'Delete 2 items' }).click();
  await page.locator('.btn.danger').filter({ hasText: 'Delete' }).click();
  await expect(page.locator('.toast .msg').filter({ hasText: 'Deleted 2 items' })).toBeVisible();
  await expect(row(page, FILE_A)).toHaveCount(0);
  await expect(row(page, FILE_B)).toHaveCount(0);

  // Copy them again — WasmFS/OPFS coherence: a copy of the same paths after a
  // delete must not fail with an I/O error.
  await expand(page, IMAGE, FILE_A);
  await row(page, FILE_A).click();
  await row(page, FILE_B).click({ modifiers: ['ControlOrMeta'] });
  await treeDrag(page, row(page, FILE_A), row(page, 'fd'));
  await expect(row(page, FILE_A)).toHaveCount(2);
  await collapse(page, IMAGE);
  await expect(row(page, FILE_A)).toHaveCount(1);
  await expect(row(page, FILE_B)).toHaveCount(1);
});

// A Mac file inside an image opens to its resource fork: the types, each
// opening to its resources, and the raw fork at its full size.
test('a file inside an image opens to its resources', async ({ page }) => {
  await stageOpfsFile(page, FD, IMAGE_HOST);
  await openFilesystemTab(page);
  await descendIntoImage(page);
  await expand(page, 'System Folder', 'Finder');
  await expand(page, 'Finder', 'CODE');
  // The Finder is all resource fork: its size is the raw fork's
  const size = await row(page, 'Finder').locator('.tree-col-0').textContent();
  expect(size).toMatch(/KB$/);
  await expect(row(page, '_raw').locator('.tree-col-0')).toHaveText(size!);
  await expand(page, 'CODE', '1');
  await expect(row(page, '1').locator('.tree-col-0')).toHaveText(/\d+ (B|KB)$/);
  await collapse(page, 'Finder');
  await expect(row(page, 'CODE')).toHaveCount(0);
});

// A branch's arrow turns into a spinner while its listing loads and back when
// it ends. A press that began on one glyph and ended on the other lost its
// click (the pressed element was gone), so a collapse clicked just as a reload
// finished did nothing. The glyph takes no pointer events: a press anywhere
// on the arrow lands on the button, which stays.
test("a branch arrow's glyph does not take the press", async ({ page }) => {
  await openFilesystemTab(page);
  const twistie = row(page, 'images').first().locator('.twistie');
  await expect(twistie).toBeVisible();
  const hit = await twistie.evaluate((el) => {
    const r = el.getBoundingClientRect();
    return document.elementFromPoint(r.left + r.width / 2, r.top + r.height / 2) === el;
  });
  expect(hit).toBe(true);
  // Press on the arrow, swap its glyph as a finished load does, release:
  // the branch still opens.
  const box = (await twistie.boundingBox())!;
  await page.mouse.move(box.x + box.width / 2, box.y + box.height / 2);
  await page.mouse.down();
  await twistie.evaluate((el) => {
    const glyph = el.firstElementChild!;
    glyph.replaceWith(glyph.cloneNode(true));
  });
  await page.mouse.up();
  await expect(row(page, 'fd')).toHaveCount(1);
});

test('shift-range multi-select drives a bulk copy out of an image', async ({ page }) => {
  await stageOpfsFile(page, FD, IMAGE_HOST);
  await openFilesystemTab(page);
  await descendIntoImage(page);

  // Click an anchor, then shift-click three rows down: Installer, Installer
  // Script, Read Me (a contiguous sibling run).
  await row(page, 'Installer').click();
  await row(page, 'Read Me').click({ modifiers: ['Shift'] });
  await expect(page.locator('.tree-row.selected')).toHaveCount(3);

  await treeDrag(page, row(page, 'Installer'), row(page, 'fd'));
  await expect(page.locator('.toast .msg').filter({ hasText: 'Copied 3 items' })).toBeVisible();
  await collapse(page, IMAGE);
  await expect(row(page, 'Installer')).toHaveCount(1);
  await expect(row(page, 'Installer Script')).toHaveCount(1);
  await expect(row(page, 'Read Me')).toHaveCount(1);
});

test('move files within OPFS by dragging into a folder', async ({ page }) => {
  await mkdirOpfs(page, `${UPLOAD}/dest`);
  await stageOpfsText(page, `${UPLOAD}/f1.bin`, 'one');
  await stageOpfsText(page, `${UPLOAD}/f2.bin`, 'two');
  await openFilesystemTab(page);
  await expand(page, 'upload', 'dest');

  await row(page, 'f1.bin').click();
  await row(page, 'f2.bin').click({ modifiers: ['ControlOrMeta'] });
  await treeDrag(page, row(page, 'f1.bin'), row(page, 'dest'));
  await expect(page.locator('.toast .msg').filter({ hasText: 'Moved 2 items' })).toBeVisible();

  // Gone from upload (dest still collapsed) ...
  await expect(row(page, 'f1.bin')).toHaveCount(0);
  await expect(row(page, 'f2.bin')).toHaveCount(0);
  // ... and present inside dest.
  await expand(page, 'dest', 'f1.bin');
  await expect(row(page, 'f1.bin')).toHaveCount(1);
  await expect(row(page, 'f2.bin')).toHaveCount(1);
});

test('rename then delete a single OPFS file', async ({ page }) => {
  await stageOpfsText(page, `${UPLOAD}/oldname.bin`, 'x');
  await openFilesystemTab(page);
  await expand(page, 'upload', 'oldname.bin');

  // Rename via context menu → RenameDialog.
  await row(page, 'oldname.bin').click({ button: 'right' });
  await page.locator('.context-menu .item').filter({ hasText: 'Rename' }).click();
  await page.locator('#rename-input').fill('newname.bin');
  await page.getByRole('button', { name: 'Rename' }).click();
  await expect(page.locator('.toast .msg').filter({ hasText: "Renamed to 'newname.bin'" })).toBeVisible();
  await expect(row(page, 'oldname.bin')).toHaveCount(0);
  await expect(row(page, 'newname.bin')).toHaveCount(1);

  // Single-item delete via context menu + confirm dialog.
  await row(page, 'newname.bin').click({ button: 'right' });
  await page.locator('.context-menu .item').filter({ hasText: 'Delete' }).click();
  await expect(page.locator('.modal-backdrop')).toBeVisible();
  await expect(page.getByText("Delete 'newname.bin'?")).toBeVisible();
  await page.locator('.btn.danger').filter({ hasText: 'Delete' }).click();
  await expect(page.locator('.toast .msg').filter({ hasText: "Deleted 'newname.bin'" })).toBeVisible();
  await expect(row(page, 'newname.bin')).toHaveCount(0);
});

test('download an OPFS file (bulk) and a file from inside an image', async ({ page }) => {
  await stageOpfsFile(page, FD, IMAGE_HOST);
  await stageOpfsText(page, `${UPLOAD}/doc1.txt`, 'aaa');
  await stageOpfsText(page, `${UPLOAD}/doc2.txt`, 'bbb');
  await openFilesystemTab(page);

  // Bulk download two OPFS files ("Save files…" menu label → one download
  // per file).
  await expand(page, 'upload', 'doc1.txt');
  const downloads: Download[] = [];
  page.on('download', (d) => downloads.push(d));
  await row(page, 'doc1.txt').click();
  await row(page, 'doc2.txt').click({ modifiers: ['ControlOrMeta'] });
  await row(page, 'doc1.txt').click({ button: 'right' });
  await page.locator('.context-menu .item').filter({ hasText: 'Save files' }).click();
  await expect.poll(() => downloads.map((d) => d.suggestedFilename()).sort()).toEqual([
    'doc1.txt',
    'doc2.txt',
  ]);

  // Download a single file from inside the (read-only) image — copied to a
  // scratch OPFS path first, then saved.
  await descendIntoImage(page);
  const inImage = page.waitForEvent('download');
  await row(page, FILE_A).click({ button: 'right' });
  await page.locator('.context-menu .item').filter({ hasText: 'Save to computer' }).click();
  // The app sets download="TeachText"; Chromium MIME-sniffs the extension-less
  // data fork and appends ".txt", so assert the prefix.
  expect((await inImage).suggestedFilename()).toMatch(/^TeachText/);
});

test('unpack a Mac archive into a sibling folder', async ({ page }) => {
  await stageOpfsFile(page, `${UPLOAD}/archive.hqx`, ARCHIVE_HOST);
  await openFilesystemTab(page);
  await expand(page, 'upload', 'archive.hqx');

  await row(page, 'archive.hqx').click({ button: 'right' });
  await page.locator('.context-menu .item').filter({ hasText: 'Unpack' }).click();
  await expect(page.locator('.toast .msg').filter({ hasText: 'Unpacked' })).toBeVisible();
  await expect(row(page, 'archive_unpacked')).toBeVisible();
});

test('external file drop uploads into an OPFS folder', async ({ page }) => {
  await openFilesystemTab(page);

  await dropFileOnRow(page, row(page, 'upload'), 'dropped.txt', 'hello world');
  await expect(page.locator('.toast .msg').filter({ hasText: 'saved to' })).toBeVisible();
  await expand(page, 'upload', 'dropped.txt');
  await expect(row(page, 'dropped.txt')).toHaveCount(1);
});

test('inside a read-only image, the context menu offers only Save to computer', async ({ page }) => {
  await stageOpfsFile(page, FD, IMAGE_HOST);
  await openFilesystemTab(page);
  await descendIntoImage(page);

  await row(page, FILE_A).click({ button: 'right' });
  const menu = page.locator('.context-menu');
  await expect(menu.locator('.item').filter({ hasText: 'Save to computer' })).toBeVisible();
  await expect(menu.locator('.item').filter({ hasText: 'Delete' })).toHaveCount(0);
  await expect(menu.locator('.item').filter({ hasText: 'Rename' })).toHaveCount(0);
  await expect(menu.locator('.item').filter({ hasText: 'Unpack' })).toHaveCount(0);
});

test('a floppy image inside an archive goes into a drive from its context menu', async ({
  page,
}) => {
  test.setTimeout(3 * 60 * 1000);
  await stageOpfsFile(page, '/opfs/images/rom/4d1f8172', PLUS_ROM_HOST);
  await stageOpfsFile(page, `${UPLOAD}/archive.hqx`, ARCHIVE_HOST);
  await page.locator('button.ptab[data-tab="terminal"]').click();
  await expect(page.locator('.console')).toBeVisible({ timeout: 15_000 });
  await terminalRun(page, 'machine.boot model="plus" rom="/opfs/images/rom/4d1f8172"');
  await expect.poll(() => gsEvalInPage(page, 'machine.created'), { timeout: 30_000 }).toBe(true);

  await openFilesystemTab(page);
  await expand(page, 'upload', 'archive.hqx');
  await expand(page, 'archive.hqx', ARCHIVE_MEMBER);
  await row(page, ARCHIVE_MEMBER).click({ button: 'right' });
  const menu = page.locator('.context-menu');
  await expect(menu.locator('.item').filter({ hasText: 'Save to computer' })).toBeVisible();
  await menu.locator('.item').filter({ hasText: 'Insert into floppy drive' }).click();
  await expect(page.locator('.toast .msg').filter({ hasText: 'Inserted' })).toBeVisible();
  // The drive holds the member itself: nothing was unpacked next to it.
  expect(await gsEvalInPage(page, 'machine.floppy.drive[0].present')).toBe(true);
  await expect(row(page, 'archive_unpacked')).toHaveCount(0);
});
