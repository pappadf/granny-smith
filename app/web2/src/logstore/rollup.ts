// Rollups: the whole run without the raw records.
//
// As each record arrives its stream adds it, per time bucket and per
// tuple, to a count and to the sums of its numeric fields, at the three
// fixed resolutions of ROLLUP_RES.  A tuple is the record's category values
// (enum, bool and string fields; never byte payloads such as a SCSI CDB,
// which would make nearly every record a tuple of its own); a stream interns
// at most MAX_TUPLES of them, the rest count under OTHER, which says nothing
// of any field's value.  A state stream also adds the time each
// value held, so CPU share per task needs no raw records.  Under the
// rollup budget the oldest buckets of the finest resolution are merged
// away first (the coarser ones still cover them).

import {
  FT_BYTES,
  isCategoryField,
  KIND_STATE,
  KIND_TEXT,
  ROLLUP_RES,
  type FieldInfo,
  type SiteInfo,
} from './types';

// Distinct tuples one stream's rollup interns
export const MAX_TUPLES = 256;
// The tuple id of everything past MAX_TUPLES
export const OTHER = -1;
// Bytes one cell takes besides its numbers, roughly (map entries, the array)
const CELL_OVERHEAD = 96;

// One bucket's cells: per tuple, [count, time held, sum of each numeric field]
type Bucket = Map<number, Float64Array>;

// True when a field is part of a rollup tuple: a category, but not bytes
export function isTupleField(f: FieldInfo): boolean {
  return isCategoryField(f) && f.type !== FT_BYTES;
}

// A site's tuple fields, in tuple order
export function tupleFields(site: SiteInfo): FieldInfo[] {
  return site.kind === KIND_TEXT ? [] : site.fields.filter(isTupleField);
}

// The rollup of one stream
export class StreamRollup {
  readonly catIdx: number[]; // the category fields, by index
  readonly numIdx: number[]; // the numeric fields, by index
  readonly tuples: (number | string)[][] = []; // tuple id -> its category values
  private readonly tupleIds = new Map<string, number>();
  readonly levels: Map<number, Bucket>[] = ROLLUP_RES.map(() => new Map());
  private readonly isState: boolean;
  private lastTime = NaN; // a state stream: when its value last changed
  private lastTuple = 0;
  bytes = 0;

  constructor(readonly site: SiteInfo) {
    const fields: readonly FieldInfo[] = site.kind === KIND_TEXT ? [] : site.fields;
    this.catIdx = [];
    this.numIdx = [];
    fields.forEach((f, i) => {
      if (isTupleField(f)) this.catIdx.push(i);
      else if (!isCategoryField(f)) this.numIdx.push(i);
    });
    this.isState = site.kind === KIND_STATE;
  }

  // The id of a record's tuple
  private tupleOf(values: readonly (number | string)[]): number {
    if (this.catIdx.length === 0) {
      if (this.tuples.length === 0) this.tuples.push([]);
      return 0;
    }
    const vals = this.catIdx.map((i) => values[i]);
    const key = vals.join('\u0001');
    let id = this.tupleIds.get(key);
    if (id === undefined) {
      if (this.tuples.length >= MAX_TUPLES) return OTHER;
      id = this.tuples.length;
      this.tuples.push(vals);
      this.tupleIds.set(key, id);
    }
    return id;
  }

  // The cell of (resolution r, bucket b, tuple t), made when missing
  private cell(r: number, b: number, t: number): Float64Array {
    const level = this.levels[r];
    let bucket = level.get(b);
    if (!bucket) {
      bucket = new Map();
      level.set(b, bucket);
    }
    let c = bucket.get(t);
    if (!c) {
      c = new Float64Array(2 + this.numIdx.length);
      bucket.set(t, c);
      this.bytes += c.byteLength + CELL_OVERHEAD;
    }
    return c;
  }

  // Spreads `held` ns of tuple t, from t0, over the buckets of each resolution
  private addHeld(t: number, from: number, to: number): void {
    for (let r = 0; r < ROLLUP_RES.length; r++) {
      const res = ROLLUP_RES[r];
      let a = from;
      while (a < to) {
        const b = Math.floor(a / res);
        const end = Math.min(to, (b + 1) * res);
        this.cell(r, b, t)[1] += end - a;
        a = end;
      }
    }
  }

