// Streamed import of disk images: the one way a large hard-disk or CD image
// enters /opfs/images.
//
// The browser charges a file's logical length against the origin's quota, so
// an image stored expanded costs its full size even when most of it is
// zeros, and staging it before storing it costs that twice.  Here the decoded
// bytes of an upload, a URL body, a zip member or a gzip stream go straight
// into the core's UDIF writer through the transfer window (files.udif_open /
// udif_append / udif_finish, bus/xfer.ts): zero runs cost nothing, the rest
// is deflated in 64 KB chunks, and the expanded image never exists -- not in
// OPFS, not in JS memory, not in the wasm heap.  The result is written to a
// <name>.dmg.part of its own in the scratch area (/opfs/upload/.scratch),
// validated as a CD or hard disk through the image layer (which reads UDIF
// in place), then moved into /opfs/images/<category>/<name>.dmg.  Every exit
// removes the .part.
//
// Small files (ROMs, floppies, tiny disks: at most LARGE_IMPORT_BYTES) keep
// the staged-raw flow, through the caller's `onSmall`: a stream of unknown
// length is gathered in memory up to that size, and only goes to the writer
// once it is bigger.  Mac archives (StuffIt, Compact Pro, BinHex, MacBinary)
// and tar files are not unpacked here; they are staged and handed to the
// caller (ImportOutcome.archive), whose extracting flow reads them in place.
//
// A QEMU QCOW2 image, whatever its size, cannot go through the writer as it
// arrives: its cluster tables say where each guest cluster lives, and the
// clusters need not be in disk order.  It is streamed to the scratch area as
// it is (compact already), and the core decodes it from there into the UDIF
// (files.convert), reading the tables and clusters it needs: never the whole
// disk in memory, and the QCOW2 removed once the UDIF is stored.  Nothing
// else keeps a QCOW2 -- the stored image is the UDIF.

import { gsEval, gsEvalWithProgress, gsOk, gsReason, isGsObject } from './emulator';
import { writeToOpfs } from './upload';
import { findStoredCopy, rmPath, uniquePath } from './vfs';
import { xferChunkBytes, xferUdifAppend, xferRead } from './xfer';
import { showNotification } from '@/state/toasts.svelte';
import { routePrintLine } from './logSink';
import { bumpImagesRevision } from '@/state/images.svelte';
import { setActivityCancel, setActivityDetail } from '@/state/activity.svelte';
import { formatSize } from '@/lib/format';
import { sanitizeName } from '@/lib/fileName';
import { scratchPath } from '@/lib/opfsPaths';
import { opfs } from './opfs';
import { storageReason } from '@/lib/storageFull';
import { MEDIA_TYPES, LARGE_IMPORT_BYTES, validateUnstated, type MediaTypeId } from '@/lib/media';
import { findMember } from '@/lib/mediaUrl';
import {
  zipEntries,
  sniffContainer,
  sniffDisk,
  isTarHead,
  decompressor,
  ZipStreamError,
} from '@/lib/zipStream';

export type DiskCategory = Extract<MediaTypeId, 'hd' | 'cdrom'>;

export type ImportSource =
  | { kind: 'blob'; blob: Blob }
  | { kind: 'stream'; stream: ReadableStream<Uint8Array>; total: number | null };

export interface ImportOptions {
  // What the image may be stored as, in the order tried.
  categories: DiskCategory[];
  // The upload did not say what the image is (a drop): it is a CD-ROM only
  // when it holds ISO 9660 (lib/media.ts validateUnstated).
  unstated?: boolean;
  // A zip member to take (forward-only, by name); null/absent: the first
  // member that is a medium.
  member?: string | null;
  // The small-file flow: `path` is the raw file staged in the scratch area,
  // `name` its own name.  Answers the stored path, or null when nothing was
  // kept.  The staged file is removed when it returns, whatever it answered:
  // nothing is used from the scratch area.  Absent: small files are imported
  // as disks too.
  onSmall?: (path: string, name: string) => Promise<string | null>;
  // Given, every medium of a zip is taken, not the first alone: this hears
  // each disk stored from it (small files go to onSmall instead).
  onStored?: (
    name: string,
    placed: { path: string; category: DiskCategory; already?: boolean },
  ) => void;
  // Progress (bytes of the source read; its length when known; bytes stored).
  onProgress?: (read: number, total: number | null, stored: number) => void;
  // The name to store the image under, and to report it as, instead of its
  // own (URL media: the file's name from the URL, or, when it names none,
  // the slot and the time; the source's own name then only hints at a
  // streamed UDIF).
  storeAs?: string;
  // Where the image came from (the URL of URL media), recorded in a UDIF the
  // import writes as gs-origin and reported back by files.udif_info: what a
  // later URL boot looks for to use the stored image instead of downloading
  // it again (bus/urlMedia.ts).
  origin?: string;
  // An archive this pipeline leaves to the caller is handed back staged
  // (ImportOutcome.archive) instead of being removed, so a download is not
  // fetched a second time to be unpacked.
  keepArchive?: boolean;
  // A drop onto a running machine: why it has no drive for a disk of the
  // category the image validated as (bus/media.ts noDriveFor), or null.  A
  // disk refused here is not stored, and the user is told why.
  admit?: (category: DiskCategory, path: string) => Promise<string | null>;
}

