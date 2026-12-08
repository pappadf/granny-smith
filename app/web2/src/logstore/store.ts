// The log store: the records of the current epoch, held under a memory
// budget, and the queries the views make of them.
//
// A stream is one (source, site) pair: its constant part (source, site,
// field names and types) is held once, its records as column chunks
// (chunk.ts), and every record also goes into the stream's rollup
// (rollup.ts) before any retention, so counts stay exact for the whole run
// while the raw detail is bounded.  A span table pairs BEGIN and END
// records by span id and keeps each span's parent, for the timeline's bars
// and the sequence view's nesting.
//
// The store is plain TypeScript with no DOM: the worker (worker.ts) hosts
// it in the browser, the tests use it directly.

import { HotChunk, SealedChunk, colValue, type ChunkData } from './chunk';
import { binRollups, pickResolution, StreamRollup, type Binned } from './rollup';
import { textMatches, type DisplayNames } from './render';
import {
  DEFAULT_SETTINGS,
  FT_ENUM,
  isCategoryField,
  KIND_BEGIN,
  KIND_END,
  KIND_TEXT,
  ROLLUP_RES,
  type Row,
  type SiteInfo,
  type SourceInfo,
  type StoreMeta,
  type StoreSettings,
  type StreamInfo,
  type WireRecord,
} from './types';
import { WireDecoder } from './wire';
import {
  csvHeader,
  csvRows,
  EXPORT_TYPES,
  lookupFromMeta,
  PerfettoWriter,
  siteFieldNames,
  toJsonLines,
  type ExportQuery,
  type ExportResult,
} from './export';

// Decoded chunks kept for repeated queries, in bytes
const DECODED_CACHE_BYTES = 64 << 20;
// Spans the span table holds before the oldest finished ones go
const MAX_SPANS = 1 << 21;
// Rows an export reads at a time; between pages it yields, so the batches
// of records keep being stored (the page's flow control waits for them)
const EXPORT_PAGE = 16384;
// Text an export gathers before it moves it into a Blob
const EXPORT_PIECE = 4 << 20;

// One stream and what the store holds of it
interface Stream {
  info: StreamInfo;
  site: SiteInfo;
  sealed: SealedChunk[];
  hot: HotChunk | null;
  rollup: StreamRollup;
}

// The span table: one entry per BEGIN, in typed arrays
class SpanTable {
  ids: Uint32Array = new Uint32Array(1024);
  parent: Uint32Array = new Uint32Array(1024);
  beginStream: Int32Array = new Int32Array(1024);
  endStream: Int32Array = new Int32Array(1024);
  beginSeq: Float64Array = new Float64Array(1024);
  endSeq: Float64Array = new Float64Array(1024);
  t0: Float64Array = new Float64Array(1024);
  t1: Float64Array = new Float64Array(1024);
  n = 0;
  readonly index = new Map<number, number>(); // span id -> entry
  readonly parentOf = new Map<number, number>(); // span id -> parent span (also for spans whose entry went)

  private grow(): void {
    const cap = this.ids.length * 2;
    const g = <T extends Uint32Array | Int32Array | Float64Array>(
      a: T,
      make: (n: number) => T,
    ): T => {
      const b = make(cap);
      b.set(a);
      return b;
    };
    this.ids = g(this.ids, (n) => new Uint32Array(n));
    this.parent = g(this.parent, (n) => new Uint32Array(n));
    this.beginStream = g(this.beginStream, (n) => new Int32Array(n));
    this.endStream = g(this.endStream, (n) => new Int32Array(n));
    this.beginSeq = g(this.beginSeq, (n) => new Float64Array(n));
    this.endSeq = g(this.endSeq, (n) => new Float64Array(n));
    this.t0 = g(this.t0, (n) => new Float64Array(n));
    this.t1 = g(this.t1, (n) => new Float64Array(n));
  }

  begin(span: number, parent: number, stream: number, seq: number, time: number): void {
    if (this.index.has(span)) return; // a retransmission: the span stands from its first begin
    if (this.n === this.ids.length) this.grow();
    const i = this.n++;
    this.ids[i] = span;
    this.parent[i] = parent;
    this.beginStream[i] = stream;
    this.endStream[i] = -1;
    this.beginSeq[i] = seq;
    this.endSeq[i] = NaN;
    this.t0[i] = time;
    this.t1[i] = NaN;
    this.index.set(span, i);
    if (parent) this.parentOf.set(span, parent);
    if (this.n > MAX_SPANS) this.prune();
  }

  end(span: number, stream: number, seq: number, time: number): void {
    const i = this.index.get(span);
    if (i === undefined) return; // its begin was before the store (or a load)
    this.endStream[i] = stream;
    this.endSeq[i] = seq;
    this.t1[i] = time;
  }

  // Drops the oldest half of the finished spans
  private prune(): void {
    const keepFrom = this.n >> 1;
    let w = 0;
    this.index.clear();
    for (let r = 0; r < this.n; r++) {
      if (r < keepFrom && !Number.isNaN(this.t1[r])) continue;
      this.ids[w] = this.ids[r];
      this.parent[w] = this.parent[r];
      this.beginStream[w] = this.beginStream[r];
      this.endStream[w] = this.endStream[r];
      this.beginSeq[w] = this.beginSeq[r];
      this.endSeq[w] = this.endSeq[r];
      this.t0[w] = this.t0[r];
      this.t1[w] = this.t1[r];
      this.index.set(this.ids[w], w);
      w++;
    }
    this.n = w;
  }

  // Nesting depth of a span: 0 for one with no parent
  depth(span: number): number {
    let d = 0;
    let s = this.parentOf.get(span);
    while (s && d < 64) {
      d++;
      s = this.parentOf.get(s);
    }
    return d;
  }
}

