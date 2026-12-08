// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

import { describe, expect, it } from 'vitest';
import { csvField, toCSV } from '../src/core/csv';
import { computePivot } from '../src/core/engine';
import { fromObjects } from '../src/core/source';
import { cfg, rows } from './fixtures';

describe('toCSV', () => {
  it('writes keys, cells and totals', () => {
    const r = computePivot(fromObjects(rows), cfg({ rows: ['task'], cols: ['kind'] }));
    expect(toCSV(r, { newline: '\n' })).toBe(
      [
        'task,fault,read,write,Totals',
        'Finder,1,2,1,4',
        'MacWrite,,1,2,3',
        'System,1,,,1',
        'Totals,2,3,3,8',
        '',
      ].join('\n'),
    );
  });

  it('labels the single value column and omits totals on request', () => {
    const r = computePivot(fromObjects(rows), cfg({ rows: ['task'] }));
    expect(toCSV(r, { totals: false })).toBe(
      'task,Count\r\nFinder,4\r\nMacWrite,3\r\nSystem,1\r\n',
    );
  });

  it('quotes separators, quotes and line breaks', () => {
    expect(csvField('a,b')).toBe('"a,b"');
    expect(csvField('say "hi"')).toBe('"say ""hi"""');
    expect(csvField('two\nlines')).toBe('"two\nlines"');
    expect(csvField('plain')).toBe('plain');
    const r = computePivot(fromObjects([{ name: 'x, "y"' }]), cfg({ rows: ['name'] }));
    expect(toCSV(r, { newline: '\n' }).split('\n')[1]).toBe('"x, ""y""",1');
  });
});
