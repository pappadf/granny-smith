// The Sequence view's model, as a pure function over the store's sequence
// rows: participants are the values of the fields an event declares as its
// ends (from, to); an event with both is a message, drawn as an arrow, any
// other record of a participant sits on its column.  Records nest by
// parent span: a depth chooses how deep to draw, and one span can be
// expanded alone.  The view names no protocol: the depth is the nesting
// depth by parent span, counted from the outermost span that is a message
// (a bus command under a guest call with no ends is at the top).

import { displayName, type Profile } from './profile';
import { renderText } from './render';
import type { SequenceRow } from './store';
import { KIND_BEGIN, KIND_END, type SiteInfo, type StoreMeta } from './types';

// A column
export interface SeqParticipant {
  key: string; // the value of a from / to field
  label: string;
}

// A drawn record: an arrow between two columns or a note on one
export interface SeqItem {
  index: number; // its place, top to bottom
  seq: number;
  stream: number;
  time: number;
  from: number; // participant index, -1 for none
  to: number;
  arrow: boolean;
  text: string;
  event: string;
  depth: number; // its level: nesting below its outermost message ancestor
  span: number; // its span (a begin or end), 0 for none
  parent: number; // the span it nests under, 0 for none
  begin: boolean; // the begin of a span
  end: boolean; // the end of a span
  hidden: number; // children not drawn at this depth (expand to draw them)
  expanded: boolean;
  gap: number; // ns since the item above (NaN for the first)
}

// A span drawn as an activation bar on the column of its receiver
export interface SeqActivation {
  participant: number;
  first: number; // item index of its begin
  last: number; // of its end (or the last item when it has none here)
  span: number;
  level: number; // bars nested on one column step right
}

// The model
export interface SequenceModel {
  participants: SeqParticipant[];
  items: SeqItem[];
  activations: SeqActivation[];
  arrows: number; // arrows that would be drawn
  tooMany: boolean; // more than the limit: the view asks to narrow
  minDepth: number;
  maxDepth: number;
  depth: number; // the depth in effect (never above the shallowest record)
  t0: number;
  t1: number;
}

// The options
export interface SequenceOptions {
  depth: number;
  expanded: ReadonlySet<number>;
  limit: number;
}

