// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// Guides around a plot: axes, legend and title, and the frame that lays
// them out around the plotting area.

import type { LegendItem, Mark } from './layout.js';
import type { BandScale, Scale } from './scale.js';
import type { Rect, Surface, TextStyle } from './surface.js';
import type { Theme } from './theme.js';

// A tick at a pixel position along an axis.
export interface AxisTick {
  pos: number;
  label: string;
}

// Where an axis sits relative to the plot.
export type AxisOrient = 'bottom' | 'left' | 'top' | 'right';

// Options for drawing an axis.
export interface AxisOptions {
  orient: AxisOrient;
  // Start of the axis line; it runs `length` pixels right (bottom/top) or down (left/right).
  x: number;
  y: number;
  length: number;
  ticks: readonly AxisTick[];
  theme: Theme;
  // Axis title.
  label?: string;
  // Gridline length into the plot; none when 0 or absent.
  grid?: number;
  tickSize?: number;
  // Rotate horizontal labels when they would overlap (default true).
  rotateOnOverlap?: boolean;
}

// Text style of tick labels.
export function tickStyle(theme: Theme): TextStyle {
  return { size: theme.fontSize, family: theme.font, color: theme.muted };
}

// Ticks of a continuous scale, labelled by the scale.
export function scaleTicks(scale: Scale, count = 5): AxisTick[] {
  return scale.ticks(count).map((v) => ({ pos: scale.map(v), label: scale.format(v, count) }));
}

// Ticks at the centres of a band scale's bands.
export function bandTicks(band: BandScale, labels: readonly string[]): AxisTick[] {
  return labels.map((label, i) => ({ pos: band.center(i), label }));
}

// How horizontal tick labels must be drawn to stay readable.
export interface LabelFit {
  rotate: boolean;
  // Draw every n-th label.
  every: number;
  // Extra height the labels need below the tick.
  height: number;
}

// Decide rotation and thinning for horizontal labels.
export function fitLabels(
  s: Surface,
  ticks: readonly AxisTick[],
  theme: Theme,
  rotateOnOverlap = true,
): LabelFit {
  const style = tickStyle(theme);
  const size = theme.fontSize;
  if (ticks.length < 2) return { rotate: false, every: 1, height: size + 2 };
  const spacing = Math.abs(ticks[1].pos - ticks[0].pos);
  let widest = 0;
  for (const t of ticks) widest = Math.max(widest, s.measureText(t.label, style));
  if (widest + 6 <= spacing) return { rotate: false, every: 1, height: size + 2 };
  if (!rotateOnOverlap) {
    return {
      rotate: false,
      every: Math.ceil((widest + 6) / Math.max(1, spacing)),
      height: size + 2,
    };
  }
  // Rotated 45 degrees, labels need about 0.75 em of horizontal room each.
  const every = Math.max(1, Math.ceil((size * 1.1) / Math.max(1, spacing)));
  const height = Math.min(widest, 120) * Math.SQRT1_2 + size;
  return { rotate: true, every, height };
}

// Draw an axis line, ticks, labels, optional gridlines and title.
export function drawAxis(s: Surface, o: AxisOptions): void {
  const { theme } = o;
  const tick = o.tickSize ?? 4;
  const style = tickStyle(theme);
  const horizontal = o.orient === 'bottom' || o.orient === 'top';
  const sign = o.orient === 'bottom' || o.orient === 'right' ? 1 : -1;
  // Gridlines first, so the axis and data draw over them.
  if (o.grid) {
    for (const t of o.ticks) {
      if (horizontal) s.line(t.pos, o.y, t.pos, o.y - sign * o.grid, { stroke: theme.grid });
      else s.line(o.x, t.pos, o.x - sign * o.grid, t.pos, { stroke: theme.grid });
    }
  }
  // The axis line.
  if (horizontal) s.line(o.x, o.y, o.x + o.length, o.y, { stroke: theme.axis });
  else s.line(o.x, o.y, o.x, o.y + o.length, { stroke: theme.axis });
  const fit = horizontal
    ? fitLabels(s, o.ticks, theme, o.rotateOnOverlap ?? true)
    : { rotate: false, every: 1, height: 0 };
  let widest = 0;
  o.ticks.forEach((t, i) => {
    if (horizontal) {
      if (tick > 0) s.line(t.pos, o.y, t.pos, o.y + sign * tick, { stroke: theme.axis });
      if (i % fit.every !== 0) return;
      const ly = o.y + sign * (tick + 2);
      if (fit.rotate && o.orient === 'bottom') {
        s.text(t.pos, ly, t.label, { ...style, align: 'end', baseline: 'middle', rotate: -45 });
      } else {
        s.text(t.pos, ly, t.label, {
          ...style,
          align: 'middle',
          baseline: sign > 0 ? 'top' : 'bottom',
        });
      }
    } else {
      if (tick > 0) s.line(o.x, t.pos, o.x + sign * tick, t.pos, { stroke: theme.axis });
      const lx = o.x + sign * (tick + 3);
      s.text(lx, t.pos, t.label, {
        ...style,
        align: sign < 0 ? 'end' : 'start',
        baseline: 'middle',
      });
      widest = Math.max(widest, s.measureText(t.label, style));
    }
  });
  if (!o.label) return;
  const titleStyle: TextStyle = { ...style, color: theme.foreground };
  if (horizontal) {
    const ty = o.y + sign * (tick + 4 + fit.height + 2);
    s.text(o.x + o.length / 2, ty, o.label, {
      ...titleStyle,
      align: 'middle',
      baseline: sign > 0 ? 'top' : 'bottom',
    });
  } else {
    const tx = o.x + sign * (tick + 6 + widest + 4);
    s.text(tx, o.y + o.length / 2, o.label, {
      ...titleStyle,
      align: 'middle',
      baseline: sign < 0 ? 'bottom' : 'top',
      rotate: -90,
    });
  }
}

