// Filesystem-tab operations — the actual I/O behind the OPFS browser:
// copy-out-of-image, move, delete, download, unpack. These are pure async
// functions returning structured results; the view layer owns the tree cache,
// refresh, toasts, and progress (via the optional `onItem` callback). Keeping
// them here makes the operations unit-testable without rendering a component.

import { gsEval, gsErrorText } from './emulator';
import { opfs } from './opfs';
import { safeFileName, sanitizeName } from '@/lib/fileName';
import { isInImageSpace } from '@/lib/diskImage';
import { scratchPath } from '@/lib/opfsPaths';
import { xferReadDisk } from './xfer';
import { saveBlob } from '@/lib/saveBlob';
import { formatSize } from '@/lib/format';
import { encodeMacBinary, parseAppleDouble, sidecarRsrcSize } from '@/lib/macBinary';

// Per-item progress hook (e.g. to drive the status-bar indicator).
export type ProgressFn = (name: string, index: number, total: number) => void;

// Result of a bulk operation, with enough to render a toast.
export interface BulkResult {
  total: number;
  failures: string[]; // basenames that failed
  firstError: string; // reason of the first failure
}

// A source for copy-out: its in-image path and whether it's a directory.
export interface CopySource {
  path: string;
  isDir: boolean;
}

// A name safe for an OPFS / cross-platform destination (lib/fileName.ts).
export const opfsSafeName = safeFileName;

function basename(path: string): string {
  return path.split('/').pop() ?? '';
}

// AppleDouble header sidecar path for an OPFS data-file path: "<dir>/._<name>".
// The sidecar carries the resource fork + Finder Info; the two files are one
// logical Mac file and move/rename/delete together.
export function adSidecarPath(path: string): string {
  const i = path.lastIndexOf('/');
  return i >= 0 ? `${path.slice(0, i + 1)}._${path.slice(i + 1)}` : `._${path}`;
}

// Apply an OPFS op to a file's AppleDouble sidecar if one exists, ignoring the
// common "no sidecar" case. Best-effort: never fails the primary operation.
async function pairSidecar(op: () => Promise<void>): Promise<void> {
  try {
    await op();
  } catch {
    // No sidecar (the overwhelmingly common case), or it could not be moved —
    // not fatal to the data-fork operation that already succeeded.
  }
}

// Copy items OUT of a read-only image into an OPFS folder (recursive for
// directories). Destination names are sanitised for OPFS. Existing entries
// are never overwritten: a collision — with an existing file, or between two
// batch items whose names sanitise identically — fails that item. The
// alternative silently truncates data; in the worst case the destination
// resolves to the very image being read (a file inside X.img named "X.img"
// dropped into the image's own folder) and destroys it.
export async function copyOutOfImage(
  sources: CopySource[],
  dstDir: string,
  onItem?: ProgressFn,
): Promise<BulkResult> {
  const failures: string[] = [];
  let firstError = '';
  const taken = new Set((await opfs.list(dstDir)).map((e) => e.name));
  for (let i = 0; i < sources.length; i++) {
    const src = sources[i].path;
    const name = basename(src);
    onItem?.(name, i, sources.length);
    const safe = opfsSafeName(name);
    const dst = `${dstDir}/${safe}`;
    // Hard guard independent of the listing: a destination that is a path
    // prefix of the source IS the container image — writing it would
    // truncate the image mid-read.
    if (src === dst || src.startsWith(`${dst}/`)) {
      failures.push(name);
      if (!firstError) firstError = `'${safe}' is the image being copied from`;
      continue;
    }
    if (taken.has(safe)) {
      failures.push(name);
      if (!firstError) firstError = `'${safe}' already exists in destination`;
      continue;
    }
    // files.cp preserves forks: a file carrying a resource fork / Finder
    // Info (e.g. an NDIF disk image, whose block map lives in the resource
    // fork) is written as an AppleDouble pair — the data fork under `dst` plus
    // a sibling "._<name>" header — so the copy is lossless and re-mountable.
    const res = await gsEval('files.cp', sources[i].isDir ? [src, dst, true] : [src, dst]);
    if (res !== true) {
      failures.push(name);
      if (!firstError) firstError = gsErrorText(res);
      console.error('copy-out failed:', src, '->', dst, '|', gsErrorText(res));
    } else {
      taken.add(safe);
    }
  }
  return { total: sources.length, failures, firstError };
}

// Move items within OPFS (each into `dstDir`).
export async function moveItems(
  srcPaths: string[],
  dstDir: string,
  onItem?: ProgressFn,
): Promise<BulkResult> {
  const failures: string[] = [];
  let firstError = '';
  for (let i = 0; i < srcPaths.length; i++) {
    const src = srcPaths[i];
    const name = basename(src);
    onItem?.(name, i, srcPaths.length);
    try {
      await opfs.move(src, `${dstDir}/${name}`);
      await pairSidecar(() => opfs.move(adSidecarPath(src), `${dstDir}/._${name}`));
    } catch (err) {
      failures.push(name);
      if (!firstError) firstError = String(err);
      console.error('move failed:', src, '->', `${dstDir}/${name}`, '|', err);
    }
  }
  return { total: srcPaths.length, failures, firstError };
}

