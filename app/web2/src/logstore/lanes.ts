// The Timeline's lanes, as pure functions over the store's meta, the loaded
// profile's timeline rules and the answers of the window queries.
//
// planLanes() decides, from the meta alone, which lane each stream draws on
// and how: one lane per source object (grouped by its tree path), each
// stream drawn by its event's declared kind (instants as ticks, begin/end
// as spans, states as spans until the next change, counters as a line),
// which a rule may re-kind, split by a field, name, colour or hide.  A
// source with spans draws its one-off events on a lane of their own beside
// them; a lane a source shares with others of its own is named by its
// events ("device[0] · cmd", "device[0] · data, select", "bus · phase").
// Only the streams the panel's filters let through get lanes, and the
// level and text filters (RowMatch) choose which raw records are drawn.
// buildTimeline() turns a window's rows, spans and rollup bins into the
// marks of those lanes; laneRows() orders the lanes into rows (groups,
// split sub-lanes, lanes nested under the lane of their parent spans), and
// rangeTotals() sums a selected time range per lane.

import {
  displayName,
  matches,
  type ContainRule,
  type LaneRule,
  type Match,
  type MarkerRule,
  type Profile,
} from './profile';
import { formatValue, textMatches, type DisplayNames } from './render';
import type { SpanQuery, SpanRow, StreamWindow, WindowQuery } from './store';
import { tupleFields, type Binned } from './rollup';
import {
  FT_BOOL,
  FT_ENUM,
  KIND_BEGIN,
  KIND_COUNTER,
  KIND_END,
  KIND_STATE,
  KIND_TEXT,
  type FieldInfo,
  type Row,
  type SiteInfo,
  type SourceInfo,
  type StoreMeta,
} from './types';

// How a stream's records are drawn
export type LaneDraw = 'instant' | 'span' | 'state' | 'counter' | 'end' | 'frames';

// One stream as the timeline draws it
export interface LaneStream {
  stream: number;
  site: SiteInfo;
  source: SourceInfo | undefined;
  draw: LaneDraw;
  rule: LaneRule | null;
  lane: string; // the key of its (base) lane
  value: number; // state / counter: the value field's index, -1 for none
  duration: number; // instant: the duration field's index, -1 for none
  split: number; // the split field's index, -1 for none
}

// A base lane: the streams drawn on one row (or on its split sub-rows)
export interface Lane {
  key: string;
  label: string;
  group: string;
  order: number; // first source id, for a stable order
  draw: LaneDraw; // its main kind; a source lane may add instants to spans
  streams: number[];
  split: string | null; // the field it splits by
}

// What a value's colour is chosen against: per field, every value it can
// show (its enum names, true / false, the profile's names for it), and
// every lane; never what one window holds, so a value keeps its colour
// from window to window
export interface ColorDomain {
  values: Map<string, string[]>; // field -> its values as shown, sorted
  lanes: string[]; // every lane's key, sorted
}

// A marker rule with its streams
export interface MarkerPlan {
  rule: MarkerRule;
  streams: number[];
  // A default marker draws only some of its records (a button going down)
  where: ((site: SiteInfo, values: readonly (number | string | null)[]) => boolean) | null;
}

// What planLanes decides from the meta
export interface LanePlan {
  streams: Map<number, LaneStream>;
  lanes: Map<string, Lane>;
  markers: MarkerPlan[];
  frames: number[]; // the screen's frame streams
  // Of them, those the panel's class, source and event filters let through:
  // their records count as the window's (all when absent)
  countedFrames?: Set<number>;
  showFrames: boolean;
  contain: ContainRule[];
  // Lanes a contain rule nests under another lane, whatever the window
  // holds: the profile's layout, the same on every visit
  nest: Map<string, string>;
  profile: Profile | null;
  sites: Map<number, SiteInfo>; // every stream's site, hidden ones included
  colors: ColorDomain;
}

// The key of the frame lane
export const FRAME_LANE = 'frames';

// The suffix of the key of a source's lane of instants beside its spans
const EVENTS = '~events';

// The default markers: a mouse button or a key going down
export const DEFAULT_MARKERS: MarkerRule[] = [
  { match: { cls: 'host_mouse', event: 'mouse' }, label: 'click' },
  { match: { cls: 'host_keyboard', event: 'key' }, label: 'key {name}' },
];

// The default markers' record filter: only a button or key going down
function defaultWhere(site: SiteInfo, values: readonly (number | string | null)[]): boolean {
  const i = site.fields.findIndex((f) => f.name === 'action' || f.name === 'down');
  if (i < 0) return true;
  const f = site.fields[i];
  return f.name === 'down' ? !!values[i] : formatValue(f, values[i]) === 'down';
}

// The index of a field by name, -1 when absent or not given
function fieldIndex(site: SiteInfo, name: string | undefined): number {
  return name ? site.fields.findIndex((f) => f.name === name) : -1;
}

// The group of a source: its tree path without the last part
export function groupOf(path: string, cls: string): string {
  if (!path) return cls;
  const i = path.lastIndexOf('.');
  return i > 0 ? path.slice(0, i) : path;
}

// A source's own label: its display name, else its path's last part
function sourceLabel(p: Profile | null, source: SourceInfo | undefined, site: SiteInfo): string {
  if (!source || !source.path) return site.cls;
  const named = displayName(p, 'source', source.path);
  if (named !== source.path) return named;
  // A logpoint is best known by the event it declares
  if (site.cls === 'logpoint' && site.event) return site.event;
  const i = source.path.lastIndexOf('.');
  return i >= 0 ? source.path.slice(i + 1) : source.path;
}

// The first rule matching a stream, or null
function ruleFor(
  rules: readonly LaneRule[],
  site: SiteInfo,
  source: SourceInfo | undefined,
): LaneRule | null {
  return rules.find((r) => matches(r.match, site, source)) ?? null;
}

// How a site draws by its declared kind, or as a rule re-kinds it
function drawOf(site: SiteInfo, rule: LaneRule | null): LaneDraw {
  const k = rule?.kind;
  if (k === 'state' || k === 'counter' || k === 'instant') return k;
  if (k === 'span' && site.kind === KIND_BEGIN) return 'span';
  switch (site.kind) {
    case KIND_BEGIN:
      return 'span';
    case KIND_END:
      return 'end';
    case KIND_STATE:
      return 'state';
    case KIND_COUNTER:
      return 'counter';
    default:
      return 'instant';
  }
}

// Whether a site is the screen's frame event
function isFrameSite(site: SiteInfo): boolean {
  return site.cls === 'screen' && site.event === 'frame';
}

