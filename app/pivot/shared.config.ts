// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// Settings shared by the element build, the demo and the tests.

import { fileURLToPath } from 'node:url';

// Read @granny-smith/draw from its sources (see tsconfig.json "paths").
export const drawAlias = {
  '@granny-smith/draw': fileURLToPath(new URL('../draw/src/index.ts', import.meta.url)),
};

// Compile only the element wrapper as a custom element.
export function isElementWrapper(filename: string): boolean {
  return filename.endsWith('PivotTableElement.svelte');
}