// A span as a query answers it
export interface SpanRow {
  span: number;
  parent: number;
  depth: number;
  beginStream: number;
  endStream: number; // -1 while open
  beginSeq: number;
  endSeq: number;
  t0: number;
  t1: number; // NaN while open
  begin?: (number | string | null)[]; // the BEGIN record's values (withValues)
  end?: (number | string | null)[]; // the END record's values
}

// Queries
export interface RowQuery {
  t0?: number;
  t1?: number;
  streams?: number[]; // all when absent
  maxLevel?: number;
  text?: string; // a substring of the rendered text, case-insensitive
  names?: DisplayNames; // display names the text also matches with (textMatches)
  limit: number;
  anchor: 'start' | 'end'; // the earliest or the latest `limit` rows
  // Only rows after this one (by time, then arrival): the next page
  after?: { time: number; seq: number };
}

export interface WindowQuery {
  t0: number;
  t1: number;
  streams: number[];
  // Raw rows a stream may answer with; past it the stream answers from
  // its rollup at `binWidth`
  limit: number;
  binWidth: number;
  // Raw rows all the streams together may answer with (the streams with
  // the fewest records in the window get them first); no bound when absent
  total?: number;
  // The streams whose value at t0 (`prior`) is wanted; all when absent
  prior?: number[];
  // The level and text filters (the Timeline under a filter): every stream
  // answers with its matching raw records, never from its rollup (whose
  // counts cannot be filtered), at most `limit` each and `total` in all,
  // the earliest first (`capped` past them); the `runs` streams (a
  // state's, whose next change ends a matching value's run) answer with the
  // record after each match too
  match?: WindowMatch;
  runs?: number[];
}

// The level and text filters of a window query
export interface WindowMatch {
  maxLevel?: number;
  text?: string; // a substring of the rendered text, case-insensitive
  names?: DisplayNames; // display names the text also matches with (textMatches)
}

// One stream's part of a window
export interface StreamWindow {
  stream: number;
  rows: Row[] | null; // null: too many, see bins
  prior: Row | null; // the last row before t0 (a state stream's value at t0)
  bins: Binned | null;
  partial: boolean; // raw rows do not reach back to t0 (dropped under the budget)
  capped?: boolean; // filtered: more records matched than it answered with
}

export interface SpanQuery {
  t0: number;
  t1: number;
  streams?: number[]; // spans whose BEGIN is of these streams
  limit: number;
  withValues?: boolean;
}

export interface ColumnsQuery {
  streams: number[];
  t0?: number;
  t1?: number;
  maxLevel?: number;
  text?: string; // a substring of the rendered text, case-insensitive
  names?: DisplayNames; // display names the text also matches with (textMatches)
}

// Columns for the pivot: every record of the streams, one entry per column
export interface Columns {
  length: number;
  time: Float64Array;
  seq: Float64Array;
  level: Float64Array;
  span: Float64Array;
  parent: Float64Array;
  stream: Uint32Array; // index into streams
  streams: number[];
  fields: Record<
    string,
    | { type: 'number'; values: Float64Array }
    | { type: 'category'; codes: Uint32Array; dictionary: string[] }
  >;
}

export interface SequenceQuery {
  t0: number;
  t1: number;
  limit: number;
  // The message streams asked for (of those with ends); all when absent
  streams?: number[];
  maxLevel?: number;
  text?: string; // a substring of the rendered text, case-insensitive
  names?: DisplayNames; // display names the text also matches with (textMatches)
  // The earliest (default) or the newest `limit` records
  anchor?: 'start' | 'end';
}

// A message (an event with both ends declared) or another record on a
// participant, for the sequence view
export interface SequenceRow {
  row: Row;
  from: string;
  to: string; // '' for a record that is not a message
  depth: number;
}

// The store
// Whether a stream's raw records stop short of a window because the store
// dropped some: it dropped (or only counted) records, the ones it holds
// begin after the window does, and the window reaches back into the
// stream's own life (a stream begun after the window dropped none of it)
export function droppedIn(info: StreamInfo, t0: number, t1: number): boolean {
  if (info.dropped + info.counted === 0) return false;
  if (info.rawFrom <= t0) return false;
  return t1 >= info.tmin;
}

export class LogStore {
  private decoder = new WireDecoder();
  private epoch = 1;
  private generation = 0;
  private seq = 0;
  private records = 0;
  private sites = new Map<number, SiteInfo>();
  private sources = new Map<number, SourceInfo>();
  private streams: Stream[] = [];
  private streamOf = new Map<number, Map<number, number>>(); // site -> source -> stream id
  private spans = new SpanTable();
  private rawBytes = 0;
  private rollupBytes = 0;
  private rollupFrom = ROLLUP_RES.map(() => -Infinity);
  private settings: StoreSettings;
  private countOnly = new Set<string>(); // site keys (siteKey) and stream keys (streamKey)
  private unknown = 0; // records of a site or source not defined this epoch
  private cache = new Map<SealedChunk, ChunkData>();
  private cacheBytes = 0;
  private tmin = NaN;
  private tmax = NaN;
  // Called when a sealed chunk finished compressing (the worker reports it)
  onChange: (() => void) | null = null;

  constructor(settings: Partial<StoreSettings> = {}) {
    this.settings = { ...DEFAULT_SETTINGS, ...settings };
  }

  // A site's key that stays the same across epochs: class.event, or
  // class:file:line for free text
  static siteKey(s: SiteInfo): string {
    return s.kind === KIND_TEXT ? `${s.cls}:${s.file}:${s.line}` : `${s.cls}.${s.event}`;
  }

  // A stream's key that stays the same across epochs: its site's key and
  // its source's path
  static streamKey(s: SiteInfo, sourcePath: string): string {
    return `${LogStore.siteKey(s)}@${sourcePath}`;
  }