// Decides each stream's lane and drawing from the meta and the profile;
// `only`, when given, the streams that may have lanes (the panel's class,
// source and event filters); markers and the screen's frames stay
export function planLanes(
  meta: StoreMeta,
  profile: Profile | null,
  only?: readonly number[] | null,
): LanePlan {
  const allowed = only ? new Set(only) : null;
  const rules = profile?.timeline?.lanes ?? [];
  const siteById = new Map(meta.sites.map((s) => [s.id, s]));
  const sourceById = new Map(meta.sources.map((s) => [s.id, s]));
  const plan: LanePlan = {
    streams: new Map(),
    lanes: new Map(),
    markers: [],
    frames: [],
    countedFrames: new Set(),
    showFrames: !!profile?.timeline?.frames,
    contain: profile?.timeline?.contain ?? [],
    nest: new Map(),
    profile,
    sites: new Map(),
    colors: { values: new Map(), lanes: [] },
  };
  const ends: LaneStream[] = [];
  // The sources with spans on their own lane: their instants draw beside
  const spanSources = new Set<number>();
  for (const st of meta.streams) {
    const site = siteById.get(st.site);
    if (!site || (allowed && !allowed.has(st.id))) continue;
    const rule = ruleFor(rules, site, sourceById.get(st.source));
    if (!rule?.hidden && !rule?.lane && !rule?.split && drawOf(site, rule) === 'span')
      spanSources.add(st.source);
  }
  for (const st of meta.streams) {
    const site = siteById.get(st.site);
    if (!site) continue;
    const source = sourceById.get(st.source);
    plan.sites.set(st.id, site);
    if (isFrameSite(site)) {
      plan.frames.push(st.id);
      if (!allowed || allowed.has(st.id)) plan.countedFrames?.add(st.id);
      if (st.emitted > 0) plan.showFrames = true;
      continue;
    }
    if (allowed && !allowed.has(st.id)) continue;
    const rule = ruleFor(rules, site, source);
    if (rule?.hidden) continue;
    const draw = drawOf(site, rule);
    const value =
      draw === 'state' || draw === 'counter'
        ? fieldIndex(site, rule?.field || site.value || site.fields[0]?.name)
        : -1;
    const split = fieldIndex(site, rule?.split);
    const ls: LaneStream = {
      stream: st.id,
      site,
      source,
      draw,
      rule,
      lane: '',
      value,
      duration: draw === 'instant' ? fieldIndex(site, site.duration) : -1,
      split,
    };
    plan.streams.set(st.id, ls);
    if (draw === 'end') {
      ends.push(ls);
      continue;
    }
    // The lane's key: a named lane collects its streams from any source;
    // a state, a counter or a split stream has a lane of its own; a
    // source's instants share a lane beside its spans' when it has spans,
    // else the source's lane
    let key: string;
    if (rule?.lane) key = `lane:${rule.lane}`;
    else if (draw === 'state' || draw === 'counter' || split >= 0)
      key = `src:${st.source}:${site.event || site.id}`;
    else if (draw === 'instant' && spanSources.has(st.source)) key = `src:${st.source}${EVENTS}`;
    else key = `src:${st.source}`;
    ls.lane = key;
    addToLane(plan, key, ls, profile);
  }
  // An END stream closes spans on the lane of its source's BEGIN stream
  for (const e of ends) {
    const begins = [...plan.streams.values()].filter(
      (s) => s.draw === 'span' && s.source?.id === e.source?.id,
    );
    const begin =
      begins.find((s) => s.site.event === e.site.event) ??
      begins.find((s) => s.site.cls === e.site.cls) ??
      begins[0];
    e.lane = begin ? begin.lane : `src:${e.source?.id ?? 0}`;
    if (begin) e.rule = begin.rule;
    if (!plan.lanes.has(e.lane)) addToLane(plan, e.lane, e, profile);
    else plan.lanes.get(e.lane)!.streams.push(e.stream);
  }
  containNest(plan);
  nameLanes(plan);
  uniqueLabels(plan);
  plan.colors = colorDomain(meta, profile, plan);
  // Markers: the profile's, or a click or a key going down
  const markerRules = profile?.timeline?.markers;
  for (const rule of markerRules ?? DEFAULT_MARKERS) {
    const streams = meta.streams
      .filter((st) => {
        const site = siteById.get(st.site);
        return site ? matches(rule.match, site, sourceById.get(st.source)) : false;
      })
      .map((st) => st.id);
    if (streams.length)
      plan.markers.push({ rule, streams, where: markerRules ? null : defaultWhere });
  }
  return plan;
}

// Every value each field can show, and every lane: what colours are
// chosen against (see ColorDomain)
function colorDomain(meta: StoreMeta, p: Profile | null, plan: LanePlan): ColorDomain {
  const sets = new Map<string, Set<string>>();
  const add = (field: string, v: string): void => {
    let set = sets.get(field);
    if (!set) sets.set(field, (set = new Set()));
    set.add(v);
  };
  for (const site of meta.sites)
    for (const f of site.fields) {
      if (f.type === FT_ENUM) f.names.forEach((_, i) => add(f.name, shown(p, f, i)));
      else if (f.type === FT_BOOL) [0, 1].forEach((i) => add(f.name, shown(p, f, i)));
    }
  for (const [field, names] of Object.entries(p?.names ?? {}))
    for (const v of Object.values(names)) add(field, v);
  const values = new Map<string, string[]>();
  for (const [field, set] of sets) values.set(field, [...set].sort());
  return { values, lanes: [...plan.lanes.keys()].sort() };
}

// The events a lane draws, as words ("ddp", "text" for free text)
function laneEvents(plan: LanePlan, lane: Lane): string[] {
  const out = new Set<string>();
  for (const id of lane.streams) {
    const site = plan.streams.get(id)?.site;
    if (site && (plan.streams.get(id)?.draw ?? '') !== 'end')
      out.add(site.kind === KIND_TEXT || !site.event ? 'text' : site.event);
  }
  return [...out].sort();
}

// Names a source's lanes by their events when it has more than one, or
// when the lane is a stream's own (a state, a counter, a split stream):
// "device[0] · cmd" beside "device[0] · data, select", "bus · phase".  A
// lane a rule names, and a logpoint's (named by its event), keep theirs
function nameLanes(plan: LanePlan): void {
  const bySource = new Map<number, Lane[]>();
  for (const l of plan.lanes.values()) {
    if (!l.key.startsWith('src:')) continue;
    const id = Number.parseInt(l.key.slice(4), 10);
    let list = bySource.get(id);
    if (!list) bySource.set(id, (list = []));
    list.push(l);
  }
  for (const lanes of bySource.values())
    for (const l of lanes) {
      const ls = plan.streams.get(l.streams[0]);
      if (!ls || ls.site.cls === 'logpoint') continue;
      const own = l.key.split(':').length > 2;
      if (!own && lanes.length < 2) continue;
      const ev = laneEvents(plan, l);
      if (ev.length) l.label = `${l.label} · ${ev.join(', ')}`;
    }
}

