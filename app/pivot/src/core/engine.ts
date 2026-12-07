// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// The pivot engine: group records by row and column keys and aggregate
// each cell, with row, column and grand totals.  Keys are mixed-radix
// numbers over dictionary codes, so grouping is integer arithmetic into
// typed arrays -- two passes over the columns, no per-row objects.

import { getAggregator, type AggInput, type Aggregator } from './aggregators.js';
import type { PivotConfig, SortOrder, ValueFilter } from './config.js';
import { applyDerived, getDerived, timeBinLabel, type DerivedSpec } from './derived.js';
import { ColumnSource } from './source.js';
import type { Column, PivotSource } from './types.js';
import { findAttribute } from './types.js';

// The result of a pivot: keys, cells and totals in display order.
// Plain data (arrays and typed arrays), so it can cross a worker boundary.
export interface PivotResult {
  rowAttrs: string[];
  colAttrs: string[];
  // One label per row attribute for each row; [[]] when there are none.
  rowKeys: string[][];
  colKeys: string[][];
  // rowKeys.length x colKeys.length, row-major; NaN where no record fell.
  cells: Float64Array;
  rowTotals: Float64Array;
  colTotals: Float64Array;
  grandTotal: number;
  aggregator: { name: string; label: string; attr?: string; share?: 'total' | 'row' | 'col' };
  // Records that passed the filters.
  records: number;
  // Answered from source.binned() instead of raw rows.
  binned: boolean;
}

// Engine limits.
export interface EngineOptions {
  // Most cells (rows x columns) a result may have.
  maxCells?: number;
}

// Default cap on result cells.
export const DEFAULT_MAX_CELLS = 4_000_000;

// Key spaces up to this size are indexed by a dense array; larger ones by a Map.
const DENSE_KEYS = 1 << 22;

// The value of a cell.
export function cellValue(result: PivotResult, row: number, col: number): number {
  return result.cells[row * result.colKeys.length + col];
}

// A grouping axis column: codes into a dictionary, and the label order.
interface AxisColumn {
  codes: Uint32Array;
  dictionary: string[];
  // Sort rank of each code.
  rank: Uint32Array;
}

// Natural label order: numbers by value, text case-insensitively.
const collator = new Intl.Collator(undefined, { numeric: true, sensitivity: 'base' });

// Ranks of a dictionary's codes in natural label order.
function rankOf(dictionary: string[], ordered: boolean): Uint32Array {
  const rank = new Uint32Array(dictionary.length);
  if (ordered) {
    for (let i = 0; i < rank.length; i++) rank[i] = i;
    return rank;
  }
  const order = [...dictionary.keys()].sort((a, b) =>
    collator.compare(dictionary[a], dictionary[b]),
  );
  order.forEach((code, i) => (rank[code] = i));
  return rank;
}

// Encode a numeric column as a category of its distinct values, ascending.
function numberAsCategory(values: Float64Array): AxisColumn {
  const sorted = Float64Array.from(values).sort();
  const distinct: number[] = [];
  for (let i = 0; i < sorted.length; i++) {
    const v = sorted[i];
    // NaN sorts last; keep one.
    if (i === 0 || !(v === sorted[i - 1] || (v !== v && sorted[i - 1] !== sorted[i - 1])))
      distinct.push(v);
  }
  const index = new Map<number, number>();
  distinct.forEach((v, i) => index.set(v, i));
  const codes = new Uint32Array(values.length);
  const nanCode = distinct.length - 1;
  for (let i = 0; i < values.length; i++) {
    const v = values[i];
    codes[i] = v === v ? index.get(v)! : nanCode;
  }
  const dictionary = distinct.map((v) => (v === v ? String(v) : '(none)'));
  return { codes, dictionary, rank: rankOf(dictionary, true) };
}

// The grouping column of an attribute.
function axisColumn(src: PivotSource, attr: string): AxisColumn {
  const a = findAttribute(src, attr);
  if (!a) throw new Error(`Unknown attribute: ${attr}`);
  if (a.type !== 'category') return numberAsCategory(src.values(attr));
  const dictionary = src.dictionary(attr);
  return { codes: src.codes(attr), dictionary, rank: rankOf(dictionary, !!a.ordered) };
}

