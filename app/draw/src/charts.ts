// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// The three chart kinds -- bars (stacked or grouped), line and heatmap --
// drawn through a Surface.  Each returns the layout it drew for hit testing.

import {
  bandTicks,
  drawAxis,
  drawFrame,
  fitLabels,
  horizontalAxisHeight,
  scaleTicks,
  tickStyle,
  verticalAxisWidth,
  type AxisTick,
} from './guides.js';
import type { ChartLayout, LegendItem, Mark } from './layout.js';
import { bandScale, formatNumber, linearScale, timeScale, type Scale } from './scale.js';
import type { Rect, Surface } from './surface.js';
import { contrastText, heatColor, lightTheme, seriesColor, type Theme } from './theme.js';

// Options every chart takes.
export interface ChartOptions {
  theme?: Theme;
  // Area to draw in; the whole surface when absent.
  rect?: Rect;
  title?: string;
  subtitle?: string;
  // Draw the legend (default true).
  legend?: boolean;
  xLabel?: string;
  yLabel?: string;
  // Fill the area with the theme background first (default false).
  background?: boolean;
  // Value label format for axes and cells.
  valueFormat?: (v: number) => string;
  // The values are whole numbers (counts): the value axis ticks only at
  // whole numbers.
  integer?: boolean;
}

// The value axis's ticks: whole numbers only for integer values (a count
// of 1 ticks at 0 and 1, not 0.2 apart).
function valueTicks(scale: Scale, count: number, o: ChartOptions): AxisTick[] {
  if (!o.integer) return scaleTicks(scale, count);
  return scale
    .ticks(count)
    .filter((v) => Number.isInteger(v))
    .map((v) => ({
      pos: scale.map(v),
      label: o.valueFormat ? o.valueFormat(v) : formatNumber(v, 1),
    }));
}

// A named series of values, one per category or x position.
export interface Series {
  name: string;
  values: ArrayLike<number>;
  color?: string;
}

// Input of a bar chart: categories along x, one bar segment per series.
export interface BarChartData {
  categories: readonly string[];
  series: readonly Series[];
}

// Options of a bar chart.
export interface BarChartOptions extends ChartOptions {
  mode?: 'stacked' | 'grouped';
}

// What a bar mark stands for.
export interface BarDatum {
  category: number;
  series: number;
  value: number;
  // Stack base (0 for grouped bars).
  base: number;
}

// Colour of series i.
function colorOf(series: readonly Series[], i: number, theme: Theme): string {
  return series[i].color ?? seriesColor(theme, i);
}

// Legend entries for a list of series.
function seriesLegend(series: readonly Series[], theme: Theme): LegendItem[] {
  return series.map((s, i) => ({ label: s.name, color: colorOf(series, i, theme) }));
}

// Lay out a plot with a left value axis and a bottom axis inside an area.
function plotArea(
  s: Surface,
  area: Rect,
  yTicks: AxisTick[],
  xTicks: AxisTick[],
  theme: Theme,
  o: ChartOptions,
): Rect {
  const left = verticalAxisWidth(s, yTicks, theme, o.yLabel);
  const bottom = horizontalAxisHeight(s, xTicks, theme, o.xLabel);
  return {
    x: area.x + left,
    y: area.y + 4,
    w: Math.max(0, area.w - left - 4),
    h: Math.max(0, area.h - bottom - 4),
  };
}