// Width a vertical axis needs for its labels (and title).
export function verticalAxisWidth(
  s: Surface,
  ticks: readonly AxisTick[],
  theme: Theme,
  label?: string,
): number {
  const style = tickStyle(theme);
  let widest = 0;
  for (const t of ticks) widest = Math.max(widest, s.measureText(t.label, style));
  return 4 + 3 + widest + (label ? theme.fontSize + 8 : 2);
}

// Height a horizontal axis needs for its labels (and title).
export function horizontalAxisHeight(
  s: Surface,
  ticks: readonly AxisTick[],
  theme: Theme,
  label?: string,
): number {
  const fit = fitLabels(s, ticks, theme);
  return 4 + 2 + fit.height + (label ? theme.fontSize + 8 : 2);
}

// Swatch size and spacing of legend entries.
const SWATCH = 10;
const SWATCH_GAP = 5;
const ITEM_GAP = 14;

// Lay out legend entries in wrapped rows; positions relative to (0, 0).
function legendRows(s: Surface, items: readonly LegendItem[], maxWidth: number, theme: Theme) {
  const style = tickStyle(theme);
  const rowH = theme.fontSize + 6;
  const placed: Mark<LegendItem>[] = [];
  let x = 0;
  let y = 0;
  let width = 0;
  for (const item of items) {
    const w = SWATCH + SWATCH_GAP + s.measureText(item.label, style);
    // Wrap when the entry would overflow, unless it is first on its row.
    if (x > 0 && x + w > maxWidth) {
      x = 0;
      y += rowH;
    }
    placed.push({ x, y, w, h: rowH, datum: item });
    x += w + ITEM_GAP;
    width = Math.max(width, x - ITEM_GAP);
  }
  return { placed, width, height: items.length ? y + rowH : 0 };
}

// Size a legend would take when wrapped to maxWidth.
export function measureLegend(
  s: Surface,
  items: readonly LegendItem[],
  maxWidth: number,
  theme: Theme,
): { width: number; height: number } {
  const { width, height } = legendRows(s, items, maxWidth, theme);
  return { width, height };
}

// Draw a legend at (x, y), wrapped to maxWidth; returns its entries' rectangles.
export function drawLegend(
  s: Surface,
  items: readonly LegendItem[],
  x: number,
  y: number,
  maxWidth: number,
  theme: Theme,
): Mark<LegendItem>[] {
  const { placed } = legendRows(s, items, maxWidth, theme);
  const style = tickStyle(theme);
  return placed.map((m) => {
    const mx = x + m.x;
    const my = y + m.y;
    const cy = my + m.h / 2;
    s.rect(mx, cy - SWATCH / 2, SWATCH, SWATCH, { fill: m.datum.color });
    s.text(mx + SWATCH + SWATCH_GAP, cy, m.datum.label, { ...style, baseline: 'middle' });
    return { ...m, x: mx, y: my };
  });
}

// Draw a title (and subtitle) across a width; returns the height used.
export function drawTitle(
  s: Surface,
  title: string,
  x: number,
  y: number,
  width: number,
  theme: Theme,
  subtitle?: string,
): number {
  const size = Math.round(theme.fontSize * 1.3);
  s.text(x + width / 2, y, title, {
    size,
    family: theme.font,
    weight: 'bold',
    color: theme.foreground,
    align: 'middle',
    baseline: 'top',
  });
  let h = size + 4;
  if (subtitle) {
    s.text(x + width / 2, y + h, subtitle, {
      ...tickStyle(theme),
      align: 'middle',
      baseline: 'top',
    });
    h += theme.fontSize + 4;
  }
  return h + 4;
}

// Options shared by every chart renderer's frame.
export interface FrameOptions {
  theme: Theme;
  // Area to draw in; the whole surface when absent.
  rect?: Rect;
  title?: string;
  subtitle?: string;
  // Legend entries; drawn only when `legend` is not false.
  legendItems?: readonly LegendItem[];
  legend?: boolean;
  // Fill the area with the theme background first.
  background?: boolean;
  padding?: number;
}

// Draw the title and legend, and return the remaining area for the plot.
export function drawFrame(s: Surface, o: FrameOptions): { area: Rect; legend: Mark<LegendItem>[] } {
  const pad = o.padding ?? 8;
  const r = o.rect ?? { x: 0, y: 0, w: s.width, h: s.height };
  if (o.background && o.theme.background !== 'transparent') {
    s.rect(r.x, r.y, r.w, r.h, { fill: o.theme.background });
  }
  let top = r.y + pad;
  if (o.title) top += drawTitle(s, o.title, r.x + pad, top, r.w - 2 * pad, o.theme, o.subtitle);
  let legend: Mark<LegendItem>[] = [];
  if (o.legend !== false && o.legendItems && o.legendItems.length > 0) {
    const maxW = r.w - 2 * pad;
    const size = measureLegend(s, o.legendItems, maxW, o.theme);
    // Centre the legend block under the title.
    legend = drawLegend(
      s,
      o.legendItems,
      r.x + pad + Math.max(0, (maxW - size.width) / 2),
      top,
      maxW,
      o.theme,
    );
    top += size.height + 6;
  }
  return {
    area: {
      x: r.x + pad,
      y: top,
      w: Math.max(0, r.w - 2 * pad),
      h: Math.max(0, r.y + r.h - pad - top),
    },
    legend,
  };
}