// Makes lane labels unique: a lane named as another (or as its own group's
// last part) adds the events it draws ("appletalk · ddp") unless its label
// already is them (a logpoint's), then its source's path, then a number.
// Each pass decides which labels are shared before it renames any lane.
function uniqueLabels(plan: LanePlan): void {
  const lanes = [...plan.lanes.values()].sort(
    (a, b) => a.order - b.order || a.key.localeCompare(b.key),
  );
  const shared = () => {
    const n = new Map<string, number>();
    for (const l of lanes) n.set(l.label, (n.get(l.label) ?? 0) + 1);
    return new Set([...n].filter(([, c]) => c > 1).map(([label]) => label));
  };
  const tail = (g: string) => g.slice(g.lastIndexOf('.') + 1);
  let dup = shared();
  for (const l of lanes) {
    if (!dup.has(l.label) && l.label !== tail(l.group)) continue;
    const ev = laneEvents(plan, l).join(', ');
    const suffix = ` · ${ev}`;
    if (ev && ev !== l.label && !l.label.endsWith(suffix)) l.label += suffix;
  }
  dup = shared();
  for (const l of lanes) {
    if (!dup.has(l.label)) continue;
    const src = plan.streams.get(l.streams[0])?.source?.path;
    if (src && !l.label.includes(src)) l.label = `${l.label} (${src})`;
  }
  const seen = new Map<string, number>();
  for (const l of lanes) {
    const n = (seen.get(l.label) ?? 0) + 1;
    seen.set(l.label, n);
    if (n > 1) l.label = `${l.label} #${n}`;
  }
}

// The lane nesting the contain rules ask for: each lane of a rule's inner
// streams under the first (in key order) lane of its outer span streams; the
// first rule placing a lane wins, a cycle is refused
function containNest(plan: LanePlan): void {
  const all = [...plan.streams.values()];
  for (const rule of plan.contain) {
    const outer = all
      .filter((ls) => ls.draw === 'span' && matches(rule.outer, ls.site, ls.source))
      .map((ls) => ls.lane)
      .sort(naturalCompare);
    if (!outer.length) continue;
    const parent = outer[0];
    const inner = new Set(
      all.filter((ls) => matches(rule.inner, ls.site, ls.source)).map((ls) => ls.lane),
    );
    for (const child of [...inner].sort(naturalCompare)) {
      if (child === parent || plan.nest.has(child) || outer.includes(child)) continue;
      if (!nestCycle(plan.nest, child, parent)) plan.nest.set(child, parent);
    }
  }
}

// Whether nesting `child` under `parent` would make a cycle
function nestCycle(nest: Map<string, string>, child: string, parent: string): boolean {
  for (let q: string | undefined = parent; q; q = nest.get(q)) if (q === child) return true;
  return false;
}

// Adds a stream to a lane, making the lane on its first stream
function addToLane(plan: LanePlan, key: string, ls: LaneStream, profile: Profile | null): void {
  let lane = plan.lanes.get(key);
  if (!lane) {
    lane = {
      key,
      label: ls.rule?.lane || sourceLabel(profile, ls.source, ls.site),
      group: groupOf(ls.source?.path ?? '', ls.site.cls),
      order: ls.source?.id ?? 0,
      draw: ls.draw === 'end' ? 'span' : ls.draw,
      streams: [],
      split: ls.split >= 0 ? ls.site.fields[ls.split].name : null,
    };
    plan.lanes.set(key, lane);
  } else if (lane.draw === 'instant' && ls.draw === 'span') lane.draw = 'span';
  lane.streams.push(ls.stream);
}

// The streams a window query asks for: every planned one, the markers' and
// the frames'
export function queryStreams(plan: LanePlan): number[] {
  const out = new Set<number>(plan.streams.keys());
  for (const m of plan.markers) for (const s of m.streams) out.add(s);
  for (const s of plan.frames) out.add(s);
  return [...out].sort((a, b) => a - b);
}

// --- Marks -------------------------------------------------------------------

// A mark on a lane
export interface TItem {
  lane: string; // the row's key (a split sub-lane's own key)
  type: 'bar' | 'tick' | 'density';
  t0: number;
  t1: number;
  color: string; // a colour key (see colorKey); '' for the lane's colour
  label?: string;
  open?: 'left' | 'right' | 'both'; // a span whose begin or end is not held
  // An open span whose end will not come: a later span of its stream (not
  // one nested in it) has begun and ended since, so it is drawn only until
  // that one began, not on to now
  lost?: boolean;
  level: number; // nesting inside its lane
  stream: number;
  seq: number; // the record it stands for (a span's begin), -1 for density
  time: number; // that record's time
  values: (number | string | null)[] | null;
  span: number;
  parent: number; // the span it nests under (from the core or a contain rule)
  value?: string; // a state's value, for range totals
  instant?: boolean; // a one-off record (a bar only by its duration field): no span
  frac?: number; // density: the bar's height as a fraction of the lane
  base?: number; // density: where it starts, as a fraction from the bottom
  count?: number; // density: records it stands for
}

// A counter's line
export interface CounterLine {
  lane: string;
  stream: number;
  points: { t: number; v: number }[];
  min: number;
  max: number;
}

// A marker line across the lanes
export interface TMarker {
  t: number;
  label: string;
  color?: string;
  stream: number;
  seq: number;
}

// The marks of a window
export interface TimelineModel {
  items: TItem[];
  counters: CounterLine[];
  markers: TMarker[];
  frames: number[]; // guest times of frame records (or bins)
  frameRecords?: number; // the frame records the window holds
  // Values seen per split lane, and lanes seen nested under another
  splitValues: Map<string, Set<string>>;
  nest: Map<string, string>;
  legend: Map<string, string>; // colour key -> legend label
  domain: ColorDomain; // what the colours are chosen against
  // Under a level or text filter, more records matched than were asked
  // for: the earliest are drawn
  capped?: boolean;
}

// What a window's queries answered
export interface TimelineInput {
  t0: number;
  t1: number;
  now: number; // the newest record's time: where an open span or state ends
  windows: StreamWindow[];
  spans: SpanRow[];
  // The newest record at or before the window's end of each state stream
  // that answered from its rollup: the value held from it until `now`,
  // which the rollup cannot know (it adds a value's time at the next change)
  last?: Row[];
  // Which raw records are drawn (the panel's level and text filters);
  // under them no stream answers from its rollup (fetchTimeline)
  match?: RowMatch;
  // Under a filter, more records matched than the queries answered with
  capped?: boolean;
}

// The level and text filters as the Timeline applies them to raw records
export interface RowMatch {
  maxLevel?: number;
  text?: string; // a substring of the record's text, case-insensitive
  names?: DisplayNames; // display names the text also matches with (textMatches)
}

// Whether the level or text filter is set: the rollups' counts cannot
// honour it, so only raw records are drawn
export function filtering(m: RowMatch | undefined): boolean {
  return !!m && (m.maxLevel !== undefined || !!m.text);
}

// Whether a record passes the level and text filters
export function rowMatches(
  m: RowMatch | undefined,
  site: SiteInfo,
  level: number,
  values: readonly (number | string | null)[] | null | undefined,
): boolean {
  if (!m) return true;
  if (m.maxLevel !== undefined && level > m.maxLevel) return false;
  if (!m.text) return true;
  return textMatches(site, values ?? [], m.text.toLowerCase(), m.names);
}