  // True when a stream's records are counted only: its site or the stream
  // itself is marked so
  private isCountOnly(site: SiteInfo, source: number): boolean {
    if (this.countOnly.has(LogStore.siteKey(site))) return true;
    return this.countOnly.has(LogStore.streamKey(site, this.sources.get(source)?.path ?? ''));
  }

  // --- Ingest ------------------------------------------------------------------

  // Takes one message from the core
  ingest(msg: Uint8Array): void {
    const m = this.decoder.decode(msg);
    if (!m) return;
    switch (m.type) {
      case 'epoch':
        this.newEpoch(m.epoch);
        break;
      case 'site':
        this.sites.set(m.site.id, m.site);
        break;
      case 'source':
        this.sources.set(m.source.id, m.source);
        break;
      case 'record':
        this.add(m.record);
        break;
    }
    this.generation++;
  }

  // Takes a batch: {u32 len} + message, each padded to 4
  ingestBatch(buf: Uint8Array): void {
    const view = new DataView(buf.buffer, buf.byteOffset, buf.byteLength);
    let pos = 0;
    while (pos + 4 <= buf.byteLength) {
      const n = view.getUint32(pos, true);
      pos += 4;
      if (pos + n > buf.byteLength) break;
      this.ingest(buf.subarray(pos, pos + n));
      pos += (n + 3) & ~3;
    }
  }

  // Starts epoch `epoch`: everything of the last one goes, the site and
  // source definitions too (the core defines them again in the new epoch)
  private newEpoch(epoch: number): void {
    this.epoch = epoch;
    this.sites.clear();
    this.sources.clear();
    this.unknown = 0;
    this.clear();
  }

  // Drops the records, rollups and spans (the Logs panel's Clear).  The
  // site and source definitions stay: the core defines each only once per
  // epoch, so the records still to come name them
  clear(): void {
    this.seq = 0;
    this.records = 0;
    this.streams = [];
    this.streamOf.clear();
    this.spans = new SpanTable();
    this.rawBytes = 0;
    this.rollupBytes = 0;
    this.rollupFrom = ROLLUP_RES.map(() => -Infinity);
    this.cache.clear();
    this.cacheBytes = 0;
    this.tmin = NaN;
    this.tmax = NaN;
    this.generation++;
  }

  // The stream of (site, source), made on its first record
  private streamFor(site: SiteInfo, source: number): Stream {
    let bySource = this.streamOf.get(site.id);
    if (!bySource) {
      bySource = new Map();
      this.streamOf.set(site.id, bySource);
    }
    const id = bySource.get(source);
    if (id !== undefined) return this.streams[id];
    const s: Stream = {
      info: {
        id: this.streams.length,
        source,
        site: site.id,
        emitted: 0,
        stored: 0,
        dropped: 0,
        counted: 0,
        tmin: NaN,
        tmax: NaN,
        rawFrom: NaN,
        bytes: 0,
        countOnly: this.isCountOnly(site, source),
      },
      site,
      sealed: [],
      hot: null,
      rollup: new StreamRollup(site),
    };
    bySource.set(source, s.info.id);
    this.streams.push(s);
    return s;
  }

  // Adds one record
  private add(r: WireRecord): void {
    const site = this.sites.get(r.site);
    // A record of a site or source not defined this epoch cannot be told
    // apart: it counts as unreadable
    if (!site || (r.source !== 0 && !this.sources.has(r.source))) {
      this.unknown++;
      return;
    }
    const s = this.streamFor(site, r.source);
    const seq = this.seq++;
    this.records++;
    const info = s.info;
    info.emitted++;
    if (Number.isNaN(info.tmin)) info.tmin = r.time;
    info.tmax = r.time;
    if (Number.isNaN(this.tmin)) this.tmin = r.time;
    this.tmax = r.time;

    // The rollup sees every record, before any retention
    const before = s.rollup.bytes;
    s.rollup.add(r.time, r.values);
    this.rollupBytes += s.rollup.bytes - before;
    if (this.rollupBytes > this.settings.rollupBudget) this.trimRollups();

    // Spans
    if (site.kind === KIND_BEGIN && r.span)
      this.spans.begin(r.span, r.parent, info.id, seq, r.time);
    else if (site.kind === KIND_END && r.span) this.spans.end(r.span, info.id, seq, r.time);

    // Raw
    if (info.countOnly) {
      info.counted++;
      return;
    }
    if (this.settings.keep === 'oldest' && this.rawBytes >= this.settings.rawBudget) {
      info.dropped++;
      return;
    }
    if (!s.hot) s.hot = new HotChunk(site.fields, this.settings.chunkRows);
    const hotBefore = s.hot.bytes();
    s.hot.append(seq, r.time, r.instr, r.pc, r.span, r.parent, r.level, r.values);
    if (Number.isNaN(info.rawFrom)) info.rawFrom = r.time;
    info.stored++;
    const grew = s.hot.bytes() - hotBefore;
    info.bytes += grew;
    this.rawBytes += grew;
    if (s.hot.full) this.seal(s);
    if (this.settings.keep === 'newest' && this.rawBytes > this.settings.rawBudget) this.evict();
  }

  // Seals a stream's hot chunk and compresses it in the background
  private seal(s: Stream): void {
    const hot = s.hot!;
    s.hot = null;
    const chunk = new SealedChunk(hot.trimmed(), s.site.fields);
    const hotBytes = hot.bytes();
    s.sealed.push(chunk);
    const sealedBytes = chunk.bytes();
    s.info.bytes += sealedBytes - hotBytes;
    this.rawBytes += sealedBytes - hotBytes;
    void chunk.compress().then(() => {
      if (!s.sealed.includes(chunk)) return; // evicted meanwhile
      const now = chunk.bytes();
      s.info.bytes += now - sealedBytes;
      this.rawBytes += now - sealedBytes;
      this.generation++;
      this.onChange?.();
    });
  }

