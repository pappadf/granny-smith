// The Timeline drawn through the drawing surface (app/draw): the same code
// draws the live canvas and the SVG and PNG exports.  It returns the layout
// it drew (row rectangles, the time scale, a mark per drawn item) so hover,
// click and range selection are computed from what is on screen.

import {
  CATEGORICAL,
  CATEGORICAL_WIDE,
  contrastText,
  drawAxis,
  drawFrame,
  mixColor,
  SvgSurface,
  tickStyle,
  timeScale,
  type AxisTick,
  type LegendItem,
  type Mark,
  type Rect,
  type Scale,
  type Surface,
  type SurfaceImage,
  type Theme,
} from '@granny-smith/draw';
import {
  baseOf,
  type ColorDomain,
  type CounterLine,
  type LaneRow,
  type TimelineModel,
  type TItem,
  type TMarker,
} from '@/logstore/lanes';
import { formatGap } from '@/logstore/sequence';

// What a mark of the timeline stands for
export type HitDatum =
  | { kind: 'item'; item: TItem }
  | { kind: 'marker'; marker: TMarker }
  | { kind: 'counter'; line: CounterLine; index: number };

// Everything one drawing needs
export interface TimelineScene {
  rows: LaneRow[];
  model: TimelineModel;
  t0: number;
  t1: number;
  selection: { span: number | null; seq: number | null };
  range: [number, number] | null;
  scrollY: number; // rows scrolled off the top (the live view)
  accent?: string; // the selection's colour
  // The screen thumbnails to draw over the frame lane (an export; the live
  // view lays them over the canvas as elements): the one shown at a guest
  // time, and the decoded images by URL (a canvas draws only those)
  thumbs?: {
    at: (time: number) => { time: number; url: string } | null;
    bitmaps?: Map<string, NonNullable<SurfaceImage['bitmap']>>;
  };
}

// The layout a drawing returns
export interface TimelineGeom {
  plot: Rect; // the lanes' area (right of the labels, below the axis)
  labelX: number;
  rows: { row: LaneRow; y: number; h: number }[]; // y in surface pixels
  x: Scale;
  marks: Mark<HitDatum>[];
  contentHeight: number; // every row's height together
}

// A thumbnail's box over the frame lane, border included
export const THUMB_W = 56;
export const THUMB_H = 40;

// Where the thumbnails over the frame lane go: one per thumbnail width
// across the lanes, each the screen at its middle's time (as `at` gives
// it), none for a time far outside the window; none when the frame lane's
// top is scrolled out of the lanes' area.  The live view and the export
// both place them so.
export function thumbPlacements<T extends { time: number }>(
  g: Pick<TimelineGeom, 'plot' | 'rows' | 'x'>,
  t0: number,
  t1: number,
  at: (time: number) => T | null,
): { x: number; y: number; thumb: T }[] {
  const row = g.rows.find((r) => r.row.kind === 'frames');
  if (!row || row.y < g.plot.y || row.y > g.plot.y + g.plot.h) return [];
  const out: { x: number; y: number; thumb: T }[] = [];
  for (let px = g.plot.x; px + THUMB_W <= g.plot.x + g.plot.w; px += THUMB_W + 2) {
    const f = at(g.x.invert(px + THUMB_W / 2));
    if (!f || f.time > t1 || f.time < t0 - (t1 - t0)) continue;
    out.push({ x: px, y: row.y + 2, thumb: f });
  }
  return out;
}

// The axis band's height
const AXIS_H = 22;
// The label column's widest
const MAX_LABEL_W = 220;

// A row's height in pixels
export function rowHeight(r: LaneRow): number {
  if (r.kind === 'group') return 18;
  if (r.kind === 'frames') return 44;
  if (r.draw === 'counter') return 30;
  return 20;
}

// Guest seconds with the decimals a step of `stepNs` needs
function secondsText(ns: number, stepNs: number): string {
  const d = Math.max(0, Math.min(9, Math.ceil(-Math.log10(stepNs / 1e9) - 1e-9)));
  return `${(ns / 1e9).toFixed(d)} s`;
}

