// The Pivot view's column source: a PivotSource (@granny-smith/pivot) over
// the store's columns (store.ts columns()), with the log-specific parts the
// package knows nothing of -- the record's class, source and event, display
// names from the profile, the as-of join (each record stamped with the value
// a state stream held at its time) and pre-binned counts from the rollups,
// which answer a time-binned pivot over the whole run even where the raw
// records were dropped.  Pure: the view fetches, this only arranges.

import {
  defaultConfig,
  validateConfig,
  type BinnedBreakdown,
  type BinnedColumn,
  type Column,
  type PivotAttribute,
  type PivotConfig,
  type PivotSource,
} from '@granny-smith/pivot';
import { displayName, matches, type Match, type Profile } from './profile';
import { visibleText } from './render';
import { isTupleField, tupleFields, type Binned } from './rollup';
import type { Columns } from './store';
import {
  FT_ENUM,
  KIND_STATE,
  KIND_TEXT,
  recordClass,
  type FieldInfo,
  type SiteInfo,
  type SourceInfo,
  type StoreMeta,
} from './types';

// Guest ns per unit of the pivot's time attribute: it is in milliseconds,
// so bin widths and labels read as ms
export const TIME_UNIT_NS = 1e6;

// The name of the time attribute and of the time-bin derived attribute
export const TIME_ATTR = 'time';
export const TIME_BIN_ATTR = 'time bin';

// The time-bin widths the view offers, in ms
export const BIN_WIDTHS: readonly { ms: number; label: string }[] = [
  { ms: 1, label: '1 ms' },
  { ms: 10, label: '10 ms' },
  { ms: 100, label: '100 ms' },
  { ms: 1000, label: '1 s' },
];

// The label of a missing value (a record without the field, a time before
// the first state)
export const NONE = '(none)';

// The attributes every record has; a field of the same name is renamed
const BASE_ATTRS = [TIME_ATTR, 'class', 'source', 'event', 'level'];

// What the store's meta the source reads
export type PivotMeta = Pick<StoreMeta, 'sites' | 'sources' | 'streams'>;

// An as-of joined attribute: the name it shows under, the state stream's
// field, and the records of the matching state streams (any order)
export interface AsOfInput {
  name: string;
  field: string;
  states: Columns;
}

// Rollup bins of each of the columns' streams (in columns.streams order),
// all over the same range at one width in guest ns
export interface StreamBins {
  width: number;
  streams: (Binned | null)[];
}

// Everything the source is built from
export interface LogPivotInput {
  columns: Columns;
  meta: PivotMeta;
  profile?: Profile | null;
  asOf?: AsOfInput[];
  bins?: StreamBins | null;
}

// An as-of rule, as the profile writes it
export interface AsOfSpec {
  name: string;
  match: Match;
  field: string;
}

// The site and source of each stream id
function streamInfo(meta: PivotMeta): (stream: number) => {
  site: SiteInfo | undefined;
  source: SourceInfo | undefined;
} {
  const sites = new Map(meta.sites.map((s) => [s.id, s]));
  const sources = new Map(meta.sources.map((s) => [s.id, s]));
  return (stream) => {
    const st = meta.streams[stream];
    return {
      site: st ? sites.get(st.site) : undefined,
      source: st ? sources.get(st.source) : undefined,
    };
  };
}

// The streams whose site and source match any of the rules
export function matchingStreams(meta: PivotMeta, rules: readonly Match[]): number[] {
  const info = streamInfo(meta);
  const out: number[] = [];
  for (const st of meta.streams) {
    const { site, source } = info(st.id);
    if (site && rules.some((m) => matches(m, site, source))) out.push(st.id);
  }
  return out;
}