  // Seals every hot chunk now (tests; an export of everything)
  sealAll(): void {
    for (const s of this.streams) if (s.hot && s.hot.n) this.seal(s);
  }

  // Drops the oldest raw chunks until the raw budget holds.  A stream
  // within its guaranteed share keeps its chunks while another is over.
  private evict(): void {
    const budget = this.settings.rawBudget;
    while (this.rawBytes > budget) {
      const withData = this.streams.filter((s) => s.sealed.length > 0);
      if (withData.length === 0) return; // only hot chunks: nothing to drop
      const share = budget / (4 * this.streams.length);
      const over = withData.filter((s) => s.info.bytes > share);
      const pool = over.length ? over : withData;
      let victim = pool[0];
      for (const s of pool) if (s.sealed[0].tmin < victim.sealed[0].tmin) victim = s;
      const chunk = victim.sealed.shift()!;
      const b = chunk.bytes();
      victim.info.bytes -= b;
      this.rawBytes -= b;
      victim.info.stored -= chunk.n;
      victim.info.dropped += chunk.n;
      victim.info.rawFrom = victim.sealed[0]?.tmin ?? (victim.hot?.n ? victim.hot.time[0] : NaN);
      const cached = this.cache.get(chunk);
      if (cached) this.uncache(chunk, cached);
    }
  }

  // Merges away the oldest finest buckets until the rollups fit
  private trimRollups(): void {
    const budget = this.settings.rollupBudget;
    for (let r = 0; r < ROLLUP_RES.length - 1 && this.rollupBytes > budget * 0.9; r++) {
      while (this.rollupBytes > budget * 0.9) {
        let oldest = Infinity;
        for (const s of this.streams) oldest = Math.min(oldest, s.rollup.oldest(r));
        if (oldest === Infinity) break;
        // Drop a tenth of the span held at a time
        let newest = -Infinity;
        for (const s of this.streams)
          for (const b of s.rollup.levels[r].keys()) newest = Math.max(newest, b);
        const cut = oldest + Math.max(1, Math.ceil((newest - oldest) / 10));
        for (const s of this.streams) this.rollupBytes -= s.rollup.dropBefore(r, cut);
        this.rollupFrom[r] = cut * ROLLUP_RES[r];
      }
    }
  }

  // --- Settings ------------------------------------------------------------------

  setSettings(next: Partial<StoreSettings>): void {
    this.settings = { ...this.settings, ...next };
    if (this.settings.keep === 'newest' && this.rawBytes > this.settings.rawBudget) this.evict();
    if (this.rollupBytes > this.settings.rollupBudget) this.trimRollups();
    this.generation++;
  }

  // Makes the streams with these keys (streamKey), or every stream of the
  // sites with these keys (siteKey), count-only (rolled up, not kept), or not
  setCountOnly(keys: string[], on: boolean): void {
    for (const k of keys) {
      if (on) this.countOnly.add(k);
      else this.countOnly.delete(k);
    }
    for (const s of this.streams) s.info.countOnly = this.isCountOnly(s.site, s.info.source);
    this.generation++;
  }

  // --- Reading chunks -------------------------------------------------------------

  private uncache(c: SealedChunk, d: ChunkData): void {
    this.cache.delete(c);
    this.cacheBytes -= d.n * 64;
  }

  // A chunk's columns, from the cache when decoded before
  private async read(c: SealedChunk): Promise<ChunkData> {
    const now = c.readNow();
    if (now) return now;
    const hit = this.cache.get(c);
    if (hit) {
      this.cache.delete(c); // refresh its place
      this.cache.set(c, hit);
      return hit;
    }
    const d = await c.read();
    this.cache.set(c, d);
    this.cacheBytes += d.n * 64;
    while (this.cacheBytes > DECODED_CACHE_BYTES && this.cache.size > 1) {
      const [old, od] = this.cache.entries().next().value as [SealedChunk, ChunkData];
      this.uncache(old, od);
    }
    return d;
  }

  // A stream's chunks with records in [t0, t1], oldest first
  private chunksIn(s: Stream, t0: number, t1: number): (SealedChunk | HotChunk)[] {
    const out: (SealedChunk | HotChunk)[] = [];
    for (const c of s.sealed) if (c.tmax >= t0 && c.tmin <= t1) out.push(c);
    if (s.hot && s.hot.n && s.hot.time[s.hot.n - 1] >= t0 && s.hot.time[0] <= t1) out.push(s.hot);
    return out;
  }

  private async data(c: SealedChunk | HotChunk): Promise<ChunkData> {
    return c instanceof HotChunk ? c : this.read(c);
  }

  // Row `i` of a chunk as a Row
  private row(stream: number, d: ChunkData, i: number): Row {
    return {
      seq: d.seq[i],
      stream,
      time: d.time[i],
      instr: d.instr[i],
      pc: d.pc[i],
      span: d.span[i],
      parent: d.parent[i],
      level: d.level[i],
      values: d.cols.map((c) => colValue(c, i)),
    };
  }

  // First index with time >= t (times ascend within a chunk)
  private static lowerBound(a: Float64Array, n: number, t: number): number {
    let lo = 0;
    let hi = n;
    while (lo < hi) {
      const mid = (lo + hi) >> 1;
      if (a[mid] < t) lo = mid + 1;
      else hi = mid;
    }
    return lo;
  }

  // First index with time > t
  private static upperBound(a: Float64Array, n: number, t: number): number {
    let lo = 0;
    let hi = n;
    while (lo < hi) {
      const mid = (lo + hi) >> 1;
      if (a[mid] <= t) lo = mid + 1;
      else hi = mid;
    }
    return lo;
  }