// Draw a stacked or grouped bar chart.
export function drawBarChart(
  s: Surface,
  data: BarChartData,
  o: BarChartOptions = {},
): ChartLayout<BarDatum> {
  const theme = o.theme ?? lightTheme;
  const mode = o.mode ?? 'stacked';
  const nc = data.categories.length;
  const ns = data.series.length;
  const frame = drawFrame(s, {
    ...o,
    theme,
    legendItems: ns > 1 ? seriesLegend(data.series, theme) : [],
  });
  // Value extent: stacks sum positives up and negatives down.
  let lo = 0;
  let hi = 0;
  for (let c = 0; c < nc; c++) {
    let pos = 0;
    let neg = 0;
    for (let k = 0; k < ns; k++) {
      const v = Number(data.series[k].values[c]) || 0;
      if (mode === 'stacked') {
        if (v >= 0) pos += v;
        else neg += v;
      } else {
        pos = Math.max(pos, v);
        neg = Math.min(neg, v);
      }
    }
    hi = Math.max(hi, pos);
    lo = Math.min(lo, neg);
  }
  // A first pass with a provisional range sizes the axes.
  const probe = linearScale([lo, hi], [frame.area.h, 0], { nice: true, format: o.valueFormat });
  const probeBand = bandScale(nc, [0, frame.area.w]);
  const plot = plotArea(
    s,
    frame.area,
    valueTicks(probe, 5, o),
    bandTicks(probeBand, data.categories),
    theme,
    o,
  );
  const y = linearScale(probe.domain, [plot.y + plot.h, plot.y], { format: o.valueFormat });
  const band = bandScale(nc, [plot.x, plot.x + plot.w]);
  drawAxis(s, {
    orient: 'left',
    x: plot.x,
    y: plot.y,
    length: plot.h,
    ticks: valueTicks(y, 5, o),
    theme,
    grid: plot.w,
    label: o.yLabel,
  });
  const marks: Mark<BarDatum>[] = [];
  const subW = mode === 'grouped' ? band.bandwidth / Math.max(1, ns) : band.bandwidth;
  for (let c = 0; c < nc; c++) {
    let pos = 0;
    let neg = 0;
    for (let k = 0; k < ns; k++) {
      const v = Number(data.series[k].values[c]) || 0;
      if (v === 0) continue;
      // Stacked bars start where the previous segment of the same sign ended.
      const base = mode === 'stacked' ? (v >= 0 ? pos : neg) : 0;
      if (mode === 'stacked') {
        if (v >= 0) pos += v;
        else neg += v;
      }
      const x = mode === 'grouped' ? band.start(c) + k * subW : band.start(c);
      const y0 = y.map(base);
      const y1 = y.map(base + v);
      const r = { x, y: Math.min(y0, y1), w: Math.max(subW, 0.5), h: Math.abs(y1 - y0) };
      s.rect(r.x, r.y, r.w, r.h, { fill: colorOf(data.series, k, theme) });
      marks.push({ ...r, datum: { category: c, series: k, value: v, base } });
    }
  }
  drawAxis(s, {
    orient: 'bottom',
    x: plot.x,
    y: y.map(0),
    length: plot.w,
    ticks: bandTicks(band, data.categories),
    theme,
    tickSize: 0,
  });
  if (o.xLabel) {
    // The category axis title sits below the plot even when zero is not at the bottom.
    const fit = fitLabels(s, bandTicks(band, data.categories), theme);
    s.text(plot.x + plot.w / 2, plot.y + plot.h + 8 + fit.height, o.xLabel, {
      ...tickStyle(theme),
      color: theme.foreground,
      align: 'middle',
      baseline: 'top',
    });
  }
  return { plot, marks, legend: frame.legend, yScale: y };
}

// Input of a line chart: shared x positions, one line per series.
export interface LineChartData {
  // Numeric x positions, or category labels.
  x: ArrayLike<number> | readonly string[];
  series: readonly Series[];
}

// Options of a line chart.
export interface LineChartOptions extends ChartOptions {
  xType?: 'linear' | 'time' | 'category';
  // For time axes: seconds per x unit, and the label mode.
  timeUnit?: number;
  timeMode?: 'elapsed' | 'clock';
  // Dot radius at each point (0 for none).
  pointRadius?: number;
  lineWidth?: number;
}

// What a line-chart point stands for.
export interface LineDatum {
  series: number;
  index: number;
  x: number | string;
  value: number;
}

