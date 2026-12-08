// Column chunks: a stream's records, each field a column in typed arrays.
//
// A stream appends to its hot chunk until it holds `chunkRows` records;
// then the chunk is sealed: trimmed, its per-column statistics taken, and
// compressed (CompressionStream) when the platform has it.  Strings are
// dictionary-coded per chunk, up to DICT_CAP distinct values; past the cap
// a chunk keeps its strings in line (the compression removes most of the
// shared wording).  A sealed chunk is decoded again when a query reads it.

import { isStringField, type FieldInfo } from './types';

// Distinct strings one column's dictionary holds in one chunk
export const DICT_CAP = 4096;
// The code of a string kept in line
const INLINE = 0xffffffff;

// A number column
export interface NumCol {
  kind: 'num';
  v: Float64Array;
}

// A string column: codes into a dictionary, or INLINE for a string kept
// in `inline`
export interface StrCol {
  kind: 'str';
  codes: Uint32Array;
  dict: string[];
  inline: Map<number, string>;
}

export type Col = NumCol | StrCol;

// A chunk's columns, decoded
export interface ChunkData {
  n: number;
  time: Float64Array;
  instr: Float64Array;
  seq: Float64Array;
  pc: Uint32Array;
  span: Uint32Array;
  parent: Uint32Array;
  level: Uint8Array;
  cols: Col[];
}

// The value of column `c` at `row`
export function colValue(c: Col, row: number): number | string | null {
  if (c.kind === 'num') {
    const v = c.v[row];
    return Number.isNaN(v) ? null : v;
  }
  const code = c.codes[row];
  return code === INLINE ? (c.inline.get(row) ?? null) : (c.dict[code] ?? null);
}

// Per-column statistics of a sealed chunk, so a query can skip it
export interface ColStats {
  min: number; // numbers only
  max: number;
  distinct: number; // strings: dictionary size (DICT_CAP+ when in line)
}

// The bytes a chunk's columns take, roughly
function dataBytes(d: ChunkData): number {
  let b = d.n * (8 + 8 + 8 + 4 + 4 + 4 + 1);
  for (const c of d.cols) {
    if (c.kind === 'num') b += d.n * 8;
    else {
      b += d.n * 4;
      for (const s of c.dict) b += 2 * s.length + 16;
      for (const s of c.inline.values()) b += 2 * s.length + 24;
    }
  }
  return b;
}

// The chunk a stream appends to
export class HotChunk implements ChunkData {
  n = 0;
  time: Float64Array;
  instr: Float64Array;
  seq: Float64Array;
  pc: Uint32Array;
  span: Uint32Array;
  parent: Uint32Array;
  level: Uint8Array;
  cols: Col[];
  private index: (Map<string, number> | null)[];
  private cap: number;
  // dataBytes(this), kept as records are appended (counting it again per
  // record would walk the dictionaries each time)
  private size = 0;
  private readonly rowBytes: number;

  constructor(
    readonly fields: readonly FieldInfo[],
    readonly maxRows: number,
  ) {
    this.cap = Math.min(256, maxRows);
    this.time = new Float64Array(this.cap);
    this.instr = new Float64Array(this.cap);
    this.seq = new Float64Array(this.cap);
    this.pc = new Uint32Array(this.cap);
    this.span = new Uint32Array(this.cap);
    this.parent = new Uint32Array(this.cap);
    this.level = new Uint8Array(this.cap);
    this.cols = fields.map((f) =>
      isStringField(f)
        ? { kind: 'str', codes: new Uint32Array(this.cap), dict: [], inline: new Map() }
        : { kind: 'num', v: new Float64Array(this.cap) },
    );
    this.index = fields.map((f) => (isStringField(f) ? new Map() : null));
    this.rowBytes = 8 + 8 + 8 + 4 + 4 + 4 + 1;
    for (const c of this.cols) this.rowBytes += c.kind === 'num' ? 8 : 4;
  }

  get full(): boolean {
    return this.n >= this.maxRows;
  }

