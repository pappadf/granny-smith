// Exports of the store's records: CSV (one row per record, fields as
// columns), JSON lines in the core's JSON-lines file sink format, and Perfetto / Chrome trace-event JSON, in which
// spans and state runs are complete events ("X"), instants "i" and
// counters "C", and each source is a thread.  Pure functions over query
// results, so the tests drive them without a worker.

import type { FieldInfo, Row, SiteInfo, SourceInfo, StoreMeta } from './types';
import {
  FF_HEX,
  FT_BOOL,
  FT_ENUM,
  FT_F64,
  FT_I32,
  FT_I64,
  KIND_BEGIN,
  KIND_COUNTER,
  KIND_END,
  KIND_STATE,
  KIND_TEXT,
  kindName,
} from './types';
import type { SpanRow } from './store';
import { formatValue, renderText } from './render';

// How a stream's site and source are found
export interface StreamLookup {
  site(stream: number): SiteInfo | undefined;
  source(stream: number): SourceInfo | undefined;
}

// A lookup over a meta
export function lookupFromMeta(meta: StoreMeta): StreamLookup {
  const sites = new Map(meta.sites.map((s) => [s.id, s]));
  const sources = new Map(meta.sources.map((s) => [s.id, s]));
  return {
    site: (id) => {
      const st = meta.streams[id];
      return st ? sites.get(st.site) : undefined;
    },
    source: (id) => {
      const st = meta.streams[id];
      return st ? sources.get(st.source) : undefined;
    },
  };
}