// Draw a line chart; NaN values break the line.
export function drawLineChart(
  s: Surface,
  data: LineChartData,
  o: LineChartOptions = {},
): ChartLayout<LineDatum> {
  const theme = o.theme ?? lightTheme;
  const n = data.x.length;
  const categorical = o.xType === 'category' || (n > 0 && typeof data.x[0] === 'string');
  const frame = drawFrame(s, {
    ...o,
    theme,
    legendItems: data.series.length > 1 ? seriesLegend(data.series, theme) : [],
  });
  let lo = Infinity;
  let hi = -Infinity;
  for (const ser of data.series) {
    for (let i = 0; i < n; i++) {
      const v = ser.values[i];
      if (Number.isFinite(v)) {
        lo = Math.min(lo, v);
        hi = Math.max(hi, v);
      }
    }
  }
  if (lo === Infinity) [lo, hi] = [0, 1];
  lo = Math.min(lo, 0);
  // Numeric x extent.
  const xs = categorical ? [] : Array.from(data.x as ArrayLike<number>);
  const x0 = categorical ? 0 : Math.min(...xs);
  const x1 = categorical ? Math.max(0, n - 1) : Math.max(...xs);
  // Scale constructors for a given pixel range.
  const makeX = (r: [number, number]): Scale =>
    o.xType === 'time'
      ? timeScale([x0, x1 === x0 ? x0 + 1 : x1], r, { unit: o.timeUnit, mode: o.timeMode })
      : linearScale([x0, x1 === x0 ? x0 + 1 : x1], r);
  const band = bandScale(n, [0, frame.area.w], { paddingInner: 0, paddingOuter: 0.5 });
  const labels = categorical ? (data.x as readonly string[]) : [];
  const probeY = linearScale([lo, hi], [frame.area.h, 0], { nice: true, format: o.valueFormat });
  const probeX = categorical ? bandTicks(band, labels) : scaleTicks(makeX([0, frame.area.w]), 6);
  const plot = plotArea(s, frame.area, valueTicks(probeY, 5, o), probeX, theme, o);
  const y = linearScale(probeY.domain, [plot.y + plot.h, plot.y], { format: o.valueFormat });
  const pband = bandScale(n, [plot.x, plot.x + plot.w], { paddingInner: 0, paddingOuter: 0.5 });
  const xs2 = categorical ? undefined : makeX([plot.x, plot.x + plot.w]);
  // Pixel x of point i.
  const px = (i: number) => (xs2 ? xs2.map(xs[i]) : pband.center(i));
  drawAxis(s, {
    orient: 'left',
    x: plot.x,
    y: plot.y,
    length: plot.h,
    ticks: valueTicks(y, 5, o),
    theme,
    grid: plot.w,
    label: o.yLabel,
  });
  drawAxis(s, {
    orient: 'bottom',
    x: plot.x,
    y: plot.y + plot.h,
    length: plot.w,
    ticks: xs2 ? scaleTicks(xs2, 6) : bandTicks(pband, labels),
    theme,
    label: o.xLabel,
  });
  const marks: Mark<LineDatum>[] = [];
  const r = o.pointRadius ?? (n <= 60 ? 2.5 : 0);
  s.pushClip(plot.x - 4, plot.y - 4, plot.w + 8, plot.h + 8);
  data.series.forEach((ser, k) => {
    const color = colorOf(data.series, k, theme);
    let run: { x: number; y: number }[] = [];
    // Flush the current unbroken run as one polyline.
    const flush = () => {
      if (run.length > 1) s.path(run, { stroke: color, lineWidth: o.lineWidth ?? 1.75 });
      run = [];
    };
    for (let i = 0; i < n; i++) {
      const v = ser.values[i];
      if (!Number.isFinite(v)) {
        flush();
        continue;
      }
      const p = { x: px(i), y: y.map(v) };
      run.push(p);
      marks.push({
        x: p.x - 4,
        y: p.y - 4,
        w: 8,
        h: 8,
        datum: { series: k, index: i, x: data.x[i], value: v },
      });
    }
    flush();
    if (r > 0)
      for (const m of marks)
        if (m.datum.series === k) s.rect(m.x + 4 - r, m.y + 4 - r, 2 * r, 2 * r, { fill: color });
  });
  s.popClip();
  return { plot, marks, legend: frame.legend, xScale: xs2, yScale: y };
}

// Input of a heatmap: a grid of values, rows by columns.
export interface HeatmapData {
  rows: readonly string[];
  cols: readonly string[];
  // values[r][c]; NaN cells are left empty.
  values: readonly ArrayLike<number>[];
}

// Options of a heatmap.
export interface HeatmapOptions extends ChartOptions {
  // Print the value in each cell when it fits (default true).
  showValues?: boolean;
  // Colour domain; the data extent when absent.
  domain?: [number, number];
}

