// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// The data the engine reads: a column source.  Category columns arrive
// dictionary-coded, numbers and times as Float64Arrays, so grouping is
// counting into integer arrays with no per-row objects.

// The kind of an attribute.
export type AttributeType = 'category' | 'number' | 'time';

// One attribute (column) of a source.
export interface PivotAttribute {
  name: string;
  type: AttributeType;
  // Display label; the name when absent.
  label?: string;
  // Category only: the dictionary is already in its natural sort order
  // (bins, top-N), so key sorting keeps it instead of sorting labels.
  ordered?: boolean;
}

// A per-bin breakdown of a binned column by one category attribute.
export interface BinnedBreakdown {
  // Records per (bin, code), bin-major: counts[bin * dictionary.length + code],
  // codes as in source.dictionary(attr).
  counts: Float64Array;
  // Per numeric attribute, the sum per (bin, code), laid out like counts.
  sums?: Record<string, Float64Array>;
}

// A time (or number) attribute pre-aggregated into equal bins, as a host
// with rollups can answer without reading raw rows.
//
// Bin i covers [start + i * width, start + (i + 1) * width).  `start` must be
// a multiple of `width` (bins aligned to zero), matching the engine's own
// time bins, so a binned and a raw answer agree.
export interface BinnedColumn {
  start: number;
  width: number;
  // Records per bin; its length is the number of bins.
  counts: Float64Array;
  // Per numeric attribute, the sum of its values per bin.
  sums?: Record<string, Float64Array>;
  // Per category attribute, the counts (and sums) per bin and code.
  by?: Record<string, BinnedBreakdown>;
}

// The column source the engine reads.
export interface PivotSource {
  // Number of records.
  length: number;
  attributes: PivotAttribute[];
  // Category: the code of each record, an index into dictionary(attr).
  codes(attr: string): Uint32Array;
  dictionary(attr: string): string[];
  // Number and time: the value of each record (NaN when missing).
  values(attr: string): Float64Array;
  // Optional pre-binned answer for a time attribute and bin width.
  binned?(attr: string, width: number): BinnedColumn | undefined;
}

// A computed column, as a derived attribute produces it.
export type Column =
  | { type: 'category'; codes: Uint32Array; dictionary: string[]; ordered?: boolean }
  | { type: 'number' | 'time'; values: Float64Array };

// Find an attribute by name.
export function findAttribute(source: PivotSource, name: string): PivotAttribute | undefined {
  return source.attributes.find((a) => a.name === name);
}