// A bar's label without a template: its event and its main field's value
// (the declared value field, else the first named-value field that is not
// one of its ends), "cmd READ"; undefined for free text
export function defaultLabel(
  site: SiteInfo,
  values: readonly (number | string | null)[] | null | undefined,
  p: Profile | null,
): string | undefined {
  if (!site.event || site.kind === KIND_TEXT) return undefined;
  let i = fieldIndex(site, site.value);
  if (i < 0)
    i = site.fields.findIndex(
      (f) => f.type === FT_ENUM && f.name !== site.from && f.name !== site.to,
    );
  const v = i >= 0 && values ? values[i] : null;
  return v === null || v === undefined
    ? site.event
    : `${site.event} ${shown(p, site.fields[i], v)}`;
}

// The colour key of a field's value: a field and its value, so two fields'
// values never share a colour by accident
export function colorKey(field: string, value: string): string {
  return `${field}\u0001${value}`;
}

// A field's value as text, its display name applied
function shown(p: Profile | null, f: FieldInfo, v: number | string | null | undefined): string {
  return displayName(p, f.name, formatValue(f, v));
}

// A label template ("{op} {lba}") filled in from a record's values
export function fillTemplate(
  tmpl: string,
  site: SiteInfo,
  values: readonly (number | string | null)[] | null | undefined,
  p: Profile | null,
): string {
  return tmpl.replace(/\{([A-Za-z_][A-Za-z0-9_]*)\}/g, (m, name: string) => {
    const i = site.fields.findIndex((f) => f.name === name);
    if (i < 0 || !values) return m;
    return shown(p, site.fields[i], values[i]);
  });
}

// The row key of a stream's record: its lane, or the split sub-lane of its value
export function subLane(lane: string, value: string): string {
  return `${lane}=${value}`;
}

// Builds the marks of a window from the queries' answers
export function buildTimeline(plan: LanePlan, input: TimelineInput): TimelineModel {
  const p = plan.profile;
  const model: TimelineModel = {
    items: [],
    counters: [],
    markers: [],
    frames: [],
    splitValues: new Map(),
    nest: new Map(),
    legend: new Map(),
    domain: plan.colors,
    capped: input.capped,
  };
  const { t0, t1 } = input;
  const end = Math.min(t1, Number.isFinite(input.now) ? input.now : t1);

  // The row of a record, noting a split value when its lane splits
  const rowOf = (ls: LaneStream, values: readonly (number | string | null)[] | null): string => {
    if (ls.split < 0 || !values) return ls.lane;
    const v = shown(p, ls.site.fields[ls.split], values[ls.split]);
    let set = model.splitValues.get(ls.lane);
    if (!set) model.splitValues.set(ls.lane, (set = new Set()));
    set.add(v);
    return subLane(ls.lane, v);
  };
  // The colour key of a record by its rule's colorBy, '' when it has none
  const colorOf = (
    site: SiteInfo | undefined,
    field: string | undefined,
    values: readonly (number | string | null)[] | null | undefined,
  ): string => {
    if (!site || !field || !values) return '';
    const i = site.fields.findIndex((f) => f.name === field);
    if (i < 0) return '';
    const v = shown(p, site.fields[i], values[i]);
    const key = colorKey(field, v);
    model.legend.set(key, `${field}: ${v}`);
    return key;
  };
  const labelOf = (
    ls: LaneStream,
    site: SiteInfo,
    values: readonly (number | string | null)[] | null | undefined,
  ): string | undefined =>
    ls.rule?.label ? fillTemplate(ls.rule.label, site, values, p) : undefined;
  // A bar's label: the rule's template, else its event and main field
  const barLabel = (
    ls: LaneStream,
    values: readonly (number | string | null)[] | null | undefined,
  ): string | undefined => labelOf(ls, ls.site, values) ?? defaultLabel(ls.site, values, p);
  const match = input.match;

  const siteOfStream = (id: number): SiteInfo | undefined => plan.streams.get(id)?.site;
  const spanLane = new Map<number, string>(); // span id -> row key
  const spanItems = new Map<number, TItem>();
  const ended = new Set<number>(); // spans the span table answered

  // Where each open span's stream moved on: the earliest span of the same
  // stream that began after it and has ended, unless nested in it
  const parentOf = new Map(input.spans.map((sp) => [sp.span, sp.parent]));
  const nestedIn = (span: number, outer: number): boolean => {
    for (let p = parentOf.get(span) ?? 0, guard = 0; p && guard < 64; guard++) {
      if (p === outer) return true;
      p = parentOf.get(p) ?? 0;
    }
    return false;
  };
  const endedByStream = new Map<number, SpanRow[]>();
  for (const sp of input.spans) {
    if (Number.isNaN(sp.t1)) continue;
    let list = endedByStream.get(sp.beginStream);
    if (!list) endedByStream.set(sp.beginStream, (list = []));
    list.push(sp);
  }
  for (const list of endedByStream.values()) list.sort((a, b) => a.t0 - b.t0);
  const movedOn = (sp: SpanRow): number | undefined => {
    for (const q of endedByStream.get(sp.beginStream) ?? [])
      if (q.t0 > sp.t0 && !nestedIn(q.span, sp.span)) return q.t0;
    return undefined;
  };

  // Spans from the span table
  for (const sp of input.spans) {
    const ls = plan.streams.get(sp.beginStream);
    if (!ls || ls.draw !== 'span') continue;
    const values = sp.begin ?? null;
    if (!rowMatches(match, ls.site, ls.site.level, values)) continue;
    const open = Number.isNaN(sp.t1);
    const lostAt = open ? movedOn(sp) : undefined;
    const rule = ls.rule;
    const endSite = sp.endStream >= 0 ? siteOfStream(sp.endStream) : undefined;
    const color =
      rule?.colorFrom === 'end'
        ? colorOf(endSite, rule.colorBy, sp.end)
        : colorOf(ls.site, rule?.colorBy, values);
    const item: TItem = {
      lane: rowOf(ls, values),
      type: 'bar',
      t0: sp.t0,
      t1: open ? Math.max(sp.t0, lostAt ?? end) : sp.t1,
      color,
      label: barLabel(ls, values),
      open: open ? 'right' : undefined,
      ...(lostAt !== undefined ? { lost: true } : {}),
      level: 0,
      stream: sp.beginStream,
      seq: sp.beginSeq,
      time: sp.t0,
      values,
      span: sp.span,
      parent: sp.parent,
    };
    model.items.push(item);
    spanLane.set(sp.span, item.lane);
    spanItems.set(sp.span, item);
    ended.add(sp.span);
  }

  for (const w of input.windows) {
    const ls = plan.streams.get(w.stream);
    const frame = plan.frames.includes(w.stream);
    // Markers first: a marker's stream may also have a lane
    for (const m of plan.markers) {
      if (!m.streams.includes(w.stream) || !w.rows) continue;
      const s = plan.sites.get(w.stream) ?? null;
      for (const r of w.rows) {
        if (s && m.where && !m.where(s, r.values)) continue;
        model.markers.push({
          t: r.time,
          label: s && m.rule.label ? fillTemplate(m.rule.label, s, r.values, p) : '',
          color: m.rule.color,
          stream: r.stream,
          seq: r.seq,
        });
      }
    }
    if (frame) {
      if (w.rows) for (const r of w.rows) model.frames.push(r.time);
      else if (w.bins) binTimes(w.bins).forEach((t) => model.frames.push(t));
      // The frames count as records, as the Table counts them; under a
      // level or text filter only those it lets through
      const fs = plan.sites.get(w.stream);
      const counted = !plan.countedFrames || plan.countedFrames.has(w.stream);
      if (!counted) continue;
      if (w.rows)
        model.frameRecords =
          (model.frameRecords ?? 0) +
          w.rows.filter(
            (r) =>
              r.time >= t0 && r.time <= t1 && (!fs || rowMatches(match, fs, r.level, r.values)),
          ).length;
      else if (w.bins && !filtering(match))
        model.frameRecords = (model.frameRecords ?? 0) + sumBins(w.bins);
      continue;
    }
    if (!ls) continue;
    if (!w.rows) {
      if (w.bins) densityOf(plan, ls, w.bins, model, rowOf);
      // A state holds its newest value until now: the rollup has its time
      // only up to the newest change
      const last = ls.draw === 'state' ? input.last?.find((r) => r.stream === w.stream) : undefined;
      if (last && rowMatches(match, ls.site, last.level, last.values))
        stateBars(ls, last, [], t0, end, model, rowOf, colorOf, labelOf, p, match);
      continue;
    }
    switch (ls.draw) {
      case 'span':
        break; // from the span table
      case 'end':
        // An END whose BEGIN the store does not hold: open to the left
        if (!plan.lanes.has(ls.lane)) break;
        for (const r of w.rows) {
          if ((r.span && ended.has(r.span)) || r.time < t0) continue;
          if (!rowMatches(match, ls.site, r.level, r.values)) continue;
          model.items.push({
            lane: ls.lane,
            type: 'bar',
            t0,
            t1: r.time,
            color: ls.rule?.colorFrom === 'end' ? colorOf(ls.site, ls.rule.colorBy, r.values) : '',
            open: 'left',
            level: 0,
            stream: r.stream,
            seq: r.seq,
            time: r.time,
            values: r.values,
            span: r.span,
            parent: r.parent,
          });
        }
        break;
      case 'state':
        stateBars(ls, w.prior, w.rows, t0, end, model, rowOf, colorOf, labelOf, p, match);
        break;
      case 'counter': {
        const pts: { t: number; v: number }[] = [];
        const all = w.prior ? [w.prior, ...w.rows] : w.rows;
        for (const r of all) {
          if (!rowMatches(match, ls.site, r.level, r.values)) continue;
          const v = r.values[ls.value];
          if (typeof v === 'number') pts.push({ t: Math.max(r.time, t0), v });
        }
        pushCounter(model, ls, pts);
        break;
      }
      default:
        for (const r of w.rows) {
          if (!rowMatches(match, ls.site, r.level, r.values)) continue;
          const dur = ls.duration >= 0 ? Number(r.values[ls.duration]) : NaN;
          const bar = Number.isFinite(dur) && dur > 0;
          model.items.push({
            instant: true,
            lane: rowOf(ls, r.values),
            type: bar ? 'bar' : 'tick',
            t0: r.time,
            t1: bar ? r.time + dur : r.time,
            color: colorOf(ls.site, ls.rule?.colorBy, r.values),
            label: bar ? barLabel(ls, r.values) : undefined,
            level: 0,
            stream: r.stream,
            seq: r.seq,
            time: r.time,
            values: r.values,
            span: r.span,
            parent: r.parent,
          });
        }
    }
  }

  // Contain rules: a span with no parent nests under the smallest span of
  // the outer streams that contains it in time
  if (plan.contain.length) applyContain(plan, model.items, spanItems);

  // Inside one lane a child span is drawn a level in
  for (const it of model.items) {
    if (!it.parent) continue;
    const parentRow = spanLane.get(it.parent);
    if (parentRow !== it.lane) continue;
    let lvl = 0;
    for (let q = spanItems.get(it.parent); q && lvl < 8; q = spanItems.get(q.parent)) {
      if (q.lane !== it.lane) break;
      lvl++;
    }
    it.level = lvl;
  }
  // Lane nesting: the contain rules' first, then a lane whose marks' parent
  // spans sit on another lane goes under the lane most of them sit on (ties
  // by key), so the layout depends on the window's records, not on the
  // order the queries answered in
  for (const [c, par] of plan.nest) model.nest.set(c, par);
  const votes = new Map<string, Map<string, number>>();
  for (const it of model.items) {
    if (!it.parent) continue;
    const parentRow = spanLane.get(it.parent);
    if (parentRow === undefined || parentRow === it.lane) continue;
    const child = baseOf(it.lane);
    const parent = baseOf(parentRow);
    if (child === parent || model.nest.has(child)) continue;
    let v = votes.get(child);
    if (!v) votes.set(child, (v = new Map()));
    v.set(parent, (v.get(parent) ?? 0) + 1);
  }
  for (const child of [...votes.keys()].sort(naturalCompare)) {
    const ranked = [...votes.get(child)!].sort((a, b) => b[1] - a[1] || naturalCompare(a[0], b[0]));
    for (const [parent] of ranked)
      if (!nestCycle(model.nest, child, parent)) {
        model.nest.set(child, parent);
        break;
      }
  }
  model.items.sort((a, b) => a.t0 - b.t0 || a.seq - b.seq);
  return model;
}