// What a heatmap cell stands for.
export interface HeatDatum {
  row: number;
  col: number;
  value: number;
}

// Draw a heatmap grid with row labels left and column labels below.
export function drawHeatmap(
  s: Surface,
  data: HeatmapData,
  o: HeatmapOptions = {},
): ChartLayout<HeatDatum> {
  const theme = o.theme ?? lightTheme;
  const fmtv = o.valueFormat ?? ((v: number) => formatNumber(v));
  const frame = drawFrame(s, { ...o, theme, legendItems: [] });
  let lo = Infinity;
  let hi = -Infinity;
  for (const row of data.values) {
    for (let c = 0; c < row.length; c++) {
      if (Number.isFinite(row[c])) {
        lo = Math.min(lo, row[c]);
        hi = Math.max(hi, row[c]);
      }
    }
  }
  const [d0, d1] = o.domain ?? (lo === Infinity ? [0, 1] : [lo, hi]);
  const style = tickStyle(theme);
  // Ramp legend above the grid, when wanted.
  let area = frame.area;
  if (o.legend !== false) {
    const rampW = Math.min(160, area.w / 2);
    const rx = area.x + area.w - rampW;
    const steps = 24;
    for (let i = 0; i < steps; i++) {
      s.rect(rx + (i * rampW) / steps, area.y, rampW / steps + 0.5, 8, {
        fill: heatColor(theme, i / (steps - 1)),
      });
    }
    s.text(rx - 4, area.y + 4, fmtv(d0), { ...style, align: 'end', baseline: 'middle' });
    s.text(rx + rampW, area.y + 10, fmtv(d1), { ...style, align: 'end', baseline: 'top' });
    area = { ...area, y: area.y + 26, h: Math.max(0, area.h - 26) };
  }
  const rowTicks = data.rows.map((label, i) => ({ pos: i, label }));
  const colBand0 = bandScale(data.cols.length, [0, area.w], { paddingInner: 0, paddingOuter: 0 });
  const left = verticalAxisWidth(s, rowTicks, theme, o.yLabel);
  const bottom = horizontalAxisHeight(s, bandTicks(colBand0, data.cols), theme, o.xLabel);
  const plot = {
    x: area.x + left,
    y: area.y,
    w: Math.max(0, area.w - left - 4),
    h: Math.max(0, area.h - bottom),
  };
  const rb = bandScale(data.rows.length, [plot.y, plot.y + plot.h], {
    paddingInner: 0,
    paddingOuter: 0,
  });
  const cb = bandScale(data.cols.length, [plot.x, plot.x + plot.w], {
    paddingInner: 0,
    paddingOuter: 0,
  });
  const marks: Mark<HeatDatum>[] = [];
  const show = o.showValues ?? true;
  const span = d1 - d0 || 1;
  data.values.forEach((row, r) => {
    for (let c = 0; c < data.cols.length; c++) {
      const v = row[c];
      if (!Number.isFinite(v)) continue;
      const fill = heatColor(theme, (v - d0) / span);
      const cell = { x: cb.start(c), y: rb.start(r), w: cb.bandwidth, h: rb.bandwidth };
      s.rect(cell.x, cell.y, cell.w, cell.h, { fill });
      marks.push({ ...cell, datum: { row: r, col: c, value: v } });
      if (show) {
        const label = fmtv(v);
        // Only label cells the text fits in.
        if (cell.h >= theme.fontSize + 2 && s.measureText(label, style) + 4 <= cell.w) {
          s.text(cell.x + cell.w / 2, cell.y + cell.h / 2, label, {
            ...style,
            color: contrastText(fill),
            align: 'middle',
            baseline: 'middle',
          });
        }
      }
    }
  });
  drawAxis(s, {
    orient: 'left',
    x: plot.x,
    y: plot.y,
    length: plot.h,
    ticks: bandTicks(rb, data.rows),
    theme,
    tickSize: 0,
    label: o.yLabel,
  });
  drawAxis(s, {
    orient: 'bottom',
    x: plot.x,
    y: plot.y + plot.h,
    length: plot.w,
    ticks: bandTicks(cb, data.cols),
    theme,
    tickSize: 0,
    label: o.xLabel,
  });
  return { plot, marks, legend: frame.legend };
}
