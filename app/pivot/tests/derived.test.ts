// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

import { describe, expect, it } from 'vitest';
import { applyDerived, listDerived, registerDerived } from '../src/core/derived';
import { computePivot } from '../src/core/engine';
import { fromObjects } from '../src/core/source';
import { cfg, rows } from './fixtures';

const src = fromObjects(rows);

describe('derived attributes', () => {
  it('bins time into ordered bins aligned to zero', () => {
    const d = applyDerived(src, [{ name: 'bin', fn: 'timeBin', attr: 't', width: 20 }]);
    expect(d.dictionary('bin')).toEqual(['0', '20', '40', '60']);
    expect(Array.from(d.codes('bin'))).toEqual([0, 0, 1, 1, 2, 2, 3, 3]);
    expect(d.attributes.find((a) => a.name === 'bin')).toMatchObject({
      type: 'category',
      ordered: true,
    });
  });

  it('labels time bins as ISO dates on request', () => {
    const s = fromObjects([{ at: new Date(Date.UTC(2024, 0, 1, 10, 30)) }]);
    expect(s.attributes[0].type).toBe('time');
    const d = applyDerived(s, [
      { name: 'h', fn: 'timeBin', attr: 'at', width: 3_600_000, format: 'iso' },
    ]);
    expect(d.dictionary('h')).toEqual(['2024-01-01T10:00:00.000Z']);
  });

  it('labels time bins scaled, with fixed decimals and a unit', () => {
    const s = fromObjects([{ at: 1229000.5 }, { at: 1230400 }]);
    const d = applyDerived(s, [
      {
        name: 'b',
        fn: 'timeBin',
        attr: 'at',
        width: 1000,
        format: 'scaled',
        scale: 0.001,
        digits: 1,
        suffix: ' s',
      },
    ]);
    expect(d.dictionary('b')).toEqual(['1229.0 s', '1230.0 s']);
  });

  it('bins numbers as ranges, with missing values apart', () => {
    const s = fromObjects([{ v: 1 }, { v: 12 }, { v: null }, { v: -3 }]);
    const d = applyDerived(s, [{ name: 'b', fn: 'numBin', attr: 'v', width: 5 }]);
    expect(d.dictionary('b')).toEqual(['-5–0', '0–5', '5–10', '10–15', '(none)']);
    expect(Array.from(d.codes('b'))).toEqual([1, 3, 4, 0]);
  });

  it('keeps the top N and folds the rest into Other', () => {
    const d = applyDerived(src, [{ name: 'top', fn: 'topN', attr: 'task', n: 1 }]);
    expect(d.dictionary('top')).toEqual(['Finder', 'Other']);
    const r = computePivot(
      src,
      cfg({
        derived: [{ name: 'top', fn: 'topN', attr: 'task', n: 2, other: 'rest' }],
        rows: ['top'],
      }),
    );
    // Ordered by frequency, Other last.
    expect(r.rowKeys.map((k) => k[0])).toEqual(['Finder', 'MacWrite', 'rest']);
    expect(Array.from(r.cells)).toEqual([4, 3, 1]);
  });

  it('maps display names and merges equal names', () => {
    const r = computePivot(
      src,
      cfg({
        derived: [
          {
            name: 'app',
            fn: 'displayName',
            attr: 'task',
            map: { Finder: 'Finder (MACS)', System: 'Finder (MACS)' },
          },
        ],
        rows: ['app'],
      }),
    );
    expect(r.rowKeys.map((k) => k[0])).toEqual(['Finder (MACS)', 'MacWrite']);
    expect(Array.from(r.cells)).toEqual([5, 3]);
  });

  it('chains derived attributes and accepts registered ones', () => {
    registerDerived('parity', (s, spec) => {
      const v = s.values(spec.attr);
      const codes = new Uint32Array(v.length);
      for (let i = 0; i < v.length; i++) codes[i] = v[i] % 2;
      return { type: 'category', codes, dictionary: ['even', 'odd'] };
    });
    expect(listDerived()).toContain('parity');
    const r = computePivot(
      src,
      cfg({
        derived: [
          { name: 'p', fn: 'parity', attr: 'size' },
          { name: 'pn', fn: 'displayName', attr: 'p', map: { even: 'E' } },
        ],
        rows: ['pn'],
      }),
    );
    expect(r.rowKeys.map((k) => k[0])).toEqual(['E', 'odd']);
    expect(Array.from(r.cells)).toEqual([4, 4]);
  });

  it('refuses unknown functions, unknown inputs and wrong types', () => {
    expect(() => applyDerived(src, [{ name: 'x', fn: 'nope', attr: 't' }])).toThrow(
      /Unknown derived/,
    );
    expect(() => applyDerived(src, [{ name: 'x', fn: 'topN', attr: 'zz', n: 1 }])).toThrow(
      /unknown attribute/,
    );
    expect(() => applyDerived(src, [{ name: 'x', fn: 'topN', attr: 'size', n: 1 }])).toThrow(
      /does not accept/,
    );
    expect(() => applyDerived(src, [{ name: 'x', fn: 'timeBin', attr: 't', width: 0 }])).toThrow(
      /positive/,
    );
  });
});
