// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// The pivot configuration: a plain, versioned JSON object a host can save
// anywhere (web2 keeps it in a profile).

import { getAggregator } from './aggregators.js';
import { getDerived, type DerivedSpec } from './derived.js';
import type { AttributeType, PivotSource } from './types.js';

// The configuration format version.
export const CONFIG_VERSION = 1;

// Sort order of row or column keys.
export type SortOrder = 'key-asc' | 'key-desc' | 'value-asc' | 'value-desc';

// All sort orders, in toggle order.
export const SORT_ORDERS: readonly SortOrder[] = ['key-asc', 'key-desc', 'value-asc', 'value-desc'];

// How the result is shown.
export type RendererName =
  'table' | 'table-heatmap' | 'bars-stacked' | 'bars-grouped' | 'line' | 'heatmap';

// All renderers.
export const RENDERERS: readonly RendererName[] = [
  'table',
  'table-heatmap',
  'bars-stacked',
  'bars-grouped',
  'line',
  'heatmap',
];

// A per-attribute value filter.  Category attributes filter by label
// (include wins when both are given); number and time attributes by range.
export interface ValueFilter {
  include?: string[];
  exclude?: string[];
  min?: number;
  max?: number;
}

// The aggregator and the attribute it reads.
export interface AggregatorRef {
  name: string;
  attr?: string;
}

// A pivot configuration.
export interface PivotConfig {
  v: 1;
  rows: string[];
  cols: string[];
  aggregator: AggregatorRef;
  derived: DerivedSpec[];
  filters: Record<string, ValueFilter>;
  sort: { rows: SortOrder; cols: SortOrder };
  renderer: RendererName;
}

// A configuration with nothing grouped: the record count.
export function defaultConfig(): PivotConfig {
  return {
    v: 1,
    rows: [],
    cols: [],
    aggregator: { name: 'count' },
    derived: [],
    filters: {},
    sort: { rows: 'key-asc', cols: 'key-asc' },
    renderer: 'table',
  };
}

// The outcome of validating a configuration.
export type ValidationResult = { ok: true; config: PivotConfig } | { ok: false; errors: string[] };

// True for a plain object.
function isObject(x: unknown): x is Record<string, unknown> {
  return typeof x === 'object' && x !== null && !Array.isArray(x);
}

// True for an array of strings.
function isStringArray(x: unknown): x is string[] {
  return Array.isArray(x) && x.every((s) => typeof s === 'string');
}

