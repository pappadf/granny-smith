// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// Derived attributes: functions from a source to a new column, held in a
// registry a host can extend.  Shipped: time bin, numeric bin, top-N with
// "other", and a display-name map.

import { ExtendedSource, MISSING_LABEL } from './source.js';
import type { AttributeType, Column, PivotSource } from './types.js';
import { findAttribute } from './types.js';

// A derived attribute in a configuration: the new attribute's name, the
// registered function, its input attribute and its parameters.
export interface DerivedSpec {
  name: string;
  fn: string;
  attr: string;
  label?: string;
  [param: string]: unknown;
}

// Describes one parameter of a derived function, for configuration UIs.
export interface DerivedParam {
  name: string;
  type: 'number' | 'string' | 'map';
  label?: string;
  default?: unknown;
  required?: boolean;
}

// A registered derived-attribute function.
export interface DerivedFunction {
  label: string;
  // Input attribute types it accepts.
  accepts: readonly AttributeType[];
  params: readonly DerivedParam[];
  compute(source: PivotSource, spec: DerivedSpec): Column;
}

// The registry of derived functions, by name.
const registry = new Map<string, DerivedFunction>();

// Register a derived function; a bare function accepts any attribute type.
export function registerDerived(
  name: string,
  fn: DerivedFunction | ((source: PivotSource, spec: DerivedSpec) => Column),
): void {
  registry.set(
    name,
    typeof fn === 'function'
      ? { label: name, accepts: ['category', 'number', 'time'], params: [], compute: fn }
      : fn,
  );
}

// Look up a derived function.
export function getDerived(name: string): DerivedFunction | undefined {
  return registry.get(name);
}

// Names of all registered derived functions.
export function listDerived(): string[] {
  return [...registry.keys()];
}

// Most bins a bin function will create.
export const MAX_BINS = 1_000_000;

// Format a number compactly for a bin label.
export function formatBinValue(v: number): string {
  if (Number.isInteger(v)) return String(v);
  return String(Number(v.toPrecision(10)));
}

// Label of a time bin starting at `start`: a number, an ISO date, or
// (format 'scaled') start * scale with `digits` decimals and a `suffix`,
// so a host counting in ms can label its bins as seconds
export function timeBinLabel(start: number, spec: DerivedSpec): string {
  if (spec.format === 'iso') return new Date(start).toISOString();
  if (spec.format === 'scaled') {
    const scale = Number(spec.scale ?? 1);
    const digits = Math.min(20, Math.max(0, Math.floor(Number(spec.digits ?? 0)) || 0));
    const v = start * (Number.isFinite(scale) ? scale : 1);
    return `${v.toFixed(digits)}${typeof spec.suffix === 'string' ? spec.suffix : ''}`;
  }
  return formatBinValue(start);
}

// Label of a numeric bin [start, start + width).
export function numBinLabel(start: number, width: number): string {
  return `${formatBinValue(start)}–${formatBinValue(start + width)}`;
}

// A bin width parameter, checked.
function widthOf(spec: DerivedSpec): number {
  const w = Number(spec.width);
  if (!(w > 0) || !Number.isFinite(w)) throw new Error(`${spec.name}: bin width must be positive`);
  return w;
}

// Bin a numeric column into equal bins aligned to `origin`; labels by `label`.
function binColumn(
  values: Float64Array,
  width: number,
  origin: number,
  label: (start: number) => string,
): Column {
  const n = values.length;
  let lo = Infinity;
  let hi = -Infinity;
  // First pass: the range of bin indices present.
  for (let i = 0; i < n; i++) {
    const v = values[i];
    if (v === v) {
      const b = Math.floor((v - origin) / width);
      if (b < lo) lo = b;
      if (b > hi) hi = b;
    }
  }
  const nb = lo === Infinity ? 0 : hi - lo + 1;
  if (nb > MAX_BINS) throw new Error(`Bin width too small: ${nb} bins (limit ${MAX_BINS})`);
  const dictionary: string[] = [];
  for (let b = 0; b < nb; b++) dictionary.push(label(origin + (lo + b) * width));
  // Missing values share one extra code after the bins.
  const missing = nb;
  let anyMissing = false;
  const codes = new Uint32Array(n);
  for (let i = 0; i < n; i++) {
    const v = values[i];
    if (v === v) codes[i] = Math.floor((v - origin) / width) - lo;
    else {
      codes[i] = missing;
      anyMissing = true;
    }
  }
  if (anyMissing) dictionary.push(MISSING_LABEL);
  return { type: 'category', codes, dictionary, ordered: true };
}

