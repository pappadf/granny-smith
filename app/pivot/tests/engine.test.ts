// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

import { describe, expect, it } from 'vitest';
import { cellValue, computePivot } from '../src/core/engine';
import { fromObjects } from '../src/core/source';
import { cfg, rows } from './fixtures';

const src = fromObjects(rows);

describe('engine grouping and totals', () => {
  it('counts every record with nothing grouped', () => {
    const r = computePivot(src, cfg({}));
    expect(r.rowKeys).toEqual([[]]);
    expect(r.colKeys).toEqual([[]]);
    expect(Array.from(r.cells)).toEqual([8]);
    expect(r.grandTotal).toBe(8);
    expect(r.records).toBe(8);
  });

  it('groups rows by columns with totals', () => {
    const r = computePivot(src, cfg({ rows: ['task'], cols: ['kind'] }));
    expect(r.rowKeys).toEqual([['Finder'], ['MacWrite'], ['System']]);
    expect(r.colKeys).toEqual([['fault'], ['read'], ['write']]);
    expect(cellValue(r, 0, 1)).toBe(2); // Finder / read
    expect(cellValue(r, 1, 2)).toBe(2); // MacWrite / write
    expect(cellValue(r, 2, 1)).toBeNaN(); // System / read: no record
    expect(Array.from(r.rowTotals)).toEqual([4, 3, 1]);
    expect(Array.from(r.colTotals)).toEqual([2, 3, 3]);
    expect(r.grandTotal).toBe(8);
  });

  it('nests several attributes on one axis', () => {
    const r = computePivot(src, cfg({ rows: ['task', 'kind'] }));
    expect(r.rowKeys).toEqual([
      ['Finder', 'fault'],
      ['Finder', 'read'],
      ['Finder', 'write'],
      ['MacWrite', 'read'],
      ['MacWrite', 'write'],
      ['System', 'fault'],
    ]);
    expect(Array.from(r.cells)).toEqual([1, 2, 1, 1, 2, 1]);
  });

  it('groups a number attribute by its distinct values, numerically', () => {
    const s = fromObjects([{ n: 10 }, { n: 9 }, { n: 10 }, { n: 100 }]);
    const r = computePivot(s, cfg({ rows: ['n'] }));
    expect(r.rowKeys).toEqual([['9'], ['10'], ['100']]);
    expect(Array.from(r.cells)).toEqual([1, 2, 1]);
  });

  it('sorts by key descending and by value', () => {
    const desc = computePivot(
      src,
      cfg({ rows: ['task'], sort: { rows: 'key-desc', cols: 'key-asc' } }),
    );
    expect(desc.rowKeys.map((k) => k[0])).toEqual(['System', 'MacWrite', 'Finder']);
    const byValue = computePivot(
      src,
      cfg({ rows: ['task'], cols: ['kind'], sort: { rows: 'value-asc', cols: 'value-desc' } }),
    );
    expect(byValue.rowKeys.map((k) => k[0])).toEqual(['System', 'MacWrite', 'Finder']);
    expect(Array.from(byValue.rowTotals)).toEqual([1, 3, 4]);
    // Columns by total, descending; ties keep key order.
    expect(byValue.colKeys.map((k) => k[0])).toEqual(['read', 'write', 'fault']);
    // Cells move with their keys.
    expect(cellValue(byValue, 2, 0)).toBe(2); // Finder / read
    expect(cellValue(byValue, 1, 1)).toBe(2); // MacWrite / write
  });

  it('sorts labels naturally', () => {
    const s = fromObjects([{ a: 'item10' }, { a: 'item9' }, { a: 'Item1' }]);
    const r = computePivot(s, cfg({ rows: ['a'] }));
    expect(r.rowKeys.map((k) => k[0])).toEqual(['Item1', 'item9', 'item10']);
  });

  it('rejects results beyond the cell limit', () => {
    const s = fromObjects(Array.from({ length: 50 }, (_, i) => ({ a: `a${i}`, b: `b${i}` })));
    expect(() => computePivot(s, cfg({ rows: ['a'], cols: ['b'] }), { maxCells: 100 })).toThrow(
      /too large/,
    );
  });

  it('returns no keys for an empty source', () => {
    const r = computePivot(fromObjects([]), cfg({}));
    expect(r.rowKeys).toEqual([]);
    expect(r.records).toBe(0);
    expect(r.grandTotal).toBeNaN();
  });
});

describe('filters', () => {
  it('excludes and includes category values', () => {
    const ex = computePivot(
      src,
      cfg({ rows: ['task'], filters: { kind: { exclude: ['fault'] } } }),
    );
    expect(ex.records).toBe(6);
    expect(ex.rowKeys.map((k) => k[0])).toEqual(['Finder', 'MacWrite']);
    const inc = computePivot(src, cfg({ filters: { task: { include: ['System', 'MacWrite'] } } }));
    expect(inc.grandTotal).toBe(4);
  });

  it('filters numbers by range', () => {
    const r = computePivot(src, cfg({ filters: { size: { min: 5, max: 20 } } }));
    expect(r.records).toBe(4); // 10, 20, 5, 7
  });

  it('treats an empty include list as nothing', () => {
    const r = computePivot(src, cfg({ filters: { task: { include: [] } } }));
    expect(r.records).toBe(0);
  });
});
