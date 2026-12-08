// Exports of the store's records: CSV (one row per record, fields as
// columns), JSON lines in the core's JSON-lines file sink format, and Perfetto / Chrome trace-event JSON, in which
// spans and state runs are complete events ("X"), instants "i" and
// counters "C", and each source is a thread.  Pure functions over query
// results, so the tests drive them without a worker; each also writes a
// page of rows at a time, so the store's exportBlob builds a large export
// in pieces (in the worker) without holding every row at once.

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
  recordClass,
} from './types';
import type { SpanRow } from './store';
import { formatValue, renderText, type DisplayNames } from './render';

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

// The field names of the sites, in order
export function siteFieldNames(sites: Iterable<SiteInfo | undefined>): string[] {
  const names: string[] = [];
  const seen = new Set<string>();
  const done = new Set<SiteInfo>();
  for (const s of sites) {
    if (!s || done.has(s)) continue;
    done.add(s);
    if (!s.event) continue;
    for (const f of s.fields)
      if (!seen.has(f.name)) {
        seen.add(f.name);
        names.push(f.name);
      }
  }
  return names;
}

// The field names of the rows' sites, in order of first appearance
function fieldNames(rows: readonly Row[], look: StreamLookup): string[] {
  return siteFieldNames(
    (function* () {
      for (const r of rows) yield look.site(r.stream);
    })(),
  );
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
  return csvHeader(fields) + csvRows(rows, look, fields);
}

// The CSV's header line for these field columns
export function csvHeader(fields: readonly string[]): string {
  const head = [...CSV_BASE, ...fields.map((f) => (CSV_BASE.includes(f) ? 'f.' + f : f))];
  return head.map(cell).join(',') + '\n';
}

// CSV lines for rows, with these field columns (a page of an export)
export function csvRows(
  rows: readonly Row[],
  look: StreamLookup,
  fields: readonly string[],
): string {
  // Per site, the column of each of its fields (-1: none)
  const colsOf = new Map<SiteInfo, number[]>();
  const columnsOf = (site: SiteInfo): number[] => {
    let c = colsOf.get(site);
    if (!c) {
      c = site.event ? site.fields.map((f) => fields.indexOf(f.name)) : [];
      colsOf.set(site, c);
    }
    return c;
  };
  const lines: string[] = [];
  const extra: string[] = new Array<string>(fields.length);
  for (const r of rows) {
    const site = look.site(r.stream);
    const src = look.source(r.stream);
    extra.fill('');
    if (site?.event) {
      const cols = columnsOf(site);
      // Of two fields of one name the last wins
      for (let i = 0; i < site.fields.length; i++)
        if (cols[i] >= 0) extra[cols[i]] = formatValue(site.fields[i], r.values[i], true);
    }
    const out = [
      String(r.instr),
      (r.time / 1e9).toFixed(9),
      site ? recordClass(site, src) : '',
      src?.path ?? '',
      site?.event ?? '',
      site ? kindName(site.kind) : '',
      String(r.level),
      r.pc ? '0x' + r.pc.toString(16).padStart(8, '0') : '',
      r.span ? String(r.span) : '',
      r.parent ? String(r.parent) : '',
      site ? renderText(site, r.values, true) : '',
      ...extra,
    ];
    lines.push(out.map(cell).join(','));
  }
  return lines.length ? lines.join('\n') + '\n' : '';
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
    o += `,"cls":${jsonStr(site ? recordClass(site, src) : '')}`;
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
  const w = new PerfettoWriter(look, names);
  return w.head() + w.rows(rows) + w.finish(spans, t1);
}

// Perfetto written a page of rows at a time: head(), rows() per page (in
// time order), then finish() with the spans; the pieces concatenated are
// toPerfetto's text
export class PerfettoWriter {
  private readonly tids = new Map<string, number>();
  // State runs: each record until the next of its stream
  private readonly lastState = new Map<number, Row>();
  private first = true;
  private out: string[] = [];

  constructor(
    private readonly look: StreamLookup,
    private readonly names?: (stream: number) => string,
  ) {}

  head(): string {
    return '{"traceEvents":[';
  }

  private emit(e: TraceEvent): void {
    this.out.push((this.first ? '' : ',') + JSON.stringify(e));
    this.first = false;
  }

  private take(): string {
    const s = this.out.join('');
    this.out = [];
    return s;
  }

