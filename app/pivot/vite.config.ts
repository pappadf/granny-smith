// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// The custom-element bundle: dist/element/pivot-table.js, self-contained
// (Svelte runtime and the drawing package included) for non-Svelte hosts.

import { defineConfig } from 'vite';
import { svelte } from '@sveltejs/vite-plugin-svelte';
import { drawAlias, isElementWrapper } from './shared.config.ts';

export default defineConfig({
  plugins: [
    svelte({
      // Styles are injected by the components instead of emitted as a file.
      emitCss: false,
      dynamicCompileOptions: ({ filename }) =>
        isElementWrapper(filename) ? { customElement: true } : undefined,
    }),
  ],
  resolve: { alias: drawAlias },
  build: {
    target: 'es2022',
    outDir: 'dist/element',
    emptyOutDir: true,
    lib: {
      entry: 'element/index.ts',
      formats: ['es'],
      fileName: () => 'pivot-table.js',
    },
  },
});
