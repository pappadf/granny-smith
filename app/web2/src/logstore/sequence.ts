// The Sequence view's model, as a pure function over the store's sequence
// rows: participants are the values of the fields an event declares as its
// ends (from, to); an event with both is a message, drawn as an arrow, any
// other record of a participant sits on its column.  Records nest by
// parent span: a depth chooses how deep to draw, and one span can be
// expanded alone.  The view names no protocol: the depth is the nesting
// depth by parent span, counted from the outermost span that is a message
// (a bus command under a guest call with no ends is at the top).
//
// Call spans (a logpoint's call:true span, or the outer span of a profile's
// contain rule) have no ends of their own: callRows() turns their spans into
// rows, drawn as messages to themselves on a column of their own (the guest's
// calls), and a contain rule nests the spans it names under the call that
// contains them in time, as the Timeline does.

import { fillTemplate } from './lanes';
import { displayName, matches, type ContainRule, type Profile } from './profile';
import { renderText } from './render';
import type { SequenceRow, SpanRow } from './store';
import { KIND_BEGIN, KIND_END, type SiteInfo, type SourceInfo, type StoreMeta } from './types';

// The key and the label of the column of the guest's calls
export const CALL_PARTICIPANT = 'call:guest';
export const CALL_LABEL = 'Guest calls';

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
  // A call and its return drawn as one self-message: the time between
  // them, and the return's text (else undefined)
  duration?: number;
  endText?: string;
  endSeq?: number;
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
  arrows: number; // arrows the window holds at this depth (a call with its return as one)
  drawn: number; // of them drawn: the newest `limit` when there are more
  tooMany: boolean; // more than the limit: the newest drawn, the earlier left out
  minDepth: number;
  maxDepth: number;
  depth: number; // the depth in effect (never above the shallowest record)
  t0: number;
  t1: number;
  events: string[]; // every event the store declares: the colours' domain
}

// The options
export interface SequenceOptions {
  depth: number;
  expanded: ReadonlySet<number>;
  limit: number;
}

// The site and the source of a stream, from the meta
function streamParts(
  meta: StoreMeta,
  stream: number,
): { site: SiteInfo | undefined; source: SourceInfo | undefined } {
  const st = meta.streams[stream];
  if (!st) return { site: undefined, source: undefined };
  return {
    site: meta.sites.find((s) => s.id === st.site),
    source: meta.sources.find((s) => s.id === st.source),
  };
}

// Whether a site's spans are calls: a span with no ends of its own that is
// a logpoint's call or the outer span of a contain rule
function isCallSite(
  site: SiteInfo,
  source: SourceInfo | undefined,
  contain: readonly ContainRule[],
): boolean {
  if (site.kind !== KIND_BEGIN || site.from || site.to) return false;
  return site.cls === 'logpoint' || contain.some((r) => matches(r.outer, site, source));
}

// The streams whose spans the Sequence draws as calls
export function callStreams(meta: StoreMeta, profile: Profile | null): number[] {
  const contain = profile?.timeline?.contain ?? [];
  const out: number[] = [];
  for (const st of meta.streams) {
    const { site, source } = streamParts(meta, st.id);
    if (site && isCallSite(site, source, contain)) out.push(st.id);
  }
  return out;
}

// The rows of call spans: each span's begin, and its end when it ended by
// t1 (an end later than the window is left open)
export function callRows(spans: readonly SpanRow[], t1 = Infinity): SequenceRow[] {
  const out: SequenceRow[] = [];
  for (const sp of spans) {
    const base = { instr: 0, pc: 0, span: sp.span, parent: sp.parent, level: 0 };
    out.push({
      row: {
        ...base,
        seq: sp.beginSeq,
        stream: sp.beginStream,
        time: sp.t0,
        values: sp.begin ?? [],
      },
      from: '',
      to: '',
      depth: sp.depth,
    });
    if (sp.endStream >= 0 && !Number.isNaN(sp.t1) && sp.t1 <= t1)
      out.push({
        row: { ...base, seq: sp.endSeq, stream: sp.endStream, time: sp.t1, values: sp.end ?? [] },
        from: '',
        to: '',
        depth: sp.depth,
      });
  }
  return out;
}

// Merges two lists of rows in time (then arrival) order, a row once
export function mergeRows(a: readonly SequenceRow[], b: readonly SequenceRow[]): SequenceRow[] {
  const seen = new Set<string>();
  const out: SequenceRow[] = [];
  for (const r of [...a, ...b]) {
    const k = `${r.row.stream}:${r.row.seq}`;
    if (seen.has(k)) continue;
    seen.add(k);
    out.push(r);
  }
  return out.sort((x, y) => x.row.time - y.row.time || x.row.seq - y.row.seq);
}