// A CSV cell
function cell(v: string): string {
  return /[",\n\r]/.test(v) ? '"' + v.replace(/"/g, '""') + '"' : v;
}

// The field names of the rows' sites, in order of first appearance
function fieldNames(rows: readonly Row[], look: StreamLookup): string[] {
  const names: string[] = [];
  const seen = new Set<string>();
  const sites = new Set<SiteInfo>();
  for (const r of rows) {
    const s = look.site(r.stream);
    if (!s || sites.has(s)) continue;
    sites.add(s);
    if (!s.event) continue;
    for (const f of s.fields)
      if (!seen.has(f.name)) {
        seen.add(f.name);
        names.push(f.name);
      }
  }
  return names;
}

// The CSV's own columns, before the fields
const CSV_BASE = [
  'instr',
  'seconds',
  'class',
  'source',
  'event',
  'kind',
  'level',
  'pc',
  'span',
  'parent',
  'message',
];

// CSV: instr, seconds, class, source, event, kind, level, pc, span, parent,
// message, then one column per field the rows' events declare (a field
// named like one of the record's own columns, a logpoint's `pc` say, is
// headed `f.pc`, so every column is unique).  The class is the event's
export function toCsv(rows: readonly Row[], look: StreamLookup): string {
  const fields = fieldNames(rows, look);
  const head = [...CSV_BASE, ...fields.map((f) => (CSV_BASE.includes(f) ? 'f.' + f : f))];
  const lines = [head.map(cell).join(',')];
  for (const r of rows) {
    const site = look.site(r.stream);
    const src = look.source(r.stream);
    const byName = new Map<string, string>();
    if (site?.event)
      site.fields.forEach((f, i) => byName.set(f.name, formatValue(f, r.values[i], true)));
    const out = [
      String(r.instr),
      (r.time / 1e9).toFixed(9),
      site?.cls ?? '',
      src?.path ?? '',
      site?.event ?? '',
      site ? kindName(site.kind) : '',
      String(r.level),
      r.pc ? '0x' + r.pc.toString(16).padStart(8, '0') : '',
      r.span ? String(r.span) : '',
      r.parent ? String(r.parent) : '',
      site ? renderText(site, r.values, true) : '',
      ...fields.map((f) => byName.get(f) ?? ''),
    ];
    lines.push(out.map(cell).join(','));
  }
  return lines.join('\n') + '\n';
}

// A JSON string as the core's sink escapes it (log_json_escape): quote,
// backslash, \n, \r and \t by name, other control characters as \u00xx
function jsonStr(v: string): string {
  let out = '"';
  for (let i = 0; i < v.length; i++) {
    const ch = v[i];
    const c = v.charCodeAt(i);
    if (ch === '"' || ch === '\\') out += '\\' + ch;
    else if (ch === '\n') out += '\\n';
    else if (ch === '\r') out += '\\r';
    else if (ch === '\t') out += '\\t';
    else if (c < 0x20) out += '\\u00' + c.toString(16).padStart(2, '0');
    else out += ch;
  }
  return out + '"';
}

// A number as C's "%.17g" prints it
export function formatG17(v: number): string {
  if (Number.isNaN(v)) return 'nan';
  if (!Number.isFinite(v)) return v > 0 ? 'inf' : '-inf';
  if (v === 0) return Object.is(v, -0) ? '-0' : '0';
  const [mant, ex] = v.toExponential(16).split('e');
  const exp = Number(ex);
  // Trailing zeros (and a bare point) go, as %g drops them
  const strip = (t: string): string => (t.includes('.') ? t.replace(/\.?0+$/, '') : t);
  if (exp >= -4 && exp < 17) return strip(v.toFixed(16 - exp));
  const e = Math.abs(exp).toString().padStart(2, '0');
  return `${strip(mant)}e${exp < 0 ? '-' : '+'}${e}`;
}

// One field value as the core's JSON-lines sink writes it (lb_field)
function jsonValue(f: FieldInfo, v: number | string | null | undefined): string {
  if (v === null || v === undefined) return 'null';
  // STR, and BYTES held as hex text
  if (typeof v === 'string') return jsonStr(v);
  switch (f.type) {
    case FT_I32:
    case FT_I64:
      return String(Math.trunc(v));
    case FT_F64:
      return formatG17(v);
    case FT_BOOL:
      return v ? 'true' : 'false';
    case FT_ENUM:
      return f.names[v] !== undefined ? jsonStr(f.names[v]) : String(v);
    default: // unsigned integers
      if (f.flags & FF_HEX) return jsonStr('0x' + v.toString(16).padStart(f.width * 2, '0'));
      return String(v);
  }
}

// JSON lines, one object per record, exactly as the core's JSON-lines file
// sink writes them (log.c, log_record_jsonl): t (guest ns, one decimal), i,
// pc (hex, when nonzero), src (when the record has a source), cls (the
// event's class), site (file:line), ev (an event's name), lv, span and
// parent (when nonzero), then f (an event's fields) or msg (free text)
export function toJsonLines(rows: readonly Row[], look: StreamLookup): string {
  let out = '';
  for (const r of rows) {
    const site = look.site(r.stream);
    const src = look.source(r.stream);
    let o = `{"t":${r.time.toFixed(1)},"i":${r.instr}`;
    if (r.pc) o += `,"pc":"0x${(r.pc >>> 0).toString(16).padStart(8, '0')}"`;
    if (src) o += `,"src":${jsonStr(src.path)}`;
    o += `,"cls":${jsonStr(site?.cls ?? '')}`;
    if (site) o += `,"site":"${site.file}:${site.line}"`;
    if (site?.event && site.kind !== KIND_TEXT) o += `,"ev":${jsonStr(site.event)}`;
    o += `,"lv":${r.level}`;
    if (r.span) o += `,"span":${r.span}`;
    if (r.parent) o += `,"parent":${r.parent}`;
    if (site && site.kind !== KIND_TEXT && site.fields.length) {
      const f = site.fields.map((fi, i) => `${jsonStr(fi.name)}:${jsonValue(fi, r.values[i])}`);
      o += `,"f":{${f.join(',')}}`;
    } else if (site?.kind === KIND_TEXT) o += `,"msg":${jsonStr(String(r.values[0] ?? ''))}`;
    out += o + '}\n';
  }
  return out;
}

// One trace event
interface TraceEvent {
  name: string;
  cat: string;
  ph: 'X' | 'i' | 'C' | 'M';
  ts: number; // µs
  dur?: number;
  pid: number;
  tid: number;
  s?: 't';
  args?: Record<string, unknown>;
}

// Perfetto (Chrome trace-event JSON).  `spans` are the begin/end pairs of
// the window; `rows` its records.  A state stream's runs end at the next
// change (the last one at `t1`).
export function toPerfetto(
  rows: readonly Row[],
  spans: readonly SpanRow[],
  look: StreamLookup,
  t1: number,
  names?: (stream: number) => string,
): string {
  const events: TraceEvent[] = [];
  const tids = new Map<string, number>();
  const tidOf = (stream: number): number => {
    const src = look.source(stream);
    const site = look.site(stream);
    const lane = names?.(stream) ?? (src?.path || site?.cls || '?');
    let t = tids.get(lane);
    if (t === undefined) {
      t = tids.size + 1;
      tids.set(lane, t);
      events.push({
        name: 'thread_name',
        cat: '',
        ph: 'M',
        ts: 0,
        pid: 1,
        tid: t,
        args: { name: lane },
      });
    }
    return t;
  };
  // A record's fields as args: numbers stay numbers, booleans booleans;
  // enum values by name and hex fields as 0x text
  const args = (site: SiteInfo, values: readonly (number | string | null)[]) => {
    const a: Record<string, unknown> = {};
    site.fields.forEach((f, i) => {
      const v = values[i];
      if (typeof v !== 'number') a[f.name] = v ?? null;
      else if (f.type === FT_BOOL) a[f.name] = !!v;
      else if (f.type === FT_ENUM || f.flags & FF_HEX) a[f.name] = formatValue(f, v, true);
      else a[f.name] = v;
    });
    return a;
  };
  // State runs: each record until the next of its stream
  const lastState = new Map<number, Row>();
  const flushState = (r: Row, end: number) => {
    const site = look.site(r.stream)!;
    const vi = site.fields.findIndex((f) => f.name === site.value);
    const label = vi >= 0 ? formatValue(site.fields[vi], r.values[vi]) : renderText(site, r.values);
    events.push({
      name: label,
      cat: site.cls,
      ph: 'X',
      ts: r.time / 1e3,
      dur: Math.max(0, end - r.time) / 1e3,
      pid: 1,
      tid: tidOf(r.stream),
      args: args(site, r.values),
    });
  };
  for (const r of rows) {
    const site = look.site(r.stream);
    if (!site) continue;
    if (site.kind === KIND_BEGIN || site.kind === KIND_END) continue; // from spans
    if (site.kind === KIND_STATE) {
      const prev = lastState.get(r.stream);
      if (prev) flushState(prev, r.time);
      lastState.set(r.stream, r);
      continue;
    }
    if (site.kind === KIND_COUNTER) {
      const vi = site.fields.findIndex((f) => f.name === site.value);
      const v = vi >= 0 ? r.values[vi] : null;
      events.push({
        name: site.event,
        cat: site.cls,
        ph: 'C',
        ts: r.time / 1e3,
        pid: 1,
        tid: tidOf(r.stream),
        args: { [site.value || 'value']: typeof v === 'number' ? v : Number(v) || 0 },
      });
      continue;
    }
    // A free-text instant is named by its class, its text in the args
    const text = site.kind === KIND_TEXT;
    events.push({
      name: text ? site.cls || 'text' : site.event,
      cat: site.cls,
      ph: 'i',
      s: 't',
      ts: r.time / 1e3,
      pid: 1,
      tid: tidOf(r.stream),
      args: text ? { message: renderText(site, r.values) } : args(site, r.values),
    });
  }
  for (const r of lastState.values()) flushState(r, Math.max(t1, r.time));
  for (const s of spans) {
    const site = look.site(s.beginStream);
    if (!site) continue;
    const end = Number.isFinite(s.t1) ? s.t1 : t1;
    const a: Record<string, unknown> = s.begin ? args(site, s.begin) : {};
    const endSite = s.endStream >= 0 ? look.site(s.endStream) : undefined;
    if (endSite && s.end)
      for (const [k, v] of Object.entries(args(endSite, s.end))) a['end.' + k] = v;
    events.push({
      name: site.event || 'span',
      cat: site.cls,
      ph: 'X',
      ts: s.t0 / 1e3,
      dur: Math.max(0, end - s.t0) / 1e3,
      pid: 1,
      tid: tidOf(s.beginStream),
      args: a,
    });
  }
  return JSON.stringify({ traceEvents: events, displayTimeUnit: 'ns' });
}