export interface ImportOutcome {
  // false: the source is a container this pipeline leaves to the caller (a
  // Mac archive, a tar), and nothing was stored.
  handled: boolean;
  // Where the image went (persisted path, or what onSmall answered); null
  // when nothing was stored (the user has been told why).
  path: string | null;
  category?: DiskCategory;
  // The same disk was stored already: `path` is that copy, nothing new kept.
  already?: boolean;
  // With keepArchive, when handled is false: the archive, staged whole; the
  // caller's to remove.
  archive?: string;
}

// Names a disk image may carry that the stored .dmg replaces.
const RAW_EXT = /\.(img|image|dsk|hda|hfv|iso|toast|cdr|raw|bin|dmg|smi|udif|qcow2|qcow)$/i;

// The name an image is stored under: its own, sanitised, as .dmg
// ("Disk Tools.img" -> "Disk_Tools.dmg").
export function storedDmgName(original: string): string {
  const base = (original.split('/').pop() || 'disk').replace(/\.(gz|zip)$/i, '');
  const stem = sanitizeName(base.replace(RAW_EXT, '')) || 'disk';
  return `${stem}.dmg`;
}

// Junk a bare zip carries besides its media (macOS resource sidecars,
// Finder state, directories).
function isZipJunk(name: string): boolean {
  const base = name.split('/').pop() ?? '';
  return (
    name.endsWith('/') ||
    name.startsWith('__MACOSX/') ||
    base.startsWith('._') ||
    base === '.DS_Store' ||
    base === ''
  );
}

// True when `head` starts with a QCOW2 header ("QFI\xfb", version 2 or 3).
export function isQcow2Head(head: Uint8Array): boolean {
  if (head.length < 8) return false;
  if (head[0] !== 0x51 || head[1] !== 0x46 || head[2] !== 0x49 || head[3] !== 0xfb) return false;
  const version = ((head[4] << 24) | (head[5] << 16) | (head[6] << 8) | head[7]) >>> 0;
  return version === 2 || version === 3;
}

// True when `blob` is a QCOW2 image: a small one goes to importImage too,
// to be converted, rather than being stored as it is.
export async function isQcow2File(blob: Blob): Promise<boolean> {
  if (blob.size < 8) return false;
  return isQcow2Head(new Uint8Array(await blob.slice(0, 8).arrayBuffer()));
}

// True when `blob` is gzip-compressed: a small one goes to importImage too,
// which unpacks it and hands what it holds (a floppy, a ROM) to the staged
// flow.  Staged as it is, it reached the core's archive probe, which sees
// through the gzip into the disk's volume and found "no mountable media".
export async function isGzipFile(blob: Blob): Promise<boolean> {
  if (blob.size < 2) return false;
  return sniffContainer(new Uint8Array(await blob.slice(0, 2).arrayBuffer())) === 'gzip';
}

export class ImportCancelled extends Error {}

// --- Windows of a source ------------------------------------------------------

// A source read as transfer-window-sized pieces (the last one shorter).
export interface WindowReader {
  next(): Promise<Uint8Array | null>;
  cancel(): void;
  read: number; // bytes taken so far
  total: number | null;
}

