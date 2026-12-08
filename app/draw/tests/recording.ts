// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// A recording stand-in for CanvasRenderingContext2D: logs every call and
// property write so tests can assert what the canvas backend did.

import type { Canvas2DLike } from '../src/canvas';

// One recorded call or property write.
export type Op = [string, ...unknown[]];

// Build a recording context and its log.
export function recordingContext(): { ctx: Canvas2DLike; ops: Op[] } {
  const ops: Op[] = [];
  const props: Record<string, unknown> = {};
  const ctx = new Proxy(
    {},
    {
      get(_t, key: string) {
        if (key === 'measureText') return (s: string) => ({ width: s.length * 6 });
        if (key in props) return props[key];
        return (...args: unknown[]) => {
          ops.push([key, ...args]);
        };
      },
      set(_t, key: string, value: unknown) {
        props[key] = value;
        ops.push([`${key}=`, value]);
        return true;
      },
    },
  ) as Canvas2DLike;
  return { ctx, ops };
}
