// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

import { describe, expect, it } from 'vitest';
import { defaultConfig, validateConfig } from '../src/core/config';
import { fromObjects } from '../src/core/source';
import { rows } from './fixtures';

const src = fromObjects(rows);

describe('validateConfig', () => {
  it('accepts the default and round-trips JSON', () => {
    const c = {
      ...defaultConfig(),
      rows: ['task'],
      derived: [{ name: 'b', fn: 'timeBin', attr: 't', width: 10 }],
      cols: ['b'],
    };
    const r = validateConfig(JSON.parse(JSON.stringify(c)), src);
    expect(r).toEqual({ ok: true, config: c });
  });

  it('fills missing optional fields', () => {
    const r = validateConfig({ v: 1, rows: ['task'] });
    expect(r.ok && r.config).toMatchObject({
      cols: [],
      aggregator: { name: 'count' },
      renderer: 'table',
      sort: { rows: 'key-asc' },
    });
  });

  it('reports shape errors', () => {
    expect(validateConfig(null)).toEqual({
      ok: false,
      errors: ['configuration must be an object'],
    });
    const r = validateConfig({
      v: 2,
      rows: 'task',
      renderer: 'pie',
      sort: { rows: 'up' },
      filters: { a: { include: 'x' } },
    });
    expect(r.ok).toBe(false);
    if (!r.ok) {
      expect(r.errors).toEqual(
        expect.arrayContaining([
          'unsupported version: 2',
          'rows must be an array of attribute names',
          'unknown renderer: pie',
          'sort.rows must be one of key-asc, key-desc, value-asc, value-desc',
          'filters.a.include must be strings',
        ]),
      );
    }
  });

  it('checks names against a source', () => {
    const r = validateConfig(
      {
        v: 1,
        rows: ['task', 'task'],
        cols: ['nope'],
        aggregator: { name: 'sum', attr: 'kind' },
        derived: [{ name: 'x', fn: 'topN', attr: 'size' }],
      },
      src,
    );
    expect(r.ok).toBe(false);
    if (!r.ok) {
      expect(r.errors).toEqual(
        expect.arrayContaining([
          'attribute task is used twice',
          'unknown attribute: nope',
          'aggregator sum needs a number attribute, kind is a category',
          'derived x: topN does not accept number',
        ]),
      );
    }
    const missing = validateConfig({ v: 1, aggregator: { name: 'sum' } });
    expect(missing.ok === false && missing.errors).toEqual(['aggregator sum needs an attribute']);
    const unknownFn = validateConfig({ v: 1, derived: [{ name: 'x', fn: 'zz', attr: 't' }] });
    expect(unknownFn.ok === false && unknownFn.errors).toEqual(['derived[0]: unknown function zz']);
  });
});
