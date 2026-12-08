// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// Chart renderers for a pivot result: stacked and grouped bars, line and
// heatmap, drawn through a @granny-smith/draw Surface so the same drawing
// shows live on a canvas and exports as SVG or PNG.

import {
  drawBarChart,
  drawHeatmap,
  drawLineChart,
  type ChartLayout,
  type ChartOptions,
  type DrawFn,
  type Series,
  type Surface,
} from '@granny-smith/draw';
import { getAggregator } from '../core/aggregators.js';
import type { RendererName } from '../core/config.js';
import { joinKey, type PivotResult } from '../core/engine.js';

// The chart kinds a pivot draws.
export type PivotChartKind = 'bars-stacked' | 'bars-grouped' | 'line' | 'heatmap';

// True when a renderer is a chart (not a table).
export function isChartRenderer(name: RendererName): name is PivotChartKind {
  return (
    name === 'bars-stacked' || name === 'bars-grouped' || name === 'line' || name === 'heatmap'
  );
}

// Options of a pivot chart: the draw package's chart options.
export type PivotChartOptions = ChartOptions;

// Category and series view of a result: row keys along x, one series per column key.
export interface PivotChartData {
  categories: string[];
  series: Series[];
}

// Label of a key, or a fallback when the axis has no attributes.
function keyLabel(key: readonly string[], fallback: string): string {
  return key.length ? joinKey(key) : fallback;
}

// The result as categories (row keys) and series (column keys); empty cells are 0.
export function pivotChartData(result: PivotResult): PivotChartData {
  const nC = result.colKeys.length;
  const categories = result.rowKeys.map((k) => keyLabel(k, 'All'));
  const series = result.colKeys.map((k, c) => {
    const values = new Float64Array(result.rowKeys.length);
    for (let r = 0; r < values.length; r++) {
      const v = result.cells[r * nC + c];
      values[r] = Number.isFinite(v) ? v : 0;
    }
    return { name: keyLabel(k, result.aggregator.label), values };
  });
  return { categories, series };
}

// The value format of a result's aggregator.
export function valueFormatOf(result: PivotResult): ((v: number) => string) | undefined {
  return getAggregator(result.aggregator.name)?.format;
}

// The default axis title for values: "Sum of size", "Count".
export function valueTitle(result: PivotResult): string {
  return result.aggregator.attr
    ? `${result.aggregator.label} of ${result.aggregator.attr}`
    : result.aggregator.label;
}

// Whether every value of a result is a whole number (counts, sums of
// counts): its value axis then ticks at whole numbers only
export function wholeValues(result: PivotResult): boolean {
  if (getAggregator(result.aggregator.name)?.share) return false;
  for (const v of result.cells) if (Number.isFinite(v) && !Number.isInteger(v)) return false;
  return true;
}

// What a pivot-chart mark stands for: a cell by row and column index.
export interface PivotMark {
  row: number;
  col: number;
  value: number;
}

// Draw a result as a chart; returns the layout with marks keyed by cell.
export function drawPivotChart(
  s: Surface,
  result: PivotResult,
  kind: PivotChartKind,
  opts: PivotChartOptions = {},
): ChartLayout<PivotMark> {
  const o: ChartOptions = {
    valueFormat: valueFormatOf(result),
    xLabel: result.rowAttrs.join(' / ') || undefined,
    yLabel: kind === 'heatmap' ? undefined : valueTitle(result),
    integer: wholeValues(result),
    ...opts,
  };
  if (kind === 'heatmap') {
    const nC = result.colKeys.length;
    const values = result.rowKeys.map((_, r) => result.cells.subarray(r * nC, r * nC + nC));
    const layout = drawHeatmap(
      s,
      {
        rows: result.rowKeys.map((k) => keyLabel(k, 'All')),
        cols: result.colKeys.map((k) => keyLabel(k, result.aggregator.label)),
        values,
      },
      {
        ...o,
        xLabel: result.colAttrs.join(' / ') || undefined,
        yLabel: result.rowAttrs.join(' / ') || undefined,
      },
    );
    return {
      ...layout,
      marks: layout.marks.map((m) => ({
        ...m,
        datum: { row: m.datum.row, col: m.datum.col, value: m.datum.value },
      })),
    };
  }
  const data = pivotChartData(result);
  if (kind === 'line') {
    const layout = drawLineChart(
      s,
      { x: data.categories, series: data.series },
      { ...o, xType: 'category' },
    );
    return {
      ...layout,
      marks: layout.marks.map((m) => ({
        ...m,
        datum: { row: m.datum.index, col: m.datum.series, value: m.datum.value },
      })),
    };
  }
  const layout = drawBarChart(s, data, {
    ...o,
    mode: kind === 'bars-grouped' ? 'grouped' : 'stacked',
  });
  return {
    ...layout,
    marks: layout.marks.map((m) => ({
      ...m,
      datum: { row: m.datum.category, col: m.datum.series, value: m.datum.value },
    })),
  };
}

// A draw function for exportSvg / exportPng that draws a result as a chart.
export function pivotDrawFn(
  result: PivotResult,
  kind: PivotChartKind,
  opts: PivotChartOptions = {},
): DrawFn {
  return (s, ctx) => {
    drawPivotChart(s, result, kind, {
      ...opts,
      theme: ctx.theme,
      title: ctx.title ?? opts.title,
      legend: ctx.legend,
    });
  };
}
