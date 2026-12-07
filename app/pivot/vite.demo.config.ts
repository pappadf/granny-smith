// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// The demo page (npm run demo): the component and the custom element fed
// from fromObjects, with no emulator.

import { defineConfig } from 'vite';
import { svelte } from '@sveltejs/vite-plugin-svelte';
import { fileURLToPath } from 'node:url';
import { drawAlias, isElementWrapper } from './shared.config.ts';

export default defineConfig({
  root: fileURLToPath(new URL('./demo', import.meta.url)),
  plugins: [
    svelte({
      emitCss: false,
      dynamicCompileOptions: ({ filename }) =>
        isElementWrapper(filename) ? { customElement: true } : undefined,
    }),
  ],
  resolve: { alias: drawAlias },
  server: { fs: { allow: [fileURLToPath(new URL('../', import.meta.url))] } },
  build: { outDir: fileURLToPath(new URL('./dist-demo', import.meta.url)), emptyOutDir: true },
});
