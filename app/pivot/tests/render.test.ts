// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

import { describe, expect, it, vi } from 'vitest';
import { exportSvg, hitTest, SvgSurface } from '@granny-smith/draw';
import { computePivot } from '../src/core/engine';
import { fromObjects } from '../src/core/source';
import {
  drawPivotChart,
  isChartRenderer,
  pivotChartData,
  pivotDrawFn,
  wholeValues,
} from '../src/render/chart';
import { formatValue, renderTable, TABLE_CSS } from '../src/render/table';
import { cfg, rows } from './fixtures';

const src = fromObjects(rows);
const result = computePivot(src, cfg({ rows: ['task'], cols: ['kind'] }));

describe('table renderer', () => {
  it('renders headers, cells and totals', () => {
    const host = document.createElement('div');
    document.body.appendChild(host);
    const t = renderTable(host, result);
    const table = host.querySelector('table')!;
    const head = [...table.tHead!.rows].map((r) => [...r.cells].map((c) => c.textContent));
    expect(head).toEqual([
      ['kind', 'fault', 'read', 'write', 'Totals'],
      ['task', ''],
    ]);
    const body = [...table.tBodies[0].rows].map((r) => [...r.cells].map((c) => c.textContent));
    expect(body).toEqual([
      ['Finder', '1', '2', '1', '4'],
      ['MacWrite', '', '1', '2', '3'],
      ['System', '1', '', '', '1'],
    ]);
    const foot = [...table.tFoot!.rows[0].cells].map((c) => c.textContent);
    expect(foot).toEqual(['Totals', '2', '3', '3', '8']);
    expect(document.getElementById('pvt-table-css')).not.toBeNull();
    t.destroy();
    expect(host.children).toHaveLength(0);
  });

  it('virtualises rows and shades a heatmap', () => {
    const many = fromObjects(
      Array.from({ length: 1000 }, (_, i) => ({ k: `k${String(i).padStart(4, '0')}`, v: i })),
    );
    const r = computePivot(many, cfg({ rows: ['k'], aggregator: { name: 'sum', attr: 'v' } }));
    const host = document.createElement('div');
    const t = renderTable(host, r, { heatmap: 'all', rowHeight: 20, overscan: 5 });
    const body = host.querySelector('tbody')!;
    // jsdom reports no viewport height: one screenful (800 px / 20) plus overscan, and a spacer.
    const data = body.querySelectorAll('tr:not(.pvt-spacer)');
    expect(data.length).toBe(45);
    const spacer = body.querySelector('tr.pvt-spacer') as HTMLElement;
    expect(spacer.style.height).toBe(`${(1000 - 45) * 20}px`);
    const cells = body.querySelectorAll('td.pvt-val');
    expect((cells[0] as HTMLElement).style.background).toMatch(/, 0\)$/);
    expect((cells[44] as HTMLElement).style.background).toMatch(/rgba/);
    t.destroy();
  });

  it('reports cell clicks and repeats nested labels only where they change', () => {
    const nested = computePivot(src, cfg({ rows: ['task', 'kind'] }));
    const onCellClick = vi.fn();
    const host = document.createElement('div');
    renderTable(host, nested, { onCellClick });
    const first = [...host.querySelectorAll('tbody tr')]
      .slice(0, 3)
      .map((r) => r.querySelector('th')!.textContent);
    expect(first).toEqual(['Finder', '', '']);
    (host.querySelector('td[data-row="1"]') as HTMLElement).click();
    expect(onCellClick).toHaveBeenCalledWith({ row: 1, col: 0, value: 2 });
  });

  it('formats values', () => {
    expect(formatValue(1234567)).toBe('1,234,567');
    expect(formatValue(1.23456)).toBe('1.235');
    expect(formatValue(NaN)).toBe('');
  });
});

describe('chart renderers', () => {
  it('maps rows to categories and columns to series', () => {
    const d = pivotChartData(result);
    expect(d.categories).toEqual(['Finder', 'MacWrite', 'System']);
    expect(d.series.map((s) => s.name)).toEqual(['fault', 'read', 'write']);
    expect(Array.from(d.series[1].values)).toEqual([2, 1, 0]);
  });

  it('draws each chart kind with marks keyed by cell', () => {
    for (const kind of ['bars-stacked', 'bars-grouped', 'line', 'heatmap'] as const) {
      expect(isChartRenderer(kind)).toBe(true);
      const s = new SvgSurface({ width: 400, height: 300 });
      const layout = drawPivotChart(s, result, kind, { title: kind });
      expect(layout.marks.length).toBeGreaterThan(0);
      const m = layout.marks.find((x) => x.datum.row === 0 && x.datum.col === 1)!;
      expect(m.datum.value).toBe(2);
      expect(hitTest(layout.marks, m.x + m.w / 2, m.y + m.h / 2)?.datum.row).toBe(0);
      expect(s.toString()).toContain(`>${kind}</text>`);
    }
    expect(isChartRenderer('table')).toBe(false);
  });

  it('exports a chart as SVG with title and legend', () => {
    const svg = exportSvg(pivotDrawFn(result, 'bars-stacked'), {
      width: 500,
      height: 300,
      title: 'Faults',
      theme: 'dark',
    });
    expect(svg).toContain('<title>Faults</title>');
    expect(svg).toContain('>write</text>');
    const noLegend = exportSvg(pivotDrawFn(result, 'bars-stacked'), {
      width: 500,
      height: 300,
      legend: false,
    });
    expect(noLegend).not.toContain('>write</text>');
  });
});

describe('chart value axis', () => {
  it('ticks whole counts at whole numbers only', () => {
    // Every task once: counts of 1, which a plain axis ticks 0.2 apart
    const once = computePivot(
      fromObjects([{ task: 'a' }, { task: 'b' }, { task: 'c' }]),
      cfg({ rows: ['task'] }),
    );
    expect(wholeValues(once)).toBe(true);
    for (const kind of ['bars-stacked', 'line'] as const) {
      const s = new SvgSurface({ width: 400, height: 300 });
      drawPivotChart(s, once, kind);
      const svg = s.toString();
      expect(svg).toContain('>1</text>');
      expect(svg).not.toMatch(/>0\.[2468]<\/text>/);
      // (without it the axis ticks 0.2 apart)
      const plain = new SvgSurface({ width: 400, height: 300 });
      drawPivotChart(plain, once, kind, { integer: false });
      expect(plain.toString()).toMatch(/>0\.[2468]<\/text>/);
    }
  });

  it('keeps fractional ticks for averages and shares', () => {
    const avg = computePivot(
      src,
      cfg({ rows: ['task'], aggregator: { name: 'average', attr: 'size' } }),
    );
    expect(wholeValues(avg)).toBe(false);
    const share = computePivot(
      src,
      cfg({ rows: ['task'], aggregator: { name: 'countShareTotal' } }),
    );
    expect(wholeValues(share)).toBe(false);
  });
});

describe('table sticky rows', () => {
  it('lays the header colour over the background, so rows never show through', () => {
    for (const sel of [
      '.pvt-table thead th{',
      '.pvt-table tfoot td,.pvt-table tfoot th{',
      'td.pvt-total{',
    ]) {
      const rule = TABLE_CSS.slice(TABLE_CSS.indexOf(sel)).split('}')[0];
      expect(rule).toContain('background-color:var(--pvt-bg');
      expect(rule).toContain('background-image:linear-gradient(');
    }
  });
});
