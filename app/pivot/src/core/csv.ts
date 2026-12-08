// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// CSV export of a pivot result (RFC 4180 quoting).

import type { PivotResult } from './engine.js';

// CSV options.
export interface CsvOptions {
  separator?: string;
  // Include the totals row and column (default true).
  totals?: boolean;
  // Joins the labels of a multi-level column key into one header.
  keySeparator?: string;
  // Line ending (default CRLF, as RFC 4180).
  newline?: string;
}

// Quote a field when it holds a separator, a quote or a line break.
export function csvField(value: string, separator = ','): string {
  if (value.includes(separator) || /["\r\n]/.test(value)) return `"${value.replace(/"/g, '""')}"`;
  return value;
}

// A number as a CSV field: empty for a missing value.
function num(v: number): string {
  return Number.isFinite(v) ? String(v) : '';
}

// The result as CSV: one column per row attribute, then one per column key,
// then the row totals; the last line holds the column totals.
export function toCSV(result: PivotResult, opts: CsvOptions = {}): string {
  const sep = opts.separator ?? ',';
  const ks = opts.keySeparator ?? ' / ';
  const nl = opts.newline ?? '\r\n';
  const totals = opts.totals ?? true;
  const nC = result.colKeys.length;
  const line = (fields: string[]) => fields.map((f) => csvField(f, sep)).join(sep);
  const colHeads = result.colKeys.map((k) => (k.length ? k.join(ks) : result.aggregator.label));
  const head = [...result.rowAttrs, ...colHeads];
  // Without row attributes, keep one leading column for the row label.
  if (result.rowAttrs.length === 0) head.unshift('');
  if (totals && result.colAttrs.length > 0) head.push('Totals');
  const lines = [line(head)];
  result.rowKeys.forEach((key, r) => {
    const fields = result.rowAttrs.length ? [...key] : [result.aggregator.label];
    for (let c = 0; c < nC; c++) fields.push(num(result.cells[r * nC + c]));
    if (totals && result.colAttrs.length > 0) fields.push(num(result.rowTotals[r]));
    lines.push(line(fields));
  });
  if (totals && result.rowAttrs.length > 0) {
    const fields = ['Totals', ...new Array(result.rowAttrs.length - 1).fill('')];
    for (let c = 0; c < nC; c++) fields.push(num(result.colTotals[c]));
    if (result.colAttrs.length > 0) fields.push(num(result.grandTotal));
    lines.push(line(fields));
  }
  return lines.join(nl) + nl;
}