  // Adds one record
  add(time: number, values: readonly (number | string)[]): void {
    const t = this.tupleOf(values);
    if (this.isState) {
      if (!Number.isNaN(this.lastTime) && time > this.lastTime)
        this.addHeld(this.lastTuple, this.lastTime, time);
      this.lastTime = time;
      this.lastTuple = t;
    }
    for (let r = 0; r < ROLLUP_RES.length; r++) {
      const c = this.cell(r, Math.floor(time / ROLLUP_RES[r]), t);
      c[0] += 1;
      for (let k = 0; k < this.numIdx.length; k++) {
        const v = values[this.numIdx[k]];
        if (typeof v === 'number') c[2 + k] += v;
      }
    }
  }

  // The oldest bucket index held at resolution r (Infinity when none)
  oldest(r: number): number {
    let min = Infinity;
    for (const b of this.levels[r].keys()) if (b < min) min = b;
    return min;
  }

  // Drops resolution r's buckets before index `before`; returns bytes freed
  dropBefore(r: number, before: number): number {
    let freed = 0;
    for (const [b, bucket] of this.levels[r]) {
      if (b >= before) continue;
      for (const c of bucket.values()) freed += c.byteLength + CELL_OVERHEAD;
      this.levels[r].delete(b);
    }
    this.bytes -= freed;
    return freed;
  }
}

// One tuple's counts in a Binned
export interface BinnedTuple {
  values: (number | string)[];
  counts: Float64Array;
  held: Float64Array;
  other?: boolean;
}

// The byTuple key of the OTHER tuple
export const OTHER_KEY = '\u0000other';

// A time range binned from one or more rollups
export interface Binned {
  start: number; // ns; a multiple of width
  width: number;
  counts: Float64Array; // per bin
  held: Float64Array; // per bin: ns a state held (summed over values)
  // Per bin and per tuple key (the category values joined by ' / '); the
  // OTHER tuple (past MAX_TUPLES) is keyed OTHER_KEY, with no values and
  // `other` set, as it holds records of any values
  byTuple: Map<string, BinnedTuple>;
  sums: Map<string, Float64Array>; // per numeric field name, per bin
  resolution: number; // the rollup resolution read
}

// The finest resolution that divides `width` and still covers `t0`
export function pickResolution(width: number, t0: number, from: readonly number[]): number {
  for (let r = 0; r < ROLLUP_RES.length; r++) {
    const res = ROLLUP_RES[r];
    if (width >= res && Math.abs(width / res - Math.round(width / res)) < 1e-9 && from[r] <= t0)
      return r;
  }
  return -1;
}

// Bins [t0, t1) of the given rollups at `width` (a multiple of resolution r)
export function binRollups(
  rollups: readonly StreamRollup[],
  r: number,
  t0: number,
  t1: number,
  width: number,
): Binned {
  const res = ROLLUP_RES[r];
  const start = Math.floor(t0 / width) * width;
  const nbins = Math.max(0, Math.ceil((t1 - start) / width));
  const out: Binned = {
    start,
    width,
    counts: new Float64Array(nbins),
    held: new Float64Array(nbins),
    byTuple: new Map(),
    sums: new Map(),
    resolution: res,
  };
  const b0 = Math.floor(start / res);
  const b1 = Math.ceil(t1 / res);
  for (const ru of rollups) {
    const fields = ru.site.fields;
    for (const [b, bucket] of ru.levels[r]) {
      if (b < b0 || b >= b1) continue;
      const bin = Math.floor((b * res - start) / width);
      if (bin < 0 || bin >= nbins) continue;
      for (const [t, c] of bucket) {
        out.counts[bin] += c[0];
        out.held[bin] += c[1];
        const other = t === OTHER;
        const values = other ? [] : ru.tuples[t];
        const key = other ? OTHER_KEY : values.join(' / ');
        let e = out.byTuple.get(key);
        if (!e) {
          e = { values, counts: new Float64Array(nbins), held: new Float64Array(nbins) };
          if (other) e.other = true;
          out.byTuple.set(key, e);
        }
        e.counts[bin] += c[0];
        e.held[bin] += c[1];
        ru.numIdx.forEach((fi, k) => {
          const name = fields[fi].name;
          let s = out.sums.get(name);
          if (!s) {
            s = new Float64Array(nbins);
            out.sums.set(name, s);
          }
          s[bin] += c[2 + k];
        });
      }
    }
  }
  return out;
}