// A reader that was cancelled throws ImportCancelled from next(): a cancelled
// stream reads as ended, and an end must never be taken for the whole disk.
export function windowsOf(src: ImportSource, size: number): WindowReader {
  if (src.kind === 'blob') {
    const blob = src.blob;
    const w: WindowReader = {
      read: 0,
      total: blob.size,
      async next() {
        if (w.read >= blob.size) return null;
        const end = Math.min(w.read + size, blob.size);
        const part = new Uint8Array(await blob.slice(w.read, end).arrayBuffer());
        w.read = end;
        return part;
      },
      cancel() {},
    };
    return w;
  }
  const reader = src.stream.getReader();
  let carry: Uint8Array | null = null;
  let ended = false;
  let stopped = false;
  const w: WindowReader = {
    read: 0,
    total: src.total,
    async next() {
      if (stopped) throw new ImportCancelled();
      if (ended && !carry) return null;
      const out = new Uint8Array(size);
      let fill = 0;
      while (fill < size) {
        if (!carry) {
          if (ended) break;
          const { done, value } = await reader.read();
          if (done) {
            ended = true;
            break;
          }
          carry = value && value.length ? value : null;
          continue;
        }
        const n = Math.min(size - fill, carry.length);
        out.set(carry.subarray(0, n), fill);
        fill += n;
        carry = n === carry.length ? null : carry.subarray(n);
      }
      if (stopped) throw new ImportCancelled();
      w.read += fill;
      return fill ? out.subarray(0, fill) : null;
    },
    cancel() {
      stopped = true;
      reader.cancel().catch(() => undefined);
    },
  };
  return w;
}

// The first `n` bytes of a source without consuming it: a Blob is sliced, a
// stream is teed.
async function headOf(
  src: ImportSource,
  n: number,
): Promise<{ head: Uint8Array; src: ImportSource }> {
  if (src.kind === 'blob')
    return { head: new Uint8Array(await src.blob.slice(0, n).arrayBuffer()), src };
  // Read up to n bytes, then hand on a stream that replays them first.
  const reader = src.stream.getReader();
  const got: Uint8Array[] = [];
  let have = 0;
  let ended = false;
  while (have < n) {
    const { done, value } = await reader.read();
    if (done) {
      ended = true;
      break;
    }
    if (value?.length) {
      got.push(value);
      have += value.length;
    }
  }
  const head = new Uint8Array(have);
  let at = 0;
  for (const g of got) {
    head.set(g, at);
    at += g.length;
  }
  const replay = new ReadableStream<Uint8Array>({
    start(ctl) {
      if (head.length) ctl.enqueue(head);
      if (ended) ctl.close();
    },
    async pull(ctl) {
      const { done, value } = await reader.read();
      if (done) ctl.close();
      else if (value?.length) ctl.enqueue(value);
    },
    cancel(reason) {
      return reader.cancel(reason);
    },
  });
  return {
    head: head.subarray(0, Math.min(n, head.length)),
    src: { kind: 'stream', stream: replay, total: src.total },
  };
}

// --- Quota -------------------------------------------------------------------

let persistAsked = false;

// Why a file was not stored: as a notice, and in the Terminal, where it stays.
function refuse(msg: string, severity: 'error' | 'warning'): void {
  showNotification(msg, severity);
  routePrintLine(`import: ${msg}`);
}

// Refuse up front when even the compressed source will not fit, and ask once
// that the origin's storage not be evicted under pressure (nothing else in
// the app asks, and an evicted origin loses every image and checkpoint).
async function preflight(name: string, sourceBytes: number | null): Promise<boolean> {
  const storage = typeof navigator !== 'undefined' ? navigator.storage : undefined;
  if (!storage) return true;
  if (!persistAsked && storage.persist) {
    persistAsked = true;
    storage.persist().catch(() => undefined);
  }
  if (!storage.estimate) return true;
  try {
    const est = await storage.estimate();
    const free = est.quota !== undefined ? est.quota - (est.usage ?? 0) : null;
    // The stored image is at most about the decoded size, at least what the
    // source compresses to; the source's own size is the cheap bound.
    if (free !== null && sourceBytes !== null && free < Math.min(sourceBytes, 64 * 1024 * 1024)) {
      refuse(`Not enough browser storage for ${name}: ${formatSize(free)} free`, 'error');
      return false;
    }
    return true;
  } catch {
    /* no estimate: try anyway */
    return true;
  }
}

// --- The pipeline ----------------------------------------------------------------

// Validate the UDIF at `part` as the first of `categories` it is (`unstated`:
// see ImportOptions), and move it into that category's directory.  Removes
// `part` either way.
// " as 'name 2.dmg'" when the image went in under another name than the one
// it was offered as (one of that name is stored already), else "".
export function storedAsSuffix(name: string, path: string): string {
  const stored = path.split('/').pop() ?? '';
  return stored && stored !== storedDmgName(name) ? ` as '${stored}'` : '';
}

