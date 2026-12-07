// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// What a renderer returns: the rectangles it drew, each tied to its datum,
// so a host computes hover and selection from the same layout.

import type { Scale } from './scale.js';
import type { Rect } from './surface.js';

// A drawn rectangle and the datum it stands for.
export interface Mark<T> extends Rect {
  datum: T;
}

// One entry of a legend.
export interface LegendItem {
  label: string;
  color: string;
}

// The layout a chart renderer returns.
export interface ChartLayout<T> {
  // The plotting area inside axes, title and legend.
  plot: Rect;
  // Data marks, in drawing order (later ones on top).
  marks: Mark<T>[];
  // Legend entries as drawn.
  legend: Mark<LegendItem>[];
  // The scales used, when the chart has continuous axes.
  xScale?: Scale;
  yScale?: Scale;
}

// True when a point lies inside a rectangle (edges included).
export function contains(r: Rect, x: number, y: number): boolean {
  return x >= r.x && x <= r.x + r.w && y >= r.y && y <= r.y + r.h;
}

// The topmost mark under a point, or undefined.
export function hitTest<T>(marks: readonly Mark<T>[], x: number, y: number): Mark<T> | undefined {
  // Later marks are drawn on top, so search from the end.
  for (let i = marks.length - 1; i >= 0; i--) if (contains(marks[i], x, y)) return marks[i];
  return undefined;
}

// Every mark intersecting a rectangle (a brush or rubber-band selection).
export function marksInRect<T>(marks: readonly Mark<T>[], r: Rect): Mark<T>[] {
  return marks.filter(
    (m) => m.x <= r.x + r.w && m.x + m.w >= r.x && m.y <= r.y + r.h && m.y + m.h >= r.y,
  );
}

// Shrink a rectangle by margins.
export function inset(r: Rect, top: number, right: number, bottom: number, left: number): Rect {
  return {
    x: r.x + left,
    y: r.y + top,
    w: Math.max(0, r.w - left - right),
    h: Math.max(0, r.h - top - bottom),
  };
}