// Builds the model of the rows a sequence query answered
export function buildSequence(
  rows: readonly SequenceRow[],
  meta: StoreMeta,
  profile: Profile | null,
  o: SequenceOptions,
): SequenceModel {
  const siteById = new Map(meta.sites.map((s) => [s.id, s]));
  const siteOf = (stream: number): SiteInfo | undefined => {
    const st = meta.streams[stream];
    return st ? siteById.get(st.site) : undefined;
  };
  const spanParent = new Map<number, number>();
  const beginRow = new Map<number, SequenceRow>();
  for (const r of rows) {
    const site = siteOf(r.row.stream);
    if (site?.kind === KIND_BEGIN && r.row.span) {
      if (r.row.parent) spanParent.set(r.row.span, r.row.parent);
      if (!beginRow.has(r.row.span)) beginRow.set(r.row.span, r);
    }
  }

  // The span a record nests under: a span's own parent, else the record's
  const parentOf = (r: SequenceRow): number => {
    const site = siteOf(r.row.stream);
    if (r.row.span && (site?.kind === KIND_BEGIN || site?.kind === KIND_END))
      return spanParent.get(r.row.span) ?? r.row.parent;
    return r.row.parent;
  };
  // A record's level: its nesting depth below the outermost of its
  // ancestors that is a message here (a span whose parent, a guest call
  // say, has no ends of its own is at the top)
  const levels = new Map<SequenceRow, number>();
  const rootOf = (r: SequenceRow): SequenceRow => {
    let q = r;
    for (let guard = 0; guard < 64; guard++) {
      const p = parentOf(q);
      const b = p ? beginRow.get(p) : undefined;
      if (!b || b === q) break;
      q = b;
    }
    return q;
  };
  let minDepth = Infinity;
  let maxDepth = 0;
  for (const r of rows) {
    const lvl = Math.max(0, r.depth - rootOf(r).depth);
    levels.set(r, lvl);
    minDepth = Math.min(minDepth, lvl);
    maxDepth = Math.max(maxDepth, lvl);
  }
  if (!Number.isFinite(minDepth)) minDepth = 0;
  const depth = Math.max(o.depth, minDepth);
  const levelOf = (r: SequenceRow): number => levels.get(r) ?? 0;

  // Whether a record is drawn: at the depth, or under an expanded span drawn
  const memo = new Map<SequenceRow, boolean>();
  const visible = (r: SequenceRow, guard = 0): boolean => {
    const hit = memo.get(r);
    if (hit !== undefined) return hit;
    let v = levelOf(r) <= depth;
    if (!v) {
      const p = parentOf(r);
      if (p && o.expanded.has(p) && guard < 64) {
        const b = beginRow.get(p);
        v = b ? b !== r && visible(b, guard + 1) : true;
      }
    }
    memo.set(r, v);
    return v;
  };

  // Children not drawn, per span
  const hiddenUnder = new Map<number, number>();
  for (const r of rows) {
    if (visible(r)) continue;
    const p = parentOf(r);
    if (p) hiddenUnder.set(p, (hiddenUnder.get(p) ?? 0) + 1);
  }

  const participants: SeqParticipant[] = [];
  const pIndex = new Map<string, number>();
  const participant = (field: string, value: string): number => {
    if (!value) return -1;
    const named = displayName(profile, field, value);
    let i = pIndex.get(value);
    if (i === undefined) {
      i = participants.length;
      pIndex.set(value, i);
      participants.push({ key: value, label: named !== value ? named : `${field} ${value}` });
    } else if (named !== value && participants[i].label !== named) {
      // A display name from any field that names the value wins
      if (participants[i].label.endsWith(` ${value}`)) participants[i].label = named;
    }
    return i;
  };

  const items: SeqItem[] = [];
  let arrows = 0;
  let prevTime = NaN;
  for (const r of rows) {
    if (!visible(r)) continue;
    const site = siteOf(r.row.stream);
    if (!site) continue;
    const from = participant(site.from, r.from);
    const to = participant(site.to, r.to);
    if (from < 0 && to < 0) continue;
    const arrow = from >= 0 && to >= 0;
    if (arrow) arrows++;
    const isBegin = site.kind === KIND_BEGIN && !!r.row.span;
    items.push({
      index: items.length,
      seq: r.row.seq,
      stream: r.row.stream,
      time: r.row.time,
      from,
      to,
      arrow,
      text: renderText(site, r.row.values),
      event: site.event,
      depth: levelOf(r),
      span: r.row.span,
      parent: parentOf(r),
      begin: isBegin,
      end: site.kind === KIND_END && !!r.row.span,
      hidden: isBegin ? (hiddenUnder.get(r.row.span) ?? 0) : 0,
      expanded: isBegin && o.expanded.has(r.row.span),
      gap: r.row.time - prevTime,
    });
    prevTime = r.row.time;
  }

  // Activations: a span's begin to its end, on the receiver's column
  const activations: SeqActivation[] = [];
  const open = new Map<number, SeqItem>();
  for (const it of items) {
    if (it.begin) open.set(it.span, it);
    else if (it.end && open.has(it.span)) {
      const b = open.get(it.span)!;
      open.delete(it.span);
      const col = b.to >= 0 ? b.to : b.from;
      activations.push({
        participant: col,
        first: b.index,
        last: it.index,
        span: it.span,
        level: 0,
      });
    }
  }
  for (const b of open.values()) {
    const col = b.to >= 0 ? b.to : b.from;
    activations.push({
      participant: col,
      first: b.index,
      last: Math.max(b.index, items.length - 1),
      span: b.span,
      level: 0,
    });
  }
  // Nested activations on one column step right
  activations.sort((a, b) => a.first - b.first || b.last - a.last);
  for (let i = 0; i < activations.length; i++) {
    const a = activations[i];
    for (let k = 0; k < i; k++) {
      const q = activations[k];
      if (q.participant === a.participant && q.first <= a.first && q.last >= a.last)
        a.level = Math.max(a.level, q.level + 1);
    }
  }

  return {
    participants,
    items,
    activations,
    arrows,
    tooMany: arrows > o.limit,
    minDepth,
    maxDepth,
    depth,
    t0: items.length ? items[0].time : NaN,
    t1: items.length ? items[items.length - 1].time : NaN,
  };
}

// A gap in guest time as short text ("+1.2 ms")
export function formatGap(ns: number): string {
  if (!Number.isFinite(ns)) return '';
  const a = Math.abs(ns);
  if (a < 1e3) return `+${a.toFixed(0)} ns`;
  if (a < 1e6) return `+${(a / 1e3).toFixed(a < 1e4 ? 1 : 0)} µs`;
  if (a < 1e9) return `+${(a / 1e6).toFixed(a < 1e7 ? 2 : 1)} ms`;
  return `+${(a / 1e9).toFixed(3)} s`;
}
