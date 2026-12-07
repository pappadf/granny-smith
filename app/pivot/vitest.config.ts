// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

import { defineConfig } from 'vitest/config';
import { svelte } from '@sveltejs/vite-plugin-svelte';
import { drawAlias, isElementWrapper } from './shared.config.ts';

export default defineConfig({
  plugins: [
    svelte({
      dynamicCompileOptions: ({ filename }) =>
        isElementWrapper(filename) ? { customElement: true } : undefined,
    }),
  ],
  resolve: {
    alias: drawAlias,
    // The client build of Svelte, so mount() works under jsdom.
    conditions: ['browser'],
  },
  test: {
    environment: 'jsdom',
    include: ['tests/**/*.test.ts'],
    setupFiles: ['./tests/setup.ts'],
    testTimeout: 60_000,
  },
});