// The per-row keep mask of the filters, or null when nothing is filtered.
function filterMask(src: PivotSource, filters: Record<string, ValueFilter>): Uint8Array | null {
  const active = Object.entries(filters).filter(
    ([, f]) =>
      f.include !== undefined ||
      (f.exclude?.length ?? 0) > 0 ||
      f.min !== undefined ||
      f.max !== undefined,
  );
  if (active.length === 0) return null;
  const n = src.length;
  const keep = new Uint8Array(n).fill(1);
  for (const [attr, f] of active) {
    const a = findAttribute(src, attr);
    if (!a) throw new Error(`Filter on unknown attribute: ${attr}`);
    if (a.type === 'category') {
      const dict = src.dictionary(attr);
      const codes = src.codes(attr);
      // Allowed codes: the include set when given, else all but the excluded.
      const ok = new Uint8Array(dict.length);
      if (f.include) {
        const inc = new Set(f.include);
        dict.forEach((l, c) => (ok[c] = inc.has(l) ? 1 : 0));
      } else {
        const exc = new Set(f.exclude ?? []);
        dict.forEach((l, c) => (ok[c] = exc.has(l) ? 0 : 1));
      }
      for (let i = 0; i < n; i++) if (!ok[codes[i]]) keep[i] = 0;
    } else {
      const v = src.values(attr);
      const lo = f.min ?? -Infinity;
      const hi = f.max ?? Infinity;
      for (let i = 0; i < n; i++) if (!(v[i] >= lo && v[i] <= hi)) keep[i] = 0;
    }
  }
  return keep;
}

// One axis (rows or columns): its columns, key space and compact keys.
interface Axis {
  cols: AxisColumn[];
  radix: number[];
  space: number;
  // Compact index of a key (-1 when unseen), dense or sparse.
  dense: Int32Array | null;
  sparse: Map<number, number> | null;
  // Keys in display order.
  keys: number[];
}

// Set up an axis over attributes.
function makeAxis(src: PivotSource, attrs: readonly string[]): Axis {
  const cols = attrs.map((a) => axisColumn(src, a));
  const radix = cols.map((c) => Math.max(1, c.dictionary.length));
  const space = radix.reduce((a, b) => a * b, 1);
  if (space > Number.MAX_SAFE_INTEGER) throw new Error('Too many key combinations');
  return { cols, radix, space, dense: null, sparse: null, keys: [] };
}

// Decode a key into its per-level codes.
function decode(axis: Axis, key: number): number[] {
  const out = new Array<number>(axis.radix.length);
  for (let j = axis.radix.length - 1; j >= 0; j--) {
    out[j] = key % axis.radix[j];
    key = Math.floor(key / axis.radix[j]);
  }
  return out;
}

// Order the seen keys by label rank level by level, and index them.
function finishAxis(axis: Axis, seen: Iterable<number>, order: SortOrder): void {
  const keys = [...seen];
  const ranks = new Map<number, number[]>();
  for (const k of keys)
    ranks.set(
      k,
      decode(axis, k).map((c, j) => axis.cols[j].rank[c]),
    );
  keys.sort((a, b) => {
    const ra = ranks.get(a)!;
    const rb = ranks.get(b)!;
    for (let j = 0; j < ra.length; j++) if (ra[j] !== rb[j]) return ra[j] - rb[j];
    return 0;
  });
  if (order === 'key-desc') keys.reverse();
  axis.keys = keys;
  if (axis.space <= DENSE_KEYS) {
    axis.dense = new Int32Array(axis.space).fill(-1);
    keys.forEach((k, i) => (axis.dense![k] = i));
  } else {
    axis.sparse = new Map(keys.map((k, i) => [k, i]));
  }
}

// Labels of each key of an axis.
function keyLabels(axis: Axis): string[][] {
  return axis.keys.map((k) => decode(axis, k).map((c, j) => axis.cols[j].dictionary[c]));
}