// Recursively delete the given paths.  An item inside another one being
// deleted (a folder and a file in it, selected together) goes with that
// folder: it is not deleted again, which, its path being gone by then,
// would fail and report it as not deleted.
export async function deleteItems(paths: string[], onItem?: ProgressFn): Promise<BulkResult> {
  const failures: string[] = [];
  const within = (p: string) => paths.some((q) => q !== p && p.startsWith(`${q}/`));
  for (let i = 0; i < paths.length; i++) {
    const name = basename(paths[i]);
    onItem?.(name, i, paths.length);
    if (within(paths[i])) continue;
    try {
      await opfs.delete(paths[i]);
      await pairSidecar(() => opfs.delete(adSidecarPath(paths[i])));
    } catch {
      failures.push(name);
    }
  }
  return { total: paths.length, failures, firstError: '' };
}

// Save through the shared anchor helper; a save that cannot start is a
// failed download to the callers below.
function saveOrThrow(blob: Blob, filename: string): void {
  if (!saveBlob(blob, filename)) throw new Error(`cannot save ${filename}`);
}

// Download one file. A plain OPFS file is read straight from OPFS; a file
// inside a (read-only) image has its data fork copied out to a file of its
// own in the scratch area first, then read and removed.  The download is
// the data fork alone: `rsrc` is the size of the resource fork it leaves
// out (0 for none), which for an application is all of it.
async function downloadOne(target: string): Promise<{ ok: boolean; rsrc: number }> {
  const name = basename(target) || 'download';
  try {
    if (isInImageSpace(target)) {
      const r = await gsEval('files.path_size', [`${target}/rsrc/_raw`]);
      const rsrc = typeof r === 'number' ? r : 0;
      const scratch = scratchPath(sanitizeName(name) || 'download');
      if ((await gsEval('files.cp', [target, scratch])) !== true) return { ok: false, rsrc };
      try {
        // readFile returns a lazy File backed by the OPFS entry; the browser
        // streams it AFTER the anchor click. Materialise the bytes before
        // deleting the scratch file or the download races its own backing
        // store and fails/truncates.
        const bytes = await (await opfs.readFile(scratch)).arrayBuffer();
        saveOrThrow(new Blob([bytes]), name);
      } finally {
        await opfs.delete(scratch);
        // The copy wrote the forks and Finder info beside it, as AppleDouble.
        await opfs.delete(adSidecarPath(scratch)).catch(() => {});
      }
      return { ok: true, rsrc };
    }
    saveOrThrow(await opfs.readFile(target), name);
    // A Mac file kept in OPFS (copied out of an image, or written to the
    // Shared folder by the Mac) has its resource fork in a "._" sidecar the
    // download leaves out: say so, as for a file inside an image.
    return { ok: true, rsrc: sidecarRsrcSize(await readSidecar(target)) };
  } catch (err) {
    console.error('download failed', err);
    return { ok: false, rsrc: 0 };
  }
}

// The AppleDouble sidecar of the OPFS file at `path`, or null when it has none.
async function readSidecar(path: string): Promise<Uint8Array | null> {
  try {
    return new Uint8Array(await (await opfs.readFile(adSidecarPath(path))).arrayBuffer());
  } catch {
    return null;
  }
}

// Download one Mac file as MacBinary (lib/macBinary.ts): its data fork,
// resource fork and Finder info in one file, "<name>.bin".  A file inside an
// image or archive is copied out to the scratch area first (files.cp writes
// the data fork and an AppleDouble sidecar, as the copy-out does); a file in
// OPFS is read with its sidecar.
export async function downloadMacBinary(target: string): Promise<boolean> {
  const name = basename(target) || 'download';
  let from = target;
  let scratch: string | null = null;
  try {
    if (isInImageSpace(target)) {
      scratch = scratchPath(sanitizeName(name) || 'download');
      if ((await gsEval('files.cp', [target, scratch])) !== true) return false;
      from = scratch;
    }
    const data = new Uint8Array(await (await opfs.readFile(from)).arrayBuffer());
    const sidecar = await readSidecar(from);
    const forks = sidecar ? parseAppleDouble(sidecar) : null;
    saveOrThrow(new Blob([encodeMacBinary(name, data, forks) as BlobPart]), `${name}.bin`);
    return true;
  } catch (err) {
    console.error('MacBinary download failed', err);
    return false;
  } finally {
    if (scratch) {
      await opfs.delete(scratch).catch(() => {});
      await opfs.delete(adSidecarPath(scratch)).catch(() => {});
    }
  }
}

// Without a save picker, a raw download is assembled in memory first; past
// this it is refused rather than risk the tab.
const RAW_DOWNLOAD_IN_MEMORY_MAX = 512 * 1024 * 1024;

// The length of the disk the UDIF at `path` holds, or null when it is none.
async function udifDiskBytes(path: string): Promise<number | null> {
  const info = (await gsEval('files.udif_info', [path])) as { bytes?: number } | null;
  return info && typeof info === 'object' && typeof info.bytes === 'number' ? info.bytes : null;
}