  private tidOf(stream: number): number {
    const src = this.look.source(stream);
    const site = this.look.site(stream);
    const lane = this.names?.(stream) ?? (src?.path || site?.cls || '?');
    let t = this.tids.get(lane);
    if (t === undefined) {
      t = this.tids.size + 1;
      this.tids.set(lane, t);
      this.emit({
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
  }

  // A record's fields as args: numbers stay numbers, booleans booleans;
  // enum values by name and hex fields as 0x text
  private args(site: SiteInfo, values: readonly (number | string | null)[]) {
    const a: Record<string, unknown> = {};
    site.fields.forEach((f, i) => {
      const v = values[i];
      if (typeof v !== 'number') a[f.name] = v ?? null;
      else if (f.type === FT_BOOL) a[f.name] = !!v;
      else if (f.type === FT_ENUM || f.flags & FF_HEX) a[f.name] = formatValue(f, v, true);
      else a[f.name] = v;
    });
    return a;
  }

  private flushState(r: Row, end: number): void {
    const site = this.look.site(r.stream)!;
    const vi = site.fields.findIndex((f) => f.name === site.value);
    const label = vi >= 0 ? formatValue(site.fields[vi], r.values[vi]) : renderText(site, r.values);
    this.emit({
      name: label,
      cat: site.cls,
      ph: 'X',
      ts: r.time / 1e3,
      dur: Math.max(0, end - r.time) / 1e3,
      pid: 1,
      tid: this.tidOf(r.stream),
      args: this.args(site, r.values),
    });
  }

  // The events of a page of rows
  rows(rows: readonly Row[]): string {
    for (const r of rows) {
      const site = this.look.site(r.stream);
      if (!site) continue;
      if (site.kind === KIND_BEGIN || site.kind === KIND_END) continue; // from spans
      if (site.kind === KIND_STATE) {
        const prev = this.lastState.get(r.stream);
        if (prev) this.flushState(prev, r.time);
        this.lastState.set(r.stream, r);
        continue;
      }
      if (site.kind === KIND_COUNTER) {
        const vi = site.fields.findIndex((f) => f.name === site.value);
        const v = vi >= 0 ? r.values[vi] : null;
        this.emit({
          name: site.event,
          cat: site.cls,
          ph: 'C',
          ts: r.time / 1e3,
          pid: 1,
          tid: this.tidOf(r.stream),
          args: { [site.value || 'value']: typeof v === 'number' ? v : Number(v) || 0 },
        });
        continue;
      }
      // A free-text instant is named by its class, its text in the args
      const text = site.kind === KIND_TEXT;
      this.emit({
        name: text ? site.cls || 'text' : site.event,
        cat: site.cls,
        ph: 'i',
        s: 't',
        ts: r.time / 1e3,
        pid: 1,
        tid: this.tidOf(r.stream),
        args: text ? { message: renderText(site, r.values) } : this.args(site, r.values),
      });
    }
    return this.take();
  }

  // The last state runs, the spans, and the end of the document
  finish(spans: readonly SpanRow[], t1: number): string {
    for (const r of this.lastState.values()) this.flushState(r, Math.max(t1, r.time));
    this.lastState.clear();
    for (const sp of spans) {
      const site = this.look.site(sp.beginStream);
      if (!site) continue;
      const end = Number.isFinite(sp.t1) ? sp.t1 : t1;
      const a: Record<string, unknown> = sp.begin ? this.args(site, sp.begin) : {};
      const endSite = sp.endStream >= 0 ? this.look.site(sp.endStream) : undefined;
      if (endSite && sp.end)
        for (const [k, v] of Object.entries(this.args(endSite, sp.end))) a['end.' + k] = v;
      this.emit({
        name: site.event || 'span',
        cat: site.cls,
        ph: 'X',
        ts: sp.t0 / 1e3,
        dur: Math.max(0, end - sp.t0) / 1e3,
        pid: 1,
        tid: this.tidOf(sp.beginStream),
        args: a,
      });
    }
    return this.take() + '],"displayTimeUnit":"ns"}';
  }
}

// --- Exports built in the store ---------------------------------------------

export type ExportFormat = 'csv' | 'jsonl' | 'perfetto';

// What to export: the records of the streams (in a window), filtered as the
// Table filters them, at most `limit`
export interface ExportQuery {
  format: ExportFormat;
  streams: number[];
  t0?: number;
  t1?: number;
  maxLevel?: number;
  text?: string;
  names?: DisplayNames; // the profile's display names, which the text also matches
  limit: number;
  page?: number; // rows read at a time (the store's default when absent)
}

export interface ExportResult {
  blob: Blob;
  rows: number; // records written
  truncated: boolean; // more matched than `limit`
}

export const EXPORT_TYPES: Record<ExportFormat, string> = {
  csv: 'text/csv',
  jsonl: 'application/x-ndjson',
  perfetto: 'application/json',
};
