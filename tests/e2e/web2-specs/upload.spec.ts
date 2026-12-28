// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// Uploads, against the local build served with real COOP/COEP
// headers (so the engine is cross-origin isolated and the WASM module boots
// without the coi-serviceworker).  Runs on Chromium in the main suite; on
// macOS, playwright.webkit-local.config.ts runs it on WebKit, the Safari
// engine (Linux WebKitGTK has no OPFS, so it skips there).
//
// Staging never uses FileSystemFileHandle.createWritable() on the main
// thread: Safari's OPFS rejects it ("UnknownError: The operation failed for
// an unknown transient reason"), and on Chromium the worker cannot see a
// main-thread write and the file strands in /opfs/upload.  bus/upload.ts::
// stageUpload streams the file in slices, so nothing buffers the whole
// thing (any size, including large CD-ROM/HD images), and the page only
// copies each chunk into the core's transfer window for the emulator thread
// to write (files.xfer_write, bus/xfer.ts): Module.FS calls on the page's
// thread would busy-wait for WasmFS's OPFS thread, which WebKit serves
// through the page's thread — a deadlock.
//
// These tests assert uploads succeed. Playwright's Linux WebKitGTK has NO OPFS
// (navigator.storage.getDirectory is undefined), so the webkit project SKIPS
// here — run on macOS to cover Safari.

import { test, expect, type Page } from '../helpers/test';
import * as fs from 'node:fs';
import * as path from 'node:path';
import { bootIsolated, opfsFiles, uploadViaPicker } from '../helpers/upload';

// A real, in-catalog SE/30 onboard-video VROM (32 KB). Named with a space +
// parentheses to match the reported "SE30 (1).vrom".
const SE30_VROM = path.resolve(__dirname, '../../data/roms/builtin-se30-video-4f71ff1a.vrom');

// Wait for the async upload pipeline (stage → probe → files.cp → cleanup) to
// land the file under `dir` AND clear the staging area, then assert no
// upload-failure toast fired. Polling both conditions tolerates the ordering of
// the copy vs. the cleanup rm while still catching a real leak (never clears).
async function expectPersisted(page: Page, dir: string, consoleLog: string[]): Promise<void> {
  await expect
    .poll(
      async () => {
        const files = await opfsFiles(page);
        const persisted = files.some((p) => p.startsWith(`${dir}/`));
        const stagingClear = !files.some((p) => p.startsWith('/opfs/upload/'));
        return persisted && stagingClear;
      },
      {
        timeout: 30_000,
        message: `upload never persisted to ${dir} (or was left in /opfs/upload).\nConsole:\n${consoleLog.join('\n')}`,
      },
    )
    .toBe(true);
  // "Upload failed: <name>" (staging write threw) / "Failed to save <name>"
  // (worker copy failed) — neither must appear.
  await expect(
    page.locator('.toast .msg').filter({ hasText: /Could not load|Failed to save/ }),
  ).toHaveCount(0);
}

test('Load ROM... persists a valid vROM to /opfs/images/vrom (not stranded / not "Upload failed")', async ({
  page,
}) => {
  const consoleLog = await bootIsolated(page);
  await uploadViaPicker(page, 'SE30 (1).vrom', fs.readFileSync(SE30_VROM));
  await expectPersisted(page, '/opfs/images/vrom', consoleLog);
});

// Large media must upload too — the streaming staging path slices the file, so
// no size threshold and no heap blow-up. 12 MB exercises multiple write chunks
// (STAGE_CHUNK_BYTES is 4 MB); the mechanism is identical for a 600 MB CD-ROM.
// A raw image that isn't a ROM/vROM/floppy size classifies as a hard disk.
test('Load ROM... streams a large (multi-chunk) image to /opfs/images/hd', async ({ page }) => {
  const consoleLog = await bootIsolated(page);
  await uploadViaPicker(page, 'big-disk.img', Buffer.alloc(12 * 1024 * 1024, 0x11));
  await expectPersisted(page, '/opfs/images/hd', consoleLog);
});
