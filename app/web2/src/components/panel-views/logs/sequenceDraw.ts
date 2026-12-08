// The Sequence view drawn through the drawing surface (app/draw), live on a
// canvas and exported as SVG or PNG: participants as columns, time
// downward, an arrow per message (a call and its return as one self-message
// with its duration), activation bars for spans, other records as notes on
// their column.  Returns the marks it drew for hover and click.

import {
  drawFrame,
  SvgSurface,
  tickStyle,
  type LegendItem,
  type Mark,
  type Surface,
  type Theme,
} from '@granny-smith/draw';
import { formatTime } from '@/logstore/render';
import { formatGap, type SequenceModel, type SeqItem } from '@/logstore/sequence';
import { assignSlots, stableHash, valuePalette } from './timelineDraw';

// Everything one drawing needs
export interface SequenceScene {
  model: SequenceModel;
  mode: 'scaled' | 'compressed';
  selection: { span: number | null; seq: number | null };
  accent?: string;
}

// The layout a drawing returns
export interface SequenceGeom {
  marks: Mark<SeqItem>[];
  ys: number[]; // each row's y as drawn (scrolled)
}

// The time column's width, and its width in a narrow view
const LEFT = 96;
const LEFT_NARROW = 64;
// Narrower than this (px), the view takes the narrow time column
const NARROW = 520;
// The participants' header
export const HEAD = 26;
// A row's height when compressed
const ROW = 22;
// A column's narrowest
export const MIN_COL = 84;

// To scale: the least room between two rows, so labels never overprint
const MIN_GAP = 18;

// The time column's width for a view `width` px wide
export function gutterWidth(width: number): number {
  return width > 0 && width < NARROW ? LEFT_NARROW : LEFT;
}

// The height the rows take (below the header): compressed, a row each;
// to scale, room for every row at MIN_GAP and as much again for the
// time between them (at least the view's height, `min`)
export function bodyHeight(
  model: SequenceModel,
  mode: 'scaled' | 'compressed',
  min: number,
): number {
  const n = model.items.length;
  if (mode === 'compressed') return Math.max(1, n) * ROW;
  return Math.max(min, 2 * n * MIN_GAP + 2 * ROW);
}

// The width `columns` columns need beside a time column `gutter` wide (at
// least `min`, the view's width: the columns share what is left)
export function sequenceWidth(columns: number, min: number, gutter = LEFT): number {
  return Math.max(min, gutter + 16 + Math.max(1, columns) * MIN_COL);
}

// The columns drawn for the rows between y0 and y1 (ys from rowYs): the
// participants of the arrows there (of every record there when none is an
// arrow), in the model's order; every participant when the stretch holds
// nothing
export function visibleColumns(
  model: SequenceModel,
  ys: readonly number[],
  y0: number,
  y1: number,
): number[] {
  const use = new Set<number>();
  let first = -1;
  let last = -1;
  model.items.forEach((_, i) => {
    if (ys[i] < y0 - ROW || ys[i] > y1 + ROW) return;
    if (first < 0) first = i;
    last = i;
  });
  if (first >= 0) {
    const shown = model.items.slice(first, last + 1);
    const anyArrow = shown.some((it) => it.arrow);
    for (const it of shown)
      if (it.arrow || !anyArrow) for (const p of [it.from, it.to]) if (p >= 0) use.add(p);
  }
  if (!use.size) return model.participants.map((_, i) => i);
  return [...use].sort((a, b) => a - b);
}

// The y of each item, top to bottom.  To scale, each step down is its
// time since the row above at one scale, or MIN_GAP where that is less
// (time expands locally where messages crowd); the scale is the one that
// fills the height h whatever the gaps, so the last row is always drawn
export function rowYs(
  model: SequenceModel,
  mode: 'scaled' | 'compressed',
  top: number,
  h: number,
): number[] {
  // Compressed, the first row leaves its label room under the header
  if (mode === 'compressed') return model.items.map((_, i) => top + ROW * (i + 0.8));
  const n = model.items.length;
  const span = model.t1 - model.t0;
  // sum(max(MIN_GAP, dt * k)) <= n * MIN_GAP + span * k = the room left
  const room = Math.max(0, h - 1.5 * ROW - n * MIN_GAP);
  const k = span > 0 ? room / span : 0;
  const out: number[] = [];
  let y = top + ROW;
  model.items.forEach((it, i) => {
    if (i > 0) y += Math.max(MIN_GAP, (it.time - model.items[i - 1].time) * k);
    out.push(y);
  });
  return out;
}

