// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// Lanes: horizontal bars on labelled rows over a time axis, with markers
// drawn as dashed vertical lines.  The timeline view is built on this.

import { drawAxis, drawFrame, scaleTicks, tickStyle } from './guides.js';
import type { ChartLayout, LegendItem, Mark } from './layout.js';
import { timeScale, type Scale } from './scale.js';
import type { Rect, Surface } from './surface.js';
import { contrastText, lightTheme, seriesColor } from './theme.js';
import type { ChartOptions } from './charts.js';

// One lane (row).
export interface Lane {
  label: string;
  // Lane height in pixels; the options' laneHeight when absent.
  height?: number;
}

// A bar on a lane from start to end (domain units).
export interface LaneItem {
  lane: number;
  start: number;
  end: number;
  color?: string;
  label?: string;
}

// A point in time marked across one lane, or all of them.
export interface LaneMarker {
  at: number;
  label?: string;
  color?: string;
  // Restrict to one lane; all lanes when absent.
  lane?: number;
}

// Input of a lanes chart.
export interface LanesData {
  lanes: readonly Lane[];
  items: readonly LaneItem[];
  markers?: readonly LaneMarker[];
  // Legend entries (e.g. what the item colours mean).
  legendItems?: readonly LegendItem[];
}

// Options of a lanes chart.
export interface LanesOptions extends ChartOptions {
  // Visible time window, in domain units.
  domain: [number, number];
  // Seconds per domain unit, and the tick label mode.
  timeUnit?: number;
  timeMode?: 'elapsed' | 'clock';
  laneHeight?: number;
  laneGap?: number;
  // Narrowest bar drawn, in pixels, so short items stay visible.
  minItemWidth?: number;
  // Width of the lane-label column; measured when absent.
  labelWidth?: number;
  // Print item labels inside bars wide enough for them (default true).
  itemLabels?: boolean;
}

// What a lanes mark stands for: an item or a marker, by index.
export type LaneDatum = { kind: 'item'; index: number } | { kind: 'marker'; index: number };

// The layout of a lanes chart: marks plus each lane's rectangle and the time scale.
export interface LanesLayout extends ChartLayout<LaneDatum> {
  lanes: Rect[];
  xScale: Scale;
}

// Draw lanes of bars over a time axis.
export function drawLanes(s: Surface, data: LanesData, o: LanesOptions): LanesLayout {
  const theme = o.theme ?? lightTheme;
  const style = tickStyle(theme);
  const frame = drawFrame(s, { ...o, theme, legendItems: data.legendItems ?? [] });
  const area = frame.area;
  const laneH = o.laneHeight ?? Math.max(theme.fontSize + 6, 18);
  const gap = o.laneGap ?? 2;
  let labelW = o.labelWidth ?? 0;
  if (o.labelWidth === undefined)
    for (const l of data.lanes) labelW = Math.max(labelW, s.measureText(l.label, style) + 10);
  const axisH = theme.fontSize + 10 + (o.xLabel ? theme.fontSize + 8 : 0);
  const plot: Rect = { x: area.x + labelW, y: area.y, w: Math.max(0, area.w - labelW), h: 0 };
  // Lane rectangles stacked from the top.
  const lanes: Rect[] = [];
  let ly = plot.y;
  for (const l of data.lanes) {
    const h = l.height ?? laneH;
    lanes.push({ x: plot.x, y: ly, w: plot.w, h });
    ly += h + gap;
  }
  plot.h = Math.min(Math.max(0, ly - gap - plot.y), Math.max(0, area.h - axisH));
  const x = timeScale(o.domain, [plot.x, plot.x + plot.w], { unit: o.timeUnit, mode: o.timeMode });
  const ticks = scaleTicks(x, Math.max(2, Math.floor(plot.w / 90)));
  // Lane backgrounds and labels.
  data.lanes.forEach((l, i) => {
    const r = lanes[i];
    if (i % 2 === 1) s.rect(r.x, r.y, r.w, r.h, { fill: theme.grid, opacity: 0.35 });
    s.text(plot.x - 6, r.y + r.h / 2, l.label, { ...style, align: 'end', baseline: 'middle' });
  });
  drawAxis(s, {
    orient: 'bottom',
    x: plot.x,
    y: plot.y + plot.h,
    length: plot.w,
    ticks,
    theme,
    grid: plot.h,
    label: o.xLabel,
  });
  const marks: Mark<LaneDatum>[] = [];
  const minW = o.minItemWidth ?? 1;
  const [t0, t1] = o.domain;
  s.pushClip(plot.x, plot.y, plot.w, plot.h);
  data.items.forEach((it, index) => {
    const r = lanes[it.lane];
    // Skip items on unknown lanes or outside the window.
    if (!r || it.end < t0 || it.start > t1) return;
    const xa = x.map(Math.max(it.start, t0));
    const xb = x.map(Math.min(it.end, t1));
    const w = Math.max(minW, xb - xa);
    const fill = it.color ?? seriesColor(theme, it.lane);
    const bar = { x: xa, y: r.y + 2, w, h: Math.max(1, r.h - 4) };
    s.rect(bar.x, bar.y, bar.w, bar.h, { fill });
    marks.push({ ...bar, datum: { kind: 'item', index } });
    if (it.label && (o.itemLabels ?? true) && bar.h >= theme.fontSize) {
      const tw = s.measureText(it.label, style);
      if (tw + 6 <= w) {
        s.text(bar.x + 3, bar.y + bar.h / 2, it.label, {
          ...style,
          color: contrastText(fill.startsWith('#') ? fill : '#808080'),
          baseline: 'middle',
        });
      }
    }
  });
  (data.markers ?? []).forEach((m, index) => {
    if (m.at < t0 || m.at > t1) return;
    const mx = x.map(m.at);
    const r = m.lane !== undefined ? lanes[m.lane] : undefined;
    const ya = r ? r.y : plot.y;
    const yb = r ? r.y + r.h : plot.y + plot.h;
    const color = m.color ?? theme.marker;
    s.line(mx, ya, mx, yb, { stroke: color, dash: [4, 3] });
    if (m.label) s.text(mx + 3, ya + 1, m.label, { ...style, color, baseline: 'top' });
    // A hit area a few pixels wide around the line.
    marks.push({ x: mx - 3, y: ya, w: 6, h: yb - ya, datum: { kind: 'marker', index } });
  });
  s.popClip();
  return { plot, marks, legend: frame.legend, lanes, xScale: x };
}
