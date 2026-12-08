// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

import { describe, expect, it } from 'vitest';
import { drawBarChart, drawHeatmap, drawLineChart } from '../src/charts';
import { drawLanes } from '../src/lanes';
import { hitTest, marksInRect } from '../src/layout';
import { SvgSurface } from '../src/svg';
import { darkTheme } from '../src/theme';
import { exportPng, exportSvg } from '../src/export';
import { drawLegend } from '../src/guides';

const data = {
  categories: ['a', 'b', 'c'],
  series: [
    { name: 'x', values: [1, 2, 3] },
    { name: 'y', values: [4, 0, 1] },
  ],
};

describe('bar chart', () => {
  it('stacks segments on top of each other', () => {
    const s = new SvgSurface({ width: 300, height: 200 });
    const layout = drawBarChart(s, data, { mode: 'stacked', title: 'T' });
    // Zero values draw nothing: 5 segments.
    expect(layout.marks).toHaveLength(5);
    const a = layout.marks.filter((m) => m.datum.category === 0);
    expect(a.map((m) => m.datum.base)).toEqual([0, 1]);
    // The second segment sits directly on top of the first.
    expect(a[1].y + a[1].h).toBeCloseTo(a[0].y);
    expect(a[0].x).toBe(a[1].x);
    // Every mark lies inside the plot.
    for (const m of layout.marks) {
      expect(m.x).toBeGreaterThanOrEqual(layout.plot.x - 0.01);
      expect(m.x + m.w).toBeLessThanOrEqual(layout.plot.x + layout.plot.w + 0.01);
      expect(m.y).toBeGreaterThanOrEqual(layout.plot.y - 0.01);
    }
    expect(layout.legend.map((l) => l.datum.label)).toEqual(['x', 'y']);
    expect(layout.yScale!.domain[1]).toBeGreaterThanOrEqual(5);
  });

  it('places grouped bars side by side and hit-tests them', () => {
    const s = new SvgSurface({ width: 300, height: 200 });
    const layout = drawBarChart(s, data, { mode: 'grouped', legend: false });
    const [x0, y0] = layout.marks.filter((m) => m.datum.category === 0);
    expect(y0.x).toBeCloseTo(x0.x + x0.w);
    expect(layout.legend).toHaveLength(0);
    const hit = hitTest(layout.marks, y0.x + 1, y0.y + y0.h - 1);
    expect(hit?.datum).toEqual({ category: 0, series: 1, value: 4, base: 0 });
    expect(hitTest(layout.marks, -5, -5)).toBeUndefined();
    expect(marksInRect(layout.marks, layout.plot)).toHaveLength(5);
  });

  it('stacks negative values downward', () => {
    const s = new SvgSurface({ width: 300, height: 200 });
    const layout = drawBarChart(s, {
      categories: ['a'],
      series: [
        { name: 'n', values: [-2] },
        { name: 'p', values: [3] },
      ],
    });
    const [neg, pos] = layout.marks;
    const zero = layout.yScale!.map(0);
    expect(neg.y).toBeCloseTo(zero);
    expect(pos.y + pos.h).toBeCloseTo(zero);
  });
});

describe('line and heatmap', () => {
  it('draws a line per series with point marks and gaps for NaN', () => {
    const s = new SvgSurface({ width: 300, height: 200 });
    const layout = drawLineChart(
      s,
      { x: [0, 1, 2, 3], series: [{ name: 'a', values: [1, NaN, 3, 2] }] },
      { xType: 'linear' },
    );
    expect(layout.marks.map((m) => m.datum.index)).toEqual([0, 2, 3]);
    // One single-point run (no path) and one two-point run.
    expect(s.toString().match(/<path /g)).toHaveLength(1);
    expect(layout.xScale!.map(0)).toBeCloseTo(layout.plot.x);
  });

  it('colours heatmap cells along the ramp', () => {
    const s = new SvgSurface({ width: 300, height: 200 });
    const layout = drawHeatmap(
      s,
      {
        rows: ['r0', 'r1'],
        cols: ['c0', 'c1'],
        values: [
          [0, 1],
          [2, NaN],
        ],
      },
      { theme: darkTheme },
    );
    expect(layout.marks.map((m) => m.datum.value)).toEqual([0, 1, 2]);
    const out = s.toString();
    expect(out).toContain(`fill="${darkTheme.heatLow}"`);
    expect(out).toContain(`fill="${darkTheme.heatHigh}"`);
  });
});

describe('lanes', () => {
  it('draws items on lanes, clips to the window and marks events', () => {
    const s = new SvgSurface({ width: 400, height: 120 });
    const layout = drawLanes(
      s,
      {
        lanes: [{ label: 'cpu' }, { label: 'disk' }],
        items: [
          { lane: 0, start: 0, end: 50, label: 'boot' },
          { lane: 1, start: 40, end: 40.0001 },
          { lane: 1, start: 200, end: 300 },
        ],
        markers: [{ at: 25, label: 'fault' }],
      },
      { domain: [0, 100], minItemWidth: 2 },
    );
    const items = layout.marks.filter((m) => m.datum.kind === 'item');
    expect(items.map((m) => m.datum.index)).toEqual([0, 1]);
    // A near-zero item is still visible.
    expect(items[1].w).toBe(2);
    expect(items[1].y).toBeGreaterThanOrEqual(layout.lanes[1].y);
    const marker = layout.marks.find((m) => m.datum.kind === 'marker')!;
    expect(marker.x + 3).toBeCloseTo(layout.xScale.map(25));
    expect(s.toString()).toContain('stroke-dasharray="4 3"');
  });
});

describe('export', () => {
  it('exports SVG with title, background and legend', () => {
    const svg = exportSvg(
      (s, ctx) => {
        drawBarChart(s, data, { theme: ctx.theme, title: ctx.title, legend: ctx.legend });
      },
      { width: 320, height: 200, theme: 'dark', title: 'Faults & pages' },
    );
    expect(svg.startsWith('<svg')).toBe(true);
    expect(svg).toContain('<title>Faults &amp; pages</title>');
    expect(svg).toContain(`fill="${darkTheme.background}"`);
    expect(svg).toContain('>Faults &amp; pages</text>');
  });

  it('leaves the background out when transparent', () => {
    const svg = exportSvg(() => undefined, { width: 10, height: 10, transparent: true });
    expect(svg).not.toContain('<rect');
  });

  it('refuses PNG export without a canvas', async () => {
    await expect(exportPng(() => undefined, { width: 10, height: 10 })).rejects.toThrow(/canvas/);
  });

  it('wraps a legend to the width', () => {
    const s = new SvgSurface({ width: 100, height: 100, measure: () => 40 });
    const items = [1, 2, 3].map((i) => ({ label: `s${i}`, color: '#000' }));
    const marks = drawLegend(s, items, 0, 0, 130, darkTheme);
    expect(marks[0].y).toBe(marks[1].y);
    expect(marks[2].y).toBeGreaterThan(marks[1].y);
  });
});