// The axis ticks: guest seconds as the panel's time range shows them
// ("215.0476 s"); zoomed in past a microsecond step, the first tick
// absolute and the rest relative to it ("+200 ns"), which stays readable
export function timeTicks(x: Scale, count: number): AxisTick[] {
  const ts = x.ticks(count);
  if (!ts.length) return [];
  const step = ts.length > 1 ? ts[1] - ts[0] : Math.abs(x.domain[1] - x.domain[0]);
  if (step >= 1e3) return ts.map((t) => ({ pos: x.map(t), label: secondsText(t, step) }));
  return ts.map((t, i) => ({
    pos: x.map(t),
    label: i === 0 ? secondsText(t, step) : formatGap(t - ts[0]),
  }));
}

// A string's stable hash (FNV-1a, 32 bits), for palette slots keyed by value
export function stableHash(text: string): number {
  let h = 0x811c9dc5;
  for (let i = 0; i < text.length; i++) {
    h ^= text.charCodeAt(i);
    h = Math.imul(h, 0x01000193);
  }
  return h >>> 0;
}

// The palette values are coloured from: the theme's series, widened with
// the draw package's wide categorical set to twenty colours
export function valuePalette(theme: Theme): readonly string[] {
  if (theme.series.length >= CATEGORICAL_WIDE.length) return theme.series;
  return [...theme.series, ...CATEGORICAL_WIDE.filter((c) => !theme.series.includes(c))];
}

// Palette slots for a set of keys: each key's slot from a hash of the key,
// so a value keeps its colour whatever else is shown and whenever it was
// first seen; a key whose slot another holds takes the next free one
// (in a fixed order), so a set no larger than the palette repeats none
export function assignSlots(keys: Iterable<string>, n: number): Map<string, number> {
  const pref = (k: string) => stableHash(k) % n;
  const sorted = [...new Set(keys)].sort(
    (a, b) => pref(a) - pref(b) || (a < b ? -1 : a > b ? 1 : 0),
  );
  const used = new Set<number>();
  const out = new Map<string, number>();
  for (const k of sorted) {
    let i = pref(k);
    if (used.size < n) while (used.has(i)) i = (i + 1) % n;
    used.add(i);
    out.set(k, i);
  }
  return out;
}

// The colours of one drawing: a value's from its field and the value alone,
// a lane's (marks without a value) from its key alone.  A state's value
// keeps off the palette's red, which reads as an error, unless its name
// (the profile's, when it names it) says it is one
interface Colors {
  of(key: string, lane: string, state?: boolean): string;
}

// The palette's red: an error's colour, kept for values named like one
const ERROR_RED = CATEGORICAL[2];

// Whether a value's name reads as an error ("error", "timeout", "failed")
export function errorLike(value: string): boolean {
  return /\b(err(or)?s?|fail(ed|ure)?|fault|abort(ed)?|time[ -]?out|timed out|reject(ed)?|bad|invalid|panic)\b/i.test(
    value,
  );
}

// A state value's palette slot: its own, moved off the red to the next
// slot its field's other values do not hold when it is not an error, onto
// the red when it is
export function stateSlot(domain: ColorDomain, key: string, pal: readonly string[]): number {
  const n = pal.length;
  const red = pal.indexOf(ERROR_RED);
  const slot = valueSlot(domain, key, n);
  if (red < 0) return slot;
  const i = key.indexOf('\u0001');
  const value = i < 0 ? key : key.slice(i + 1);
  if (errorLike(value)) return red;
  if (slot !== red) return slot;
  const used = new Set(
    domainSlots(domain, n)
      .values.get(i < 0 ? '' : key.slice(0, i))
      ?.values(),
  );
  for (let k = 1; k < n; k++) {
    const c = (red + k) % n;
    if (!used.has(c)) return c;
  }
  return (red + 1) % n;
}

// Slots per colour domain and palette size, made once per plan
const slotCache = new WeakMap<
  ColorDomain,
  Map<number, { values: Map<string, Map<string, number>>; lanes: Map<string, number> }>
>();

// The palette slots of a domain: each field's values resolved against that
// field's whole dictionary, the lanes against every lane
function domainSlots(
  domain: ColorDomain,
  n: number,
): { values: Map<string, Map<string, number>>; lanes: Map<string, number> } {
  let byN = slotCache.get(domain);
  if (!byN) slotCache.set(domain, (byN = new Map()));
  let out = byN.get(n);
  if (!out) {
    const values = new Map<string, Map<string, number>>();
    // A field of few values takes the palette's first, most distinct, ten
    for (const [field, dict] of domain.values)
      values.set(field, assignSlots(dict, dict.length <= BASE_SLOTS ? Math.min(n, BASE_SLOTS) : n));
    out = { values, lanes: assignSlots(domain.lanes, n) };
    byN.set(n, out);
  }
  return out;
}

