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
}

// The time column's width
const LEFT = 96;
// The participants' header
const HEAD = 26;
// A row's height when compressed
const ROW = 22;
// A column's narrowest
export const MIN_COL = 120;

// To scale: the least room between two rows, so labels never overprint
const MIN_GAP = 18;

// The height the rows take (below the header): compressed, a row each;
// to scale, room for every row at MIN_GAP and as much again for the
// time between them (at least the view's height, `min`)
export function bodyHeight(
  model: SequenceModel,
  mode: 'scaled' | 'compressed',
  min: number,
): number {
  const n = model.items.length;
  if (mode === 'compressed') return (n + 1.5) * ROW;
  return Math.max(min, 2 * n * MIN_GAP + 2 * ROW);
}

// The width the columns need
export function sequenceWidth(model: SequenceModel, min: number): number {
  return Math.max(min, LEFT + 16 + model.participants.length * MIN_COL);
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
  if (mode === 'compressed') return model.items.map((_, i) => top + ROW * (i + 1));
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

// Draws the ladder
export function drawSequence(
  s: Surface,
  scene: SequenceScene,
  o: { theme: Theme; title?: string; legend: boolean },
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
  const n = Math.max(1, m.participants.length);
  const colW = (a.w - LEFT) / n;
  const colX = (i: number) => a.x + LEFT + colW * (i + 0.5);
  const top = a.y + HEAD;
  const h = Math.max(0, a.y + a.h - top);
  const ys = rowYs(m, scene.mode, top, h);
  const bottom = a.y + a.h;

  // Participants and their lifelines
  m.participants.forEach((p, i) => {
    const x = colX(i);
    const label = fit(s, p.label, colW - 8, { ...style, weight: 'bold' });
    s.text(x, a.y + HEAD / 2, label, {
      ...style,
      weight: 'bold',
      color: theme.foreground,
      align: 'middle',
      baseline: 'middle',
    });
    s.line(x, top, x, bottom, { stroke: theme.axis, dash: [3, 3] });
  });
  s.line(a.x, top, a.x + a.w, top, { stroke: theme.grid });

  // Activations: a span from its begin to its end on the receiver
  for (const act of m.activations) {
    if (act.participant < 0) continue;
    const x = colX(act.participant) - 4 + act.level * 4;
    const y0 = ys[act.first];
    const y1 = ys[act.last];
    s.rect(x, y0, 8, Math.max(2, y1 - y0), { fill: theme.grid, stroke: theme.axis });
  }

  // Times (and gaps, compressed) at the left
  let lastLabel = -Infinity;
  m.items.forEach((it, i) => {
    const y = ys[i];
    if (y - lastLabel < 12) return;
    lastLabel = y;
    const text =
      scene.mode === 'compressed' && i > 0 ? formatGap(it.gap) : `${formatTime(it.time)}`;
    s.text(a.x + LEFT - 8, y, text, {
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
  return { marks };
}

// The size an export needs
export function exportSize(
  scene: SequenceScene,
  o: { theme: Theme; title?: string; legend: boolean; width: number },
): { width: number; height: number } {
  const width = sequenceWidth(scene.model, o.width);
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
