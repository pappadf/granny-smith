// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

import { describe, expect, it } from 'vitest';
import { ColumnSource, fromObjects, MISSING_LABEL } from '../src/core/source';

describe('fromObjects', () => {
  it('infers categories, numbers and times', () => {
    const s = fromObjects([
      { a: 'x', n: 1, d: new Date(0), mixed: 1 },
      { a: 'y', n: 2.5, d: new Date(1000), mixed: 'two' },
      { a: 'x', n: null, d: null },
    ]);
    expect(s.length).toBe(3);
    expect(s.attributes).toEqual([
      { name: 'a', type: 'category' },
      { name: 'n', type: 'number' },
      { name: 'd', type: 'time' },
      { name: 'mixed', type: 'category' },
    ]);
    expect(Array.from(s.codes('a'))).toEqual([0, 1, 0]);
    expect(s.dictionary('a')).toEqual(['x', 'y']);
    expect(Array.from(s.values('n'))).toEqual([1, 2.5, NaN]);
    expect(Array.from(s.values('d'))).toEqual([0, 1000, NaN]);
    expect(s.dictionary('mixed')).toEqual(['1', 'two', MISSING_LABEL]);
  });

  it('honours forced types and an attribute list', () => {
    const s = fromObjects([{ a: 1, b: 'q' }], { types: { a: 'category' }, attributes: ['a'] });
    expect(s.attributes).toEqual([{ name: 'a', type: 'category' }]);
    expect(s.dictionary('a')).toEqual(['1']);
  });

  it('rejects the wrong accessor for a type', () => {
    const s = new ColumnSource(1, { n: { type: 'number', values: new Float64Array([1]) } });
    expect(() => s.codes('n')).toThrow(/not a category/);
    expect(() => s.values('zz')).toThrow(/Unknown attribute/);
  });
});