// The length of the disk a raw download reads from `from`.  A machine's copy
// can be longer than the stored image: a disk cut short is whole in the Mac.
async function sourceBytes(from: string): Promise<number> {
  const bytes = await udifDiskBytes(from);
  if (bytes === null) throw new Error('not a UDIF image');
  return bytes;
}

// Download the disk a stored image holds (a .dmg) as a flat raw image.  The
// decoded bytes are read from the core a transfer window at a time
// (files.xfer_read_disk) and written to a file the user picks (the File
// System Access save picker), so neither OPFS nor memory ever holds the raw
// image; a browser without the picker gets an in-memory Blob up to
// RAW_DOWNLOAD_IN_MEMORY_MAX.  `onProgress` hears bytes written of the total.
// `source`: makes the .dmg to read in place of the one at `path` (the disk as
// a machine has it now), once the user has picked a file: the picker opens
// only for a click just made.
export async function downloadRawImage(
  path: string,
  onProgress?: (done: number, total: number) => void,
  source: () => Promise<string> = async () => path,
): Promise<{ ok: boolean; error?: string }> {
  if ((await udifDiskBytes(path)) === null) return { ok: false, error: 'not a UDIF image' };
  const name = (basename(path) || 'disk').replace(/\.dmg$/i, '') + '.img';
  const window = 2 * 1024 * 1024;
  const picker = (
    globalThis as {
      showSaveFilePicker?: (o: unknown) => Promise<{
        createWritable(): Promise<{
          write(d: Uint8Array): Promise<void>;
          close(): Promise<void>;
          abort(): Promise<void>;
        }>;
      }>;
    }
  ).showSaveFilePicker;
  try {
    if (picker) {
      let handle;
      try {
        handle = await picker({ suggestedName: name });
      } catch {
        return { ok: false, error: 'cancelled' };
      }
      const from = await source();
      const total = await sourceBytes(from);
      const out = await handle.createWritable();
      try {
        for (let at = 0; at < total;) {
          const part = await xferReadDisk(from, at, window);
          if (!part.length) throw new Error(`the disk could be read only up to byte ${at}`);
          await out.write(part);
          at += part.length;
          onProgress?.(at, total);
        }
        await out.close();
      } catch (e) {
        await out.abort().catch(() => undefined);
        throw e;
      }
      return { ok: true };
    }
    const from = await source();
    const total = await sourceBytes(from);
    if (total > RAW_DOWNLOAD_IN_MEMORY_MAX)
      return {
        ok: false,
        error: `this browser cannot save a ${formatSize(total)} raw image (no save picker); save the .dmg instead`,
      };
    const parts: Uint8Array[] = [];
    for (let at = 0; at < total;) {
      const part = await xferReadDisk(from, at, window);
      if (!part.length) throw new Error(`the disk could be read only up to byte ${at}`);
      parts.push(part);
      at += part.length;
      onProgress?.(at, total);
    }
    saveOrThrow(new Blob(parts as BlobPart[]), name);
    return { ok: true };
  } catch (err) {
    console.error('raw download failed', err);
    return { ok: false, error: err instanceof Error ? err.message : String(err) };
  }
}

// Download the given files to the host.  `forkless`: the basenames saved
// without the resource fork they have (a Mac file inside an image).
export async function downloadFiles(
  filePaths: string[],
  onItem?: ProgressFn,
): Promise<BulkResult & { forkless: string[] }> {
  const failures: string[] = [];
  const forkless: string[] = [];
  for (let i = 0; i < filePaths.length; i++) {
    onItem?.(basename(filePaths[i]), i, filePaths.length);
    const r = await downloadOne(filePaths[i]);
    if (!r.ok) failures.push(basename(filePaths[i]));
    else if (r.rsrc > 0) forkless.push(basename(filePaths[i]));
  }
  return { total: filePaths.length, failures, firstError: '', forkless };
}

// Extract a peeler-recognised archive into a sibling "<base>_unpacked" folder.
// Returns the base name (for the output dir) and whether it succeeded.
export async function unpackArchive(path: string): Promise<{ ok: boolean; base: string }> {
  const name = basename(path);
  const parentDir = path.replace(/\/[^/]+$/, '');
  const base = name.replace(/\.[^.]+$/, '') || name;
  let ok: boolean;
  try {
    // A disk with no partition map (a floppy, a .moof, a bare volume) lists
    // as one synthetic "partition1": browsing shows its files directly
    // (bus/vfs.ts listDir), and so does the unpacked folder.
    const top = await gsEval('files.list', [path]);
    const lone =
      Array.isArray(top) &&
      top.length === 1 &&
      (top[0] as { kind?: string }).kind === 'directory' &&
      /^partition\d+$/i.test(String((top[0] as { name?: string }).name));
    const from = lone ? `${path}/${(top[0] as { name: string }).name}` : path;
    ok = (await gsEval('files.archive.extract', [from, `${parentDir}/${base}_unpacked`])) === true;
  } catch {
    ok = false;
  }
  return { ok, base };
}
