// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

import { describe, expect, it } from 'vitest';
import { computePivot, type PivotResult } from '../src/core/engine';
import { ColumnSource } from '../src/core/source';
import type { BinnedColumn, PivotSource } from '../src/core/types';
import { cfg } from './fixtures';

// A raw source of n records: time t (µs), task category, size number.
function raw(n: number): ColumnSource {
  const t = new Float64Array(n);
  const task = new Uint32Array(n);
  const size = new Float64Array(n);
  for (let i = 0; i < n; i++) {
    t[i] = 1000 + i * 37;
    task[i] = (i * 7) % 3;
    size[i] = (i % 11) + 1;
  }
  return new ColumnSource(n, {
    t: { type: 'time', values: t },
    task: { type: 'category', codes: task, dictionary: ['Finder', 'MacWrite', 'System'] },
    size: { type: 'number', values: size },
  });
}

// Pre-bin a raw source the way a host with rollups would.
function rollup(src: ColumnSource, width: number): BinnedColumn {
  const t = src.values('t');
  const task = src.codes('task');
  const size = src.values('size');
  let lo = Infinity;
  let hi = -Infinity;
  for (const v of t) {
    lo = Math.min(lo, Math.floor(v / width));
    hi = Math.max(hi, Math.floor(v / width));
  }
  const nb = hi - lo + 1;
  const nd = 3;
  const col: BinnedColumn = {
    start: lo * width,
    width,
    counts: new Float64Array(nb),
    sums: { size: new Float64Array(nb) },
    by: { task: { counts: new Float64Array(nb * nd), sums: { size: new Float64Array(nb * nd) } } },
  };
  for (let i = 0; i < t.length; i++) {
    const b = Math.floor(t[i] / width) - lo;
    col.counts[b]++;
    col.sums!.size[b] += size[i];
    col.by!.task.counts[b * nd + task[i]]++;
    col.by!.task.sums!.size[b * nd + task[i]] += size[i];
  }
  return col;
}

// A source that answers binned() and records whether raw times were read.
function withRollups(src: ColumnSource) {
  const log = { rawTimeReads: 0, binnedCalls: 0 };
  const s: PivotSource = {
    length: src.length,
    attributes: src.attributes,
    codes: (a) => src.codes(a),
    dictionary: (a) => src.dictionary(a),
    values: (a) => {
      if (a === 't') log.rawTimeReads++;
      return src.values(a);
    },
    binned: (attr, width) => {
      log.binnedCalls++;
      return attr === 't' ? rollup(src, width) : undefined;
    },
  };
  return { s, log };
}

// The comparable parts of a result.
function plain(r: PivotResult) {
  return {
    rowKeys: r.rowKeys,
    colKeys: r.colKeys,
    cells: Array.from(r.cells),
    rowTotals: Array.from(r.rowTotals),
    colTotals: Array.from(r.colTotals),
    grandTotal: r.grandTotal,
    records: r.records,
  };
}

const bin = { name: 'bin', fn: 'timeBin', attr: 't', width: 500 };

describe('binned path', () => {
  const base = raw(400);

  it('answers a time bin from rollups, matching the raw answer', () => {
    const { s, log } = withRollups(base);
    for (const aggregator of [
      { name: 'count' },
      { name: 'sum', attr: 'size' },
      { name: 'average', attr: 'size' },
      { name: 'countShareRow' },
    ]) {
      const c = cfg({ derived: [bin], rows: ['bin'], cols: ['task'], aggregator });
      const fast = computePivot(s, c);
      const slow = computePivot(base, c);
      expect(fast.binned).toBe(true);
      expect(slow.binned).toBe(false);
      expect(plain(fast)).toEqual(plain(slow));
    }
    // Single bin dimension, and a filter on the breakdown attribute.
    const c2 = cfg({ derived: [bin], cols: ['bin'], filters: { task: { exclude: ['System'] } } });
    expect(plain(computePivot(s, c2))).toEqual(plain(computePivot(base, c2)));
    expect(log.rawTimeReads).toBe(0);
  });

  it('falls back to raw rows when the configuration needs them', () => {
    const { s, log } = withRollups(base);
    // max cannot read sums.
    expect(
      computePivot(
        s,
        cfg({ derived: [bin], rows: ['bin'], aggregator: { name: 'max', attr: 'size' } }),
      ).binned,
    ).toBe(false);
    // A range filter on another attribute needs the rows.
    expect(
      computePivot(s, cfg({ derived: [bin], rows: ['bin'], filters: { size: { min: 3 } } })).binned,
    ).toBe(false);
    // A width the host does not serve.
    const other = { ...withRollups(base).s, binned: () => undefined };
    expect(computePivot(other, cfg({ derived: [bin], rows: ['bin'] })).binned).toBe(false);
    expect(log.rawTimeReads).toBeGreaterThan(0);
  });
});
