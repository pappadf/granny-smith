// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// Scale check: grouping a million records must stay well inside interactive
// time (the engine is aimed at ten million).  Generous bounds, so a slow CI
// runner does not flake; the timings are printed.

import { describe, expect, it } from 'vitest';
import { computePivot } from '../src/core/engine';
import { ColumnSource } from '../src/core/source';
import { cfg } from './fixtures';

const N = 1_000_000;

// A million records: three category columns, a time and a size.
function big(): ColumnSource {
  const task = new Uint32Array(N);
  const kind = new Uint32Array(N);
  const site = new Uint32Array(N);
  const t = new Float64Array(N);
  const size = new Float64Array(N);
  let seed = 1;
  for (let i = 0; i < N; i++) {
    // A small LCG: deterministic, cheap.
    seed = (seed * 1103515245 + 12345) >>> 0;
    // High bits: an LCG's low bits have short periods.
    task[i] = (seed >>> 16) % 40;
    kind[i] = (seed >>> 20) % 6;
    site[i] = (seed >>> 8) % 500;
    t[i] = i * 13;
    size[i] = seed % 4096;
  }
  const names = (p: string, n: number) => Array.from({ length: n }, (_, i) => `${p}${i}`);
  return new ColumnSource(N, {
    task: { type: 'category', codes: task, dictionary: names('task', 40) },
    kind: { type: 'category', codes: kind, dictionary: names('kind', 6) },
    site: { type: 'category', codes: site, dictionary: names('site', 500) },
    t: { type: 'time', values: t },
    size: { type: 'number', values: size },
  });
}

describe('engine at scale', () => {
  const src = big();

  it('groups 1e6 records by two attributes quickly', () => {
    const t0 = performance.now();
    const r = computePivot(
      src,
      cfg({ rows: ['task'], cols: ['kind'], aggregator: { name: 'sum', attr: 'size' } }),
    );
    const ms = performance.now() - t0;
    console.log(`1e6 rows, task x kind, sum: ${ms.toFixed(0)} ms`);
    expect(r.rowKeys.length).toBe(40);
    expect(r.colKeys.length).toBe(6);
    expect(r.records).toBe(N);
    expect(ms).toBeLessThan(3000);
  });

  it('groups 1e6 records three deep with a time bin and a filter', () => {
    const t0 = performance.now();
    const r = computePivot(
      src,
      cfg({
        derived: [{ name: 'bin', fn: 'timeBin', attr: 't', width: 1_000_000 }],
        rows: ['task', 'site'],
        cols: ['bin'],
        filters: { kind: { exclude: ['kind0'] } },
      }),
    );
    const ms = performance.now() - t0;
    console.log(`1e6 rows, task/site x bin, filtered count: ${ms.toFixed(0)} ms`);
    expect(r.colKeys.length).toBe(13);
    expect(r.grandTotal).toBe(r.records);
    expect(ms).toBeLessThan(5000);
  });
});