  // Doubles the arrays
  private grow(): void {
    const cap = Math.min(this.cap * 2, this.maxRows);
    const g = <T extends Float64Array | Uint32Array | Uint8Array>(
      a: T,
      make: (n: number) => T,
    ): T => {
      const b = make(cap);
      b.set(a);
      return b;
    };
    this.time = g(this.time, (n) => new Float64Array(n));
    this.instr = g(this.instr, (n) => new Float64Array(n));
    this.seq = g(this.seq, (n) => new Float64Array(n));
    this.pc = g(this.pc, (n) => new Uint32Array(n));
    this.span = g(this.span, (n) => new Uint32Array(n));
    this.parent = g(this.parent, (n) => new Uint32Array(n));
    this.level = g(this.level, (n) => new Uint8Array(n));
    for (const c of this.cols) {
      if (c.kind === 'num') c.v = g(c.v, (n) => new Float64Array(n));
      else c.codes = g(c.codes, (n) => new Uint32Array(n));
    }
    this.cap = cap;
  }

  // Appends one record
  append(
    seq: number,
    time: number,
    instr: number,
    pc: number,
    span: number,
    parent: number,
    level: number,
    values: readonly (number | string)[],
  ): void {
    if (this.n === this.cap) this.grow();
    const i = this.n++;
    this.seq[i] = seq;
    this.time[i] = time;
    this.instr[i] = instr;
    this.pc[i] = pc;
    this.span[i] = span;
    this.parent[i] = parent;
    this.level[i] = level;
    this.size += this.rowBytes;
    for (let k = 0; k < this.cols.length; k++) {
      const c = this.cols[k];
      const v = values[k];
      if (c.kind === 'num') {
        c.v[i] = typeof v === 'number' ? v : NaN;
        continue;
      }
      const s = v === undefined ? '' : String(v);
      const index = this.index[k]!;
      let code = index.get(s);
      if (code === undefined) {
        if (c.dict.length < DICT_CAP) {
          code = c.dict.length;
          c.dict.push(s);
          index.set(s, code);
          this.size += 2 * s.length + 16;
        } else {
          code = INLINE;
          c.inline.set(i, s);
          this.size += 2 * s.length + 24;
        }
      }
      c.codes[i] = code;
    }
  }

  // The bytes it takes, roughly (as dataBytes counts them)
  bytes(): number {
    return this.size;
  }

  // Its columns trimmed to the records held
  trimmed(): ChunkData {
    const n = this.n;
    return {
      n,
      time: this.time.slice(0, n),
      instr: this.instr.slice(0, n),
      seq: this.seq.slice(0, n),
      pc: this.pc.slice(0, n),
      span: this.span.slice(0, n),
      parent: this.parent.slice(0, n),
      level: this.level.slice(0, n),
      cols: this.cols.map((c) =>
        c.kind === 'num'
          ? { kind: 'num', v: c.v.slice(0, n) }
          : { kind: 'str', codes: c.codes.slice(0, n), dict: c.dict, inline: c.inline },
      ),
    };
  }
}

// --- Sealed chunks --------------------------------------------------------------

// Serialises a chunk's columns into one buffer: the typed arrays, then the
// dictionaries and in-line strings as JSON
function serialise(d: ChunkData): Uint8Array {
  const strings = d.cols.map((c) =>
    c.kind === 'str' ? { dict: c.dict, inline: [...c.inline] } : null,
  );
  const json = new TextEncoder().encode(JSON.stringify(strings));
  const arrays: ArrayBufferView[] = [d.time, d.instr, d.seq, d.pc, d.span, d.parent];
  for (const c of d.cols) arrays.push(c.kind === 'num' ? c.v : c.codes);
  arrays.push(d.level);
  let size = 8;
  for (const a of arrays) size += a.byteLength;
  size += json.byteLength;
  const out = new Uint8Array(size);
  const head = new DataView(out.buffer);
  head.setUint32(0, d.n, true);
  head.setUint32(4, json.byteLength, true);
  let pos = 8;
  for (const a of arrays) {
    out.set(new Uint8Array(a.buffer, a.byteOffset, a.byteLength), pos);
    pos += a.byteLength;
  }
  out.set(json, pos);
  return out;
}