// A value's palette slot, a pure function of its field and the value given
// the field's dictionary: a dictionary value its resolved slot; any other
// a number by its value (neighbours apart), else text by its hash
export function valueSlot(domain: ColorDomain, key: string, n: number): number {
  const i = key.indexOf('\u0001');
  const field = i < 0 ? '' : key.slice(0, i);
  const value = i < 0 ? key : key.slice(i + 1);
  const known = domainSlots(domain, n).values.get(field);
  const hit = known?.get(value);
  if (hit !== undefined) return hit;
  const num = value.trim() === '' ? NaN : Number(value);
  if (Number.isInteger(num)) return (((num + stableHash(field)) % n) + n) % n;
  return seenSlot(field, value, known, n);
}

// The palette's first slots, the most distinct of its colours
const BASE_SLOTS = 10;

// The red's slot in the palette (its third colour)
const RED_SLOT = CATEGORICAL.indexOf(ERROR_RED);

// Slots given to a field's text values outside its dictionary (a
// logpoint's task names): each the next free one, most distinct first, on
// first sight, kept for the session so a value's colour never changes
const seenSlots = new Map<string, Map<string, number>>();

// A text value's slot outside its field's dictionary
function seenSlot(
  field: string,
  value: string,
  known: Map<string, number> | undefined,
  n: number,
): number {
  let mine = seenSlots.get(field);
  if (!mine) seenSlots.set(field, (mine = new Map()));
  const had = mine.get(value);
  if (had !== undefined && had < n) return had;
  // The red is kept for values named like errors (stateSlot)
  const used = new Set([...(known?.values() ?? []), ...mine.values(), RED_SLOT]);
  if (errorLike(value)) used.delete(RED_SLOT);
  let slot = -1;
  for (let i = 0; i < n && slot < 0; i++) if (!used.has(i)) slot = i;
  if (slot < 0) slot = stableHash(`${field}\u0001${value}`) % n;
  mine.set(value, slot);
  return slot;
}

// The colours of a scene's values and lanes
function colorsOf(scene: TimelineScene, theme: Theme): Colors {
  const pal = valuePalette(theme);
  const n = pal.length;
  const domain = scene.model.domain;
  const lanes = domainSlots(domain, n).lanes;
  return {
    of(key, lane, state) {
      if (key && state) return pal[stateSlot(domain, key, pal)];
      if (key) return pal[valueSlot(domain, key, n)];
      const base = baseOf(lane);
      return pal[lanes.get(base) ?? stableHash(`lane\u0001${base}`) % n];
    },
  };
}

// The legend: the colour keys the window's marks use
export function legendOf(scene: TimelineScene, theme: Theme, colors?: Colors): LegendItem[] {
  const c = colors ?? colorsOf(scene, theme);
  const used = new Map<string, boolean>(); // key -> a state's value
  for (const it of scene.model.items)
    if (it.color) used.set(it.color, (used.get(it.color) ?? false) || isStateMark(it));
  return [...scene.model.legend]
    .filter(([k]) => used.has(k))
    .sort((a, b) => a[1].localeCompare(b[1]))
    .map(([k, label]) => ({ label, color: c.of(k, '', used.get(k)) }));
}

// Whether a mark is a run (or a density share) of a state's value
function isStateMark(it: TItem): boolean {
  return it.value !== undefined && it.type !== 'tick';
}

// A state's fill: its colour mixed toward the background, so runs of
// ordinary values stay quiet beside the bars and ticks of events
export function softFill(color: string, background: string): string {
  const hex = /^#([0-9a-f]{3}|[0-9a-f]{6})$/i;
  if (!hex.test(color) || !hex.test(background)) return color;
  return mixColor(color, background, 0.45);
}

// Text cut to a width, ending in an ellipsis; '' when not even one
// character and the ellipsis fit
export function fitLabel(
  s: Pick<Surface, 'measureText'>,
  text: string,
  width: number,
  style: Parameters<Surface['measureText']>[1],
): string {
  if (s.measureText(text, style) <= width) return text;
  let lo = 0;
  let hi = text.length;
  while (lo < hi) {
    const mid = (lo + hi + 1) >> 1;
    if (s.measureText(text.slice(0, mid) + '…', style) <= width) lo = mid;
    else hi = mid - 1;
  }
  return lo > 0 ? text.slice(0, lo).trimEnd() + '…' : '';
}