// Say what came of a placed import: "<name> stored" (with `sizes`, the
// disk's size and what it was stored in), or "already stored" when the same
// disk was stored before and that copy is the one kept.
function notePlaced(
  shown: string,
  placed: { path: string; already?: boolean },
  sizes?: { bytes_in?: number; stored_bytes?: number },
): void {
  const stored = placed.path.split('/').pop() ?? '';
  if (placed.already) {
    const as = stored && stored !== storedDmgName(shown) ? ` (as '${stored}')` : '';
    showNotification(`${shown} already stored${as}`, 'info');
  } else if (sizes?.bytes_in && sizes.stored_bytes)
    showNotification(
      `${shown}: ${formatSize(sizes.bytes_in)} disk stored in ${formatSize(sizes.stored_bytes)}${storedAsSuffix(shown, placed.path)}`,
      'info',
    );
  else showNotification(`${shown} stored${storedAsSuffix(shown, placed.path)}`, 'info');
}

async function placeUdif(
  part: string,
  name: string,
  categories: DiskCategory[],
  unstated = false,
  admit?: ImportOptions['admit'],
): Promise<{ path: string; category: DiskCategory; already?: boolean } | null> {
  let reject: string | undefined;
  for (const cat of categories) {
    const d = MEDIA_TYPES[cat];
    const v = unstated ? await validateUnstated(cat, part, gsEval) : await d.validate(part, gsEval);
    if (!v.valid) {
      reject ??= v.reject;
      continue;
    }
    const refused = admit ? await admit(cat, part) : null;
    if (refused) {
      await rmPath(part);
      refuse(`'${name}' ${refused}`, 'error');
      return null;
    }
    await gsEval('files.mkdir', [d.persistDir]);
    // The same disk imported again, under whatever name and from wherever,
    // is the one stored already (its decoded content, findStoredCopy); a
    // different one of that name is stored beside it ("name 2.dmg").
    const copy = await findStoredCopy(d.persistDir, part);
    if (copy) {
      await rmPath(part);
      return { path: copy, category: cat, already: true };
    }
    const { path: dest } = await uniquePath(d.persistDir, storedDmgName(name));
    const moved = await gsEval('files.mv', [part, dest]);
    if (!gsOk(moved)) {
      refuse(`Could not store ${name}: ${gsReason(moved)}`, 'error');
      await rmPath(part);
      return null;
    }
    bumpImagesRevision();
    return { path: dest, category: cat };
  }
  await rmPath(part);
  const what = categories.length
    ? categories.map((c) => MEDIA_TYPES[c].label).join(' or ')
    : 'medium of that kind';
  // The reason, when the core has one (a UDIF in a compression it cannot
  // decode), in place of the bare verdict.
  refuse(`'${name}' ${reject ?? `is not a valid ${what}`}`, 'error');
  return null;
}

// What placeUdif came to, as the outcome of an import.
function outcomeOf(
  placed: { path: string; category: DiskCategory; already?: boolean } | null,
): ImportOutcome {
  return {
    handled: true,
    path: placed?.path ?? null,
    category: placed?.category,
    ...(placed?.already ? { already: true } : {}),
  };
}

interface Pump {
  source: WindowReader;
  // Windows already read (a small-path probe's buffer), fed first.
  pending: Uint8Array[];
}

// Write every byte of `pump` into a new UDIF at `part`.  Throws on failure
// (the partial file removed).  The stats files.udif_finish answered.
async function writeUdif(
  part: string,
  name: string,
  pump: Pump,
  opts: ImportOptions,
  cancelled: () => boolean,
): Promise<{ bytes_in: number; stored_bytes: number }> {
  const h = await gsEval('files.udif_open', [part, 64, 1, name, opts.origin ?? '']);
  if (typeof h !== 'number' || h < 0) throw new Error(gsReason(h));
  try {
    for (;;) {
      if (cancelled()) throw new ImportCancelled();
      const win = pump.pending.shift() ?? (await pump.source.next());
      if (!win) break;
      const stored = await xferUdifAppend(h, win);
      opts.onProgress?.(pump.source.read, pump.source.total, stored);
    }
    const st = (await gsEval('files.udif_finish', [h])) as {
      bytes_in?: number;
      stored_bytes?: number;
    } | null;
    if (!st || typeof st !== 'object' || typeof st.stored_bytes !== 'number')
      throw new Error(gsReason(st));
    return { bytes_in: st.bytes_in ?? 0, stored_bytes: st.stored_bytes };
  } catch (e) {
    try {
      await gsEval('files.udif_abort', [h]);
    } catch {
      /* finish already released it */
    }
    await rmPath(part);
    throw e;
  }
}