// The inverse of serialise
function deserialise(b: Uint8Array, fields: readonly FieldInfo[]): ChunkData {
  const head = new DataView(b.buffer, b.byteOffset, b.byteLength);
  const n = head.getUint32(0, true);
  const jsonLen = head.getUint32(4, true);
  // Copy so every array starts aligned
  const buf = b.slice(8).buffer;
  let pos = 0;
  const f64 = (): Float64Array => {
    const a = new Float64Array(buf.slice(pos, pos + 8 * n));
    pos += 8 * n;
    return a;
  };
  const u32 = (): Uint32Array => {
    const a = new Uint32Array(buf.slice(pos, pos + 4 * n));
    pos += 4 * n;
    return a;
  };
  const time = f64();
  const instr = f64();
  const seq = f64();
  const pc = u32();
  const span = u32();
  const parent = u32();
  const raw = fields.map((f) => (isStringField(f) ? u32() : f64()));
  const level = new Uint8Array(buf.slice(pos, pos + n));
  pos += n;
  const strings = JSON.parse(new TextDecoder().decode(new Uint8Array(buf, pos, jsonLen))) as ({
    dict: string[];
    inline: [number, string][];
  } | null)[];
  const cols: Col[] = fields.map((f, k) => {
    const s = strings[k];
    return isStringField(f) && s
      ? { kind: 'str', codes: raw[k] as Uint32Array, dict: s.dict, inline: new Map(s.inline) }
      : { kind: 'num', v: raw[k] as Float64Array };
  });
  return { n, time, instr, seq, pc, span, parent, level, cols };
}

// Pipes bytes through a compression or decompression stream
async function pipe(
  b: Uint8Array,
  stream: CompressionStream | DecompressionStream,
): Promise<Uint8Array> {
  const input = new ReadableStream<Uint8Array>({
    start(c) {
      c.enqueue(b);
      c.close();
    },
  });
  const reader = input
    .pipeThrough(stream as unknown as ReadableWritablePair<Uint8Array, Uint8Array>)
    .getReader();
  const parts: Uint8Array[] = [];
  let size = 0;
  for (;;) {
    const { done, value } = await reader.read();
    if (done) break;
    parts.push(value);
    size += value.byteLength;
  }
  const out = new Uint8Array(size);
  let pos = 0;
  for (const p of parts) {
    out.set(p, pos);
    pos += p.byteLength;
  }
  return out;
}

// Whether the platform compresses
const canCompress =
  typeof CompressionStream === 'function' &&
  typeof DecompressionStream === 'function' &&
  typeof ReadableStream === 'function';

// A full chunk: its statistics always at hand, its columns decoded or
// compressed
export class SealedChunk {
  readonly n: number;
  readonly tmin: number;
  readonly tmax: number;
  readonly seqMin: number;
  readonly seqMax: number;
  readonly stats: ColStats[];
  private data: ChunkData | null;
  private packed: Uint8Array | null = null;
  private rawBytes: number;

  constructor(
    d: ChunkData,
    private readonly fields: readonly FieldInfo[],
  ) {
    this.n = d.n;
    this.tmin = d.n ? d.time[0] : NaN;
    this.tmax = d.n ? d.time[d.n - 1] : NaN;
    this.seqMin = d.n ? d.seq[0] : NaN;
    this.seqMax = d.n ? d.seq[d.n - 1] : NaN;
    this.stats = d.cols.map((c) => {
      if (c.kind === 'str')
        return { min: NaN, max: NaN, distinct: c.inline.size ? DICT_CAP + 1 : c.dict.length };
      let min = Infinity;
      let max = -Infinity;
      for (let i = 0; i < d.n; i++) {
        const v = c.v[i];
        if (v < min) min = v;
        if (v > max) max = v;
      }
      return { min, max, distinct: NaN };
    });
    this.data = d;
    this.rawBytes = dataBytes(d);
  }

  // Compresses the columns; the chunk reads them back on demand
  async compress(): Promise<void> {
    if (!canCompress || !this.data) return;
    let packed: Uint8Array;
    try {
      packed = await pipe(serialise(this.data), new CompressionStream('gzip'));
    } catch {
      return; // kept as it is
    }
    // Only worth keeping when smaller
    if (packed.byteLength < this.rawBytes) {
      this.packed = packed;
      this.data = null;
    }
  }

  // The bytes it holds now
  bytes(): number {
    return this.packed ? this.packed.byteLength : this.rawBytes;
  }

  // Whether its columns are compressed
  get compressed(): boolean {
    return this.packed !== null;
  }

  // Its columns (decoded when compressed; the caller may cache them)
  async read(): Promise<ChunkData> {
    if (this.data) return this.data;
    const raw = await pipe(this.packed!, new DecompressionStream('gzip'));
    return deserialise(raw, this.fields);
  }

  // Its columns when they are at hand without decoding
  readNow(): ChunkData | null {
    return this.data;
  }
}