// The streams the pivot reads: the profile's (else every stream), of them
// those the panel's class, source and event filters let through
export function pivotStreams(
  meta: PivotMeta,
  profile: Profile | null | undefined,
  filtered?: readonly number[],
): number[] {
  const rules = profile?.pivot?.streams;
  const base = rules?.length ? matchingStreams(meta, rules) : meta.streams.map((s) => s.id);
  if (!filtered) return base;
  const allowed = new Set(filtered);
  return base.filter((id) => allowed.has(id));
}

// The as-of attributes: the profile's, else one per state event in the store
// (named after its value field), so a task state is an attribute of every
// record without a profile
export function asOfSpecs(meta: PivotMeta, profile: Profile | null | undefined): AsOfSpec[] {
  if (profile?.pivot?.asOf) return profile.pivot.asOf;
  const out: AsOfSpec[] = [];
  const seen = new Set<string>();
  for (const site of meta.sites) {
    if (site.kind !== KIND_STATE || !site.event) continue;
    const field = site.value || site.fields[0]?.name;
    if (!field || seen.has(site.cls + '\u0001' + site.event)) continue;
    seen.add(site.cls + '\u0001' + site.event);
    out.push({ name: `${field} (as of)`, match: { cls: site.cls, event: site.event }, field });
  }
  return out;
}

// For each record, the index of the state record in effect at its time (the
// last at or before it, a tie broken by arrival), or -1 before the first.
// A binary search per record over the states sorted by time.
export function asOfJoin(
  time: Float64Array,
  seq: Float64Array,
  stateTime: Float64Array,
  stateSeq: Float64Array,
): Int32Array {
  const m = stateTime.length;
  const order = new Uint32Array(m);
  for (let k = 0; k < m; k++) order[k] = k;
  order.sort((a, b) => stateTime[a] - stateTime[b] || stateSeq[a] - stateSeq[b]);
  const st = new Float64Array(m);
  const sq = new Float64Array(m);
  for (let k = 0; k < m; k++) {
    st[k] = stateTime[order[k]];
    sq[k] = stateSeq[order[k]];
  }
  const n = time.length;
  const out = new Int32Array(n);
  for (let i = 0; i < n; i++) {
    const t = time[i];
    const s = seq[i];
    // The first state after (t, s)
    let lo = 0;
    let hi = m;
    while (lo < hi) {
      const mid = (lo + hi) >>> 1;
      if (st[mid] < t || (st[mid] === t && sq[mid] <= s)) lo = mid + 1;
      else hi = mid;
    }
    out[i] = lo > 0 ? order[lo - 1] : -1;
  }
  return out;
}

// A category column relabelled (display names, missing values), labels that
// come out the same merged into one code; the input when nothing changes
function relabel(
  codes: Uint32Array,
  dict: readonly string[],
  label: (raw: string) => string,
): { codes: Uint32Array; dictionary: string[] } {
  const dictionary: string[] = [];
  const index = new Map<string, number>();
  const remap = new Uint32Array(dict.length);
  let same = true;
  dict.forEach((raw, c) => {
    const shown = label(raw);
    let code = index.get(shown);
    if (code === undefined) {
      code = dictionary.length;
      dictionary.push(shown);
      index.set(shown, code);
    }
    remap[c] = code;
    if (code !== c) same = false;
  });
  if (same) return { codes, dictionary };
  const out = new Uint32Array(codes.length);
  for (let i = 0; i < codes.length; i++) out[i] = remap[codes[i]];
  return { codes: out, dictionary };
}

// The code of a label in a dictionary, appending it when new
function codeOf(dictionary: string[], index: Map<string, number>, label: string): number {
  let c = index.get(label);
  if (c === undefined) {
    c = dictionary.length;
    dictionary.push(label);
    index.set(label, c);
  }
  return c;
}

// A field's value in a rollup tuple, as the columns would label it
function tupleLabel(f: FieldInfo, v: number | string): string {
  return f.type === FT_ENUM && typeof v === 'number' ? (f.names[v] ?? String(v)) : String(v);
}

