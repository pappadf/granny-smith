// The Timeline drawn through the drawing surface (app/draw): the same code
// draws the live canvas and the SVG and PNG exports.  It returns the layout
// it drew (row rectangles, the time scale, a mark per drawn item) so hover,
// click and range selection are computed from what is on screen.

import {
  contrastText,
  drawAxis,
  drawFrame,
  scaleTicks,
  seriesColor,
  SvgSurface,
  tickStyle,
  timeScale,
  type LegendItem,
  type Mark,
  type Rect,
  type Scale,
  type Surface,
  type Theme,
} from '@granny-smith/draw';
import {
  baseOf,
  type CounterLine,
  type LaneRow,
  type TimelineModel,
  type TItem,
  type TMarker,
} from '@/logstore/lanes';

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
  // Colour keys and lanes to palette slots, kept across redraws so a
  // value keeps its colour while the window moves
  colors: Map<string, number>;
  selection: { span: number | null; seq: number | null };
  range: [number, number] | null;
  scrollY: number; // rows scrolled off the top (the live view)
  accent?: string; // the selection's colour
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

// The palette colour of a colour key (or a lane, for marks without one)
function colorOf(scene: TimelineScene, theme: Theme, key: string, lane: string): string {
  const k = key || `lane\u0001${baseOf(lane)}`;
  let i = scene.colors.get(k);
  if (i === undefined) {
    i = scene.colors.size;
    scene.colors.set(k, i);
  }
  return seriesColor(theme, i);
}

// The legend: the colour keys the window's marks use
export function legendOf(scene: TimelineScene, theme: Theme): LegendItem[] {
  const used = new Set(scene.model.items.map((i) => i.color).filter(Boolean));
  return [...scene.model.legend]
    .filter(([k]) => used.has(k))
    .sort((a, b) => a[1].localeCompare(b[1]))
    .map(([k, label]) => ({ label, color: colorOf(scene, theme, k, '') }));
}

// Draws the timeline; `full` draws every row (an export), else the rows
// below scene.scrollY that fit
export function drawTimeline(
  s: Surface,
  scene: TimelineScene,
  o: { theme: Theme; title?: string; legend: boolean; full: boolean },
): TimelineGeom {
  const theme = o.theme;
  const style = tickStyle(theme);
  const frame = drawFrame(s, {
    theme,
    title: o.title,
    legend: o.legend,
    legendItems: o.legend ? legendOf(scene, theme) : [],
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
  const plot: Rect = {
    x: area.x + labelW,
    y: area.y + AXIS_H,
    w: Math.max(1, area.w - labelW - 16), // room for the last tick label
    h: Math.max(0, area.h - AXIS_H),
  };
  const x = timeScale([scene.t0, scene.t1], [plot.x, plot.x + plot.w], { unit: 1e-9 });
  const ticks = scaleTicks(x, Math.max(2, Math.floor(plot.w / 100)));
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
      s.text(area.x + 2, g.y + g.h / 2, `${r.collapsed ? '▸' : '▾'} ${r.label}`, {
        ...style,
        weight: 'bold',
        color: theme.foreground,
        baseline: 'middle',
      });
      return;
    }
    if (i % 2 === 1) s.rect(plot.x, g.y, plot.w, g.h, { fill: theme.grid, opacity: 0.35 });
    s.pushClip(area.x, g.y, labelW - 4, g.h);
    s.text(area.x + 4 + r.depth * 10, g.y + g.h / 2, r.label, {
      ...style,
      color: r.kind === 'frames' ? theme.muted : theme.foreground,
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
  for (const it of scene.model.items) {
    const g = byKey.get(it.lane);
    if (!g || it.t1 < t0 || it.t0 > t1 || g.y + g.h < plot.y || g.y > bottom) continue;
    const xa = x.map(Math.max(it.t0, t0));
    const xb = x.map(Math.min(it.t1, t1));
    const fill = colorOf(scene, theme, it.color, it.lane);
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
    s.rect(bar.x, bar.y, bar.w, bar.h, { fill, opacity: it.open ? 0.6 : 1 });
    if (selected)
      s.rect(bar.x - 1, bar.y - 1, bar.w + 2, bar.h + 2, { stroke: accent, lineWidth: 2 });
    marks.push({ ...bar, datum: { kind: 'item', item: it } });
    if (it.label && bar.h >= theme.fontSize && bar.w > 24) {
      const tw = s.measureText(it.label, style);
      if (tw + 6 <= bar.w)
        s.text(bar.x + 3, bar.y + bar.h / 2, it.label, {
          ...style,
          color: contrastText(fill),
          baseline: 'middle',
        });
    }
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
    s.path(pts, { stroke: colorOf(scene, theme, '', line.lane), lineWidth: 1.5 });
    s.text(plot.x + plot.w - 2, g.y + 1, `${line.min}–${line.max}`, {
      ...style,
      size: theme.fontSize - 2,
      align: 'end',
      baseline: 'top',
    });
  }

  // The frame lane: a tick per frame (the live view lays thumbnails over it)
  const fr = byKey.get('frames');
  if (fr && fr.y + fr.h >= plot.y && fr.y <= bottom)
    for (const t of scene.model.frames) {
      if (t < t0 || t > t1) continue;
      const fx = x.map(t);
      s.line(fx, fr.y + fr.h - 6, fx, fr.y + fr.h - 2, { stroke: theme.axis });
    }

  // Markers: dashed lines across the lanes, labelled at the foot
  const lanesBottom = Math.min(bottom, y);
  for (const m of scene.model.markers) {
    if (m.t < t0 || m.t > t1) continue;
    const mx = x.map(m.t);
    const color = m.color ?? theme.marker;
    s.line(mx, plot.y, mx, lanesBottom, { stroke: color, dash: [4, 3] });
    if (m.label) s.text(mx + 3, lanesBottom - 2, m.label, { ...style, color, baseline: 'bottom' });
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