// A row key's base lane (a split sub-lane's lane)
export function baseOf(row: string): string {
  const i = row.indexOf('=');
  return i < 0 ? row : row.slice(0, i);
}

// The records a stream's bins count
function sumBins(b: Binned): number {
  let n = 0;
  for (let i = 0; i < b.counts.length; i++) n += b.counts[i];
  return n;
}

// The start of each non-empty bin
function binTimes(b: Binned): number[] {
  const out: number[] = [];
  for (let i = 0; i < b.counts.length; i++) if (b.counts[i] > 0) out.push(b.start + i * b.width);
  return out;
}

// A counter line, with its range
function pushCounter(model: TimelineModel, ls: LaneStream, pts: { t: number; v: number }[]): void {
  if (!pts.length) return;
  let min = Infinity;
  let max = -Infinity;
  for (const q of pts) {
    min = Math.min(min, q.v);
    max = Math.max(max, q.v);
  }
  model.counters.push({ lane: ls.lane, stream: ls.stream, points: pts, min, max });
}

// A state stream's bars: each value from its record to the next change
function stateBars(
  ls: LaneStream,
  prior: Row | null,
  rows: Row[],
  t0: number,
  end: number,
  model: TimelineModel,
  rowOf: (ls: LaneStream, values: readonly (number | string | null)[] | null) => string,
  colorOf: (
    site: SiteInfo | undefined,
    field: string | undefined,
    values: readonly (number | string | null)[] | null | undefined,
  ) => string,
  labelOf: (
    ls: LaneStream,
    site: SiteInfo,
    values: readonly (number | string | null)[] | null | undefined,
  ) => string | undefined,
  p: Profile | null,
  match?: RowMatch,
): void {
  const all = prior ? [prior, ...rows] : rows;
  const vf = ls.site.fields[ls.value];
  const rule = ls.rule;
  for (let i = 0; i < all.length; i++) {
    const r = all[i];
    const next = all[i + 1];
    const a = Math.max(r.time, t0);
    const b = next ? next.time : Math.max(a, end);
    // A run the filters leave out still ends the run before it
    if (b < a || !rowMatches(match, ls.site, r.level, r.values)) continue;
    const value = vf ? shown(p, vf, r.values[ls.value]) : '';
    // Coloured by the value, by a field of this record, or of the record
    // that ended the run (how a task's run ended)
    let color: string;
    if (rule?.colorBy)
      color =
        rule.colorFrom === 'end'
          ? next
            ? colorOf(ls.site, rule.colorBy, next.values)
            : ''
          : colorOf(ls.site, rule.colorBy, r.values);
    else if (vf) {
      color = colorKey(vf.name, value);
      model.legend.set(color, `${vf.name}: ${value}`);
    } else color = '';
    model.items.push({
      lane: rowOf(ls, r.values),
      type: 'bar',
      t0: a,
      t1: b,
      color,
      label: labelOf(ls, ls.site, r.values) ?? value,
      open: next ? undefined : 'right',
      level: 0,
      stream: r.stream,
      seq: r.seq,
      time: r.time,
      values: r.values,
      span: r.span,
      parent: r.parent,
      value,
    });
  }
}