  // --- Queries ------------------------------------------------------------------

  meta(): StoreMeta {
    return {
      epoch: this.epoch,
      generation: this.generation,
      sites: [...this.sites.values()],
      sources: [...this.sources.values()],
      streams: this.streams.map((s) => ({ ...s.info })),
      records: this.records,
      rawBytes: this.rawBytes,
      rollupBytes: this.rollupBytes,
      tmin: this.tmin,
      tmax: this.tmax,
      settings: { ...this.settings },
      rollupFrom: [...this.rollupFrom],
      lost: this.decoder.lost + this.unknown,
    };
  }

  // Rows of the streams in a time range, interleaved by time (then arrival),
  // the earliest or latest `limit` of them
  async rows(q: RowQuery): Promise<Row[]> {
    const after = q.after;
    const t0 = Math.max(q.t0 ?? -Infinity, after?.time ?? -Infinity);
    const t1 = q.t1 ?? Infinity;
    const ids = q.streams ?? this.streams.map((s) => s.info.id);
    const needle = q.text?.toLowerCase() || '';
    const fromEnd = q.anchor === 'end';
    type Ref = { s: Stream; c: SealedChunk | HotChunk; tmin: number; tmax: number };
    const refs: Ref[] = [];
    for (const id of ids) {
      const s = this.streams[id];
      if (!s) continue;
      for (const c of this.chunksIn(s, t0, t1)) {
        const tmin = c instanceof HotChunk ? c.time[0] : c.tmin;
        const tmax = c instanceof HotChunk ? c.time[c.n - 1] : c.tmax;
        refs.push({ s, c, tmin, tmax });
      }
    }
    refs.sort((a, b) => (fromEnd ? b.tmax - a.tmax : a.tmin - b.tmin));
    const out: Row[] = [];
    const cmp = (a: Row, b: Row): number => a.time - b.time || a.seq - b.seq;
    let threshold = fromEnd ? -Infinity : Infinity;
    // Keeps the `limit` rows wanted of those collected, and the time past
    // which (or before which, from the end) no other row can be wanted
    const trim = (): void => {
      out.sort(cmp);
      if (fromEnd) out.splice(0, out.length - q.limit);
      else out.length = q.limit;
      threshold = fromEnd ? out[0].time : out[out.length - 1].time;
    };
    for (const ref of refs) {
      if (out.length >= q.limit && (fromEnd ? ref.tmax < threshold : ref.tmin > threshold)) break;
      const d = await this.data(ref.c);
      const lo = LogStore.lowerBound(d.time, d.n, t0);
      const hi = t1 === Infinity ? d.n : LogStore.upperBound(d.time, d.n, t1);
      // From the end, only the rows at or after the threshold can be wanted
      let from = lo;
      if (fromEnd && out.length >= q.limit)
        from = Math.max(lo, LogStore.lowerBound(d.time, d.n, threshold));
      for (let i = from; i < hi; i++) {
        // From the start, rows past the threshold are not wanted (times
        // ascend in a chunk)
        if (!fromEnd && out.length >= q.limit && d.time[i] > threshold) break;
        if (q.maxLevel !== undefined && d.level[i] > q.maxLevel) continue;
        if (after && d.time[i] === after.time && d.seq[i] <= after.seq) continue;
        const row = this.row(ref.s.info.id, d, i);
        if (needle && !textMatches(ref.s.site, row.values, needle, q.names)) continue;
        out.push(row);
        if (out.length >= 2 * q.limit) trim();
      }
      if (out.length >= q.limit) trim();
    }
    out.sort(cmp);
    if (out.length > q.limit) {
      if (fromEnd) out.splice(0, out.length - q.limit);
      else out.length = q.limit;
    }
    return out;
  }

  // The records of one stream with the given seq numbers (a span's ends)
  async rowsBySeq(stream: number, seqs: number[]): Promise<(Row | null)[]> {
    const s = this.streams[stream];
    if (!s) return seqs.map(() => null);
    const chunks: (SealedChunk | HotChunk)[] = [...s.sealed];
    if (s.hot && s.hot.n) chunks.push(s.hot);
    const lo = (k: SealedChunk | HotChunk): number => (k instanceof HotChunk ? k.seq[0] : k.seqMin);
    const hi = (k: SealedChunk | HotChunk): number =>
      k instanceof HotChunk ? k.seq[k.n - 1] : k.seqMax;
    const out: (Row | null)[] = [];
    for (const q of seqs) {
      // The chunks ascend by seq: the last one starting at or before q
      let a = 0;
      let b = chunks.length;
      while (a < b) {
        const m = (a + b) >> 1;
        if (lo(chunks[m]) <= q) a = m + 1;
        else b = m;
      }
      const c = a > 0 && q <= hi(chunks[a - 1]) ? chunks[a - 1] : undefined;
      if (!c) {
        out.push(null);
        continue;
      }
      const d = await this.data(c);
      const i = LogStore.lowerBound(d.seq, d.n, q);
      out.push(i < d.n && d.seq[i] === q ? this.row(stream, d, i) : null);
    }
    return out;
  }

