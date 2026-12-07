// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

import { afterEach } from 'vitest';
import { cleanup } from '@testing-library/svelte';

// Unmount components between tests (vitest globals are off, so
// @testing-library does not register this itself).
afterEach(() => cleanup());

// jsdom has no 2D canvas: give the component a no-op context so chart
// renderers run their code paths without a real raster.

const noop = () => undefined;
const context = new Proxy(
  {},
  {
    get: (_t, key) => (key === 'measureText' ? (s: string) => ({ width: s.length * 6 }) : noop),
    set: () => true,
  },
);

if (typeof HTMLCanvasElement !== 'undefined') {
  HTMLCanvasElement.prototype.getContext = function getContext() {
    return context as unknown as CanvasRenderingContext2D;
  } as unknown as HTMLCanvasElement['getContext'];
}
