// E4-08: a Mac file kept on a fork-less filesystem (its data fork plus an
// AppleDouble "._" sidecar) saved as one MacBinary II file with both forks.
import { describe, it, expect } from 'vitest';
import {
  crc16Xmodem,
  encodeMacBinary,
  macRomanName,
  parseAppleDouble,
  sidecarRsrcSize,
} from '@/lib/macBinary';

// An AppleDouble header with a resource fork, Finder info and dates, laid
// out as the core's writer does (entry descriptors, then the entries).
function appleDouble(rsrc: Uint8Array, finder: Uint8Array, dates: [number, number]): Uint8Array {
  const entries: [number, Uint8Array][] = [
    [9, finder],
    [8, new Uint8Array(16)],
    [2, rsrc],
  ];
  const dv = (b: Uint8Array) => new DataView(b.buffer, b.byteOffset, b.byteLength);
  new DataView(entries[1][1].buffer).setInt32(0, dates[0]);
  new DataView(entries[1][1].buffer).setInt32(4, dates[1]);
  let off = 26 + 12 * entries.length;
  const total = off + entries.reduce((n, [, b]) => n + b.length, 0);
  const out = new Uint8Array(total);
  const v = dv(out);
  v.setUint32(0, 0x00051607);
  v.setUint32(4, 0x00020000);
  v.setUint16(24, entries.length);
  entries.forEach(([id, b], i) => {
    v.setUint32(26 + 12 * i, id);
    v.setUint32(30 + 12 * i, off);
    v.setUint32(34 + 12 * i, b.length);
    out.set(b, off);
    off += b.length;
  });
  return out;
}

const finder = new Uint8Array(32);
finder.set(new TextEncoder().encode('APPLBDC2'), 0); // type, creator
finder[8] = 0x21; // Finder flags
finder[9] = 0x00;
const rsrc = new Uint8Array(300).map((_, i) => i & 0xff);

describe('MacBinary from an AppleDouble pair', () => {
  it('reads the resource fork, Finder info and dates of a sidecar', () => {
    const f = parseAppleDouble(appleDouble(rsrc, finder, [0, 86400]));
    expect(f?.rsrc).toEqual(rsrc);
    expect(f?.finder?.subarray(0, 8)).toEqual(finder.subarray(0, 8));
    expect(f?.created).toBe(3029529600); // 2000-01-01 in Mac seconds
    expect(f?.modified).toBe(3029529600 + 86400);
    expect(sidecarRsrcSize(appleDouble(rsrc, finder, [0, 0]))).toBe(300);
    expect(sidecarRsrcSize(new Uint8Array(10))).toBe(0);
    expect(sidecarRsrcSize(null)).toBe(0);
  });

  it('writes a MacBinary II header and both forks in 128-byte blocks', () => {
    const data = new Uint8Array(0); // an application: all in the resource fork
    const forks = parseAppleDouble(appleDouble(rsrc, finder, [0, 0]));
    const mb = encodeMacBinary('Beyond Dark Castle', data, forks);
    expect(mb.length).toBe(128 + 0 + 384);
    expect(mb[0]).toBe(0);
    expect(mb[1]).toBe(18);
    expect(new TextDecoder().decode(mb.subarray(2, 20))).toBe('Beyond Dark Castle');
    expect(new TextDecoder().decode(mb.subarray(65, 73))).toBe('APPLBDC2');
    expect(mb[73]).toBe(0x21);
    expect(new DataView(mb.buffer).getUint32(83)).toBe(0);
    expect(new DataView(mb.buffer).getUint32(87)).toBe(300);
    expect(mb[122]).toBe(129);
    expect(mb[123]).toBe(129);
    expect((mb[124] << 8) | mb[125]).toBe(crc16Xmodem(mb.subarray(0, 124)));
    expect(mb.subarray(128, 128 + 300)).toEqual(rsrc);
  });

  it('computes the XMODEM CRC', () => {
    expect(crc16Xmodem(new TextEncoder().encode('123456789'))).toBe(0x31c3);
  });

  it('spells names in Mac OS Roman, a host colon as the Mac slash', () => {
    expect([...macRomanName('A:UX é')]).toEqual([0x41, 0x2f, 0x55, 0x58, 0x20, 0x8e]);
  });
});