// Copy `pump` byte-for-byte to `path` (a .dmg that is already compact).
async function writeExact(path: string, pump: Pump, opts: ImportOptions, cancelled: () => boolean) {
  const all = new ReadableStream<Uint8Array>({
    async pull(ctl) {
      if (cancelled()) {
        ctl.error(new ImportCancelled());
        return;
      }
      const win = pump.pending.shift() ?? (await pump.source.next());
      if (!win) ctl.close();
      else {
        ctl.enqueue(win);
        opts.onProgress?.(pump.source.read, pump.source.total, pump.source.read);
      }
    },
  });
  await writeToOpfs(path, all);
}

// A UDIF staged at `part` (stored as uploaded): keep it when the emulator
// reads it in place and it already says where it came from, else rewrite it
// (re-chunked, and recording `origin`).  The path of the UDIF to place.
async function settleUdif(part: string, name: string, origin?: string): Promise<string> {
  const info = (await gsEval('files.udif_info', [part])) as {
    in_place?: boolean;
    origin?: string;
  } | null;
  const inPlace = !!info && typeof info === 'object' && !!info.in_place;
  if (inPlace && (!origin || info?.origin === origin)) return part;
  const rechunked = `${part}.re`;
  if (!inPlace) showNotification(`Re-chunking ${name} so it can be read in place...`, 'info');
  const r = await gsEval('files.convert', [part, rechunked, 64, 1, 'udif', name, origin ?? '']);
  await rmPath(part);
  if (!isGsObject(r)) {
    await rmPath(rechunked);
    throw new Error(`${name}: ${gsReason(r)}`);
  }
  return rechunked;
}

// How much of a file's end is searched for a UDIF's trailer.
const TRAILER_SCAN = 64 * 1024;

// Whether `tail`, a file's bytes from `at` to its end, holds a UDIF's trailer:
// at the end, or before bytes something added, where its property list ends
// (the core's rule, udif_find_trailer).
export function hasUdifTrailer(tail: Uint8Array, at: number): boolean {
  const v = new DataView(tail.buffer, tail.byteOffset, tail.byteLength);
  for (let i = tail.length - 512; i >= 0; i--) {
    if (v.getUint32(i) !== 0x6b6f6c79) continue; // 'koly'
    if (i === tail.length - 512) return true;
    if (v.getUint32(i + 4) !== 4 || v.getUint32(i + 8) !== 512) continue;
    const length = Number(v.getBigUint64(i + 0xe0));
    if (length && Number(v.getBigUint64(i + 0xd8)) + length === at + i) return true;
  }
  return false;
}