// A message's text as drawn: the record's, its arrows as one glyph
function messageText(text: string): string {
  return text.replace(/\s*->\s*/g, ' → ');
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
  const sourceById = new Map(meta.sources.map((s) => [s.id, s]));
  const siteOf = (stream: number): SiteInfo | undefined => {
    const st = meta.streams[stream];
    return st ? siteById.get(st.site) : undefined;
  };
  const sourceOf = (stream: number): SourceInfo | undefined => {
    const st = meta.streams[stream];
    return st ? sourceById.get(st.source) : undefined;
  };
  const contain = profile?.timeline?.contain ?? [];
  const spanParent = new Map<number, number>();
  const beginRow = new Map<number, SequenceRow>();
  const endTime = new Map<number, number>(); // span -> its end's time here
  for (const r of rows) {
    const site = siteOf(r.row.stream);
    if (site?.kind === KIND_BEGIN && r.row.span) {
      if (r.row.parent) spanParent.set(r.row.span, r.row.parent);
      if (!beginRow.has(r.row.span)) beginRow.set(r.row.span, r);
    } else if (site?.kind === KIND_END && r.row.span) endTime.set(r.row.span, r.row.time);
  }
  // Whether a row is a call (drawn on the guest's calls column)
  const isCall = (r: SequenceRow): boolean => {
    const site = siteOf(r.row.stream);
    if (!site || r.from || r.to || !r.row.span) return false;
    if (site.kind === KIND_END) {
      const b = beginRow.get(r.row.span);
      return !!b && b !== r && isCall(b);
    }
    return isCallSite(site, sourceOf(r.row.stream), contain);
  };

  // Contain rules: a span with no parent nests under the smallest call span
  // of the rule's outer streams that contains it in time (of equal ones the
  // lowest span id), as on the Timeline
  const containLink = new Set<number>(); // spans placed by a contain rule
  for (const rule of contain) {
    const outer: { span: number; t0: number; t1: number }[] = [];
    for (const [span, b] of beginRow) {
      const site = siteOf(b.row.stream);
      if (site && matches(rule.outer, site, sourceOf(b.row.stream)))
        outer.push({ span, t0: b.row.time, t1: endTime.get(span) ?? Infinity });
    }
    if (!outer.length) continue;
    for (const [span, b] of beginRow) {
      if (spanParent.has(span)) continue;
      const site = siteOf(b.row.stream);
      if (!site || !matches(rule.inner, site, sourceOf(b.row.stream))) continue;
      const t0 = b.row.time;
      const t1 = endTime.get(span) ?? t0;
      let best: { span: number; t0: number; t1: number } | null = null;
      for (const o of outer) {
        if (o.span === span || o.t0 > t0 || o.t1 < t1) continue;
        const len = o.t1 - o.t0;
        const bestLen = best ? best.t1 - best.t0 : Infinity;
        if (!best || len < bestLen || (len === bestLen && o.span < best.span)) best = o;
      }
      if (best) {
        spanParent.set(span, best.span);
        containLink.add(span);
      }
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
  // ancestors drawn here (a span whose parent, a guest call say, is not
  // among the rows is at the top); a step the core nests counts as the
  // store's depths differ, a step a contain rule made as one level
  const levels = new Map<SequenceRow, number>();
  const levelAt = (r: SequenceRow, guard = 0): number => {
    const hit = levels.get(r);
    if (hit !== undefined) return hit;
    const p = parentOf(r);
    const b = p ? beginRow.get(p) : undefined;
    let lvl = 0;
    if (b && b !== r && guard < 64) {
      const site = siteOf(r.row.stream);
      const own = site?.kind === KIND_BEGIN || site?.kind === KIND_END;
      const step = own && containLink.has(r.row.span) ? 1 : Math.max(0, r.depth - b.depth);
      lvl = levelAt(b, guard + 1) + step;
    }
    levels.set(r, lvl);
    return lvl;
  };
  let minDepth = Infinity;
  let maxDepth = 0;
  for (const r of rows) {
    const lvl = levelAt(r);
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
  let participants: SeqParticipant[] = [];
  const pIndex = new Map<string, number>();
  // The column of the guest's calls
  const callColumn = (): number => {
    let i = pIndex.get(CALL_PARTICIPANT);
    if (i === undefined) {
      i = participants.length;
      pIndex.set(CALL_PARTICIPANT, i);
      participants.push({ key: CALL_PARTICIPANT, label: CALL_LABEL });
    }
    return i;
  };
  // A call's text: its event and the label the profile's lane rule gives it
  const callText = (r: SequenceRow, site: SiteInfo): string => {
    if (site.kind === KIND_END) return renderText(site, r.row.values);
    const rule = profile?.timeline?.lanes?.find((l) =>
      matches(l.match, site, sourceOf(r.row.stream)),
    );
    const label = rule?.label ? fillTemplate(rule.label, site, r.row.values, profile) : '';
    return label ? `${site.event} ${label}` : renderText(site, r.row.values);
  };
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

  let items: SeqItem[] = [];
  let arrows = 0;
  let prevTime = NaN;
  for (const r of rows) {
    if (!visible(r)) continue;
    const site = siteOf(r.row.stream);
    if (!site) continue;
    const call = isCall(r);
    const from = call ? callColumn() : participant(site, site.from, r.from);
    const to = call ? from : participant(site, site.to, r.to);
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
      text: messageText(call ? callText(r, site) : renderText(site, r.row.values)),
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

  // A message to itself directly followed by its own end (a guest call and
  // its return, nothing drawn between them) is one row: the call, with the
  // time it took
  {
    const merged: SeqItem[] = [];
    for (let i = 0; i < items.length; i++) {
      const b = items[i];
      const e = items[i + 1];
      if (
        e &&
        b.begin &&
        e.end &&
        b.span === e.span &&
        b.arrow &&
        e.arrow &&
        b.from === b.to &&
        e.from === b.from &&
        e.to === b.to
      ) {
        const duration = e.time - b.time;
        merged.push({
          ...b,
          text: `${b.text} · ${formatDuration(duration)}`,
          duration,
          endText: e.text,
          endSeq: e.seq,
        });
        arrows--;
        i++;
        continue;
      }
      merged.push(b);
    }
    items = merged.map((it, i) => ({
      ...it,
      index: i,
      gap: i === 0 ? NaN : it.time - merged[i - 1].time,
    }));
  }

  // Past the limit only the newest `limit` arrows are drawn (the records
  // from the first of them on): the earlier ones are left out
  let drawn = arrows;
  if (arrows > o.limit) {
    let seen = 0;
    let from = items.length;
    while (from > 0 && seen < o.limit) if (items[--from].arrow) seen++;
    items = items.slice(from).map((it, i) => ({
      ...it,
      index: i,
      gap: i === 0 ? NaN : it.gap,
    }));
    drawn = o.limit;
  }

  // Only the columns an arrow drawn uses, in their order: a participant
  // with nothing but notes (an idle target) takes no width, its notes left
  // out (unless no arrow is drawn at all)
  {
    const keep = participants.map(() => -1);
    const anyArrow = items.some((it) => it.arrow);
    for (const it of items)
      if (it.arrow || !anyArrow) for (const p of [it.from, it.to]) if (p >= 0) keep[p] = 0;
    const order = [...keep.keys()].filter((p) => keep[p] >= 0);
    order.forEach((p, i) => (keep[p] = i));
    participants = order.map((p) => participants[p]);
    const shown = items.filter((it) => [it.from, it.to].some((p) => p >= 0 && keep[p] >= 0));
    items = shown.map((it, i) => ({
      ...it,
      index: i,
      from: it.from >= 0 ? keep[it.from] : -1,
      to: it.to >= 0 ? keep[it.to] : -1,
      gap: i === 0 ? NaN : it.time - shown[i - 1].time,
    }));
  }

  // Activations: a span's begin to its end, on the receiver's column (a
  // call drawn with its return as one row has none)
  const activations: SeqActivation[] = [];
  const open = new Map<number, SeqItem>();
  for (const it of items) {
    if (it.begin && it.duration === undefined) open.set(it.span, it);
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
  // A span whose end is not drawn (still open, past the window, or left
  // out by a filter) lasts until the next row on its column that is not
  // nested in it, else to the last row: activations whose ends were
  // filtered out never stack up
  const spanParentOf = new Map<number, number>();
  for (const it of items) if (it.begin) spanParentOf.set(it.span, it.parent);
  // Whether a span is `outer` or nests (at any depth) in it
  const under = (span: number, outer: number): boolean => {
    for (let p = span, guard = 0; p && guard < 64; guard++) {
      if (p === outer) return true;
      p = spanParentOf.get(p) ?? 0;
    }
    return false;
  };
  for (const b of open.values()) {
    const col = b.to >= 0 ? b.to : b.from;
    let last = items.length - 1;
    for (let k = b.index + 1; k < items.length; k++) {
      const q = items[k];
      if (q.from !== col && q.to !== col) continue;
      if (q.span === b.span || under(q.parent, b.span)) continue;
      last = k - 1;
      break;
    }
    activations.push({
      participant: col,
      first: b.index,
      last: Math.max(b.index, last),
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
    drawn,
    tooMany: arrows > o.limit,
    minDepth,
    maxDepth,
    depth,
    t0: items.length ? items[0].time : NaN,
    t1: items.length ? items[items.length - 1].time : NaN,
    events: [...new Set(['text', ...meta.sites.map((s) => s.event || 'text')])].sort(),
  };
}

// A duration in guest time as short text ("17 µs")
export function formatDuration(ns: number): string {
  return formatGap(ns).slice(1);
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