// Check a configuration's shape and, given a source, that every attribute,
// aggregator and derived function it names exists and fits.  Missing
// optional fields are filled with defaults.
export function validateConfig(input: unknown, source?: PivotSource): ValidationResult {
  const errors: string[] = [];
  if (!isObject(input)) return { ok: false, errors: ['configuration must be an object'] };
  const d = defaultConfig();
  if (input.v !== CONFIG_VERSION) errors.push(`unsupported version: ${String(input.v)}`);
  const rows = input.rows ?? d.rows;
  const cols = input.cols ?? d.cols;
  if (!isStringArray(rows)) errors.push('rows must be an array of attribute names');
  if (!isStringArray(cols)) errors.push('cols must be an array of attribute names');
  const aggregator = input.aggregator ?? d.aggregator;
  if (!isObject(aggregator) || typeof aggregator.name !== 'string') {
    errors.push('aggregator must be { name, attr? }');
  } else if (aggregator.attr !== undefined && typeof aggregator.attr !== 'string') {
    errors.push('aggregator.attr must be a string');
  }
  const derived = input.derived ?? d.derived;
  if (!Array.isArray(derived)) errors.push('derived must be an array');
  else {
    derived.forEach((s, i) => {
      if (
        !isObject(s) ||
        typeof s.name !== 'string' ||
        typeof s.fn !== 'string' ||
        typeof s.attr !== 'string'
      ) {
        errors.push(`derived[${i}] must be { name, fn, attr, ...params }`);
      } else if (!getDerived(s.fn)) errors.push(`derived[${i}]: unknown function ${s.fn}`);
    });
  }
  const filters = input.filters ?? d.filters;
  if (!isObject(filters)) errors.push('filters must be an object');
  else {
    for (const [k, f] of Object.entries(filters)) {
      if (!isObject(f)) errors.push(`filters.${k} must be an object`);
      else {
        if (f.include !== undefined && !isStringArray(f.include))
          errors.push(`filters.${k}.include must be strings`);
        if (f.exclude !== undefined && !isStringArray(f.exclude))
          errors.push(`filters.${k}.exclude must be strings`);
        if (f.min !== undefined && typeof f.min !== 'number')
          errors.push(`filters.${k}.min must be a number`);
        if (f.max !== undefined && typeof f.max !== 'number')
          errors.push(`filters.${k}.max must be a number`);
      }
    }
  }
  const sort = input.sort ?? d.sort;
  if (!isObject(sort)) errors.push('sort must be { rows, cols }');
  else {
    for (const k of ['rows', 'cols'] as const) {
      if (sort[k] !== undefined && !SORT_ORDERS.includes(sort[k] as SortOrder)) {
        errors.push(`sort.${k} must be one of ${SORT_ORDERS.join(', ')}`);
      }
    }
  }
  const renderer = input.renderer ?? d.renderer;
  if (!RENDERERS.includes(renderer as RendererName))
    errors.push(`unknown renderer: ${String(renderer)}`);
  if (errors.length) return { ok: false, errors };

  const config: PivotConfig = {
    v: 1,
    rows: rows as string[],
    cols: cols as string[],
    aggregator: aggregator as AggregatorRef,
    derived: derived as DerivedSpec[],
    filters: filters as Record<string, ValueFilter>,
    sort: { rows: d.sort.rows, cols: d.sort.cols, ...(sort as object) },
    renderer: renderer as RendererName,
  };
  const agg = getAggregator(config.aggregator.name);
  if (!agg) errors.push(`unknown aggregator: ${config.aggregator.name}`);
  else if (agg.input !== 'none' && !config.aggregator.attr) {
    errors.push(`aggregator ${agg.name} needs an attribute`);
  }
  const seen = new Set<string>();
  for (const a of [...config.rows, ...config.cols]) {
    if (seen.has(a)) errors.push(`attribute ${a} is used twice`);
    seen.add(a);
  }
  if (source) errors.push(...checkAgainstSource(config, source));
  return errors.length ? { ok: false, errors } : { ok: true, config };
}

// Check the names a configuration uses against a source.
function checkAgainstSource(config: PivotConfig, source: PivotSource): string[] {
  const errors: string[] = [];
  const types = new Map<string, AttributeType>(source.attributes.map((a) => [a.name, a.type]));
  for (const s of config.derived) {
    const fn = getDerived(s.fn);
    const t = types.get(s.attr);
    if (t === undefined) errors.push(`derived ${s.name}: unknown attribute ${s.attr}`);
    else if (fn && !fn.accepts.includes(t))
      errors.push(`derived ${s.name}: ${s.fn} does not accept ${t}`);
    // A derived bin or map yields a category; a custom function is assumed to.
    types.set(s.name, 'category');
  }
  for (const a of [...config.rows, ...config.cols, ...Object.keys(config.filters)]) {
    if (!types.has(a)) errors.push(`unknown attribute: ${a}`);
  }
  const agg = getAggregator(config.aggregator.name);
  const attr = config.aggregator.attr;
  if (agg && attr && agg.input !== 'none') {
    const t = types.get(attr);
    if (t === undefined) errors.push(`aggregator: unknown attribute ${attr}`);
    else if (agg.input === 'number' && t === 'category') {
      errors.push(`aggregator ${agg.name} needs a number attribute, ${attr} is a category`);
    }
  }
  return errors;
}
