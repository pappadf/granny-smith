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
  key: string; // its family and the value of a from / to field ("id:7")
  label: string;
}

// The kind of numbers an event's ends are: SCSI bus ids or network nodes
type Family = 'id' | 'node';

// The classes whose ends are bus ids: those with an event from or to an
// initiator or a target (their other events' src/dst are bus ids too)
function idClasses(sites: readonly SiteInfo[]): Set<string> {
  const out = new Set<string>();
  for (const s of sites)
    if ([s.from, s.to].some((e) => e === 'initiator' || e === 'target')) out.add(s.cls);
  return out;
}

// A participant's label: the profile's name for the value under its own
// field or another end field of its family, else "Mac (ID 7)" for a SCSI
// initiator, "target 0" for another SCSI id, "node 10" for a network node
export function participantLabel(
  profile: Profile | null,
  family: Family,
  field: string,
  value: string,
  siblings: readonly string[],
  initiators: ReadonlySet<string>,
): string {
  for (const f of [field, ...siblings.filter((x) => x !== field)]) {
    const named = displayName(profile, f, value);
    if (named !== value) return named;
  }
  if (family === 'id')
    return field === 'initiator' || initiators.has(value) ? `Mac (ID ${value})` : `target ${value}`;
  return `node ${value}`;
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
  const ids = idClasses(meta.sites);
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

  // Participants: a SCSI id and a network node of the same number are
  // different columns; a column is named by the profile (under the field
  // that names it, or any other end field of its family), else as a SCSI
  // initiator ("Mac (ID 7)") or target, or a node
  const endFields = new Map<Family, string[]>();
  for (const site of meta.sites)
    for (const f of [site.from, site.to]) {
      if (!f) continue;
      const fam: Family = ids.has(site.cls) ? 'id' : 'node';
      const list = endFields.get(fam) ?? [];
      if (!list.includes(f)) list.push(f);
      endFields.set(fam, list.sort());
    }
  // The SCSI ids that act as initiator anywhere in the rows
  const initiators = new Set<string>();
  for (const r of rows) {
    const site = siteOf(r.row.stream);
    if (!site || !ids.has(site.cls)) continue;
    if (site.from === 'initiator' && r.from) initiators.add(r.from);
    if (site.to === 'initiator' && r.to) initiators.add(r.to);
  }
  const participants: SeqParticipant[] = [];
  const pIndex = new Map<string, number>();
  const participant = (site: SiteInfo, field: string, value: string): number => {
    if (!value) return -1;
    const fam: Family = ids.has(site.cls) ? 'id' : 'node';
    const key = `${fam}:${value}`;
    let i = pIndex.get(key);
    if (i === undefined) {
      i = participants.length;
      pIndex.set(key, i);
      participants.push({
        key,
        label: participantLabel(profile, fam, field, value, endFields.get(fam) ?? [], initiators),
      });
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
    const from = participant(site, site.from, r.from);
    const to = participant(site, site.to, r.to);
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