  // Each stream's records in a window, or its rollup when there are more
  // than `limit`; a state stream also answers its value at t0
  async window(q: WindowQuery): Promise<StreamWindow[]> {
    const m = q.match;
    if (m && (m.maxLevel !== undefined || m.text)) return this.filteredWindow(q, m);
    const wantPrior = q.prior ? new Set(q.prior) : null;
    // Each stream's chunks in the window and how many records they hold at
    // most (a sealed chunk's count without decoding it)
    const plans: { id: number; s: Stream; chunks: (SealedChunk | HotChunk)[]; count: number }[] =
      [];
    for (const id of q.streams) {
      const s = this.streams[id];
      if (!s) continue;
      const chunks = this.chunksIn(s, q.t0, q.t1);
      let count = 0;
      for (const c of chunks) {
        if (c instanceof HotChunk) {
          const lo = LogStore.lowerBound(c.time, c.n, q.t0);
          const hi = LogStore.upperBound(c.time, c.n, q.t1);
          count += hi - lo;
        } else count += c.n; // an upper bound, without decoding
      }
      plans.push({ id, s, chunks, count });
    }
    // Which streams answer with rows: within `limit` each and `total` in
    // all, the fewest first
    const rowsFor = new Set<number>();
    let budget = q.total ?? Infinity;
    for (const p of [...plans].sort((a, b) => a.count - b.count || a.id - b.id)) {
      if (p.count > q.limit || p.count > budget) continue;
      rowsFor.add(p.id);
      budget -= p.count;
    }
    const out: StreamWindow[] = [];
    for (const { id, s, chunks, count } of plans) {
      const partial = droppedIn(s.info, q.t0, q.t1);
      const prior = !wantPrior || wantPrior.has(id) ? await this.priorRow(s, q.t0) : null;
      const bins = (): StreamWindow => ({
        stream: id,
        rows: null,
        prior,
        bins: this.binnedOf([s], q.t0, q.t1, q.binWidth),
        partial,
      });
      if (!rowsFor.has(id) || s.info.countOnly || (partial && count === 0)) {
        out.push(bins());
        continue;
      }
      const rows: Row[] = [];
      for (const c of chunks) {
        const d = await this.data(c);
        for (let i = LogStore.lowerBound(d.time, d.n, q.t0); i < d.n && d.time[i] <= q.t1; i++)
          rows.push(this.row(id, d, i));
        if (rows.length > q.limit) break;
      }
      if (rows.length > q.limit) out.push(bins());
      else out.push({ stream: id, rows, prior, bins: null, partial });
    }
    return out;
  }

  // A window under the level and text filters: each stream's matching raw
  // records (a `runs` stream's with the record after each match, which
  // ends its run), the earliest first, within `limit` each and `total` in
  // all; no rollups
  private async filteredWindow(q: WindowQuery, m: WindowMatch): Promise<StreamWindow[]> {
    const wantPrior = q.prior ? new Set(q.prior) : null;
    const runs = new Set(q.runs ?? []);
    const needle = m.text?.toLowerCase() || '';
    // Whether a record passes the filters
    const pass = (site: SiteInfo, row: Row): boolean =>
      (m.maxLevel === undefined || row.level <= m.maxLevel) &&
      (!needle || textMatches(site, row.values, needle, m.names));
    let budget = q.total ?? Infinity;
    const out: StreamWindow[] = [];
    for (const id of q.streams) {
      const s = this.streams[id];
      if (!s) continue;
      const partial = droppedIn(s.info, q.t0, q.t1);
      const wantsPrior = !wantPrior || wantPrior.has(id);
      const prior = wantsPrior || runs.has(id) ? await this.priorRow(s, q.t0) : null;
      const rows: Row[] = [];
      let capped = false;
      // A stream kept as counts only has no records to match
      if (!s.info.countOnly) {
        const cap = Math.min(q.limit, budget);
        // Whether the record before matched: the next one ends its run
        let after = runs.has(id) && !!prior && pass(s.site, prior);
        scan: for (const c of this.chunksIn(s, q.t0, q.t1)) {
          const d = await this.data(c);
          for (let i = LogStore.lowerBound(d.time, d.n, q.t0); i < d.n && d.time[i] <= q.t1; i++) {
            // The level first: no record is built for one it leaves out
            if (!after && m.maxLevel !== undefined && d.level[i] > m.maxLevel) continue;
            const row = this.row(id, d, i);
            const ok = pass(s.site, row);
            const keep = ok || after;
            after = runs.has(id) && ok;
            if (!keep) continue;
            // One more than fits: the stream is capped
            if (rows.length >= cap) {
              capped = true;
              break scan;
            }
            rows.push(row);
          }
        }
      }
      budget -= rows.length;
      out.push({ stream: id, rows, prior: wantsPrior ? prior : null, bins: null, partial, capped });
    }
    return out;
  }

  // The last row of a stream before t
  private async priorRow(s: Stream, t: number): Promise<Row | null> {
    const chunks: (SealedChunk | HotChunk)[] = [...s.sealed];
    if (s.hot && s.hot.n) chunks.push(s.hot);
    for (let k = chunks.length - 1; k >= 0; k--) {
      const c = chunks[k];
      const tmin = c instanceof HotChunk ? c.time[0] : c.tmin;
      if (tmin >= t) continue;
      const d = await this.data(c);
      const i = LogStore.lowerBound(d.time, d.n, t) - 1;
      if (i >= 0) return this.row(s.info.id, d, i);
    }
    return null;
  }

  // Streams binned from their rollups, at the finest resolution that fits
  private binnedOf(streams: Stream[], t0: number, t1: number, width: number): Binned | null {
    let w = width;
    let r = pickResolution(w, t0, this.rollupFrom);
    if (r < 0) {
      // Round the width up to a multiple of a resolution that still covers t0
      for (let k = 0; k < ROLLUP_RES.length && r < 0; k++) {
        if (this.rollupFrom[k] > t0) continue;
        w = Math.max(ROLLUP_RES[k], Math.ceil(width / ROLLUP_RES[k]) * ROLLUP_RES[k]);
        r = k;
      }
    }
    if (r < 0) return null;
    return binRollups(
      streams.map((s) => s.rollup),
      r,
      t0,
      t1,
      w,
    );
  }

