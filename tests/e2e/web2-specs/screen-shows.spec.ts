// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// The Mac's picture reaches the page.  The render thread draws on a canvas
// the page transferred to it, and a browser can lose the link between the
// two without any error: in Firefox the screen stayed black while the
// machine ran.  So this looks at what the page shows, not at the canvas.
// It runs in Chromium with the rest of the suite and in Firefox through
// playwright.firefox.config.ts.

import { test, expect, type Page } from '../helpers/test';
import * as fs from 'node:fs';
import * as path from 'node:path';

const PLUS_ROM = path.resolve(__dirname, '../../data/roms/plus-v3-4d1f8172.rom');

// The mean brightness, 0 to 1, of Playwright's screenshot of the element: the
// pixels the page presents.  (drawImage from a transferred canvas does not
// return them.)
async function brightness(page: Page): Promise<number> {
  const png = (await page.locator('#screen').screenshot()).toString('base64');
  return page.evaluate(async (b64) => {
    const img = new Image();
    img.src = `data:image/png;base64,${b64}`;
    await img.decode();
    const c = document.createElement('canvas');
    c.width = img.naturalWidth;
    c.height = img.naturalHeight;
    const g = c.getContext('2d')!;
    g.drawImage(img, 0, 0);
    const { data } = g.getImageData(0, 0, c.width, c.height);
    let sum = 0;
    for (let i = 0; i < data.length; i += 4) sum += data[i];
    return sum / (data.length / 4) / 255;
  }, png);
}

test("a running Mac's picture shows on the page", async ({ page }) => {
  const body = fs.readFileSync(PLUS_ROM);
  await page.route('**/screen-plus.rom', (route) =>
    route.fulfill({ status: 200, contentType: 'application/octet-stream', body }),
  );
  await page.goto('/index.html?rom=screen-plus.rom&model=plus');
  await expect(page.locator('.gs-statusbar .sb-state .label')).toHaveText('Running', {
    timeout: 60_000,
  });

  // A Plus without a disk shows a grey desktop, half black and half white (0.5,
  // at any zoom).  The page behind an empty canvas is nearly black (0.1).
  await expect.poll(() => brightness(page), { timeout: 30_000 }).toBeGreaterThan(0.3);
});