// The column an aggregator reads.
function aggInput(
  src: PivotSource,
  agg: Aggregator,
  attr: string | undefined,
  weights?: Float64Array,
): AggInput {
  const input: AggInput = { weights };
  if (agg.input === 'none' || !attr) return input;
  const a = findAttribute(src, attr);
  if (!a) throw new Error(`Unknown attribute: ${attr}`);
  if (a.type === 'category') {
    if (agg.input === 'number') throw new Error(`${agg.label} needs a number attribute`);
    input.codes = src.codes(attr);
  } else input.values = src.values(attr);
  return input;
}

// Permutation sorting indices by value, ties keeping their order.
function valueOrder(totals: Float64Array, order: SortOrder): number[] {
  const idx = [...totals.keys()];
  const dir = order === 'value-desc' ? -1 : 1;
  // NaN totals sort last either way.
  const v = (i: number) => (Number.isNaN(totals[i]) ? Infinity * dir : totals[i]);
  return idx.sort((a, b) => (v(a) - v(b)) * dir || a - b);
}

// Run the engine over a source whose derived columns are already in place.
function run(
  src: PivotSource,
  config: PivotConfig,
  agg: Aggregator,
  opts: EngineOptions,
  weights?: Float64Array,
): PivotResult {
  const base = agg.base ? getAggregator(agg.base)! : agg;
  const n = src.length;
  const keep = filterMask(src, config.filters);
  const rowAxis = makeAxis(src, config.rows);
  const colAxis = makeAxis(src, config.cols);
  const rc = rowAxis.cols.map((c) => c.codes);
  const rr = rowAxis.radix;
  const cc = colAxis.cols.map((c) => c.codes);
  const cr = colAxis.radix;
  const nrd = rc.length;
  const ncd = cc.length;

  // Pass 1: which row and column keys occur.
  const denseR = rowAxis.space <= DENSE_KEYS;
  const denseC = colAxis.space <= DENSE_KEYS;
  const seenR = denseR ? new Uint8Array(rowAxis.space) : null;
  const seenC = denseC ? new Uint8Array(colAxis.space) : null;
  const setR = denseR ? null : new Set<number>();
  const setC = denseC ? null : new Set<number>();
  let records = 0;
  for (let i = 0; i < n; i++) {
    if (keep !== null && keep[i] === 0) continue;
    records++;
    let rk = 0;
    for (let j = 0; j < nrd; j++) rk = rk * rr[j] + rc[j][i];
    let ck = 0;
    for (let j = 0; j < ncd; j++) ck = ck * cr[j] + cc[j][i];
    if (seenR) seenR[rk] = 1;
    else setR!.add(rk);
    if (seenC) seenC[ck] = 1;
    else setC!.add(ck);
  }
  // Seen keys of a dense marker array.
  const marked = (m: Uint8Array) => {
    const out: number[] = [];
    for (let k = 0; k < m.length; k++) if (m[k]) out.push(k);
    return out;
  };
  finishAxis(rowAxis, seenR ? marked(seenR) : setR!, config.sort.rows);
  finishAxis(colAxis, seenC ? marked(seenC) : setC!, config.sort.cols);
  const nR = rowAxis.keys.length;
  const nC = colAxis.keys.length;
  const maxCells = opts.maxCells ?? DEFAULT_MAX_CELLS;
  if (nR * nC > maxCells) {
    throw new Error(
      `Pivot too large: ${nR} x ${nC} cells (limit ${maxCells}); filter or bin further`,
    );
  }

  // Pass 2: accumulate cells and totals.
  const input = aggInput(src, base, config.aggregator.attr, weights);
  const accCell = base.create(input, nR * nC);
  const accRow = base.create(input, nR);
  const accCol = base.create(input, nC);
  const accAll = base.create(input, 1);
  const hit = new Uint8Array(nR * nC);
  const dR = rowAxis.dense;
  const dC = colAxis.dense;
  const sR = rowAxis.sparse;
  const sC = colAxis.sparse;
  for (let i = 0; i < n; i++) {
    if (keep !== null && keep[i] === 0) continue;
    let rk = 0;
    for (let j = 0; j < nrd; j++) rk = rk * rr[j] + rc[j][i];
    let ck = 0;
    for (let j = 0; j < ncd; j++) ck = ck * cr[j] + cc[j][i];
    const r = dR ? dR[rk] : sR!.get(rk)!;
    const c = dC ? dC[ck] : sC!.get(ck)!;
    const cell = r * nC + c;
    accCell.add(cell, i);
    accRow.add(r, i);
    accCol.add(c, i);
    accAll.add(0, i);
    hit[cell] = 1;
  }
  let cells = new Float64Array(nR * nC);
  for (let k = 0; k < cells.length; k++) cells[k] = hit[k] ? accCell.value(k) : NaN;
  let rowTotals = new Float64Array(nR);
  for (let r = 0; r < nR; r++) rowTotals[r] = accRow.value(r);
  let colTotals = new Float64Array(nC);
  for (let c = 0; c < nC; c++) colTotals[c] = accCol.value(c);
  let grandTotal = records > 0 ? accAll.value(0) : NaN;

  // Share variants divide by the grand, row or column total.
  if (agg.share) {
    const g = grandTotal;
    for (let r = 0; r < nR; r++) {
      for (let c = 0; c < nC; c++) {
        const k = r * nC + c;
        const d = agg.share === 'total' ? g : agg.share === 'row' ? rowTotals[r] : colTotals[c];
        cells[k] = cells[k] / d;
      }
    }
    rowTotals = rowTotals.map((v) => (agg.share === 'row' ? 1 : v / g));
    colTotals = colTotals.map((v) => (agg.share === 'col' ? 1 : v / g));
    grandTotal = records > 0 ? 1 : NaN;
  }

  let rowKeys = keyLabels(rowAxis);
  let colKeys = keyLabels(colAxis);
  // Value sorting reorders by totals.
  if (config.sort.rows.startsWith('value')) {
    const p = valueOrder(rowTotals, config.sort.rows);
    const old = cells;
    cells = new Float64Array(old.length);
    p.forEach((from, to) => cells.set(old.subarray(from * nC, from * nC + nC), to * nC));
    rowKeys = p.map((i) => rowKeys[i]);
    rowTotals = Float64Array.from(p, (i) => rowTotals[i]);
  }
  if (config.sort.cols.startsWith('value')) {
    const p = valueOrder(colTotals, config.sort.cols);
    const old = cells;
    cells = new Float64Array(old.length);
    for (let r = 0; r < nR; r++) p.forEach((from, to) => (cells[r * nC + to] = old[r * nC + from]));
    colKeys = p.map((i) => colKeys[i]);
    colTotals = Float64Array.from(p, (i) => colTotals[i]);
  }
  return {
    rowAttrs: [...config.rows],
    colAttrs: [...config.cols],
    rowKeys,
    colKeys,
    cells,
    rowTotals,
    colTotals,
    grandTotal,
    aggregator: {
      name: agg.name,
      label: agg.label,
      ...(config.aggregator.attr && agg.input !== 'none' ? { attr: config.aggregator.attr } : {}),
      ...(agg.share ? { share: agg.share } : {}),
    },
    records,
    binned: false,
  };
}