// Density bars (and a counter's mean line) from a stream's rollup bins
function densityOf(
  plan: LanePlan,
  ls: LaneStream,
  b: Binned,
  model: TimelineModel,
  rowOf: (ls: LaneStream, values: readonly (number | string | null)[] | null) => string,
): void {
  const p = plan.profile;
  const n = b.counts.length;
  if (ls.draw === 'counter') {
    const name = ls.site.fields[ls.value]?.name;
    const sums = name ? b.sums.get(name) : undefined;
    const pts: { t: number; v: number }[] = [];
    if (sums)
      for (let i = 0; i < n; i++)
        if (b.counts[i] > 0)
          pts.push({ t: b.start + (i + 0.5) * b.width, v: sums[i] / b.counts[i] });
    pushCounter(model, ls, pts);
    return;
  }
  const cats = tupleFields(ls.site);
  const catIdx = (fi: number): number =>
    fi < 0 ? -1 : cats.findIndex((f) => f === ls.site.fields[fi]);
  const splitAt = catIdx(ls.split);
  const valueAt = ls.draw === 'state' ? catIdx(ls.value) : -1;
  const vf = ls.draw === 'state' ? ls.site.fields[ls.value] : undefined;
  // The rule's colorBy, read as drawn rows read it: of the record itself, or
  // for an END stream of the record that closed the span.  The bins honour
  // it when it is a tuple field; when not (a number, or how a state's run
  // ended, which a bin does not know) they take the lane's colour, never
  // another field's, so a colour means the same at every zoom
  const rule = ls.rule;
  const colorBy = rule?.colorBy;
  const ownRecord = (rule?.colorFrom === 'end') === (ls.draw === 'end');
  const cfi = colorBy && ownRecord ? ls.site.fields.findIndex((f) => f.name === colorBy) : -1;
  const colorAt = catIdx(cfi);
  // Rows of the bins: per split value when the split field is a category
  const groups = new Map<string, Part[]>();
  for (const e of b.byTuple.values()) {
    let row = ls.lane;
    // The OTHER tuple's values are unknown: its counts go to the lane itself
    if (splitAt >= 0 && !e.other) {
      const vals: (number | string | null)[] = ls.site.fields.map(() => null);
      vals[ls.split] = e.values[splitAt] ?? null;
      row = rowOf(ls, vals);
    }
    const value =
      valueAt >= 0 && vf ? (e.other ? 'other' : shown(p, vf, e.values[valueAt] ?? null)) : '';
    // The part's colour: by the colorBy field, else a state's by its value
    let color = '';
    let legend = '';
    if (colorAt >= 0) {
      const v = e.other ? 'other' : shown(p, ls.site.fields[cfi], e.values[colorAt] ?? null);
      color = colorKey(colorBy!, v);
      legend = `${colorBy}: ${v}`;
    } else if (!colorBy && vf && valueAt >= 0) {
      color = colorKey(vf.name, value);
      legend = `${vf.name}: ${value}`;
    }
    let g = groups.get(row);
    if (!g) groups.set(row, (g = []));
    g.push({ counts: e.counts, held: e.held, value, color, legend });
  }
  for (const [row, parts] of groups) {
    // One colour's parts stacked together
    parts.sort((x, y) => (x.color < y.color ? -1 : x.color > y.color ? 1 : 0));
    // A state whose value is a number has no per-value counts (numbers are
    // summed, not tuples): its bins count records, as an event's do
    if (ls.draw === 'state' && vf && valueAt >= 0) {
      // Each bin stacked by the share of time each value held
      for (let i = 0; i < n; i++) {
        let base = 0;
        for (const q of parts) {
          const frac = Math.min(1, q.held[i] / b.width);
          if (frac <= 0) continue;
          if (q.legend) model.legend.set(q.color, q.legend);
          model.items.push(densityItem(row, ls, b, i, q.color, frac, base, q.counts[i], q.value));
          base += frac;
        }
      }
      continue;
    }
    // Counts: height by the bin's share of the busiest bin, split by the
    // share of each colour when the bins honour a colorBy
    const counts = new Float64Array(n);
    for (const q of parts) for (let i = 0; i < n; i++) counts[i] += q.counts[i];
    let max = 0;
    for (let i = 0; i < n; i++) max = Math.max(max, counts[i]);
    if (max <= 0) continue;
    for (let i = 0; i < n; i++) {
      if (counts[i] <= 0) continue;
      const h = Math.max(0.15, counts[i] / max);
      let base = 0;
      for (const q of parts) {
        if (q.counts[i] <= 0) continue;
        if (q.legend) model.legend.set(q.color, q.legend);
        const frac = (h * q.counts[i]) / counts[i];
        // Parts of one colour (or none) merge into one bar
        const prev = model.items[model.items.length - 1];
        if (base > 0 && prev.color === q.color) {
          prev.frac = (prev.frac ?? 0) + frac;
          prev.count = (prev.count ?? 0) + q.counts[i];
        } else model.items.push(densityItem(row, ls, b, i, q.color, frac, base, q.counts[i]));
        base += frac;
      }
    }
  }
}

// One part of a stream's bins: one tuple's counts, coloured
interface Part {
  counts: Float64Array;
  held: Float64Array;
  value: string; // a state's value ('' for an event)
  color: string; // its colour key ('' for the lane's colour)
  legend: string; // the legend's text for that key
}

// One density bar
function densityItem(
  lane: string,
  ls: LaneStream,
  b: Binned,
  i: number,
  color: string,
  frac: number,
  base: number,
  count: number,
  value?: string,
): TItem {
  return {
    lane,
    type: 'density',
    t0: b.start + i * b.width,
    t1: b.start + (i + 1) * b.width,
    color,
    level: 0,
    stream: ls.stream,
    seq: -1,
    time: b.start + i * b.width,
    values: null,
    span: 0,
    parent: 0,
    value,
    frac,
    base,
    count,
  };
}