  // Bins of the given streams' rollups (the pivot's time bins, the
  // timeline's density)
  binned(streams: number[], t0: number, t1: number, width: number): Binned | null {
    const ss = streams.map((id) => this.streams[id]).filter((s): s is Stream => !!s);
    return ss.length ? this.binnedOf(ss, t0, t1, width) : null;
  }

  // Spans overlapping a window, oldest first
  async spansIn(q: SpanQuery): Promise<SpanRow[]> {
    const t = this.spans;
    const want = q.streams ? new Set(q.streams) : null;
    const out: SpanRow[] = [];
    for (let i = 0; i < t.n && out.length < q.limit; i++) {
      const end = Number.isNaN(t.t1[i]) ? Infinity : t.t1[i];
      if (t.t0[i] > q.t1 || end < q.t0) continue;
      if (want && !want.has(t.beginStream[i])) continue;
      out.push({
        span: t.ids[i],
        parent: t.parent[i],
        depth: t.depth(t.ids[i]),
        beginStream: t.beginStream[i],
        endStream: t.endStream[i],
        beginSeq: t.beginSeq[i],
        endSeq: t.endSeq[i],
        t0: t.t0[i],
        t1: t.t1[i],
      });
    }
    if (q.withValues) {
      for (const sp of out) {
        const [b] = await this.rowsBySeq(sp.beginStream, [sp.beginSeq]);
        sp.begin = b?.values;
        if (sp.endStream >= 0) {
          const [e] = await this.rowsBySeq(sp.endStream, [sp.endSeq]);
          sp.end = e?.values;
        }
      }
    }
    return out;
  }

  // Nesting depth of a record: its span's depth, or one below its parent's
  depthOf(span: number, parent: number): number {
    if (span) return this.spans.depth(span);
    if (parent) return this.spans.depth(parent) + 1;
    return 0;
  }

  // The messages and other records on participants in a window
  async sequence(q: SequenceQuery): Promise<{ rows: SequenceRow[]; truncated: boolean }> {
    const want = q.streams ? new Set(q.streams) : null;
    const ids = this.streams
      .filter((s) => (s.site.from || s.site.to) && (!want || want.has(s.info.id)))
      .map((s) => s.info.id);
    const fromEnd = q.anchor === 'end';
    const rows = await this.rows({
      t0: q.t0,
      t1: q.t1,
      streams: ids,
      maxLevel: q.maxLevel,
      text: q.text,
      names: q.names,
      limit: q.limit + 1,
      anchor: fromEnd ? 'end' : 'start',
    });
    const truncated = rows.length > q.limit;
    if (truncated) {
      if (fromEnd) rows.splice(0, rows.length - q.limit);
      else rows.length = q.limit;
    }
    const out: SequenceRow[] = rows.map((row) => {
      const s = this.streams[row.stream];
      const fi = (name: string): number =>
        name ? s.site.fields.findIndex((f) => f.name === name) : -1;
      const fromIdx = fi(s.site.from);
      const toIdx = fi(s.site.to);
      return {
        row,
        from: fromIdx >= 0 ? String(row.values[fromIdx] ?? '') : '',
        to: toIdx >= 0 ? String(row.values[toIdx] ?? '') : '',
        depth: this.depthOf(row.span, row.parent),
      };
    });
    return { rows: out, truncated };
  }

  // Every record of the streams (in a range) as columns, for the pivot
  async columns(q: ColumnsQuery): Promise<Columns> {
    const t0 = q.t0 ?? -Infinity;
    const t1 = q.t1 ?? Infinity;
    const needle = q.text?.toLowerCase() || '';
    const filtered = q.maxLevel !== undefined || !!needle;
    // Each chunk's range of rows, or (filtered) the rows of it that match
    const parts: { stream: number; d: ChunkData; lo: number; hi: number; pick?: number[] }[] = [];
    let n = 0;
    for (const id of q.streams) {
      const s = this.streams[id];
      if (!s) continue;
      for (const c of this.chunksIn(s, t0, t1)) {
        const d = await this.data(c);
        const lo = LogStore.lowerBound(d.time, d.n, t0);
        let hi = d.n;
        if (t1 !== Infinity) hi = LogStore.upperBound(d.time, d.n, t1);
        if (!(hi > lo)) continue;
        if (!filtered) {
          parts.push({ stream: id, d, lo, hi });
          n += hi - lo;
          continue;
        }
        const pick: number[] = [];
        for (let i = lo; i < hi; i++) {
          if (q.maxLevel !== undefined && d.level[i] > q.maxLevel) continue;
          if (needle && !textMatches(s.site, this.row(id, d, i).values, needle, q.names)) continue;
          pick.push(i);
        }
        if (pick.length) {
          parts.push({ stream: id, d, lo, hi, pick });
          n += pick.length;
        }
      }
    }
    const cols: Columns = {
      length: n,
      time: new Float64Array(n),
      seq: new Float64Array(n),
      level: new Float64Array(n),
      span: new Float64Array(n),
      parent: new Float64Array(n),
      stream: new Uint32Array(n),
      streams: q.streams,
      fields: {},
    };
    // A field per name across the sites; numbers stay numbers, the rest
    // (and a name that is a number in one site and a category in another)
    // become categories
    const kinds = new Map<string, 'number' | 'category'>();
    for (const id of q.streams) {
      const s = this.streams[id];
      if (!s || s.site.kind === KIND_TEXT) continue;
      for (const f of s.site.fields) {
        const k = isCategoryField(f) ? 'category' : 'number';
        const had = kinds.get(f.name);
        kinds.set(f.name, had && had !== k ? 'category' : k);
      }
    }
    const dicts = new Map<string, Map<string, number>>();
    for (const [name, k] of kinds) {
      if (k === 'number')
        cols.fields[name] = { type: 'number', values: new Float64Array(n).fill(NaN) };
      else {
        cols.fields[name] = { type: 'category', codes: new Uint32Array(n), dictionary: [''] };
        dicts.set(name, new Map([['', 0]]));
      }
    }
    const streamIdx = new Map(q.streams.map((id, i) => [id, i]));
    let w = 0;
    for (const p of parts) {
      const site = this.streams[p.stream].site;
      const fieldPlan =
        site.kind === KIND_TEXT
          ? []
          : site.fields.map((f, k) => ({ f, k, col: cols.fields[f.name] }));
      const at = p.pick ?? null;
      const count = at ? at.length : p.hi - p.lo;
      for (let j = 0; j < count; j++, w++) {
        const i = at ? at[j] : p.lo + j;
        cols.time[w] = p.d.time[i];
        cols.seq[w] = p.d.seq[i];
        cols.level[w] = p.d.level[i];
        cols.span[w] = p.d.span[i];
        cols.parent[w] = p.d.parent[i];
        cols.stream[w] = streamIdx.get(p.stream)!;
        for (const { f, k, col } of fieldPlan) {
          const v = colValue(p.d.cols[k], i);
          if (col.type === 'number') col.values[w] = typeof v === 'number' ? v : NaN;
          else {
            const text =
              v === null
                ? ''
                : f.type === FT_ENUM && typeof v === 'number'
                  ? (f.names[v] ?? String(v))
                  : String(v);
            const dict = dicts.get(f.name)!;
            let code = dict.get(text);
            if (code === undefined) {
              code = col.dictionary.length;
              col.dictionary.push(text);
              dict.set(text, code);
            }
            col.codes[w] = code;
          }
        }
      }
    }
    return cols;
  }

