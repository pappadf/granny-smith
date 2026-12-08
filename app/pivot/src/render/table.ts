// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// The table renderer: a DOM table with sticky headers and totals, optional
// heatmap shading, and virtualised rows so a result with many thousands of
// rows stays cheap to scroll.

import { getAggregator } from '../core/aggregators.js';
import type { PivotResult } from '../core/engine.js';

// Heatmap shading scope: none, over all cells, per row or per column.
export type HeatmapScope = 'none' | 'all' | 'rows' | 'cols';

// A cell the user clicked: indices into the result (-1 for a total).
export interface CellRef {
  row: number;
  col: number;
  value: number;
}

// Options of the table renderer.
export interface TableOptions {
  heatmap?: HeatmapScope;
  // Shading colour (#rrggbb).
  heatColor?: string;
  // Show the totals row and column (default true).
  totals?: boolean;
  // Fixed row height in pixels, for virtualisation (default 24).
  rowHeight?: number;
  // Rows rendered beyond the viewport on each side (default 10).
  overscan?: number;
  format?: (v: number) => string;
  onCellClick?: (cell: CellRef) => void;
}

// A rendered table.
export interface TableHandle {
  readonly element: HTMLElement;
  update(result: PivotResult, opts?: TableOptions): void;
  destroy(): void;
}

// Default number format: grouped integers, up to three decimals otherwise.
export function formatValue(v: number): string {
  if (!Number.isFinite(v)) return '';
  return v.toLocaleString('en-US', { maximumFractionDigits: Number.isInteger(v) ? 0 : 3 });
}

// The stylesheet of the table renderer; themed through CSS custom properties.
// The sticky header, footer and totals lay their colour over the view's
// background, so the rows scrolled under them never show through a
// translucent (or transparent) header colour.
export const TABLE_CSS = `
.pvt-scroll{overflow:auto;height:100%;max-height:100%;position:relative;font-family:var(--pvt-font,var(--pivot-font,system-ui,sans-serif));font-size:var(--pivot-font-size,12px);line-height:1.4;color:var(--pvt-fg,var(--pivot-fg,#1f2328));background:var(--pvt-bg,var(--pivot-bg,#fff))}
.pvt-table{border-collapse:separate;border-spacing:0;min-width:100%}
.pvt-table th,.pvt-table td{padding:0 8px;white-space:nowrap;border-right:1px solid var(--pvt-border,var(--pivot-border,#e6e8eb));border-bottom:1px solid var(--pvt-border,var(--pivot-border,#e6e8eb));box-sizing:border-box}
.pvt-table thead th{position:sticky;background-color:var(--pvt-bg,var(--pivot-bg,#fff));background-image:linear-gradient(var(--pvt-head-bg,var(--pivot-head-bg,#f6f8fa)),var(--pvt-head-bg,var(--pivot-head-bg,#f6f8fa)));z-index:2;text-align:left;font-weight:600}
.pvt-table tfoot td,.pvt-table tfoot th{position:sticky;bottom:0;background-color:var(--pvt-bg,var(--pivot-bg,#fff));background-image:linear-gradient(var(--pvt-head-bg,var(--pivot-head-bg,#f6f8fa)),var(--pvt-head-bg,var(--pivot-head-bg,#f6f8fa)));z-index:2;font-weight:600}
.pvt-table th.pvt-axis{color:var(--pvt-muted,var(--pivot-muted,#57606a));font-weight:500;text-align:right}
.pvt-table th.pvt-row{background:var(--pvt-bg,var(--pivot-bg,#fff));font-weight:500;text-align:left}
.pvt-table td.pvt-val{text-align:right;font-variant-numeric:tabular-nums}
.pvt-table td.pvt-total{font-weight:600;background-color:var(--pvt-bg,var(--pivot-bg,#fff));background-image:linear-gradient(var(--pvt-head-bg,var(--pivot-head-bg,#f6f8fa)),var(--pvt-head-bg,var(--pivot-head-bg,#f6f8fa)))}
.pvt-table td.pvt-val[data-row]{cursor:pointer}
.pvt-table tr.pvt-spacer td{padding:0;border:0}
.pvt-empty{padding:16px;color:var(--pvt-muted,var(--pivot-muted,#57606a))}
`;

// Add the stylesheet to a document once.
export function injectTableStyles(doc: Document = document): void {
  if (doc.getElementById('pvt-table-css')) return;
  const style = doc.createElement('style');
  style.id = 'pvt-table-css';
  style.textContent = TABLE_CSS;
  doc.head.appendChild(style);
}

// Shading background for a value in [lo, hi].
function shade(v: number, lo: number, hi: number, color: string): string {
  if (!Number.isFinite(v) || !(hi > lo)) return '';
  const n = parseInt(color.slice(1, 7), 16);
  const a = ((v - lo) / (hi - lo)) * 0.8;
  return `rgba(${(n >> 16) & 255},${(n >> 8) & 255},${n & 255},${a.toFixed(3)})`;
}