// Import one decoded stream (no container left) as a disk image.
async function importDecoded(
  src: ImportSource,
  name: string,
  opts: ImportOptions,
  cancelled: () => boolean,
  onReader: (w: WindowReader) => void,
): Promise<ImportOutcome> {
  const window = await xferChunkBytes();
  const reader = windowsOf(src, window);
  onReader(reader);
  const pump: Pump = { source: reader, pending: [] };
  const base = sanitizeName(name.split('/').pop() || 'disk') || 'disk';

  // The first window says whether this is a QCOW2 image (see the header).
  const first = await reader.next();
  if (first) pump.pending.push(first);
  const isQcow2 = !!first && isQcow2Head(first);

  // A tar, as uploaded or out of a gzip: staged whole, for the caller.
  if (first && isTarHead(first)) {
    if (!opts.keepArchive) return { handled: false, path: null };
    const staged = scratchPath(base);
    try {
      await writeExact(staged, pump, opts, cancelled);
    } catch (e) {
      await rmPath(staged);
      throw e;
    }
    return { handled: false, path: null, archive: staged };
  }

  // Small: everything fits under the threshold.  A known length decides at
  // once; an unknown one is gathered until it is past it.
  const known = reader.total;
  if (opts.onSmall && !isQcow2 && (known === null || known <= LARGE_IMPORT_BYTES)) {
    let gathered = first?.length ?? 0;
    opts.onProgress?.(reader.read, reader.total, 0);
    while (gathered <= LARGE_IMPORT_BYTES) {
      const win = await reader.next();
      if (!win) break;
      pump.pending.push(win);
      gathered += win.length;
      // The download's progress while it is gathered (from the first
      // window on): a small disk's row read "0 B of 10 MB" until it had
      // all arrived.
      opts.onProgress?.(reader.read, reader.total, 0);
    }
    if (gathered <= LARGE_IMPORT_BYTES) {
      const staged = scratchPath(base);
      const bytes = new Uint8Array(gathered);
      let at = 0;
      for (const p of pump.pending) {
        bytes.set(p, at);
        at += p.length;
      }
      try {
        await writeToOpfs(staged, bytes);
        return { handled: true, path: await opts.onSmall(staged, name) };
      } finally {
        await rmPath(staged);
      }
    }
  }

  const shown = opts.storeAs ?? name;
  // A UDIF is stored as it is (or re-chunked): never compressed twice.  A
  // Blob's trailer is read directly; a stream's is known by its name.
  let isUdif = /\.(dmg|smi|udif)$/i.test(name);
  if (src.kind === 'blob' && src.blob.size >= 512) {
    const at = Math.max(0, src.blob.size - TRAILER_SCAN);
    isUdif = hasUdifTrailer(new Uint8Array(await src.blob.slice(at).arrayBuffer()), at);
  }
  const part = scratchPath(`${base}.dmg.part`);
  try {
    if (isQcow2) {
      // Staged as it is, then decoded by the core straight into a UDIF.
      const staged = scratchPath(`${base}.qcow2.part`);
      try {
        await writeExact(staged, pump, opts, cancelled);
        setActivityDetail('converting the QCOW2 image...');
        const r = await gsEvalWithProgress(
          'files.convert',
          [staged, part, 64, 1, 'udif', name, opts.origin ?? ''],
          (done, total) =>
            setActivityDetail(
              `converting the QCOW2 image: ${formatSize(done)}${total ? ` of ${formatSize(total)}` : ''}`,
            ),
        );
        // The reason names the staged copy; the user knows the file by its name.
        if (!isGsObject(r)) throw new Error(asNamed(gsReason(r), staged, name));
      } finally {
        await rmPath(staged);
      }
      const placed = await placeUdif(part, shown, opts.categories, opts.unstated, opts.admit);
      if (placed) notePlaced(shown, placed);
      return outcomeOf(placed);
    }
    if (isUdif) {
      await writeExact(part, pump, opts, cancelled);
      const at = Math.max(0, reader.read - TRAILER_SCAN);
      if (!hasUdifTrailer(await xferRead(part, at, TRAILER_SCAN), at)) {
        // Not a UDIF after all: it is a raw image, now staged whole.  Store
        // it compressed from the staged copy.
        const dmg = `${part}.re`;
        const r = await gsEval('files.convert', [
          part,
          dmg,
          64,
          1,
          'udif',
          name,
          opts.origin ?? '',
        ]);
        await rmPath(part);
        if (!isGsObject(r)) throw new Error(gsReason(r));
        const placed = await placeUdif(dmg, shown, opts.categories, opts.unstated, opts.admit);
        if (placed) notePlaced(shown, placed);
        return outcomeOf(placed);
      }
      const settled = await settleUdif(part, name, opts.origin);
      const placed = await placeUdif(settled, shown, opts.categories, opts.unstated, opts.admit);
      if (placed) notePlaced(shown, placed);
      return outcomeOf(placed);
    }

    const st = await writeUdif(part, name, pump, opts, cancelled);
    const placed = await placeUdif(part, shown, opts.categories, opts.unstated, opts.admit);
    if (placed) notePlaced(shown, placed, st);
    return outcomeOf(placed);
  } finally {
    // Gone already when it was placed; left by a failure or a cancel otherwise.
    await rmPath(part);
    await rmPath(`${part}.re`);
  }
}

// `reason` with the staged copy at `path`, by its path or its name alone,
// called `name`.
function asNamed(reason: string, path: string, name: string): string {
  const file = path.split('/').pop() ?? path;
  return reason.split(path).join(name).split(file).join(name);
}