// The PivotSource over a store's columns
export class LogPivotSource implements PivotSource {
  readonly length: number;
  readonly attributes: PivotAttribute[];
  private readonly cols: Columns;
  private readonly profile: Profile | null;
  private readonly bins: StreamBins | null;
  private readonly asOf: Map<string, AsOfInput>;
  // The pivot's name of each store field, and back
  private readonly fieldOf = new Map<string, string>();
  // Per stream index: its site and source
  private readonly sites: (SiteInfo | undefined)[];
  private readonly sources: (SourceInfo | undefined)[];
  private readonly cache = new Map<string, Column>();

  // Arrange the columns; columns themselves are built on first use
  constructor(input: LogPivotInput) {
    const { columns, meta } = input;
    this.cols = columns;
    this.length = columns.length;
    this.profile = input.profile ?? null;
    this.bins = input.bins ?? null;
    const info = streamInfo(meta);
    this.sites = columns.streams.map((id) => info(id).site);
    this.sources = columns.streams.map((id) => info(id).source);
    const attrs: PivotAttribute[] = [
      { name: TIME_ATTR, type: 'time', label: 'time (ms)' },
      { name: 'class', type: 'category' },
      { name: 'source', type: 'category' },
      { name: 'event', type: 'category' },
      { name: 'level', type: 'category', ordered: true },
    ];
    const taken = new Set(BASE_ATTRS);
    for (const [field, c] of Object.entries(columns.fields)) {
      const name = taken.has(field) ? `${field} (field)` : field;
      taken.add(name);
      this.fieldOf.set(name, field);
      // A number with display names (a SCSI target "7" -> "Mac") groups as a category
      const named = c.type === 'number' && !!this.profile?.names?.[field];
      attrs.push({ name, type: c.type === 'category' || named ? 'category' : 'number' });
    }
    this.asOf = new Map();
    for (const a of input.asOf ?? []) {
      let name = a.name;
      while (taken.has(name)) name += "'";
      taken.add(name);
      this.asOf.set(name, a);
      attrs.push({ name, type: 'category' });
    }
    this.attributes = attrs;
  }

  // A value's display name for a field (or 'source'); missing values as NONE
  private shown(field: string, raw: string): string {
    if (raw === '') return NONE;
    const named = displayName(this.profile, field, raw);
    return named === raw ? visibleText(raw) : named;
  }

  // The column of an attribute, built once
  private column(attr: string): Column {
    let c = this.cache.get(attr);
    if (!c) {
      c = this.build(attr);
      this.cache.set(attr, c);
    }
    return c;
  }

  // A category over the streams: one label per stream index
  private perStream(label: (k: number) => string): Column {
    const dictionary: string[] = [];
    const index = new Map<string, number>();
    const byStream = this.cols.streams.map((_, k) => codeOf(dictionary, index, label(k)));
    const codes = new Uint32Array(this.length);
    const s = this.cols.stream;
    for (let i = 0; i < codes.length; i++) codes[i] = byStream[s[i]];
    return { type: 'category', codes, dictionary };
  }