// The colours of a drawing's events: keyed by the event's name, slots
// resolved over every event the store declares (not only those drawn), so
// an event keeps its colour whatever else the window holds
function eventColors(scene: SequenceScene, theme: Theme): (event: string) => string {
  const pal = valuePalette(theme);
  const slots = assignSlots(
    [...scene.model.events, ...scene.model.items.map((i) => i.event || 'text')],
    pal.length,
  );
  return (event) => pal[(slots.get(event) ?? stableHash(event)) % pal.length];
}

// The legend: one entry per event drawn
export function sequenceLegend(scene: SequenceScene, theme: Theme): LegendItem[] {
  const colorOf = eventColors(scene, theme);
  const events = [...new Set(scene.model.items.map((i) => i.event || 'text'))];
  return events.map((e) => ({ label: e, color: colorOf(e) }));
}

// Text cut to a width, with an ellipsis
function fit(s: Surface, text: string, w: number, style: Parameters<Surface['text']>[3]): string {
  if (s.measureText(text, style) <= w) return text;
  let lo = 0;
  let hi = text.length;
  while (lo < hi) {
    const mid = (lo + hi + 1) >> 1;
    if (s.measureText(text.slice(0, mid) + '…', style) <= w) lo = mid;
    else hi = mid - 1;
  }
  return lo > 0 ? text.slice(0, lo) + '…' : '';
}

// The live view's scroll: the rows scrolled off the top, the height of
// every row together and the time column's width (an export draws every
// row and every column)
export interface SequenceView {
  scrollY: number;
  bodyH: number;
  gutter: number;
}

