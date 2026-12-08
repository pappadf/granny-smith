// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// Aggregators: how the records of a cell become one number.  Each keeps
// its state in typed arrays indexed by slot (a cell, a row or column total,
// or the grand total), so accumulating creates no per-row objects.

// The columns an accumulator reads.
export interface AggInput {
  // The numeric attribute's values, when the aggregator takes one.
  values?: Float64Array;
  // The category attribute's codes, when a category is given.
  codes?: Uint32Array;
  // Pre-aggregated rows: row i stands for weights[i] records, and values[i]
  // is the sum of their values (the binned path).
  weights?: Float64Array;
}

// Accumulates rows into slots.
export interface Accumulator {
  add(slot: number, row: number): void;
  value(slot: number): number;
}

// What an aggregator reads: nothing, a number attribute, or any attribute.
export type AggregatorInput = 'none' | 'number' | 'any';

// A registered aggregator.
export interface Aggregator {
  name: string;
  label: string;
  input: AggregatorInput;
  // Can it read pre-aggregated (weighted) rows?
  weighted: boolean;
  // Share variants: computed as `base`, then divided by a total.
  share?: 'total' | 'row' | 'col';
  base?: string;
  // Display format for values (shares print as percentages).
  format?: (v: number) => string;
  create(input: AggInput, slots: number): Accumulator;
}

// The registry of aggregators, by name.
const registry = new Map<string, Aggregator>();

// Register (or replace) an aggregator.
export function registerAggregator(agg: Aggregator): void {
  registry.set(agg.name, agg);
}

// Look up an aggregator.
export function getAggregator(name: string): Aggregator | undefined {
  return registry.get(name);
}

// All registered aggregators, in registration order.
export function listAggregators(): Aggregator[] {
  return [...registry.values()];
}

// Format a share as a percentage.
export function formatPercent(v: number): string {
  return Number.isFinite(v) ? `${(v * 100).toFixed(1)}%` : '';
}

// Count of records.
export const count: Aggregator = {
  name: 'count',
  label: 'Count',
  input: 'none',
  weighted: true,
  create(input, slots) {
    const n = new Float64Array(slots);
    const w = input.weights;
    return {
      add: w ? (s, r) => (n[s] += w[r]) : (s) => n[s]++,
      value: (s) => n[s],
    };
  },
};

// Sum of a number attribute (missing values skipped).
export const sum: Aggregator = {
  name: 'sum',
  label: 'Sum',
  input: 'number',
  weighted: true,
  create(input, slots) {
    const t = new Float64Array(slots);
    const v = input.values!;
    return {
      add: (s, r) => {
        const x = v[r];
        if (x === x) t[s] += x;
      },
      value: (s) => t[s],
    };
  },
};

// Mean of a number attribute.
export const average: Aggregator = {
  name: 'average',
  label: 'Average',
  input: 'number',
  weighted: true,
  create(input, slots) {
    const t = new Float64Array(slots);
    const n = new Float64Array(slots);
    const v = input.values!;
    const w = input.weights;
    return {
      add: (s, r) => {
        const x = v[r];
        if (x === x) {
          t[s] += x;
          n[s] += w ? w[r] : 1;
        }
      },
      value: (s) => (n[s] > 0 ? t[s] / n[s] : NaN),
    };
  },
};

// Minimum or maximum of a number attribute.
function extreme(name: string, label: string, max: boolean): Aggregator {
  return {
    name,
    label,
    input: 'number',
    weighted: false,
    create(input, slots) {
      const t = new Float64Array(slots).fill(max ? -Infinity : Infinity);
      const v = input.values!;
      return {
        add: max
          ? (s, r) => {
              if (v[r] > t[s]) t[s] = v[r];
            }
          : (s, r) => {
              if (v[r] < t[s]) t[s] = v[r];
            },
        value: (s) => (Number.isFinite(t[s]) ? t[s] : NaN),
      };
    },
  };
}

export const min = extreme('min', 'Minimum', false);
export const max = extreme('max', 'Maximum', true);

// Number of distinct values of any attribute.
export const distinct: Aggregator = {
  name: 'distinct',
  label: 'Distinct count',
  input: 'any',
  weighted: false,
  create(input, slots) {
    const sets: (Set<number> | undefined)[] = new Array(slots);
    const col: ArrayLike<number> = input.codes ?? input.values!;
    return {
      add: (s, r) => {
        const x = col[r];
        // NaN (a missing number) is not a value.
        if (x !== x) return;
        (sets[s] ??= new Set()).add(x);
      },
      value: (s) => sets[s]?.size ?? 0,
    };
  },
};

// A share-of-total/row/column variant of a base aggregator.
function shareOf(base: Aggregator, share: 'total' | 'row' | 'col', label: string): Aggregator {
  return {
    name: `${base.name}Share${share[0].toUpperCase()}${share.slice(1)}`,
    label,
    input: base.input,
    weighted: base.weighted,
    share,
    base: base.name,
    format: formatPercent,
    create: base.create,
  };
}

for (const agg of [count, sum, average, min, max, distinct]) registerAggregator(agg);
registerAggregator(shareOf(count, 'total', 'Count as share of total'));
registerAggregator(shareOf(count, 'row', 'Count as share of row'));
registerAggregator(shareOf(count, 'col', 'Count as share of column'));
registerAggregator(shareOf(sum, 'total', 'Sum as share of total'));
registerAggregator(shareOf(sum, 'row', 'Sum as share of row'));
registerAggregator(shareOf(sum, 'col', 'Sum as share of column'));
