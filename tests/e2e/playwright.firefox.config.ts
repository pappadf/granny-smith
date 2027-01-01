// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// The specs that also run in Firefox: what depends on the browser's own
// graphics path.  The full suite stays on Chromium (playwright.web2.config.ts,
// whose server and build this shares).
//
// Headed, because Firefox offers no WebGL in headless mode on a machine
// without a GPU: run it on a display, or under Xvfb as CI does.

import { defineConfig } from '@playwright/test';
import web2 from './playwright.web2.config';

export default defineConfig({
  ...web2,
  testMatch: ['screen-shows.spec.ts'],
  workers: 1,
  reporter: process.env.CI ? 'github' : 'list',
  use: { ...web2.use, headless: false, launchOptions: {} },
  projects: [{ name: 'firefox', use: { browserName: 'firefox' } }],
});