// Bars at least this wide carry their label (cut to fit)
export const LABEL_MIN_W = 40;

// Draws the timeline; `full` draws every row (an export), else the rows
// below scene.scrollY that fit; `minLabelW` keeps the label column at least
// that wide and `minPlotY` the lanes' top at least that low (the live
// view's floating toolbar sits in the corner they leave)
export function drawTimeline(
  s: Surface,
  scene: TimelineScene,
  o: {
    theme: Theme;
    title?: string;
    legend: boolean;
    full: boolean;
    minLabelW?: number;
    minPlotY?: number;
  },
): TimelineGeom {
  const theme = o.theme;
  const style = tickStyle(theme);
  const colors = colorsOf(scene, theme);
  const frame = drawFrame(s, {
    theme,
    title: o.title,
    legend: o.legend,
    legendItems: o.legend ? legendOf(scene, theme, colors) : [],
  });
  const area = frame.area;
  let labelW = 60;
  for (const r of scene.rows) {
    const w =
      s.measureText(r.label, { ...style, weight: r.kind === 'group' ? 'bold' : 'normal' }) +
      r.depth * 10 +
      14;
    labelW = Math.max(labelW, w);
  }
  labelW = Math.min(labelW, MAX_LABEL_W, area.w / 3);
  if (o.minLabelW) labelW = Math.min(Math.max(labelW, o.minLabelW), area.w / 2);
  const plotY = Math.max(area.y + AXIS_H, o.minPlotY ?? 0);
  const plot: Rect = {
    x: area.x + labelW,
    y: plotY,
    w: Math.max(1, area.w - labelW - 16), // room for the last tick label
    h: Math.max(0, area.y + area.h - plotY),
  };
  const x = timeScale([scene.t0, scene.t1], [plot.x, plot.x + plot.w], { unit: 1e-9 });
  const ticks = timeTicks(x, Math.max(2, Math.floor(plot.w / 110)));
  drawAxis(s, {
    orient: 'top',
    x: plot.x,
    y: plot.y,
    length: plot.w,
    ticks,
    theme,
    grid: plot.h,
    rotateOnOverlap: false,
  });

  // Rows from the top, scrolled
  const rows: TimelineGeom['rows'] = [];
  let y = plot.y - (o.full ? 0 : scene.scrollY);
  let content = 0;
  for (const r of scene.rows) {
    const h = rowHeight(r);
    rows.push({ row: r, y, h });
    y += h;
    content += h;
  }
  const byKey = new Map(rows.map((r) => [r.row.key, r]));
  const marks: Mark<HitDatum>[] = [];
  const bottom = plot.y + plot.h;

  // Labels and stripes
  s.pushClip(area.x, plot.y, area.w, plot.h);
  rows.forEach((g, i) => {
    if (g.y + g.h < plot.y || g.y > bottom) return;
    const r = g.row;
    if (r.kind === 'group') {
      s.line(area.x, g.y + 0.5, plot.x + plot.w, g.y + 0.5, { stroke: theme.grid });
      const head = fitLabel(
        s,
        `${r.collapsed ? '▸' : '▾'} ${r.label}`,
        plot.x + plot.w - area.x - 4,
        {
          ...style,
          weight: 'bold',
        },
      );
      s.text(area.x + 2, g.y + g.h / 2, head, {
        ...style,
        weight: 'bold',
        color: theme.foreground,
        baseline: 'middle',
      });
      return;
    }
    if (i % 2 === 1) s.rect(plot.x, g.y, plot.w, g.h, { fill: theme.grid, opacity: 0.35 });
    // A label too long for the column ends in an ellipsis
    const lx = area.x + 4 + r.depth * 10;
    const text = fitLabel(s, r.label, area.x + labelW - 6 - lx, style);
    s.pushClip(area.x, g.y, labelW - 4, g.h);
    s.text(lx, g.y + g.h / 2, text, {
      ...style,
      color: r.kind === 'frames' || r.idle ? theme.muted : theme.foreground,
      baseline: 'middle',
    });
    s.popClip();
  });
  s.popClip();

  // Marks
  s.pushClip(plot.x, plot.y, plot.w, plot.h);
  const [t0, t1] = [scene.t0, scene.t1];
  const sel = scene.selection;
  const accent = scene.accent ?? theme.marker;
  // Bars' labels, drawn after every bar so a later bar never covers one;
  // each stops where the next bar on its row starts
  const barLabels: {
    x: number;
    y: number;
    w: number;
    h: number;
    band: string;
    text: string;
    color: string;
  }[] = [];
  for (const it of scene.model.items) {
    const g = byKey.get(it.lane);
    if (!g || it.t1 < t0 || it.t0 > t1 || g.y + g.h < plot.y || g.y > bottom) continue;
    const xa = x.map(Math.max(it.t0, t0));
    const xb = x.map(Math.min(it.t1, t1));
    const state = isStateMark(it);
    const own = colors.of(it.color, it.lane, state);
    const fill =
      state && theme.background !== 'transparent' ? softFill(own, theme.background) : own;
    const selected =
      it.type !== 'density' &&
      ((sel.span !== null && sel.span !== 0 && it.span === sel.span) ||
        (sel.seq !== null && it.seq === sel.seq));
    if (it.type === 'tick') {
      s.line(xa, g.y + 3, xa, g.y + g.h - 3, { stroke: fill, lineWidth: selected ? 3 : 1 });
      marks.push({ x: xa - 2, y: g.y, w: 4, h: g.h, datum: { kind: 'item', item: it } });
      continue;
    }
    if (it.type === 'density') {
      const ih = g.h - 4;
      const h = Math.max(1, (it.frac ?? 1) * ih);
      const by = g.y + g.h - 2 - (it.base ?? 0) * ih - h;
      const w = Math.max(1, xb - xa);
      s.rect(xa, by, w, h, { fill, opacity: 0.85 });
      marks.push({ x: xa, y: g.y, w, h: g.h, datum: { kind: 'item', item: it } });
      continue;
    }
    const inset = Math.min(it.level * 3, (g.h - 6) / 2);
    const bar = {
      x: xa,
      y: g.y + 2 + inset,
      w: Math.max(1, xb - xa),
      h: Math.max(2, g.h - 4 - 2 * inset),
    };
    s.rect(bar.x, bar.y, bar.w, bar.h, {
      fill,
      opacity: it.lost ? 0.35 : it.open ? 0.6 : 1,
      ...(it.lost ? { stroke: own, dash: [3, 2] } : {}),
    });
    if (selected)
      s.rect(bar.x - 1, bar.y - 1, bar.w + 2, bar.h + 2, { stroke: accent, lineWidth: 2 });
    marks.push({ ...bar, datum: { kind: 'item', item: it } });
    barLabels.push({
      ...bar,
      band: `${it.lane}\u0001${bar.y}`,
      text: it.label && bar.h >= theme.fontSize ? it.label : '',
      color: it.lost ? theme.foreground : contrastText(fill),
    });
  }
  // A label fits between its bar's start and the end of its bar or the
  // start of the next bar on the same row, whichever comes first
  const bands = new Map<string, typeof barLabels>();
  for (const l of barLabels) {
    const list = bands.get(l.band);
    if (list) list.push(l);
    else bands.set(l.band, [l]);
  }
  for (const list of bands.values()) {
    list.sort((p, q) => p.x - q.x);
    list.forEach((l, i) => {
      // A bar drawn over this one from the same start hides its label
      if (!l.text || (i + 1 < list.length && list[i + 1].x === l.x)) return;
      let room = l.w;
      for (let k = i + 1; k < list.length; k++)
        if (list[k].x > l.x) {
          room = Math.min(room, list[k].x - l.x);
          break;
        }
      if (room < LABEL_MIN_W) return;
      const text = fitLabel(s, l.text, room - 6, style);
      if (text)
        s.text(l.x + 3, l.y + l.h / 2, text, {
          ...style,
          color: l.color,
          baseline: 'middle',
        });
    });
  }

  // Counters: a step line scaled to the lane
  for (const line of scene.model.counters) {
    const g = byKey.get(line.lane);
    if (!g || g.y + g.h < plot.y || g.y > bottom) continue;
    const span = line.max - line.min || 1;
    const yOf = (v: number) => g.y + g.h - 3 - ((v - line.min) / span) * (g.h - 6);
    const pts: { x: number; y: number }[] = [];
    line.points.forEach((p, i) => {
      const px = x.map(p.t);
      const py = yOf(p.v);
      if (i > 0) pts.push({ x: px, y: pts[pts.length - 1].y });
      pts.push({ x: px, y: py });
      marks.push({ x: px - 2, y: g.y, w: 4, h: g.h, datum: { kind: 'counter', line, index: i } });
    });
    if (pts.length) pts.push({ x: plot.x + plot.w, y: pts[pts.length - 1].y });
    s.path(pts, { stroke: colors.of('', line.lane), lineWidth: 1.5 });
    s.text(plot.x + plot.w - 2, g.y + 1, `${line.min}–${line.max}`, {
      ...style,
      size: theme.fontSize - 2,
      align: 'end',
      baseline: 'top',
    });
  }

  // The frame lane: a tick per frame (the thumbnails go over it, last)
  const fr = byKey.get('frames');
  if (fr && fr.y + fr.h >= plot.y && fr.y <= bottom)
    for (const t of scene.model.frames) {
      if (t < t0 || t > t1) continue;
      const fx = x.map(t);
      s.line(fx, fr.y + fr.h - 6, fx, fr.y + fr.h - 2, { stroke: theme.axis });
    }

  // Markers: dashed lines across the lanes, labelled at the foot; a label
  // that would run into the one before it (in time) is left out, the line kept
  const lanesBottom = Math.min(bottom, y);
  let labelEnd = -Infinity; // the right edge of the last label drawn
  const shownMarkers = scene.model.markers
    .filter((m) => m.t >= t0 && m.t <= t1)
    .sort((a, b) => a.t - b.t);
  const labels: { x: number; text: string; color: string; w: number }[] = [];
  for (const m of shownMarkers) {
    const mx = x.map(m.t);
    const color = m.color ?? theme.marker;
    s.line(mx, plot.y, mx, lanesBottom, { stroke: color, dash: [4, 3] });
    if (m.label && mx + 3 >= labelEnd + 4) {
      const w = s.measureText(m.label, style);
      labels.push({ x: mx + 3, text: m.label, color, w });
      labelEnd = mx + 3 + w + 4;
    }
    marks.push({
      x: mx - 3,
      y: plot.y,
      w: 6,
      h: lanesBottom - plot.y,
      datum: { kind: 'marker', marker: m },
    });
  }

  // The selected range
  if (scene.range) {
    const ra = x.map(Math.max(t0, Math.min(scene.range[0], scene.range[1])));
    const rb = x.map(Math.min(t1, Math.max(scene.range[0], scene.range[1])));
    s.rect(ra, plot.y, Math.max(1, rb - ra), lanesBottom - plot.y, { fill: accent, opacity: 0.15 });
    s.line(ra, plot.y, ra, lanesBottom, { stroke: accent });
    s.line(rb, plot.y, rb, lanesBottom, { stroke: accent });
  }

  // The markers' labels last, each on a chip of the background, so no line
  // or mark runs through them
  const chipH = theme.fontSize + 4;
  for (const l of labels) {
    s.rect(l.x - 2, lanesBottom - 1 - chipH, l.w + 4, chipH, { fill: theme.background });
    s.text(l.x, lanesBottom - 3, l.text, { ...style, color: l.color, baseline: 'bottom' });
  }

  // The screen thumbnails over everything, as the live view lays them
  if (scene.thumbs) {
    const { at, bitmaps } = scene.thumbs;
    for (const p of thumbPlacements({ plot, rows, x }, t0, t1, at)) {
      s.rect(p.x + 0.5, p.y + 0.5, THUMB_W - 1, THUMB_H - 1, { stroke: theme.grid });
      s.image(p.x + 1, p.y + 1, THUMB_W - 2, THUMB_H - 2, {
        url: p.thumb.url,
        bitmap: bitmaps?.get(p.thumb.url),
      });
    }
  }
  s.popClip();
  return { plot, labelX: area.x, rows, x, marks, contentHeight: content };
}

// The height an export needs to show every row
export function exportHeight(
  scene: TimelineScene,
  o: { theme: Theme; title?: string; legend: boolean; width: number },
): number {
  const probe = new SvgSurface({ width: o.width, height: 10000 });
  const frame = drawFrame(probe, {
    theme: o.theme,
    title: o.title,
    legend: o.legend,
    legendItems: o.legend ? legendOf(scene, o.theme) : [],
  });
  let content = 0;
  for (const r of scene.rows) content += rowHeight(r);
  return Math.ceil(frame.area.y + AXIS_H + content + 12);
}