  // Build a column
  private build(attr: string): Column {
    const cols = this.cols;
    switch (attr) {
      case TIME_ATTR: {
        const values = new Float64Array(this.length);
        for (let i = 0; i < values.length; i++) values[i] = cols.time[i] / TIME_UNIT_NS;
        return { type: 'time', values };
      }
      case 'class':
        return this.perStream((k) => this.classOf(k));
      case 'source':
        return this.perStream((k) => this.shown('source', this.sources[k]?.path ?? ''));
      case 'event':
        return this.perStream((k) => this.eventOf(k));
      case 'level': {
        const levels = [...new Set(cols.level)].sort((a, b) => a - b);
        const index = new Map(levels.map((l, i) => [l, i]));
        const codes = new Uint32Array(this.length);
        for (let i = 0; i < codes.length; i++) codes[i] = index.get(cols.level[i])!;
        return { type: 'category', codes, dictionary: levels.map(String), ordered: true };
      }
    }
    const asOf = this.asOf.get(attr);
    if (asOf) return this.joined(asOf);
    const field = this.fieldOf.get(attr);
    const c = field !== undefined ? cols.fields[field] : undefined;
    if (!c || field === undefined) throw new Error(`Unknown attribute: ${attr}`);
    if (c.type === 'category') {
      const out = relabel(c.codes, c.dictionary, (raw) => this.shown(field, raw));
      // Labels only the rollups hold (records dropped from the raw store)
      const index = new Map(out.dictionary.map((l, i) => [l, i]));
      for (const raw of this.rollupLabels(field))
        codeOf(out.dictionary, index, this.shown(field, raw));
      return { type: 'category', ...out };
    }
    if (this.attributes.find((a) => a.name === attr)?.type === 'category') {
      // A named number: its distinct values as labels, NaN as missing
      const dictionary: string[] = [];
      const index = new Map<string, number>();
      const byValue = new Map<number, number>();
      const codes = new Uint32Array(this.length);
      for (let i = 0; i < codes.length; i++) {
        const v = c.values[i];
        let code = byValue.get(v);
        if (code === undefined) {
          code = codeOf(dictionary, index, v === v ? this.shown(field, String(v)) : NONE);
          byValue.set(v, code);
        }
        codes[i] = code;
      }
      for (const raw of this.rollupLabels(field)) codeOf(dictionary, index, this.shown(field, raw));
      return { type: 'category', codes, dictionary };
    }
    return { type: 'number', values: c.values };
  }

  // A stream's class: the record's (recordClass)
  private classOf(k: number): string {
    const site = this.sites[k];
    return (site ? recordClass(site, this.sources[k]) : this.sources[k]?.cls) || NONE;
  }

  // A stream's event name; free text as "(text)"
  private eventOf(k: number): string {
    const site = this.sites[k];
    if (!site) return NONE;
    return site.kind === KIND_TEXT || !site.event ? '(text)' : site.event;
  }

  // The as-of joined column: the state field's value at each record's time
  private joined(a: AsOfInput): Column {
    const st = a.states;
    const at = asOfJoin(this.cols.time, this.cols.seq, st.time, st.seq);
    const f = st.fields[a.field];
    const codes = new Uint32Array(this.length);
    let dict: string[];
    if (!f) dict = [NONE];
    else if (f.type === 'category') {
      // Code 0 is "before the first state"; state codes shift up by one
      dict = [NONE, ...f.dictionary];
      for (let i = 0; i < codes.length; i++) codes[i] = at[i] < 0 ? 0 : f.codes[at[i]] + 1;
    } else {
      dict = [NONE];
      const byValue = new Map<number, number>();
      for (let i = 0; i < codes.length; i++) {
        if (at[i] < 0) continue;
        const v = f.values[at[i]];
        let code = byValue.get(v);
        if (code === undefined) {
          code = dict.length;
          dict.push(v === v ? String(v) : '');
          byValue.set(v, code);
        }
        codes[i] = code;
      }
    }
    const field = a.field;
    const out = relabel(codes, dict, (raw) =>
      raw === NONE ? NONE : this.shown(this.profile?.names?.[a.name] ? a.name : field, raw),
    );
    return { type: 'category', ...out };
  }

  // The raw labels of a category field in the rollup tuples
  private rollupLabels(field: string): string[] {
    if (!this.bins) return [];
    const out = new Set<string>();
    this.bins.streams.forEach((b, k) => {
      const site = this.sites[k];
      if (!b || !site) return;
      const tf = tupleFields(site);
      const j = tf.findIndex((f) => f.name === field);
      if (j < 0) return;
      const f = tf[j];
      for (const e of b.byTuple.values()) {
        if (e.other) continue;
        const v = e.values[j];
        if (v !== undefined) out.add(tupleLabel(f, v));
      }
    });
    return [...out];
  }

