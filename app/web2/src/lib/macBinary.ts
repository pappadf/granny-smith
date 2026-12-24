// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// MacBinary II: one host file that carries a Mac file whole -- its data
// fork, its resource fork and its Finder info -- for a download, which can
// hold one fork only.  The Mac file comes as the emulator keeps it on a
// fork-less filesystem: the data fork as a plain file and everything else in
// its AppleDouble "._<name>" sidecar (src/peeler/include/appledouble.h).
// StuffIt Expander, The Unarchiver and the emulator's own archive reader
// (peeler) open the result.

// AppleDouble / AppleSingle entry ids this reads.
const AD_RSRC = 2;
const AD_DATES = 8;
const AD_FINDER = 9;
const AD_MAGICS = [0x00051607, 0x00051600];

// Seconds from the Mac epoch (1904-01-01) to AppleDouble's (2000-01-01).
const MAC_TO_AD_EPOCH = 3029529600;

// What a sidecar holds of a Mac file: its resource fork, its 32 bytes of
// Finder info and its creation / modification dates (Mac epoch seconds).
export interface MacForks {
  rsrc: Uint8Array;
  finder: Uint8Array | null;
  created: number;
  modified: number;
}

function u32(b: Uint8Array, at: number): number {
  return ((b[at] << 24) | (b[at + 1] << 16) | (b[at + 2] << 8) | b[at + 3]) >>> 0;
}

function put32(b: Uint8Array, at: number, v: number): void {
  b[at] = (v >>> 24) & 0xff;
  b[at + 1] = (v >>> 16) & 0xff;
  b[at + 2] = (v >>> 8) & 0xff;
  b[at + 3] = v & 0xff;
}

// The entries of an AppleDouble sidecar (or an AppleSingle file), or null
// when `ad` is neither.  Entries past the end of the buffer are left out.
export function parseAppleDouble(ad: Uint8Array): MacForks | null {
  if (ad.length < 26 || !AD_MAGICS.includes(u32(ad, 0))) return null;
  const n = (ad[24] << 8) | ad[25];
  const out: MacForks = { rsrc: new Uint8Array(0), finder: null, created: 0, modified: 0 };
  for (let i = 0; i < n; i++) {
    const at = 26 + i * 12;
    if (at + 12 > ad.length) break;
    const id = u32(ad, at);
    const off = u32(ad, at + 4);
    const len = u32(ad, at + 8);
    if (off + len > ad.length) continue;
    const bytes = ad.subarray(off, off + len);
    if (id === AD_RSRC) out.rsrc = bytes;
    else if (id === AD_FINDER && len >= 16) out.finder = bytes;
    else if (id === AD_DATES && len >= 8) {
      // Signed seconds from 2000; the Mac's unsigned seconds from 1904.
      out.created = (u32(bytes, 0) + MAC_TO_AD_EPOCH) >>> 0;
      out.modified = (u32(bytes, 4) + MAC_TO_AD_EPOCH) >>> 0;
    }
  }
  return out;
}

// The size of the resource fork a sidecar holds (0 for none or no sidecar).
export function sidecarRsrcSize(ad: Uint8Array | null): number {
  return ad ? (parseAppleDouble(ad)?.rsrc.length ?? 0) : 0;
}

// Mac OS Roman's upper half, 0x80..0xFF, as Unicode.
const MAC_ROMAN_HIGH =
  'ÄÅÇÉÑÖÜáàâäãåçéèêëíìîïñóòôöõúùûü†°¢£§•¶ß®©™´¨≠ÆØ∞±≤≥¥µ∂∑∏π∫ªºΩæø' +
  '¿¡¬√ƒ≈∆«»…\u00A0ÀÃÕŒœ–—“”‘’÷◊ÿŸ⁄€‹›ﬁﬂ‡·‚„‰ÂÊÁËÈÍÎÏÌÓÔ\uF8FFÒÚÛÙıˆ˜¯˘˙˚¸˝˛ˇ';

// `name` in Mac OS Roman, at most 63 bytes ('?' for a character it lacks;
// the host's ':' stands for the Mac's '/').
export function macRomanName(name: string): Uint8Array {
  const out: number[] = [];
  for (const ch of name.replace(/:/g, '/')) {
    if (out.length >= 63) break;
    const c = ch.codePointAt(0) ?? 0x3f;
    if (c < 0x80) out.push(c);
    else {
      const i = MAC_ROMAN_HIGH.indexOf(ch);
      out.push(i >= 0 ? 0x80 + i : 0x3f);
    }
  }
  return new Uint8Array(out.length ? out : [0x3f]);
}

// CRC-16/XMODEM (CCITT polynomial, initial 0): the MacBinary II header CRC.
export function crc16Xmodem(b: Uint8Array): number {
  let crc = 0;
  for (const byte of b) {
    crc ^= byte << 8;
    for (let k = 0; k < 8; k++)
      crc = crc & 0x8000 ? ((crc << 1) ^ 0x1021) & 0xffff : (crc << 1) & 0xffff;
  }
  return crc;
}

// Rounded up to MacBinary's 128-byte blocks.
const pad128 = (n: number) => (n + 127) & ~127;

// One MacBinary II file of the Mac file `name`: `data` its data fork,
// `forks` what its sidecar holds (null: no sidecar, no resource fork).
export function encodeMacBinary(
  name: string,
  data: Uint8Array,
  forks: MacForks | null,
): Uint8Array {
  const rsrc = forks?.rsrc ?? new Uint8Array(0);
  const out = new Uint8Array(128 + pad128(data.length) + pad128(rsrc.length));
  const nm = macRomanName(name);
  out[1] = nm.length;
  out.set(nm, 2);
  const fi = forks?.finder;
  if (fi) {
    out.set(fi.subarray(0, 8), 65); // type, creator
    out[73] = fi[8]; // Finder flags, high byte
    out.set(fi.subarray(10, 16), 75); // location (v, h) and folder
    out[101] = fi[9]; // Finder flags, low byte (MacBinary II)
  }
  put32(out, 83, data.length);
  put32(out, 87, rsrc.length);
  put32(out, 91, forks?.created ?? 0);
  put32(out, 95, forks?.modified ?? 0);
  out[122] = 129; // written by MacBinary II
  out[123] = 129; // read by MacBinary II and later
  const crc = crc16Xmodem(out.subarray(0, 124));
  out[124] = crc >> 8;
  out[125] = crc & 0xff;
  out.set(data, 128);
  out.set(rsrc, 128 + pad128(data.length));
  return out;
}
