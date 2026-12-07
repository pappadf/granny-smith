// Exports of the store's records: CSV and JSON lines (one row per record,
// fields as columns), and Perfetto / Chrome trace-event JSON, in which
// spans and state runs are complete events ("X"), instants "i" and
// counters "C", and each source is a thread.  Pure functions over query
// results, so the tests drive them without a worker.

import type { Row, SiteInfo, SourceInfo, StoreMeta } from './types';
import { KIND_BEGIN, KIND_COUNTER, KIND_END, KIND_STATE, kindName } from './types';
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

// CSV: instr, seconds, class, source, event, kind, level, pc, span, parent,
// message, then one column per field the rows' events declare
export function toCsv(rows: readonly Row[], look: StreamLookup): string {
  const fields = fieldNames(rows, look);
  const head = [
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
    ...fields,
  ];
  const lines = [head.map(cell).join(',')];
  for (const r of rows) {
    const site = look.site(r.stream);
    const src = look.source(r.stream);
    const byName = new Map<string, string>();
    if (site?.event) site.fields.forEach((f, i) => byName.set(f.name, formatValue(f, r.values[i])));
    const out = [
      String(r.instr),
      (r.time / 1e9).toFixed(9),
      src?.cls || site?.cls || '',
      src?.path ?? '',
      site?.event ?? '',
      site ? kindName(site.kind) : '',
      String(r.level),
      r.pc ? '0x' + r.pc.toString(16).padStart(8, '0') : '',
      r.span ? String(r.span) : '',
      r.parent ? String(r.parent) : '',
      site ? renderText(site, r.values) : '',
      ...fields.map((f) => byName.get(f) ?? ''),
    ];
    lines.push(out.map(cell).join(','));
  }
  return lines.join('\n') + '\n';
}

// JSON lines, one object per record, as the core's JSON-lines file sink
// writes them
export function toJsonLines(rows: readonly Row[], look: StreamLookup): string {
  let out = '';
  for (const r of rows) {
    const site = look.site(r.stream);
    const src = look.source(r.stream);
    const o: Record<string, unknown> = {
      t: r.time,
      instr: r.instr,
      class: src?.cls || site?.cls || '',
      level: r.level,
    };
    if (src?.path) o.source = src.path;
    if (site?.event) {
      o.event = site.event;
      o.kind = kindName(site.kind);
      const f: Record<string, unknown> = {};
      site.fields.forEach((fi, i) => {
        const v = r.values[i];
        f[fi.name] = typeof v === 'number' && fi.names.length ? (fi.names[v] ?? v) : v;
      });
      o.fields = f;
    }
    if (r.pc) o.pc = r.pc;
    if (r.span) o.span = r.span;
    if (r.parent) o.parent = r.parent;
    if (site) o.msg = renderText(site, r.values);
    out += JSON.stringify(o) + '\n';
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
    const lane = names?.(stream) ?? (src?.path || src?.cls || site?.cls || '?');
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
  const args = (site: SiteInfo, values: readonly (number | string | null)[]) => {
    const a: Record<string, unknown> = {};
    site.fields.forEach((f, i) => (a[f.name] = formatValue(f, values[i])));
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
    events.push({
      name: site.event || renderText(site, r.values),
      cat: site.cls,
      ph: 'i',
      s: 't',
      ts: r.time / 1e3,
      pid: 1,
      tid: tidOf(r.stream),
      args: site.event ? args(site, r.values) : undefined,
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