// Sets the parent of spans a contain rule places inside another source's span
function applyContain(plan: LanePlan, items: TItem[], spans: Map<number, TItem>): void {
  const m = (match: Match, stream: number): boolean => {
    const ls = plan.streams.get(stream);
    return !!ls && matches(match, ls.site, ls.source);
  };
  for (const rule of plan.contain) {
    const outer = [...spans.values()].filter((it) => m(rule.outer, it.stream));
    if (!outer.length) continue;
    for (const it of items) {
      if (it.parent || it.type === 'density' || !m(rule.inner, it.stream)) continue;
      let best: TItem | null = null;
      // The smallest containing span; of equal ones the lowest span id
      for (const o of outer)
        if (
          o !== it &&
          o.t0 <= it.t0 &&
          o.t1 >= it.t1 &&
          (!best ||
            o.t1 - o.t0 < best.t1 - best.t0 ||
            (o.t1 - o.t0 === best.t1 - best.t0 && o.span < best.span))
        )
          best = o;
      if (best) it.parent = best.span;
    }
  }
}

// --- Rows --------------------------------------------------------------------

// One row of the timeline: a group's heading, a lane, a split sub-lane or
// the frame lane
export interface LaneRow {
  kind: 'group' | 'lane' | 'frames';
  key: string;
  label: string;
  depth: number; // indent
  draw: LaneDraw;
  group: string;
  collapsed?: boolean; // a group's heading: its lanes are hidden
  idle?: boolean; // a lane idle in the window, shown as the heading of lanes under it
}

// What the rows depend on besides the plan
export interface RowOptions {
  splitValues: Map<string, Set<string>>;
  nest: Map<string, string>;
  collapsed: Set<string>;
  hidden?: Set<string>; // lanes left out (see idleLanes)
}

// Compares two names with their runs of digits as numbers, so device[2]
// comes before device[10]
export function naturalCompare(a: string, b: string): number {
  const re = /(\d+)|(\D+)/g;
  const pa = a.match(re) ?? [];
  const pb = b.match(re) ?? [];
  for (let i = 0; i < Math.min(pa.length, pb.length); i++) {
    const x = pa[i];
    const y = pb[i];
    if (x === y) continue;
    const dx = /^\d/.test(x);
    const dy = /^\d/.test(y);
    if (dx && dy) {
      const d = Number(x) - Number(y);
      if (d) return d;
      continue;
    }
    const c = x.localeCompare(y, undefined, { sensitivity: 'base' });
    if (c) return c;
  }
  // The same but for case (or a number's leading zeros): by case last
  return pa.length - pb.length || a.localeCompare(b);
}

// The lanes idle in a window: nothing drawn on them (no bar, tick, density
// bin or counter point), so hiding them never hides a record of the window
export function idleLanes(plan: LanePlan, model: TimelineModel): Set<string> {
  const busy = new Set<string>();
  const mark = (stream: number, row: string): void => {
    busy.add(row);
    const ls = plan.streams.get(stream);
    if (ls) busy.add(ls.lane);
  };
  for (const it of model.items) mark(it.stream, it.lane);
  for (const c of model.counters) mark(c.stream, c.lane);
  const out = new Set<string>();
  for (const key of plan.lanes.keys()) if (!busy.has(key)) out.add(key);
  return out;
}

// Compares split values: numbers by value, the rest as text
function byValue(a: string, b: string): number {
  const na = Number(a);
  const nb = Number(b);
  if (a !== '' && b !== '' && Number.isFinite(na) && Number.isFinite(nb)) return na - nb;
  return a.localeCompare(b);
}

// The rows: groups in tree order, each lane under its group or under the
// lane of its parent spans, split lanes with a sub-row per value ("target
// 0"); siblings in natural order.  A hidden (idle) lane is left out, but
// one with a lane under it that shows stays as that lane's heading: hiding
// a lane never moves another
export function laneRows(plan: LanePlan, o: RowOptions): LaneRow[] {
  const rows: LaneRow[] = [];
  if (plan.showFrames)
    rows.push({
      kind: 'frames',
      key: FRAME_LANE,
      label: 'Screen',
      depth: 0,
      draw: 'frames',
      group: '',
    });
  // Siblings in natural order (device[2] before device[10]), by group first
  const lanes = [...plan.lanes.values()].sort(
    (a, b) =>
      naturalCompare(a.group, b.group) ||
      naturalCompare(a.label, b.label) ||
      a.order - b.order ||
      a.key.localeCompare(b.key),
  );
  // Children by parent lane, refusing parents that are not lanes
  const children = new Map<string, Lane[]>();
  const top: Lane[] = [];
  for (const l of lanes) {
    const parent = o.nest.get(l.key);
    if (parent && plan.lanes.has(parent) && parent !== l.key) {
      let c = children.get(parent);
      if (!c) children.set(parent, (c = []));
      c.push(l);
    } else top.push(l);
  }
  const hidden = (l: Lane): boolean => !!o.hidden?.has(l.key);
  // Whether a lane shows: not hidden, or a heading of a lane under it that shows
  const showsMemo = new Map<string, boolean>();
  const shows = (l: Lane, guard = 0): boolean => {
    const hit = showsMemo.get(l.key);
    if (hit !== undefined) return hit;
    showsMemo.set(l.key, !hidden(l)); // a cycle stops here
    const v =
      !hidden(l) || (guard < 64 && (children.get(l.key) ?? []).some((c) => shows(c, guard + 1)));
    showsMemo.set(l.key, v);
    return v;
  };
  const placed = new Set<string>();
  const emit = (l: Lane, depth: number, group: string): void => {
    if (placed.has(l.key)) return;
    placed.add(l.key);
    if (!shows(l)) return;
    const idle = hidden(l);
    rows.push({
      kind: 'lane',
      key: l.key,
      label: l.label,
      depth,
      draw: l.draw,
      group,
      ...(idle ? { idle } : {}),
    });
    if (l.split && !idle) {
      const values = [...(o.splitValues.get(l.key) ?? [])].sort(byValue);
      for (const v of values)
        rows.push({
          kind: 'lane',
          key: subLane(l.key, v),
          label: `${l.split} ${v}`,
          depth: depth + 1,
          draw: l.draw,
          group,
        });
    }
    for (const c of children.get(l.key) ?? []) emit(c, depth + 1, group);
  };
  let group: string | null = null;
  for (const l of top) {
    if (!shows(l)) continue;
    if (l.group !== group) {
      group = l.group;
      const collapsed = o.collapsed.has(group);
      rows.push({
        kind: 'group',
        key: `group:${group}`,
        label: group,
        depth: 0,
        draw: l.draw,
        group,
        collapsed,
      });
    }
    if (o.collapsed.has(l.group)) {
      placed.add(l.key);
      continue;
    }
    emit(l, 1, l.group);
  }
  // A lane nested under a lane of a collapsed group (or in a cycle) shows
  // at the top of its own group
  for (const l of lanes) if (!placed.has(l.key) && !o.collapsed.has(l.group)) emit(l, 1, l.group);
  return rows;
}

