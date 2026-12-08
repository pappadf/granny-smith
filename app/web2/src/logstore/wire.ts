// Decodes the core's flat log messages (src/core/debug/log_wire.h).  Every
// message is little-endian and a multiple of 4 bytes; a string is {u32 len}
// + bytes, padded to 4.
//
//   EPOCH   {type, epoch}
//   SITE    {type, id, level, kind, nfields, line} + file, class, event,
//           template, value, duration, from, to; then per field
//           {type, flags | width << 8, nnames} + name + nnames names
//   SOURCE  {type, id} + path, class
//   RECORD  {type, site, source, span, parent, level, pc, instr lo, hi,
//           time_ns (f64)} + values (free text: one string; an event: one
//           per field, numbers 8 bytes, STR and BYTES as strings)
//
// A RECORD's values can only be read knowing its site, so the decoder keeps
// the sites of the current epoch.

import {
  FT_BYTES,
  FT_F64,
  FT_I32,
  FT_I64,
  FT_STR,
  KIND_TEXT,
  type FieldInfo,
  type SiteInfo,
  type SourceInfo,
  type WireRecord,
} from './types';

export const WIRE_EPOCH = 1;
export const WIRE_SITE = 2;
export const WIRE_SOURCE = 3;
export const WIRE_RECORD = 4;

export type WireMessage =
  | { type: 'epoch'; epoch: number }
  | { type: 'site'; site: SiteInfo }
  | { type: 'source'; source: SourceInfo }
  | { type: 'record'; record: WireRecord };

const utf8 = new TextDecoder();

// The field of a free-text site
const TEXT_FIELD: FieldInfo = { name: 'text', type: FT_STR, flags: 0, width: 0, names: [] };

// A reader over one message
class Reader {
  private readonly view: DataView;
  pos = 0;

  constructor(private readonly u8: Uint8Array) {
    this.view = new DataView(u8.buffer, u8.byteOffset, u8.byteLength);
  }

  u32(): number {
    const v = this.view.getUint32(this.pos, true);
    this.pos += 4;
    return v;
  }

  i64(): number {
    const v = this.view.getBigInt64(this.pos, true);
    this.pos += 8;
    return Number(v);
  }

  u64(): number {
    const v = this.view.getBigUint64(this.pos, true);
    this.pos += 8;
    return Number(v);
  }

  f64(): number {
    const v = this.view.getFloat64(this.pos, true);
    this.pos += 8;
    return v;
  }

  bytes(): Uint8Array {
    const n = this.u32();
    const b = this.u8.subarray(this.pos, this.pos + n);
    if (b.length !== n) throw new RangeError('string past the end of the message');
    this.pos += (n + 3) & ~3;
    return b;
  }

  str(): string {
    return utf8.decode(this.bytes());
  }
}

// Hex text of a byte string ("0a1bff")
export function hexBytes(b: Uint8Array): string {
  let s = '';
  for (let i = 0; i < b.length; i++) s += b[i].toString(16).padStart(2, '0');
  return s;
}

// Decodes messages; holds the sites of the current epoch
export class WireDecoder {
  private sites = new Map<number, SiteInfo>();
  lost = 0; // messages that could not be read

  // The site with id `id` in the current epoch
  site(id: number): SiteInfo | undefined {
    return this.sites.get(id);
  }

  // Decodes one message; undefined when it cannot be read
  decode(u8: Uint8Array): WireMessage | undefined {
    try {
      return this.decodeOrThrow(u8);
    } catch {
      this.lost++;
      return undefined;
    }
  }

  private decodeOrThrow(u8: Uint8Array): WireMessage | undefined {
    const r = new Reader(u8);
    const type = r.u32();
    switch (type) {
      case WIRE_EPOCH: {
        this.sites.clear();
        return { type: 'epoch', epoch: r.u32() };
      }
      case WIRE_SITE: {
        const id = r.u32();
        const level = r.u32();
        const kind = r.u32();
        const nfields = r.u32();
        const line = r.u32();
        const site: SiteInfo = {
          id,
          level,
          kind,
          line,
          file: r.str(),
          cls: r.str(),
          event: r.str(),
          tmpl: r.str(),
          value: r.str(),
          duration: r.str(),
          from: r.str(),
          to: r.str(),
          fields: [],
        };
        for (let i = 0; i < nfields; i++) {
          const ftype = r.u32();
          const fw = r.u32();
          const nnames = r.u32();
          const name = r.str();
          const names: string[] = [];
          for (let k = 0; k < nnames; k++) names.push(r.str());
          site.fields.push({
            name,
            type: ftype,
            flags: fw & 0xff,
            width: (fw >>> 8) & 0xff,
            names,
          });
        }
        // The gate's classes (a record's class: recordClass)
        if (r.pos + 4 <= u8.byteLength) {
          const n = r.u32();
          site.classes = [];
          for (let k = 0; k < n; k++) site.classes.push(r.str());
        }
        if (kind === KIND_TEXT) site.fields = [TEXT_FIELD];
        this.sites.set(id, site);
        return { type: 'site', site };
      }
      case WIRE_SOURCE: {
        const id = r.u32();
        return { type: 'source', source: { id, path: r.str(), cls: r.str() } };
      }
      case WIRE_RECORD: {
        const siteId = r.u32();
        const source = r.u32();
        const span = r.u32();
        const parent = r.u32();
        const level = r.u32();
        const pc = r.u32();
        const lo = r.u32();
        const hi = r.u32();
        const time = r.f64();
        const site = this.sites.get(siteId);
        if (!site) throw new Error(`record of undefined site ${siteId}`);
        const values: (number | string)[] = [];
        for (const f of site.fields) values.push(readValue(r, f));
        return {
          type: 'record',
          record: {
            site: siteId,
            source,
            span,
            parent,
            level,
            pc,
            instr: hi * 2 ** 32 + lo,
            time,
            values,
          },
        };
      }
      default:
        throw new Error(`unknown message type ${type}`);
    }
  }
}