  // Category codes
  codes(attr: string): Uint32Array {
    const c = this.column(attr);
    if (c.type !== 'category') throw new Error(`Attribute ${attr} is not a category`);
    return c.codes;
  }

  // Category dictionary
  dictionary(attr: string): string[] {
    const c = this.column(attr);
    if (c.type !== 'category') throw new Error(`Attribute ${attr} is not a category`);
    return c.dictionary;
  }

  // Number and time values
  values(attr: string): Float64Array {
    const c = this.column(attr);
    if (c.type === 'category') throw new Error(`Attribute ${attr} is not numeric`);
    return c.values;
  }

  // Time bins from the rollups: counts over the whole range the bins were
  // fetched for, broken down by class, source, event and category fields
  binned(attr: string, width: number): BinnedColumn | undefined {
    const bins = this.bins;
    if (attr !== TIME_ATTR || !bins || bins.streams.length === 0) return undefined;
    const wns = width * TIME_UNIT_NS;
    if (Math.abs(bins.width - wns) > 1e-6 * wns) return undefined;
    const parts = bins.streams;
    const first = parts.find((b) => b);
    if (!first) return undefined;
    const nb = first.counts.length;
    for (const b of parts) {
      // A stream the rollups cannot answer at this width (or range) spoils the whole
      if (!b || b.width !== first.width || b.start !== first.start || b.counts.length !== nb)
        return undefined;
    }
    const counts = new Float64Array(nb);
    for (const b of parts) for (let i = 0; i < nb; i++) counts[i] += b!.counts[i];
    const by: Record<string, BinnedBreakdown> = {};
    // Per-stream attributes: each stream's whole count under its code
    for (const name of ['class', 'source', 'event']) {
      const col = this.column(name) as Extract<Column, { type: 'category' }>;
      const byStream = this.cols.streams.map((_, k) => this.perStreamCode(name, k, col));
      const nd = col.dictionary.length;
      const out = new Float64Array(nb * nd);
      parts.forEach((b, k) => {
        for (let i = 0; i < nb; i++) out[i * nd + byStream[k]] += b!.counts[i];
      });
      by[name] = { counts: out };
    }
    // Category fields, from the tuples
    for (const a of this.attributes) {
      const field = this.fieldOf.get(a.name);
      if (field === undefined || a.type !== 'category') continue;
      const br = this.fieldBreakdown(a.name, field, nb);
      if (br) by[a.name] = br;
    }
    // Sums of numeric fields every stream has
    const sums: Record<string, Float64Array> = {};
    for (const a of this.attributes) {
      const field = this.fieldOf.get(a.name);
      if (field === undefined || a.type !== 'number') continue;
      const all = this.sites.every(
        (s) => s && s.kind !== KIND_TEXT && s.fields.some((f) => f.name === field),
      );
      if (!all) continue;
      const out = new Float64Array(nb);
      for (const b of parts) {
        const s = b!.sums.get(field);
        if (s) for (let i = 0; i < nb; i++) out[i] += s[i];
      }
      sums[a.name] = out;
    }
    return { start: first.start / TIME_UNIT_NS, width, counts, sums, by };
  }

  // The code of stream index k in a per-stream column
  private perStreamCode(
    name: string,
    k: number,
    col: Extract<Column, { type: 'category' }>,
  ): number {
    const label =
      name === 'class'
        ? this.classOf(k)
        : name === 'event'
          ? this.eventOf(k)
          : this.shown('source', this.sources[k]?.path ?? '');
    return col.dictionary.indexOf(label);
  }