// --- Range totals --------------------------------------------------------------

// What a selected range holds on one row
export interface RangeTotal {
  key: string;
  label: string;
  count: number; // records (ticks, bars started, density counts)
  spans: number; // spans overlapping the range (never an instant's)
  meanSpan: number; // their mean length (ns), NaN when none
  states: { value: string; time: number; share: number }[]; // time per state value
}

// Totals per row over [a, b]
export function rangeTotals(
  model: TimelineModel,
  rows: LaneRow[],
  a: number,
  b: number,
): RangeTotal[] {
  const lo = Math.min(a, b);
  const hi = Math.max(a, b);
  const len = hi - lo;
  const byRow = new Map<string, RangeTotal & { spanLen: number; held: Map<string, number> }>();
  const get = (r: LaneRow) => {
    let t = byRow.get(r.key);
    if (!t)
      byRow.set(
        r.key,
        (t = {
          key: r.key,
          label: r.label,
          count: 0,
          spans: 0,
          meanSpan: NaN,
          states: [],
          spanLen: 0,
          held: new Map(),
        }),
      );
    return t;
  };
  const rowByKey = new Map(rows.map((r) => [r.key, r]));
  for (const it of model.items) {
    const r = rowByKey.get(it.lane);
    if (!r || it.t1 < lo || it.t0 > hi) continue;
    const t = get(r);
    const overlap = Math.max(0, Math.min(hi, it.t1) - Math.max(lo, it.t0));
    if (it.type === 'density') {
      const w = it.t1 - it.t0;
      const share = w > 0 ? overlap / w : 1;
      if (it.value !== undefined && r.draw === 'state') {
        const held = (it.frac ?? 0) * overlap;
        t.held.set(it.value, (t.held.get(it.value) ?? 0) + held);
      } else t.count += (it.count ?? 0) * share;
      continue;
    }
    if (it.t0 >= lo && it.t0 <= hi) t.count++;
    if (it.value !== undefined && r.draw === 'state')
      t.held.set(it.value, (t.held.get(it.value) ?? 0) + overlap);
    else if (it.type === 'bar' && !it.instant && r.draw !== 'instant') {
      // Instants have no spans, only records (a duration bar included)
      t.spans++;
      t.spanLen += it.t1 - it.t0;
    }
  }
  const out: RangeTotal[] = [];
  for (const r of rows) {
    const t = byRow.get(r.key);
    if (!t) continue;
    t.count = Math.round(t.count);
    t.meanSpan = t.spans ? t.spanLen / t.spans : NaN;
    t.states = [...t.held]
      .map(([value, time]) => ({ value, time, share: len > 0 ? time / len : 0 }))
      .sort((x, y) => y.time - x.time);
    const { key, label, count, spans, meanSpan, states } = t;
    out.push({ key, label, count, spans, meanSpan, states });
  }
  return out;
}

// --- Fetching --------------------------------------------------------------------

// The queries the timeline makes (the store's, or the worker client's)
export interface TimelineQueries {
  window(q: WindowQuery): Promise<StreamWindow[]>;
  spansIn(q: SpanQuery): Promise<SpanRow[]>;
}

// Asks the store for a window: each stream's rows (or its rollup past
// `limit`), the spans of the span streams that answered with rows, and the
// newest record of each state stream that answered from its rollup.  Under
// a level or text filter (`match`) every stream answers with its matching
// raw records only (a state's with the record after each: a change the
// filters leave out still ends a run), capped at `limit` each and `total` in all, as the
// rollups cannot be filtered; `match` is handed on to buildTimeline
export async function fetchTimeline(
  q: TimelineQueries,
  plan: LanePlan,
  t0: number,
  t1: number,
  now: number,
  o: { limit: number; binWidth: number; spanLimit: number; total?: number; match?: RowMatch },
): Promise<TimelineInput> {
  // Only a state's or a counter's value at t0 is drawn
  const prior: number[] = [];
  const states: number[] = [];
  for (const [id, ls] of plan.streams) {
    if (ls.draw === 'state' || ls.draw === 'counter') prior.push(id);
    if (ls.draw === 'state') states.push(id);
  }
  const filtered = filtering(o.match);
  const all = queryStreams(plan);
  const base = {
    t0,
    t1,
    limit: o.limit,
    binWidth: Math.max(1, o.binWidth),
    total: o.total,
    prior,
  };
  // Under a filter the lanes' streams answer with their matching records
  // alone; the markers and the frames are landmarks, never filtered, and
  // asked for apart so they never take the lanes' share of the rows
  const lanes = all.filter((id) => plan.streams.has(id));
  const landmarks = all.filter((id) => !plan.streams.has(id));
  const windows = !filtered
    ? await q.window({ ...base, streams: all })
    : [
        ...(lanes.length
          ? await q.window({ ...base, streams: lanes, match: o.match, runs: states })
          : []),
        ...(landmarks.length ? await q.window({ ...base, streams: landmarks }) : []),
      ];
  const begins = windows
    .filter((w) => w.rows && plan.streams.get(w.stream)?.draw === 'span')
    .map((w) => w.stream);
  const spans = begins.length
    ? await q.spansIn({ t0, t1, streams: begins, limit: o.spanLimit, withValues: true })
    : [];
  // The value each binned state holds at the window's end: the record
  // before a point just past it (the `prior` of a window starting there)
  const binnedStates = windows
    .filter((w) => !w.rows && plan.streams.get(w.stream)?.draw === 'state')
    .map((w) => w.stream);
  const end = Math.min(t1, Number.isFinite(now) ? now : t1) + 1;
  const last = binnedStates.length
    ? (
        await q.window({
          t0: end,
          t1: end,
          streams: binnedStates,
          limit: 1e6,
          binWidth: 1,
          prior: binnedStates,
        })
      )
        .map((w) => w.prior)
        .filter((r): r is Row => !!r)
    : [];
  // A begin or end stream's bars come from the span query, so its raw rows
  // running short of the window leaves nothing undrawn
  const drawnFromRows = (w: StreamWindow) => {
    const d = plan.streams.get(w.stream)?.draw;
    return d !== 'span' && d !== 'end';
  };
  const capped =
    filtered && (windows.some((w) => w.capped && drawnFromRows(w)) || spans.length >= o.spanLimit)
      ? true
      : undefined;
  return { t0, t1, now, windows, spans, last, match: o.match, capped };
}

// The records a window draws: its raw records (a state's runs, a counter's
// points; a span once) within [t0, t1], the records its density bins stand
// for, and its screen frames
export function drawnRecords(model: TimelineModel, t0: number, t1: number): number {
  let n = model.frameRecords ?? 0;
  for (const it of model.items)
    if (it.type === 'density') n += it.count ?? 0;
    else if (it.time >= t0 && it.time <= t1) n++;
  for (const c of model.counters) for (const p of c.points) if (p.t > t0 && p.t <= t1) n++;
  return Math.round(n);
}