// Time bin: equal bins of `width` time units, aligned to zero.
export const timeBin: DerivedFunction = {
  label: 'Time bin',
  accepts: ['time', 'number'],
  params: [
    { name: 'width', type: 'number', label: 'Bin width', required: true },
    {
      name: 'format',
      type: 'string',
      label: 'Label format (number | iso | scaled)',
      default: 'number',
    },
    { name: 'scale', type: 'number', label: 'Scaled: factor on the bin start', default: 1 },
    { name: 'digits', type: 'number', label: 'Scaled: decimals', default: 0 },
    { name: 'suffix', type: 'string', label: 'Scaled: unit suffix', default: '' },
  ],
  compute(source, spec) {
    const width = widthOf(spec);
    return binColumn(source.values(spec.attr), width, 0, (s) => timeBinLabel(s, spec));
  },
};

// Numeric bin: equal bins of `width`, aligned to `origin` (default 0).
export const numBin: DerivedFunction = {
  label: 'Numeric bin',
  accepts: ['number', 'time'],
  params: [
    { name: 'width', type: 'number', label: 'Bin width', required: true },
    { name: 'origin', type: 'number', label: 'Origin', default: 0 },
  ],
  compute(source, spec) {
    const width = widthOf(spec);
    const origin = Number(spec.origin ?? 0) || 0;
    return binColumn(source.values(spec.attr), width, origin, (s) => numBinLabel(s, width));
  },
};

// Top-N: the N most frequent values, everything else folded into "Other".
export const topN: DerivedFunction = {
  label: 'Top N',
  accepts: ['category'],
  params: [
    { name: 'n', type: 'number', label: 'N', required: true, default: 10 },
    { name: 'other', type: 'string', label: 'Other label', default: 'Other' },
  ],
  compute(source, spec) {
    const n = Math.max(0, Math.floor(Number(spec.n ?? 10)));
    const other = typeof spec.other === 'string' ? spec.other : 'Other';
    const codes = source.codes(spec.attr);
    const dict = source.dictionary(spec.attr);
    // Frequency of each code.
    const freq = new Float64Array(dict.length);
    for (let i = 0; i < codes.length; i++) freq[codes[i]]++;
    const order = [...dict.keys()]
      .filter((c) => freq[c] > 0)
      .sort((a, b) => freq[b] - freq[a] || a - b);
    const keep = order.slice(0, n);
    const map = new Uint32Array(dict.length).fill(keep.length);
    keep.forEach((c, i) => (map[c] = i));
    const dictionary = keep.map((c) => dict[c]);
    if (order.length > keep.length) dictionary.push(other);
    const out = new Uint32Array(codes.length);
    for (let i = 0; i < codes.length; i++) out[i] = map[codes[i]];
    return { type: 'category', codes: out, dictionary, ordered: true };
  },
};

// Display-name map: relabel values (e.g. MACS -> "Finder (MACS)"); values
// mapped to the same label merge.
export const displayName: DerivedFunction = {
  label: 'Display names',
  accepts: ['category'],
  params: [{ name: 'map', type: 'map', label: 'Value → name', required: true }],
  compute(source, spec) {
    const map = (spec.map ?? {}) as Record<string, unknown>;
    const codes = source.codes(spec.attr);
    const dict = source.dictionary(spec.attr);
    const dictionary: string[] = [];
    const index = new Map<string, number>();
    // Old code to new code.
    const remap = new Uint32Array(dict.length);
    dict.forEach((label, c) => {
      const m = map[label];
      const shown = typeof m === 'string' ? m : label;
      let code = index.get(shown);
      if (code === undefined) {
        code = dictionary.length;
        dictionary.push(shown);
        index.set(shown, code);
      }
      remap[c] = code;
    });
    const out = new Uint32Array(codes.length);
    for (let i = 0; i < codes.length; i++) out[i] = remap[codes[i]];
    return { type: 'category', codes: out, dictionary };
  },
};

registerDerived('timeBin', timeBin);
registerDerived('numBin', numBin);
registerDerived('topN', topN);
registerDerived('displayName', displayName);

// Layer the configured derived columns over a source, in order (a derived
// attribute may use an earlier one).
export function applyDerived(source: PivotSource, specs: readonly DerivedSpec[]): PivotSource {
  if (specs.length === 0) return source;
  const ext = new ExtendedSource(source);
  for (const spec of specs) {
    const fn = registry.get(spec.fn);
    if (!fn) throw new Error(`Unknown derived function: ${spec.fn}`);
    const input = findAttribute(ext, spec.attr);
    if (!input) throw new Error(`${spec.name}: unknown attribute ${spec.attr}`);
    if (!fn.accepts.includes(input.type)) {
      throw new Error(`${spec.name}: ${spec.fn} does not accept a ${input.type} attribute`);
    }
    ext.add(spec.name, fn.compute(ext, spec), spec.label);
  }
  return ext;
}