// A Mac archive (StuffIt, Compact Pro, BinHex, MacBinary): staged as it is
// -- the compressed side -- then one member decoded by the core straight
// into a UDIF (files.archive.import), nothing extracted.  When that member is
// not a disk the archive is left to the caller's extracting flow.
async function importMacArchive(
  src: ImportSource,
  name: string,
  opts: ImportOptions,
): Promise<ImportOutcome> {
  const base = sanitizeName(name.split('/').pop() || 'archive') || 'archive';
  const staged = scratchPath(base);
  const part = scratchPath(`${base}.dmg.part`);
  const body = src.kind === 'blob' ? src.blob : src.stream;
  let handedOver = false;
  // Not imported: the caller's extracting flow takes it, from the staged
  // copy when it asked for one.
  const leave = (): ImportOutcome => {
    if (!opts.keepArchive) return { handled: false, path: null };
    handedOver = true;
    return { handled: false, path: null, archive: staged };
  };
  try {
    await writeToOpfs(staged, body, (n) =>
      opts.onProgress?.(n, src.kind === 'blob' ? src.blob.size : src.total, 0),
    );
    setActivityDetail('decoding the archive...');
    const r = (await gsEval('files.archive.import', [
      staged,
      part,
      opts.member ?? '',
      opts.origin ?? '',
    ])) as {
      member?: string;
      bytes_in?: number;
      stored_bytes?: number;
    } | null;
    if (!r || typeof r !== 'object' || typeof r.member !== 'string') return leave();
    const shown = opts.storeAs ?? (r.member.split('/').pop() || name);
    for (const cat of opts.categories) {
      const v = opts.unstated
        ? await validateUnstated(cat, part, gsEval)
        : await MEDIA_TYPES[cat].validate(part, gsEval);
      if (v.valid) {
        const placed = await placeUdif(part, shown, [cat], opts.unstated, opts.admit);
        if (placed && (placed.already || (r.bytes_in && r.stored_bytes)))
          notePlaced(shown, placed, r);
        return outcomeOf(placed);
      }
    }
    // Not a disk (a floppy, a ROM, an application): the staged flow.
    return leave();
  } finally {
    if (!handedOver) await rmPath(staged);
    await rmPath(part);
  }
}

// Import the gzip `blob` of a file called `name`, unpacked by the core from a
// staged copy.
async function importGzipByCore(
  blob: Blob,
  name: string,
  opts: ImportOptions,
  cancelled: () => boolean,
  onReader: (w: WindowReader) => void,
): Promise<ImportOutcome> {
  const packed = scratchPath('import.gz');
  const unpacked = scratchPath('import.unpacked');
  try {
    await writeToOpfs(packed, blob);
    await unpackGzip(packed, unpacked);
    const whole = await opfs.readFile(unpacked);
    return await importDecoded({ kind: 'blob', blob: whole }, name, opts, cancelled, onReader);
  } finally {
    await rmPath(packed);
    await rmPath(unpacked);
  }
}

// Unpack the stored gzip at `packed` into `dest`, every member of it.
export async function unpackGzip(packed: string, dest: string): Promise<void> {
  const held = await gsEval('files.list', [packed]);
  const inner = Array.isArray(held) ? (held[0] as { name?: unknown } | undefined)?.name : undefined;
  const r =
    typeof inner === 'string' ? await gsEval('files.cp', [`${packed}/${inner}`, dest]) : held;
  if (r !== true) throw new Error(gsReason(r));
}

