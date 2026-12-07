// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

import { describe, expect, it } from 'vitest';
import {
  formatPercent,
  getAggregator,
  listAggregators,
  registerAggregator,
} from '../src/core/aggregators';
import { cellValue, computePivot } from '../src/core/engine';
import { fromObjects } from '../src/core/source';
import { cfg, rows } from './fixtures';

const src = fromObjects(rows);

// Aggregate by task with an aggregator.
function byTask(name: string, attr?: string) {
  return computePivot(src, cfg({ rows: ['task'], aggregator: attr ? { name, attr } : { name } }));
}

describe('aggregators', () => {
  it('sum', () => {
    const r = byTask('sum', 'size');
    expect(Array.from(r.cells)).toEqual([37, 44, 7]);
    expect(r.grandTotal).toBe(88);
  });

  it('average', () => {
    const r = byTask('average', 'size');
    expect(Array.from(r.cells)).toEqual([37 / 4, 44 / 3, 7]);
    expect(r.grandTotal).toBe(11);
  });

  it('min and max', () => {
    expect(Array.from(byTask('min', 'size').cells)).toEqual([2, 1, 7]);
    expect(Array.from(byTask('max', 'size').cells)).toEqual([20, 40, 7]);
  });

  it('distinct count of a category and of a number', () => {
    expect(Array.from(byTask('distinct', 'kind').cells)).toEqual([3, 2, 1]);
    expect(byTask('distinct', 'kind').grandTotal).toBe(3);
    expect(Array.from(byTask('distinct', 'size').cells)).toEqual([4, 3, 1]);
  });

  it('skips missing numbers', () => {
    const s = fromObjects([
      { a: 'x', v: 1 },
      { a: 'x', v: null },
      { a: 'x', v: 3 },
    ]);
    const r = computePivot(s, cfg({ aggregator: { name: 'average', attr: 'v' } }));
    expect(r.grandTotal).toBe(2);
  });

  it('share of total, row and column', () => {
    const base = { rows: ['task'], cols: ['kind'] };
    const total = computePivot(src, cfg({ ...base, aggregator: { name: 'countShareTotal' } }));
    expect(cellValue(total, 0, 1)).toBe(2 / 8);
    expect(total.rowTotals[0]).toBe(4 / 8);
    expect(total.grandTotal).toBe(1);
    const row = computePivot(src, cfg({ ...base, aggregator: { name: 'countShareRow' } }));
    expect(cellValue(row, 0, 1)).toBe(2 / 4);
    expect(Array.from(row.rowTotals)).toEqual([1, 1, 1]);
    expect(row.colTotals[1]).toBe(3 / 8);
    const col = computePivot(src, cfg({ ...base, aggregator: { name: 'countShareCol' } }));
    expect(cellValue(col, 0, 1)).toBe(2 / 3);
    expect(Array.from(col.colTotals)).toEqual([1, 1, 1]);
    const sumRow = computePivot(
      src,
      cfg({ ...base, aggregator: { name: 'sumShareRow', attr: 'size' } }),
    );
    expect(cellValue(sumRow, 0, 1)).toBe(30 / 37);
    const sumTotal = computePivot(
      src,
      cfg({ ...base, aggregator: { name: 'sumShareTotal', attr: 'size' } }),
    );
    expect(sumTotal.colTotals[1]).toBe(70 / 88);
    const sumCol = computePivot(
      src,
      cfg({ ...base, aggregator: { name: 'sumShareCol', attr: 'size' } }),
    );
    expect(cellValue(sumCol, 1, 2)).toBe(4 / 9);
    expect(formatPercent(0.25)).toBe('25.0%');
  });

  it('accepts registered aggregators', () => {
    registerAggregator({
      name: 'range',
      label: 'Range',
      input: 'number',
      weighted: false,
      create(input, slots) {
        const lo = new Float64Array(slots).fill(Infinity);
        const hi = new Float64Array(slots).fill(-Infinity);
        const v = input.values!;
        return {
          add: (s, r) => {
            lo[s] = Math.min(lo[s], v[r]);
            hi[s] = Math.max(hi[s], v[r]);
          },
          value: (s) => hi[s] - lo[s],
        };
      },
    });
    expect(getAggregator('range')?.label).toBe('Range');
    expect(listAggregators().map((a) => a.name)).toContain('range');
    expect(Array.from(byTask('range', 'size').cells)).toEqual([18, 39, 0]);
  });

  it('refuses a number aggregator over a category', () => {
    expect(() => byTask('sum', 'kind')).toThrow(/number/);
    expect(() => byTask('sum')).toThrow(/needs an attribute/);
    expect(() => byTask('nope')).toThrow(/Unknown aggregator/);
  });
});