// A plan to answer from source.binned(): the bin spec and the breakdown attribute.
interface BinnedPlan {
  spec: DerivedSpec;
  by?: string;
}

// Decide whether a configuration can be answered from pre-binned data:
// a single time bin on a time attribute, at most one plain category beside
// it, filters only on that category, and an aggregator that can read sums.
function binnedPlan(
  source: PivotSource,
  config: PivotConfig,
  agg: Aggregator,
): BinnedPlan | undefined {
  if (!source.binned || !agg.weighted) return undefined;
  const axes = [...config.rows, ...config.cols];
  const derivedNames = new Set(config.derived.map((d) => d.name));
  const binSpecs = config.derived.filter((d) => axes.includes(d.name));
  if (binSpecs.length !== 1) return undefined;
  const spec = binSpecs[0];
  if (spec.fn !== 'timeBin' || getDerived('timeBin') === undefined) return undefined;
  if (findAttribute(source, spec.attr)?.type !== 'time') return undefined;
  const others = axes.filter((a) => a !== spec.name);
  if (others.length > 1) return undefined;
  // Attributes with an active filter; only category label filters qualify.
  const filtered: string[] = [];
  for (const [attr, f] of Object.entries(config.filters)) {
    const ranged = f.min !== undefined || f.max !== undefined;
    if (ranged) return undefined;
    if (f.include !== undefined || (f.exclude?.length ?? 0) > 0) filtered.push(attr);
  }
  // The breakdown: the other axis attribute, else the one filtered attribute.
  const by = others[0] ?? filtered[0];
  if (filtered.some((a) => a !== by)) return undefined;
  if (
    by !== undefined &&
    (derivedNames.has(by) || findAttribute(source, by)?.type !== 'category')
  ) {
    return undefined;
  }
  const attr = config.aggregator.attr;
  if (agg.input !== 'none' && (!attr || derivedNames.has(attr))) return undefined;
  return { spec, by };
}