  // Counts per (bin, label) of a category field from the rollup tuples, or
  // undefined when the tuples cannot say: some stream holds it as a number or
  // as bytes (no tuple field), or records of the range fell under OTHER (past
  // the tuple cap, values unknown) -- the raw path answers those
  private fieldBreakdown(attr: string, field: string, nb: number): BinnedBreakdown | undefined {
    const dict = this.dictionary(attr);
    const index = new Map(dict.map((l, i) => [l, i]));
    const nd = dict.length;
    const out = new Float64Array(nb * nd);
    const parts = this.bins!.streams;
    for (let k = 0; k < parts.length; k++) {
      const b = parts[k]!;
      const site = this.sites[k];
      const fields = !site || site.kind === KIND_TEXT ? [] : site.fields;
      const f = fields.find((x) => x.name === field);
      if (f && !isTupleField(f)) return undefined;
      if (!f) {
        // Records without the field count as missing
        const none = index.get(NONE);
        if (none === undefined) return undefined;
        for (let i = 0; i < nb; i++) out[i * nd + none] += b.counts[i];
        continue;
      }
      const j = tupleFields(site!).indexOf(f);
      for (const e of b.byTuple.values()) {
        if (e.other) {
          if (e.counts.some((c) => c > 0)) return undefined;
          continue;
        }
        const v = e.values[j];
        const code = index.get(v === undefined ? NONE : this.shown(field, tupleLabel(f, v)));
        if (code === undefined) return undefined;
        for (let i = 0; i < nb; i++) out[i * nd + code] += e.counts[i];
      }
    }
    return { counts: out };
  }
}

// Build the pivot's source
export function logPivotSource(input: LogPivotInput): LogPivotSource {
  return new LogPivotSource(input);
}

// The width (ms) of the configuration's time bin on the time attribute
export function timeBinWidth(config: PivotConfig): number | undefined {
  const d = config.derived.find((x) => x.fn === 'timeBin' && x.attr === TIME_ATTR);
  const w = Number(d?.width);
  return w > 0 ? w : undefined;
}

// Whether the configuration's time bin is on its rows or columns: the
// bin width matters (and is offered) only then
export function timeBinPlaced(config: PivotConfig): boolean {
  const names = config.derived
    .filter((x) => x.fn === 'timeBin' && x.attr === TIME_ATTR)
    .map((x) => x.name);
  return [...config.rows, ...config.cols].some((a) => names.includes(a));
}

// How a time bin of `ms` is labelled: its start in guest seconds, with as
// many decimals as the width needs (1229.0 s, 1229.35 s, 1229.351 s)
export function timeBinLabelling(ms: number): {
  format: string;
  scale: number;
  digits: number;
  suffix: string;
} {
  const digits = Math.max(1, Math.min(6, Math.ceil(-Math.log10(ms / 1000) - 1e-9)));
  return { format: 'scaled', scale: 1 / 1000, digits, suffix: ' s' };
}

// The configuration with its time bin on the time attribute at `ms` (and
// labelled in seconds), added (named TIME_BIN_ATTR) when it has none
export function withTimeBin(config: PivotConfig, ms: number): PivotConfig {
  const i = config.derived.findIndex((x) => x.fn === 'timeBin' && x.attr === TIME_ATTR);
  const derived = [...config.derived];
  const label = timeBinLabelling(ms);
  if (i >= 0) derived[i] = { ...derived[i], width: ms, ...label };
  else
    derived.unshift({ name: TIME_BIN_ATTR, fn: 'timeBin', attr: TIME_ATTR, width: ms, ...label });
  return { ...config, derived };
}

// The layout without a profile's: a count of each event (rows) per class
// (columns), so scsi_bus shows select, cmd, done, phase and data at once
export function defaultLayout(): PivotConfig {
  return { ...defaultConfig(), rows: ['event'], cols: ['class'] };
}

// The starting configuration: the profile's, else the default layout, with
// a time bin to pick (100 ms when the profile names none)
export function initialConfig(profile: Profile | null | undefined): PivotConfig {
  let base = defaultLayout();
  if (profile?.pivot?.config) {
    const r = validateConfig(JSON.parse(JSON.stringify(profile.pivot.config)));
    if (r.ok) base = r.config;
  }
  return withTimeBin(base, timeBinWidth(base) ?? 100);
}