// Minimum and maximum of the finite values in a strided range.
function extent(
  cells: Float64Array,
  start: number,
  count: number,
  stride: number,
): [number, number] {
  let lo = Infinity;
  let hi = -Infinity;
  for (let i = 0; i < count; i++) {
    const v = cells[start + i * stride];
    if (Number.isFinite(v)) {
      if (v < lo) lo = v;
      if (v > hi) hi = v;
    }
  }
  return [lo, hi];
}

// Create an element with a class and text.
function el<K extends keyof HTMLElementTagNameMap>(
  doc: Document,
  tag: K,
  cls?: string,
  text?: string,
): HTMLElementTagNameMap[K] {
  const e = doc.createElement(tag);
  if (cls) e.className = cls;
  if (text !== undefined) e.textContent = text;
  return e;
}

// Render a result as a table inside a container; returns a handle to update it.
export function renderTable(
  container: HTMLElement,
  result: PivotResult,
  options: TableOptions = {},
): TableHandle {
  const doc = container.ownerDocument;
  injectTableStyles(doc);
  const scroll = el(doc, 'div', 'pvt-scroll');
  container.appendChild(scroll);
  let res = result;
  let opts = options;
  let tbody: HTMLTableSectionElement | null = null;
  let frame = 0;
  let lastRange = '';
  // Per-row or per-column extents for heatmap shading.
  let rowExt: [number, number][] = [];
  let colExt: [number, number][] = [];
  let allExt: [number, number] = [0, 0];

  // Format a value with the options, the aggregator, or the default.
  const fmt = (v: number) =>
    (opts.format ?? getAggregator(res.aggregator.name)?.format ?? formatValue)(v);

  // Build header, footer and an empty body for the current result.
  const build = () => {
    scroll.textContent = '';
    lastRange = '';
    const nR = res.rowKeys.length;
    const nC = res.colKeys.length;
    if (nR === 0) {
      scroll.appendChild(el(doc, 'div', 'pvt-empty', 'No records.'));
      tbody = null;
      return;
    }
    const totals = (opts.totals ?? true) && (res.colAttrs.length > 0 || res.rowAttrs.length > 0);
    const rowH = opts.rowHeight ?? 24;
    const heat = opts.heatmap ?? 'none';
    if (heat === 'rows') rowExt = res.rowKeys.map((_, r) => extent(res.cells, r * nC, nC, 1));
    if (heat === 'cols') colExt = res.colKeys.map((_, c) => extent(res.cells, c, nR, nC));
    if (heat === 'all') allExt = extent(res.cells, 0, nR * nC, 1);
    const table = el(doc, 'table', 'pvt-table');
    const thead = el(doc, 'thead');
    const rowSpan = Math.max(1, res.rowAttrs.length);
    const showColTotals = totals && res.colAttrs.length > 0;
    // One header row per column attribute, spanning equal key prefixes.
    res.colAttrs.forEach((attr, j) => {
      const tr = el(doc, 'tr');
      const axis = el(doc, 'th', 'pvt-axis', attr);
      axis.colSpan = rowSpan;
      tr.appendChild(axis);
      for (let c = 0; c < nC;) {
        let span = 1;
        // Extend while the key prefix up to level j is the same.
        while (
          c + span < nC &&
          res.colKeys[c + span].slice(0, j + 1).join('\u0000') ===
            res.colKeys[c].slice(0, j + 1).join('\u0000')
        )
          span++;
        const th = el(doc, 'th', '', res.colKeys[c][j]);
        th.colSpan = span;
        tr.appendChild(th);
        c += span;
      }
      if (showColTotals && j === 0) {
        const th = el(doc, 'th', '', 'Totals');
        th.rowSpan = res.colAttrs.length + 1;
        tr.appendChild(th);
      }
      thead.appendChild(tr);
    });
    // The last header row names the row attributes.
    const tr = el(doc, 'tr');
    if (res.rowAttrs.length) for (const a of res.rowAttrs) tr.appendChild(el(doc, 'th', '', a));
    else tr.appendChild(el(doc, 'th', '', ''));
    if (res.colAttrs.length === 0) tr.appendChild(el(doc, 'th', '', res.aggregator.label));
    else {
      const th = el(doc, 'th');
      th.colSpan = nC;
      tr.appendChild(th);
    }
    thead.appendChild(tr);
    // Header rows stack at fixed offsets.
    [...thead.rows].forEach((row, i) => {
      row.style.height = `${rowH}px`;
      for (const th of row.cells) (th as HTMLElement).style.top = `${i * rowH}px`;
    });
    table.appendChild(thead);
    tbody = el(doc, 'tbody');
    table.appendChild(tbody);
    if (totals && res.rowAttrs.length > 0) {
      const tfoot = el(doc, 'tfoot');
      const fr = el(doc, 'tr');
      fr.style.height = `${rowH}px`;
      const th = el(doc, 'th', 'pvt-row', 'Totals');
      th.colSpan = rowSpan;
      fr.appendChild(th);
      for (let c = 0; c < nC; c++)
        fr.appendChild(valueCell(res.colTotals[c], -1, c, 'pvt-val pvt-total'));
      if (showColTotals) fr.appendChild(valueCell(res.grandTotal, -1, -1, 'pvt-val pvt-total'));
      tfoot.appendChild(fr);
      table.appendChild(tfoot);
    }
    scroll.appendChild(table);
    paint();
  };

  // A value cell, clickable unless it is a total.
  const valueCell = (v: number, row: number, col: number, cls: string): HTMLTableCellElement => {
    const td = el(doc, 'td', cls, fmt(v));
    if (row >= 0 && col >= 0) {
      td.dataset.row = String(row);
      td.dataset.col = String(col);
    }
    return td;
  };

  // A spacer row standing in for rows outside the viewport.
  const spacer = (height: number, cols: number): HTMLTableRowElement => {
    const tr = el(doc, 'tr', 'pvt-spacer');
    const td = el(doc, 'td');
    td.colSpan = cols;
    tr.style.height = `${height}px`;
    tr.appendChild(td);
    return tr;
  };

  // Render the rows in (and near) the viewport.
  const paint = () => {
    frame = 0;
    if (!tbody) return;
    const nR = res.rowKeys.length;
    const nC = res.colKeys.length;
    const rowH = opts.rowHeight ?? 24;
    const over = opts.overscan ?? 10;
    const totals = (opts.totals ?? true) && res.colAttrs.length > 0;
    // jsdom and hidden containers report no height: render a first screenful.
    const viewH = scroll.clientHeight || 800;
    const first = Math.max(0, Math.floor(scroll.scrollTop / rowH) - over);
    const last = Math.min(nR, Math.ceil((scroll.scrollTop + viewH) / rowH) + over);
    const range = `${first}:${last}`;
    if (range === lastRange) return;
    lastRange = range;
    const heat = opts.heatmap ?? 'none';
    const color = opts.heatColor ?? '#4e79a7';
    const width = Math.max(1, res.rowAttrs.length) + nC + (totals ? 1 : 0);
    const frag = doc.createDocumentFragment();
    if (first > 0) frag.appendChild(spacer(first * rowH, width));
    for (let r = first; r < last; r++) {
      const tr = el(doc, 'tr');
      tr.style.height = `${rowH}px`;
      const key = res.rowKeys[r];
      if (key.length === 0) tr.appendChild(el(doc, 'th', 'pvt-row', res.aggregator.label));
      // A level's label repeats only where it changes (or at the top of the window).
      let same = r > first;
      key.forEach((label, j) => {
        same = same && res.rowKeys[r - 1][j] === label;
        tr.appendChild(el(doc, 'th', 'pvt-row', same ? '' : label));
      });
      for (let c = 0; c < nC; c++) {
        const v = res.cells[r * nC + c];
        const td = valueCell(v, r, c, 'pvt-val');
        if (heat !== 'none') {
          const [lo, hi] = heat === 'rows' ? rowExt[r] : heat === 'cols' ? colExt[c] : allExt;
          const bg = shade(v, lo, hi, color);
          if (bg) td.style.background = bg;
        }
        tr.appendChild(td);
      }
      if (totals) tr.appendChild(valueCell(res.rowTotals[r], -1, -1, 'pvt-val pvt-total'));
      frag.appendChild(tr);
    }
    if (last < nR) frag.appendChild(spacer((nR - last) * rowH, width));
    tbody.textContent = '';
    tbody.appendChild(frag);
  };

  // Repaint on the next frame after a scroll.
  const onScroll = () => {
    if (frame) return;
    frame =
      typeof requestAnimationFrame === 'function'
        ? requestAnimationFrame(paint)
        : (setTimeout(paint, 0) as unknown as number);
  };

  // Report clicks on value cells.
  const onClick = (e: Event) => {
    const td = (e.target as HTMLElement).closest('td[data-row]') as HTMLElement | null;
    if (!td || !opts.onCellClick) return;
    const row = Number(td.dataset.row);
    const col = Number(td.dataset.col);
    opts.onCellClick({ row, col, value: res.cells[row * res.colKeys.length + col] });
  };

  scroll.addEventListener('scroll', onScroll, { passive: true });
  scroll.addEventListener('click', onClick);
  build();

  return {
    element: scroll,
    update(next, nextOpts) {
      res = next;
      if (nextOpts) opts = nextOpts;
      build();
    },
    destroy() {
      if (frame && typeof cancelAnimationFrame === 'function') cancelAnimationFrame(frame);
      scroll.removeEventListener('scroll', onScroll);
      scroll.removeEventListener('click', onClick);
      scroll.remove();
    },
  };
}