  // An export of the records (export.ts's formats) built a page at a time
  // into a Blob, reporting progress after each page: the worker answers it
  // without holding every row, or every line, at once
  async exportBlob(
    q: ExportQuery,
    progress?: (done: number, total: number) => void,
  ): Promise<ExportResult> {
    const look = lookupFromMeta(this.meta());
    const ids = q.streams.filter((id) => this.streams[id]);
    // What is held now: records that arrive while it runs are not chased
    let t1 = q.t1 ?? -Infinity;
    if (q.t1 === undefined) for (const id of ids) t1 = Math.max(t1, this.streams[id].info.tmax);
    // The upper bound progress counts to: every held record of the streams
    let total = 0;
    for (const id of ids) total += this.streams[id].info.stored;
    total = Math.min(total, q.limit);
    const pieces: Blob[] = [];
    let text: string[] = [];
    let textLen = 0;
    const out = (t: string): void => {
      if (!t) return;
      text.push(t);
      textLen += t.length;
      if (textLen >= EXPORT_PIECE) {
        pieces.push(new Blob(text));
        text = [];
        textLen = 0;
      }
    };
    // CSV columns: the fields of the streams' sites, the earliest stream first
    const fields =
      q.format === 'csv'
        ? siteFieldNames(
            [...ids]
              .sort((a, b) => this.streams[a].info.tmin - this.streams[b].info.tmin || a - b)
              .map((id) => this.streams[id].site),
          )
        : [];
    const perfetto = q.format === 'perfetto' ? new PerfettoWriter(look) : null;
    if (q.format === 'csv') out(csvHeader(fields));
    if (perfetto) out(perfetto.head());
    // With a level or text filter, Perfetto keeps only the spans whose
    // begin record it let through
    const filtered = q.maxLevel !== undefined || !!q.text;
    const kept = perfetto && filtered ? new Set<string>() : null;
    let done = 0;
    let after: { time: number; seq: number } | undefined;
    let truncated = false;
    for (;;) {
      const want = Math.min(q.page ?? EXPORT_PAGE, q.limit - done);
      const page = await this.rows({
        streams: ids,
        t0: q.t0,
        t1,
        maxLevel: q.maxLevel,
        text: q.text,
        names: q.names,
        limit: want + 1, // one more says whether there are more
        anchor: 'start',
        after,
      });
      const more = page.length > want;
      if (more) page.length = want;
      if (q.format === 'csv') out(csvRows(page, look, fields));
      else if (q.format === 'jsonl') out(toJsonLines(page, look));
      else out(perfetto!.rows(page));
      if (kept) for (const r of page) kept.add(`${r.stream}:${r.seq}`);
      done += page.length;
      if (!more) break;
      if (done >= q.limit) {
        truncated = true;
        break;
      }
      const last = page[page.length - 1];
      after = { time: last.time, seq: last.seq };
      progress?.(done, Math.max(total, done));
      await new Promise((r) => setTimeout(r, 0));
    }
    if (perfetto) {
      // Open spans and the last state runs end where the window does, or at
      // the newest record
      const s0 = q.t0 ?? this.tmin;
      const s1 = q.t1 ?? this.tmax;
      let spans = await this.spansIn({
        t0: s0,
        t1: s1,
        streams: ids,
        limit: q.limit,
        withValues: true,
      });
      if (kept) spans = spans.filter((sp) => kept.has(`${sp.beginStream}:${sp.beginSeq}`));
      out(perfetto.finish(spans, s1));
    }
    pieces.push(new Blob(text));
    progress?.(done, done);
    return {
      blob: new Blob(pieces, { type: EXPORT_TYPES[q.format] }),
      rows: done,
      truncated,
    };
  }

  // The site and source of a stream
  describe(stream: number): { site: SiteInfo; source: SourceInfo | undefined } | undefined {
    const s = this.streams[stream];
    if (!s) return undefined;
    return { site: s.site, source: this.sources.get(s.info.source) };
  }
}