// Import `src` (named `name`) as a disk image, unpacking a zip or gzip
// container on the way.  See the header.  Never throws: a failure is a toast
// and { handled: true, path: null }.
export async function importImage(
  src: ImportSource,
  name: string,
  opts: ImportOptions,
): Promise<ImportOutcome> {
  let cancel = false;
  const live: { reader: WindowReader | null } = { reader: null };
  let zipCancel: (() => void) | null = null;
  const cancelled = () => cancel;
  setActivityCancel(() => {
    cancel = true;
    live.reader?.cancel();
    zipCancel?.();
  });
  const total = src.kind === 'blob' ? src.blob.size : src.total;
  const report = opts.onProgress;
  opts = {
    ...opts,
    onProgress(read, t, stored) {
      setActivityDetail(
        `${formatSize(read)}${t ? ` of ${formatSize(t)}` : ''} read, ${formatSize(stored)} stored`,
      );
      report?.(read, t, stored);
    },
  };
  try {
    if (!(await preflight(name, total))) return { handled: true, path: null };
    const peeked = await headOf(src, 512);
    src = peeked.src;
    const kind = sniffContainer(peeked.head);
    if (kind === 'mac') return await importMacArchive(src, name, opts);
    if (kind === 'gzip') {
      const inner = name.replace(/\.gz$/i, '');
      const onReader = (w: WindowReader) => (live.reader = w);
      const inflated = (src.kind === 'blob' ? src.blob.stream() : src.stream)
        .pipeThrough(decompressor('gzip'))
        .getReader();
      let refused = false; // the inflate itself failed
      const stream = new ReadableStream<Uint8Array>({
        async pull(ctl) {
          const { done, value } = await inflated.read().catch((e: unknown) => {
            refused = true;
            throw e;
          });
          if (done) ctl.close();
          else ctl.enqueue(value);
        },
        cancel: (why) => inflated.cancel(why),
      });
      try {
        return await importDecoded(
          { kind: 'stream', stream, total: null },
          inner,
          opts,
          cancelled,
          onReader,
        );
      } catch (e) {
        // The browser takes one member with nothing after it.  A file of
        // several, or padded at its end, is unpacked by the core instead,
        // which also finds the damaged ones.
        if (!refused || cancel || src.kind !== 'blob') throw e;
        return await importGzipByCore(src.blob, inner, opts, cancelled, onReader);
      }
    }
    if (kind === 'zip') {
      const body = src.kind === 'blob' ? src.blob.stream() : src.stream;
      let zipRead = 0;
      const entries = zipEntries(body, (n) => (zipRead = n));
      zipCancel = () => entries.return(undefined).catch(() => undefined);
      const member = opts.member ?? null;
      const tried: string[] = [];
      let first: ImportOutcome | null = null; // the first medium stored
      for await (const e of entries) {
        if (cancel) throw new ImportCancelled();
        if (member !== null) {
          if (e.isDir || !findMember([e.name], member)) {
            tried.push(e.name);
            continue;
          }
        } else if (isZipJunk(e.name)) continue;
        if (!e.supported) {
          if (member !== null)
            throw new ZipStreamError(`${e.name}: compression method ${e.method} is not supported`);
          continue;
        }
        const memberOpts: ImportOptions = {
          ...opts,
          keepArchive: true,
          onProgress: (_r, _t, stored) => opts.onProgress?.(zipRead, total, stored),
        };
        const base = e.name.split('/').pop() || e.name;
        let stream = e.open();
        // Beside a medium already stored, a file imported as a disk must
        // show itself to be one, by its name or its first sectors: any bytes would do.
        const asDisk = !opts.onSmall || (e.size !== null && e.size > LARGE_IMPORT_BYTES);
        if (first && asDisk && !RAW_EXT.test(base)) {
          const peek = await headOf({ kind: 'stream', stream, total: e.size }, 32774);
          stream = (peek.src as { stream: ReadableStream<Uint8Array> }).stream;
          if (!sniffDisk(peek.head)) {
            await stream.pipeTo(new WritableStream()); // on to the next member
            continue;
          }
        }
        let out = await importDecoded(
          { kind: 'stream', stream, total: e.size },
          base,
          memberOpts,
          cancelled,
          (w) => (live.reader = w),
        );
        // A tar in the zip: probed like a small file.
        if (out.archive) {
          const staged = out.archive;
          try {
            out = { handled: true, path: (await opts.onSmall?.(staged, base)) ?? null };
          } finally {
            await rmPath(staged);
          }
        }
        // A named member is the answer whatever it came to; for a bare
        // archive, the first member that stored is (one that did not was
        // removed, and the next is tried from the same stream) -- or each of
        // them, for a caller that hears them all.
        if (member !== null || (out.path && !opts.onStored)) return out;
        if (!out.path) continue;
        first ??= out;
        if (out.category) opts.onStored?.(base, { ...out, path: out.path, category: out.category });
      }
      if (first) return first;
      if (member !== null) {
        const shown = tried.slice(0, 5).join(', ');
        refuse(
          `"${member}" is not in ${name}${tried.length ? ` (it has ${shown}${tried.length > 5 ? ', ...' : ''})` : ''}`,
          'error',
        );
      } else refuse(`No mountable media inside ${name}`, 'warning');
      return { handled: true, path: null };
    }
    return await importDecoded(src, name, opts, cancelled, (w) => (live.reader = w));
  } catch (e) {
    live.reader?.cancel();
    if (e instanceof ImportCancelled || cancel) {
      showNotification(`Import of ${name} cancelled`, 'info');
    } else {
      const msg = e instanceof Error ? e.message : String(e);
      refuse(`Could not import ${name}: ${storageReason(msg)}`, 'error');
      console.error('[importImage]', e);
    }
    return { handled: true, path: null };
  } finally {
    setActivityCancel(null);
    setActivityDetail('');
  }
}