// Draws the ladder: live (`view`), the rows in sight under a fixed header,
// with columns only for the participants of the arrows in sight
export function drawSequence(
  s: Surface,
  scene: SequenceScene,
  o: { theme: Theme; title?: string; legend: boolean; view?: SequenceView },
): SequenceGeom {
  const theme = o.theme;
  const style = tickStyle(theme);
  const m = scene.model;
  const colorOf = eventColors(scene, theme);
  const frame = drawFrame(s, {
    theme,
    title: o.title,
    legend: o.legend,
    legendItems: o.legend ? sequenceLegend(scene, theme) : [],
  });
  const a = frame.area;
  const gutter = o.view?.gutter ?? LEFT;
  const top = a.y + HEAD;
  const bottom = a.y + a.h;
  const h = o.view ? o.view.bodyH : Math.max(0, bottom - top);
  const scroll = o.view?.scrollY ?? 0;
  const ys = rowYs(m, scene.mode, top, h).map((y) => y - scroll);
  // The columns drawn, and each one's place among them
  const cols = o.view ? visibleColumns(m, ys, top, bottom) : m.participants.map((_, i) => i);
  const slot = new Map(cols.map((p, i) => [p, i]));
  const colW = (a.w - gutter) / Math.max(1, cols.length);
  const colX = (p: number) => a.x + gutter + colW * ((slot.get(p) ?? 0) + 0.5);
  const drawn = (p: number) => p < 0 || slot.has(p);
  // Whether row i is in sight
  const inSight = (i: number) => ys[i] >= top - ROW && ys[i] <= bottom + ROW;

  // Participants' lifelines (their names last, over the rows)
  for (const p of cols) s.line(colX(p), top, colX(p), bottom, { stroke: theme.axis, dash: [3, 3] });
  s.line(a.x, top, a.x + a.w, top, { stroke: theme.grid });

  // The rows, clipped below the header
  s.pushClip(a.x - 8, top, a.w + 16, Math.max(0, bottom - top));

  // Activations: a span from its begin to its end on the receiver
  for (const act of m.activations) {
    if (act.participant < 0 || !slot.has(act.participant)) continue;
    const x = colX(act.participant) - 4 + act.level * 4;
    const y0 = ys[act.first];
    const y1 = ys[act.last];
    if (y1 < top || y0 > bottom) continue;
    s.rect(x, y0, 8, Math.max(2, y1 - y0), { fill: theme.grid, stroke: theme.axis });
  }

  // Times (and gaps, compressed) at the left
  let lastLabel = -Infinity;
  m.items.forEach((it, i) => {
    const y = ys[i];
    if (!inSight(i) || y - lastLabel < 12) return;
    lastLabel = y;
    const text =
      scene.mode === 'compressed' && i > 0 ? formatGap(it.gap) : `${formatTime(it.time)}`;
    s.text(a.x + gutter - 8, y, text, {
      ...style,
      size: theme.fontSize - 1,
      align: 'end',
      baseline: 'middle',
    });
  });

  // Messages and notes
  const marks: Mark<SeqItem>[] = [];
  const sel = scene.selection;
  const accent = scene.accent ?? theme.marker;
  m.items.forEach((it, i) => {
    const y = ys[i];
    if (!inSight(i) || !drawn(it.from) || !drawn(it.to)) return;
    const selected =
      (sel.span !== null && sel.span !== 0 && it.span === sel.span) ||
      (sel.seq !== null && (it.seq === sel.seq || it.endSeq === sel.seq));
    const color = selected ? accent : colorOf(it.event || 'text');
    const lw = selected ? 2.5 : 1.25;
    const badge = it.hidden ? ` [+${it.hidden}]` : it.expanded ? ' [−]' : '';
    if (it.arrow && it.from !== it.to) {
      const xa = colX(it.from);
      const xb = colX(it.to);
      const dir = xb > xa ? 1 : -1;
      s.line(xa, y, xb - dir * 6, y, {
        stroke: color,
        lineWidth: lw,
        dash: it.end ? [5, 3] : undefined,
      });
      s.path([['M', xb, y], ['L', xb - dir * 8, y - 4], ['L', xb - dir * 8, y + 4], ['Z']], {
        fill: color,
      });
      const w = Math.abs(xb - xa) - 12;
      const text = fit(s, it.text + badge, w, style);
      s.text((xa + xb) / 2, y - 2, text, {
        ...style,
        color: theme.foreground,
        align: 'middle',
        baseline: 'bottom',
      });
      marks.push({ x: Math.min(xa, xb), y: y - 12, w: Math.abs(xb - xa), h: 16, datum: it });
      return;
    }
    // A message to itself, or a record on one column
    const col = it.from >= 0 ? it.from : it.to;
    const x = colX(col);
    if (it.arrow) {
      s.path(
        [
          ['M', x, y - 5],
          ['L', x + 24, y - 5],
          ['L', x + 24, y + 4],
          ['L', x + 6, y + 4],
        ],
        { stroke: color, lineWidth: lw, dash: it.end ? [5, 3] : undefined },
      );
      // The arrowhead back on the lifeline: a call with its return drawn
      // as one row shows where it came back
      if (it.duration !== undefined)
        s.path([['M', x + 2, y + 4], ['L', x + 8, y + 1], ['L', x + 8, y + 7], ['Z']], {
          fill: color,
        });
    } else s.rect(x - 3, y - 3, 6, 6, { fill: color });
    const text = fit(s, it.text + badge, colW - 34, style);
    s.text(x + (it.arrow ? 28 : 7), y, text, {
      ...style,
      color: theme.foreground,
      baseline: 'middle',
    });
    marks.push({ x: x - 4, y: y - 8, w: colW / 2, h: 16, datum: it });
  });
  s.popClip();

  // The participants' names, over the rows scrolled under them
  for (const p of cols) {
    const label = fit(s, m.participants[p].label, colW - 8, { ...style, weight: 'bold' });
    s.text(colX(p), a.y + HEAD / 2, label, {
      ...style,
      weight: 'bold',
      color: theme.foreground,
      align: 'middle',
      baseline: 'middle',
    });
  }
  return { marks, ys };
}

// The size an export needs
export function exportSize(
  scene: SequenceScene,
  o: { theme: Theme; title?: string; legend: boolean; width: number },
): { width: number; height: number } {
  const width = sequenceWidth(scene.model.participants.length, o.width);
  const probe = new SvgSurface({ width, height: 10000 });
  const frame = drawFrame(probe, {
    theme: o.theme,
    title: o.title,
    legend: o.legend,
    legendItems: o.legend ? sequenceLegend(scene, o.theme) : [],
  });
  const body = bodyHeight(scene.model, scene.mode, 300);
  return { width, height: Math.ceil(frame.area.y + HEAD + body + 12) };
}

// The surface height the live view needs for a body height (frame padding
// and the header included)
export function liveHeight(body: number, legendH: number): number {
  return body + HEAD + 16 + legendH;
}
