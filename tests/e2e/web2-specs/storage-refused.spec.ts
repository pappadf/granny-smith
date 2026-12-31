// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// web2 e2e: a browser that lets the page open its storage (OPFS) but refuses
// the emulator's worker.  The app starts all the same, with /opfs in memory,
// and says that nothing will be saved.

import { test, expect } from '../helpers/test';
import { gotoWeb2 } from '../helpers/web2-fs';

const REFUSE_IN_WORKERS = `if (typeof WorkerGlobalScope !== 'undefined')
  navigator.storage.getDirectory = () => Promise.reject(new DOMException('blocked', 'SecurityError'));
`;

test('storage refused to the worker: the app starts in memory and says so', async ({ page }) => {
  test.setTimeout(90_000);
  await page.route(/\/main\.mjs(\?|$)/, async (route) => {
    const response = await route.fetch();
    await route.fulfill({ response, body: REFUSE_IN_WORKERS + (await response.text()) });
  });
  await gotoWeb2(page);
  await expect(page.getByTestId('storage-warning')).toContainText('nothing will be saved');
});
