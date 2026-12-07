// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// Building sources: from plain objects (the common way in), from ready
// columns, and a view adding derived columns to an existing source.

import type { AttributeType, Column, PivotAttribute, PivotSource } from './types.js';

// The label used for a missing category value.
export const MISSING_LABEL = '(none)';

// A source over ready-made columns.
export class ColumnSource implements PivotSource {
  readonly length: number;
  readonly attributes: PivotAttribute[];
  private readonly columns: Map<string, Column>;

  // Wrap named columns of equal length.
  constructor(
    length: number,
    columns: Record<string, Column>,
    labels: Record<string, string> = {},
  ) {
    this.length = length;
    this.columns = new Map(Object.entries(columns));
    this.attributes = [...this.columns].map(([name, c]) => ({
      name,
      type: c.type,
      ...(labels[name] ? { label: labels[name] } : {}),
      ...(c.type === 'category' && c.ordered ? { ordered: true } : {}),
    }));
  }

  // The column of an attribute, or an error naming it.
  private column(attr: string): Column {
    const c = this.columns.get(attr);
    if (!c) throw new Error(`Unknown attribute: ${attr}`);
    return c;
  }

  // Category codes.
  codes(attr: string): Uint32Array {
    const c = this.column(attr);
    if (c.type !== 'category') throw new Error(`Attribute ${attr} is not a category`);
    return c.codes;
  }

  // Category dictionary.
  dictionary(attr: string): string[] {
    const c = this.column(attr);
    if (c.type !== 'category') throw new Error(`Attribute ${attr} is not a category`);
    return c.dictionary;
  }

  // Number or time values.
  values(attr: string): Float64Array {
    const c = this.column(attr);
    if (c.type === 'category') throw new Error(`Attribute ${attr} is not numeric`);
    return c.values;
  }
}

// Options for fromObjects.
export interface FromObjectsOptions {
  // Force the type of some attributes; others are inferred.
  types?: Record<string, AttributeType>;
  // Only these attributes, in this order; every key seen when absent.
  attributes?: string[];
}

// Infer an attribute type from its values: numbers are numbers, Dates are
// times, anything else is a category.
function inferType(rows: readonly Record<string, unknown>[], key: string): AttributeType {
  let seen = false;
  let allNumbers = true;
  let allDates = true;
  for (const r of rows) {
    const v = r[key];
    if (v === undefined || v === null || v === '') continue;
    seen = true;
    if (typeof v !== 'number') allNumbers = false;
    if (!(v instanceof Date)) allDates = false;
    if (!allNumbers && !allDates) return 'category';
  }
  if (!seen) return 'category';
  return allDates ? 'time' : allNumbers ? 'number' : 'category';
}

// Build a source from an array of plain objects, inferring each attribute's type.
export function fromObjects(
  rows: readonly Record<string, unknown>[],
  opts: FromObjectsOptions = {},
): ColumnSource {
  // Attribute names in order of first appearance.
  let names = opts.attributes;
  if (!names) {
    const set = new Set<string>();
    for (const r of rows) for (const k of Object.keys(r)) set.add(k);
    names = [...set];
  }
  const n = rows.length;
  const columns: Record<string, Column> = {};
  for (const name of names) {
    const type = opts.types?.[name] ?? inferType(rows, name);
    if (type === 'category') {
      const codes = new Uint32Array(n);
      const dictionary: string[] = [];
      const index = new Map<string, number>();
      for (let i = 0; i < n; i++) {
        const v = rows[i][name];
        const label = v === undefined || v === null || v === '' ? MISSING_LABEL : String(v);
        let code = index.get(label);
        if (code === undefined) {
          code = dictionary.length;
          dictionary.push(label);
          index.set(label, code);
        }
        codes[i] = code;
      }
      columns[name] = { type, codes, dictionary };
    } else {
      const values = new Float64Array(n);
      for (let i = 0; i < n; i++) {
        const v = rows[i][name];
        // Dates become epoch milliseconds; anything unparsable is NaN.
        values[i] = v instanceof Date ? v.getTime() : v === null || v === '' ? NaN : Number(v);
      }
      columns[name] = { type, values };
    }
  }
  return new ColumnSource(n, columns);
}

// A source with extra (derived) columns layered over a base source.
export class ExtendedSource implements PivotSource {
  readonly length: number;
  readonly attributes: PivotAttribute[];
  readonly base: PivotSource;
  private readonly extra = new Map<string, Column>();

  // Start from a base source with no extra columns.
  constructor(base: PivotSource) {
    this.base = base;
    this.length = base.length;
    this.attributes = [...base.attributes];
  }

  // Add (or replace) a column under a name.
  add(name: string, column: Column, label?: string): void {
    this.extra.set(name, column);
    const attr: PivotAttribute = { name, type: column.type };
    if (label) attr.label = label;
    if (column.type === 'category' && column.ordered) attr.ordered = true;
    const i = this.attributes.findIndex((a) => a.name === name);
    if (i >= 0) this.attributes[i] = attr;
    else this.attributes.push(attr);
  }

  // True when a name is a derived column.
  isDerived(name: string): boolean {
    return this.extra.has(name);
  }

  // Category codes, from the extra columns first.
  codes(attr: string): Uint32Array {
    const c = this.extra.get(attr);
    if (!c) return this.base.codes(attr);
    if (c.type !== 'category') throw new Error(`Attribute ${attr} is not a category`);
    return c.codes;
  }

  // Category dictionary, from the extra columns first.
  dictionary(attr: string): string[] {
    const c = this.extra.get(attr);
    if (!c) return this.base.dictionary(attr);
    if (c.type !== 'category') throw new Error(`Attribute ${attr} is not a category`);
    return c.dictionary;
  }

  // Number or time values, from the extra columns first.
  values(attr: string): Float64Array {
    const c = this.extra.get(attr);
    if (!c) return this.base.values(attr);
    if (c.type === 'category') throw new Error(`Attribute ${attr} is not numeric`);
    return c.values;
  }
}