// Answer a planned configuration from the binned column, or undefined if
// the source cannot provide what it needs.
function runBinned(
  source: PivotSource,
  config: PivotConfig,
  agg: Aggregator,
  plan: BinnedPlan,
  opts: EngineOptions,
): PivotResult | undefined {
  const width = Number(plan.spec.width);
  if (!(width > 0)) return undefined;
  const col = source.binned!(plan.spec.attr, width);
  if (!col) return undefined;
  const attr = agg.input !== 'none' ? config.aggregator.attr : undefined;
  const nb = col.counts.length;
  const lo = Math.round(col.start / width);
  const breakdown = plan.by ? col.by?.[plan.by] : undefined;
  if (plan.by && !breakdown) return undefined;
  const dict = plan.by ? source.dictionary(plan.by) : [''];
  const nd = dict.length;
  const counts = breakdown ? breakdown.counts : col.counts;
  const sums = attr ? (breakdown ? breakdown.sums?.[attr] : col.sums?.[attr]) : undefined;
  if (attr && !sums) return undefined;
  // One pre-aggregated row per non-empty (bin, code).
  let rows = 0;
  for (let k = 0; k < nb * nd; k++) if (counts[k] > 0) rows++;
  const binCodes = new Uint32Array(rows);
  const byCodes = new Uint32Array(rows);
  const weights = new Float64Array(rows);
  const values = new Float64Array(rows);
  let i = 0;
  for (let k = 0; k < nb * nd; k++) {
    if (!(counts[k] > 0)) continue;
    binCodes[i] = Math.floor(k / nd);
    byCodes[i] = k % nd;
    weights[i] = counts[k];
    values[i] = sums ? sums[k] : 0;
    i++;
  }
  const labels: string[] = [];
  for (let b = 0; b < nb; b++) labels.push(timeBinLabel((lo + b) * width, plan.spec));
  const columns: Record<string, Column> = {
    [plan.spec.name]: { type: 'category', codes: binCodes, dictionary: labels, ordered: true },
  };
  if (plan.by) columns[plan.by] = { type: 'category', codes: byCodes, dictionary: dict };
  if (attr) columns[attr] = { type: 'number', values };
  const mini = new ColumnSource(rows, columns);
  const result = run(mini, { ...config, derived: [] }, agg, opts, weights);
  // Record count is the represented records, not the pre-aggregated rows.
  const records = countFiltered(mini, config, weights);
  return { ...result, records, binned: true };
}

// Weighted record count after the filters (binned path).
function countFiltered(src: PivotSource, config: PivotConfig, weights: Float64Array): number {
  const keep = filterMask(src, config.filters);
  let total = 0;
  for (let i = 0; i < weights.length; i++) if (!keep || keep[i]) total += weights[i];
  return total;
}

// Compute a pivot.  Uses source.binned() when the configuration is a single
// time bin it can answer; otherwise reads the raw columns.
export function computePivot(
  source: PivotSource,
  config: PivotConfig,
  opts: EngineOptions = {},
): PivotResult {
  const agg = getAggregator(config.aggregator.name);
  if (!agg) throw new Error(`Unknown aggregator: ${config.aggregator.name}`);
  if (agg.input !== 'none' && !config.aggregator.attr)
    throw new Error(`${agg.label} needs an attribute`);
  const plan = binnedPlan(source, config, agg);
  if (plan) {
    const r = runBinned(source, config, agg, plan, opts);
    if (r) return r;
  }
  return run(applyDerived(source, config.derived), config, agg, opts);
}

// Row and column keys joined into single labels (for charts and CSV).
export function joinKey(key: readonly string[], sep = ' / '): string {
  return key.join(sep);
}