// One field value of a record
function readValue(r: Reader, f: FieldInfo): number | string {
  switch (f.type) {
    case FT_STR:
      return r.str();
    case FT_BYTES:
      return hexBytes(r.bytes());
    case FT_F64:
      return r.f64();
    case FT_I32:
    case FT_I64:
      return r.i64();
    default: // unsigned integers, bools and enum indices
      return r.u64();
  }
}

// --- Encoding, for tests and fixtures -----------------------------------------

// Builds messages as the core would (the inverse of the decoder)
export class WireWriter {
  private parts: number[] = [];

  private u32(v: number): void {
    this.parts.push(v >>> 0);
  }

  private str(s: string): void {
    const b = new TextEncoder().encode(s);
    this.u32(b.length);
    const padded = new Uint8Array((b.length + 3) & ~3);
    padded.set(b);
    const w = new Uint32Array(padded.buffer);
    for (const x of w) this.parts.push(x);
  }

  private f64(v: number): void {
    const w = new Uint32Array(new Float64Array([v]).buffer);
    this.parts.push(w[0], w[1]);
  }

  private u64(v: number): void {
    const big = BigInt.asUintN(64, BigInt(Math.trunc(v)));
    this.parts.push(Number(big & 0xffffffffn), Number(big >> 32n));
  }

  private finish(): Uint8Array {
    const out = new Uint8Array(new Uint32Array(this.parts).buffer);
    this.parts = [];
    return out;
  }

  epoch(epoch: number): Uint8Array {
    this.u32(WIRE_EPOCH);
    this.u32(epoch);
    return this.finish();
  }

  site(s: Omit<SiteInfo, 'fields'> & { fields?: FieldInfo[] }): Uint8Array {
    const fields = s.kind === KIND_TEXT ? [] : (s.fields ?? []);
    this.u32(WIRE_SITE);
    for (const v of [s.id, s.level, s.kind, fields.length, s.line]) this.u32(v);
    for (const v of [s.file, s.cls, s.event, s.tmpl, s.value, s.duration, s.from, s.to])
      this.str(v);
    for (const f of fields) {
      this.u32(f.type);
      this.u32(f.flags | (f.width << 8));
      this.u32(f.names.length);
      this.str(f.name);
      for (const n of f.names) this.str(n);
    }
    const classes = s.classes ?? [s.cls];
    this.u32(classes.length);
    for (const c of classes) this.str(c);
    return this.finish();
  }

  source(s: SourceInfo): Uint8Array {
    this.u32(WIRE_SOURCE);
    this.u32(s.id);
    this.str(s.path);
    this.str(s.cls);
    return this.finish();
  }

  record(
    rec: Omit<WireRecord, 'values'> & { values: (number | string)[] },
    fields: FieldInfo[],
  ): Uint8Array {
    this.u32(WIRE_RECORD);
    for (const v of [rec.site, rec.source, rec.span, rec.parent, rec.level, rec.pc]) this.u32(v);
    this.u64(rec.instr);
    this.f64(rec.time);
    rec.values.forEach((v, i) => {
      const f = fields[i] ?? TEXT_FIELD;
      if (f.type === FT_STR) this.str(String(v));
      else if (f.type === FT_BYTES) {
        const hex = String(v);
        const b = new Uint8Array(hex.length / 2);
        for (let k = 0; k < b.length; k++) b[k] = parseInt(hex.slice(2 * k, 2 * k + 2), 16);
        this.u32(b.length);
        const padded = new Uint8Array((b.length + 3) & ~3);
        padded.set(b);
        for (const x of new Uint32Array(padded.buffer)) this.parts.push(x);
      } else if (f.type === FT_F64) this.f64(Number(v));
      else this.u64(Number(v));
    });
    return this.finish();
  }
}
