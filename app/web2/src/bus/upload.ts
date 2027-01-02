// Upload pipeline — port of app/web/js/drop.js + upload-pipeline.js
// + media.js. Single entry point: `acceptFiles(files)` (called from the
// drag-and-drop overlay, the Upload-ROM button, and the URL-media path).
//
// Flow:
//   1. A checkpoint dropped on its own short-circuits to load; one in a drop
//      with other files is refused.
//   2. Every other file runs the single-file flow on its own (acceptOne):
//      stage it into the scratch area, /opfs/upload/.scratch/ (see
//      stageUpload), under a name no other upload uses; probe it (ROM?
//      floppy? archive? something else?); move it into the right
//      /opfs/images/<category>/ or refuse it; discard the staging copy,
//      whatever came of it.
//   2a. Except the chips of a Lisa / Macintosh XL boot ROM, dumped as two
//      byte-wide halves: they are staged and told apart first (stageLisaChips),
//      and two of one drop are interleaved and stored as one ROM
//      (storeLisaChips).  A chip that arrives alone is refused, as the half
//      of a ROM it is, not stored as a tiny "hard disk".
//   3. Then, as a single drop would: boot a default machine from a ROM that
//      is the drop's only ROM, and put the first file of each category into
//      an empty drive.  A drop of several files ends with one summary.
//
// STAGING (see stageUpload): the write goes through the emulator's own
// filesystem, on the emulator thread: the page copies each chunk into the
// core's transfer window and files.xfer_write puts it in the file
// (bus/xfer.ts).  The page never touches the filesystem itself: Module.FS
// under WasmFS runs on the page's thread and busy-waits for WasmFS's OPFS
// thread -- jank on Chrome, and a deadlock on Safari, where WebKit serves
// that thread's OPFS requests through the busy page thread.  Nor does it
// write staging with its own navigator.storage: Safari's OPFS rejects
// main-thread createWritable() with "UnknownError", and on Chromium the
// emulator's WasmFS can't see an out-of-band OPFS write, so a follow-up
// files.cp would strand the file in /opfs/upload.  The file is sliced
// and written chunk by chunk, so uploads of any size (including hundreds-of-MB
// CD-ROMs) never buffer the whole file.  This mirrors how move/delete route
// through the worker (files.mv/files.rm).

import {
  gsEval,
  gsErrorText,
  gsOk,
  gsReason,
  isGsObject,
  isModuleReady,
  whenModuleReady,
} from './emulator';
import { loadCheckpoint } from './checkpoint';
import { routePrintLine } from './logSink';
import { modelName } from './profile';
import { xferChunkBytes, xferRead, xferReadAll, xferWrite } from './xfer';
import { reconcileUiWithMachine, prepareFreshMachine, recordRecentBoot } from './boot';
import { showNotification } from '@/state/toasts.svelte';
import { confirmLoadCheckpoint } from '@/state/powerConfirm';
import { machine } from '@/state/machine.svelte';
import { layout, requestConfigRom } from '@/state/layout.svelte';
import { setMounted, clearMounts, bumpImagesRevision } from '@/state/images.svelte';
import { startActivity, endActivity } from '@/state/activity.svelte';
import { sanitizeName } from '@/lib/fileName';
import { interleaveHalves } from '@/lib/mediaUrl';
import { storageReason } from '@/lib/storageFull';
import { fileHasCheckpointSignature, scratchPath, ROMS_DIR, HD_DIR, CD_DIR } from '@/lib/opfsPaths';
import {
  MEDIA_TYPES,
  LARGE_IMPORT_BYTES,
  identifyFile,
  identifyRom,
  hasDiskContainer,
  isWrappedDisk,
  validateUnstated,
  type MediaTypeId,
  type MediaTypeDescriptor,
} from '@/lib/media';
import { machineDevices, mountImage, insertFloppy, noDriveFor } from './media';
import { opfsSafeName, adSidecarPath } from './fsOps';
import { findStoredCopy, pathExists, rmPath, uniquePath, walkFiles } from './vfs';
import {
  importImage,
  isGzipFile,
  isQcow2File,
  storedAsSuffix,
  storedDmgName,
  type DiskCategory,
  type ImportOutcome,
} from './importImage';
import { formatSize } from '@/lib/format';

// The one chunked writer: everything the page puts on the emulator's
// filesystem — an upload's File, a URL download's response body, a dropped
// checkpoint — goes through here, to an OPFS path, a transfer window at a time
// (bus/xfer.ts; see STAGING above).  A stream's small network chunks are
// gathered into full windows first, so a download costs one request per
// window, not per packet.  Nothing buffers the whole file, so any size works.
// `onProgress` hears the bytes taken from the source so far: per network
// chunk for a stream (a download's progress bar), per window otherwise.
// Throws the core's reason when a write fails.
export async function writeToOpfs(
  opfsPath: string,
  source: Blob | ReadableStream<Uint8Array> | Uint8Array,
  onProgress?: (bytesWritten: number) => void,
): Promise<void> {
  const size = await xferChunkBytes();
  let pos = 0;
  let wrote = false;
  const put = async (chunk: Uint8Array) => {
    await xferWrite(opfsPath, pos, chunk);
    pos += chunk.length;
    wrote = true;
  };
  if (source instanceof Uint8Array) {
    for (let at = 0; at < source.length; at += size) {
      await put(source.subarray(at, Math.min(at + size, source.length)));
      onProgress?.(pos);
    }
  } else if (source instanceof Blob) {
    for (let at = 0; at < source.size; at += size) {
      await put(
        new Uint8Array(await source.slice(at, Math.min(at + size, source.size)).arrayBuffer()),
      );
      onProgress?.(pos);
    }
  } else {
    const reader = source.getReader();
    const pending = new Uint8Array(size);
    let fill = 0;
    let seen = 0;
    for (;;) {
      const { done, value } = await reader.read();
      if (done) break;
      seen += value?.length ?? 0;
      onProgress?.(seen);
      for (let at = 0; value && at < value.length;) {
        const n = Math.min(size - fill, value.length - at);
        pending.set(value.subarray(at, at + n), fill);
        fill += n;
        at += n;
        if (fill === size) {
          await put(pending);
          fill = 0;
        }
      }
    }
    if (fill) await put(pending.subarray(0, fill));
  }
  if (!wrote) await put(new Uint8Array(0)); // an empty file still exists
}

// writeToOpfs for a caller with its own words for a failure: true on success.
export async function streamToOpfs(...args: Parameters<typeof writeToOpfs>): Promise<boolean> {
  try {
    await writeToOpfs(...args);
    return true;
  } catch (err) {
    console.error('upload: staging write failed', err);
    return false;
  }
}

// Stage an uploaded file in the scratch area for probing/persisting and return
// the staged path; on failure, throws why (completing "'<name>' …") with
// nothing left behind.  Callers discard it via rmPath() on every exit.
async function stageUpload(file: File): Promise<string> {
  const path = scratchPath(sanitizeName(file.name) || 'image.img');
  try {
    await writeToOpfs(path, file);
    return path;
  } catch (err) {
    console.error('upload: staging write failed', err);
    await rmPath(path); // a partial write
    throw new StageError(notStored(errorText(err), path, file.name));
  }
}

// An upload that could not be staged; its message completes "'<name>' …".
class StageError extends Error {}

function errorText(err: unknown): string {
  return err instanceof Error ? err.message : String(err);
}

// Why a file was not stored, from the core's reason (completes "'<name>' …"):
// the user knows the file by its `name`, not the scratch path it is at.
function notStored(reason: string, path: string, name: string): string {
  return `could not be stored: ${storageReason(reason).split(path).join(name)}`;
}

// Top-level entry. Caller supplies a flat list of File objects.
export interface AcceptFilesOptions {
  // When true (default) and a freshly-uploaded file validates as a ROM,
  // boot a default machine straight away. The Display drag-and-drop
  // path keeps this on so dropping a ROM lands the user in a running
  // emulator. The Welcome "Upload ROM..." button passes false: the user
  // is on the Welcome screen specifically to configure a machine, and
  // auto-booting strands them mid-setup (no VROM, no disks).
  autoBootOnRom?: boolean;
}

// Why a drop onto a running machine is refused a medium (bus/media.ts
// noDriveFor), or null.
type Admit = (category: MediaTypeId, path: string) => Promise<string | null>;

// What one uploaded file came to: stored as `category` at `path`, or not
// stored -- `reason` completes "'<name>' …", and `told` is set when the user
// has already been told why (a streamed import, a failed store say so).
// `already`: the same file was stored before (nothing new was stored).
// Of an archive that held several media, `path` is the first, `member` its
// name in the archive, `more` the others stored, and `refused` those that
// were not, each as a sentence.
export interface StoredMember {
  name: string;
  path: string;
  category: MediaTypeId;
  already?: boolean;
}
export type FileOutcome =
  | {
      stored: true;
      category: MediaTypeId;
      path: string;
      already?: boolean;
      member?: string;
      more?: StoredMember[];
      refused?: string[];
    }
  | { stored: false; reason: string; severity: 'error' | 'warning'; told?: boolean };

// How a drop of several files names what it stored, by category.
const STORED_NOUN: Record<MediaTypeId, [string, string]> = {
  rom: ['ROM', 'ROMs'],
  vrom: ['video ROM', 'video ROMs'],
  prom: ['PCI expansion ROM', 'PCI expansion ROMs'],
  fd: ['floppy', 'floppies'],
  hd: ['hard disk', 'hard disks'],
  cdrom: ['CD-ROM', 'CD-ROMs'],
};

// `media` counted by kind: ["2 floppies", "1 ROM"].
function kindCounts(media: Array<{ category: MediaTypeId }>): string[] {
  const counts = new Map<MediaTypeId, number>();
  for (const { category } of media) counts.set(category, (counts.get(category) ?? 0) + 1);
  return [...counts].map(([c, n]) => `${n} ${STORED_NOUN[c][n === 1 ? 0 : 1]}`);
}

// What came of the media of an archive named `name` that held more than the
// one its own message names: what was stored, and what was not and why.
// Null when there is nothing to add.
function archiveNote(name: string, o: FileOutcome): string | null {
  if (!o.stored || (!o.more?.length && !o.refused?.length)) return null;
  const media = [{ name: o.member ?? o.path.split('/').pop() ?? '', category: o.category }];
  media.push(...(o.more ?? []));
  const names = media.map((m) => m.name).join(', ');
  const kinds = kindCounts(media);
  if (!o.refused?.length)
    return `'${name}' holds ${kinds.length === 1 ? kinds[0] : `${media.length} media (${kinds.join(', ')})`}, all stored: ${names}`;
  return `'${name}': ${media.length} stored (${kinds.join(', ')}): ${names}; not stored: ${o.refused.join('; ')}`;
}

// Say it, and put what was not stored in the terminal too, where it stays.
function tellArchive(name: string, o: FileOutcome): void {
  const note = archiveNote(name, o);
  if (!note || !o.stored) return;
  showNotification(note, o.refused?.length ? 'warning' : 'info');
  for (const r of o.refused ?? []) routePrintLine(`upload: '${name}': ${r}`);
}

// The one message a drop of several files ends with: how many were stored,
// as what, how many were stored already, and each one that was not with its
// reason -- e.g. "3 stored (2 floppies, 1 ROM), 1 already stored,
// 1 rejected: 'notes.txt' doesn't look like …".
export function dropSummary(
  names: string[],
  outcomes: FileOutcome[],
): { msg: string; severity: 'info' | 'warning' | 'error' } {
  const rejected: string[] = [];
  const media: Array<{ category: MediaTypeId; already?: boolean }> = [];
  outcomes.forEach((o, i) => {
    if (o.stored) media.push(o, ...(o.more ?? []));
    else rejected.push(`'${names[i]}' ${o.reason}`);
  });
  const fresh = media.filter((m) => !m.already);
  const stored = fresh.length;
  const already = media.length - stored;
  const kinds = kindCounts(fresh);
  const parts: string[] = [];
  // "0 stored" only when nothing at all was had (a drop of files all refused).
  if (stored || !already)
    parts.push(`${stored} stored${kinds.length ? ` (${kinds.join(', ')})` : ''}`);
  if (already) parts.push(`${already} already stored`);
  let msg = parts.join(', ');
  if (rejected.length) msg += `, ${rejected.length} rejected: ${rejected.join('; ')}`;
  const severity = !rejected.length ? 'info' : stored ? 'warning' : 'error';
  return { msg, severity };
}

// The Display drop and the generic Upload button.  Every file runs the
// single-file flow on its own, and a drop of several ends with one summary
// of what each came to.  A checkpoint is loaded when it is dropped alone,
// and refused in a drop with other files: loading it would replace the
// machine they were meant for.
export async function acceptFiles(
  files: File[],
  opts: AcceptFilesOptions = {},
): Promise<FileOutcome[]> {
  if (!files.length) return [];
  if (!isModuleReady()) {
    showNotification('Emulator still starting; please retry', 'warning');
    return [];
  }
  const single = files.length === 1;
  // A drop onto a running machine stores only what it has a drive for:
  // a disk it can never use is refused, with the reason.
  const live =
    (opts.autoBootOnRom ?? true) && (machine.status === 'running' || machine.status === 'paused');
  const admit: Admit | undefined = live ? noDriveFor : undefined;
  if (single && (await fileHasCheckpointSignature(files[0]))) {
    await loadCheckpointFile(files[0]);
    return [];
  }

  // The Lisa ROM chips first: a pair is one ROM, named after both files.
  const { chips, rest } = await stageLisaChips(files);
  const names: string[] = [];
  const outcomes: FileOutcome[] = [];
  for (const { name, outcome } of await storeLisaChips(chips, !single)) {
    names.push(name);
    outcomes.push(outcome);
  }
  for (const file of rest) {
    startActivity(file.name);
    names.push(file.name);
    try {
      outcomes.push(
        (await fileHasCheckpointSignature(file))
          ? {
              stored: false,
              reason: 'is a checkpoint: load a checkpoint on its own',
              severity: 'error',
            }
          : await acceptOne(file, !single, admit),
      );
    } finally {
      endActivity();
    }
  }

  // An archive of several media: each was stored or refused, and is listed.
  outcomes.forEach((o, i) => tellArchive(names[i], o));
  if (!single) {
    const { msg, severity } = dropSummary(names, outcomes);
    showNotification(msg, severity);
  } else if (!outcomes[0].stored && !outcomes[0].told) {
    showNotification(`'${names[0]}' ${outcomes[0].reason}`, outcomes[0].severity);
  }
  // Each file that was not stored, and why, goes to the terminal too, where
  // it stays.
  outcomes.forEach((o, i) => {
    if (!o.stored && !(single && o.told)) routePrintLine(`upload: '${names[i]}' ${o.reason}`);
  });
  await actOnStored(
    outcomes.flatMap((o) => (o.stored ? [o, ...(o.more ?? [])] : [])),
    opts.autoBootOnRom ?? true,
  );
  return outcomes;
}

// One file of an upload through the single-file flow: a large one streamed
// into a compact disk image, any other staged, probed, stored or refused,
// and discarded.  `quiet` holds the per-file "uploaded" messages back for a
// drop that ends with a summary.
async function acceptOne(file: File, quiet: boolean, admit?: Admit): Promise<FileOutcome> {
  // A large file is a disk image (or an archive holding one): streamed into
  // a compact UDIF, never staged expanded.  A Mac archive or a tar is not
  // unpacked there; it comes back staged, for the staged flow below.  A QCOW2 image of any
  // size is converted there too, and a gzip of any size unpacked.
  let archive: string | undefined;
  if (file.size > LARGE_IMPORT_BYTES || (await isQcow2File(file)) || (await isGzipFile(file))) {
    // What was stored or refused, in order: the file itself, or the media of
    // a zip that holds several.
    const parts: ArchivePart[] = [];
    const out = await importImage({ kind: 'blob', blob: file }, file.name, {
      categories: ['cdrom', 'hd'],
      unstated: true,
      keepArchive: true,
      admit,
      onSmall: async (path, name) => {
        const first = !parts.some((p) => p.outcome.stored);
        const small = await probeStaged(path, name, quiet || !first, admit, !first);
        parts.push({ name, outcome: small });
        return small.stored ? small.path : null;
      },
      onStored: (name, { path, category, already }) =>
        parts.push({
          name,
          outcome: { stored: true, category, path, ...(already ? { already: true } : {}) },
        }),
    });
    if (out.handled) {
      if (parts.length === 1) return parts[0].outcome;
      const all = joinParts(parts);
      if (all) return all;
      if (out.path && out.category)
        return {
          stored: true,
          category: out.category,
          path: out.path,
          ...(out.already ? { already: true } : {}),
        };
      // The import has said why.
      return { stored: false, reason: 'was not stored', severity: 'error', told: true };
    }
    archive = out.archive;
  }
  let staging = archive;
  try {
    staging ??= await stageUpload(file);
    return await probeStaged(staging, file.name, quiet, admit);
  } catch (e) {
    if (e instanceof StageError) return { stored: false, reason: e.message, severity: 'error' };
    throw e;
  } finally {
    if (staging) await rmPath(staging);
  }
}

// What a drop does with what it stored, exactly as single drops would: a ROM
// boots a default machine when it is the drop's only ROM, and the first file
// of each other category goes into an empty drive (a hard disk only into a
// machine without one).  Nothing more is mounted.
async function actOnStored(
  stored: Array<{ category: MediaTypeId; path: string }>,
  autoBootOnRom: boolean,
): Promise<void> {
  const roms = stored.filter((s) => s.category === 'rom');
  // A machine this drop just booted takes its disks, though its run state
  // may not have reached the page yet.
  let booted = false;
  if (autoBootOnRom && roms.length === 1) booted = await maybeBootFromRom(roms[0].path);
  else if (autoBootOnRom && roms.length > 1)
    showNotification(`Not booting: the drop holds ${roms.length} ROMs`, 'info');
  const mounted = new Set<MediaTypeId>();
  for (const s of stored) {
    if (s.category === 'rom' || mounted.has(s.category)) continue;
    mounted.add(s.category);
    if (s.category === 'hd') await connectIfNoHardDisk(s.path, booted);
    else await autoMountIfEmpty(s.path, s.category, booted);
  }
}

// A hard disk dropped on a machine that has none is connected: a Mac waiting
// at the "?" looks for a startup disk again and again, and starts from it.
// One dropped on a machine that has a hard disk is only stored, and the notice says so.
async function connectIfNoHardDisk(path: string, justBooted: boolean): Promise<void> {
  if (!justBooted && machine.status !== 'running' && machine.status !== 'paused') return;
  const name = path.split('/').pop();
  if ((await machineDevices('hd')).some((d) => d.present)) {
    showNotification(
      `'${name}' is stored, not connected: this machine already has a hard disk. ` +
        'To add it, choose Mount in its menu in Images › Hard Disk and restart the Mac, ' +
        'or use it in New Machine',
      'warning',
    );
    return;
  }
  const r = await mountImage('hd', path);
  if (!r.ok) {
    showNotification(`'${name}' is stored, not connected: ${r.reason}`, 'warning');
    return;
  }
  setMounted(path, r.mount);
  showNotification(
    `Connected '${name}' as the hard disk. A Mac waiting at the “?” starts from it; ` +
      'one that has already started shows it after a restart',
    'info',
  );
}

// Several files dropped on one Images section: each is stored as that
// category (acceptFilesAsCategory), a Lisa ROM's two chips as one ROM, and
// only the first stored goes into the machine.  True when any was stored.
export async function acceptFilesIntoCategory(
  files: File[],
  category: MediaTypeId,
): Promise<boolean> {
  let stored = false;
  for (let i = 0; i < files.length;) {
    const pair =
      category === 'rom' &&
      files[i].size === LISA_CHIP_BYTES &&
      files[i + 1]?.size === LISA_CHIP_BYTES;
    const take = files.slice(i, i + (pair ? 2 : 1));
    i += take.length;
    if ((await acceptFilesAsCategory(take, category, { autoMount: !stored })) !== null)
      stored = true;
  }
  return stored;
}

// Category-strict entry — used by the New Machine dialog dropdowns and
// the Images-tab per-category drop targets. Validates the staged file
// AS THIS SPECIFIC category only; rejects (with a toast) anything that
// doesn't match. Single-file flow.  Returns the persisted path, or null
// when nothing was stored.
export async function acceptFilesAsCategory(
  files: File[],
  category: MediaTypeId,
  // autoMount false: only store it (the New Machine dialog selects the image
  // for the machine it builds); true puts it into the running machine (a
  // ROM boots one when none runs).
  opts: { autoMount?: boolean } = {},
): Promise<string | null> {
  const autoMount = opts.autoMount ?? true;
  if (!files.length) return null;
  if (!isModuleReady()) {
    showNotification('Emulator still starting; please retry', 'warning');
    return null;
  }
  const file = files[0];
  // A ROM dumped as two Lisa chips is one file of two: the first file and,
  // when it is a chip, the second as its partner.
  if (category === 'rom' && file.size === LISA_CHIP_BYTES) {
    const { chips } = await stageLisaChips(files.slice(0, 2));
    if (chips[0]?.file === file) {
      const [first] = await storeLisaChips(chips, false);
      if (!first.outcome.stored) {
        showNotification(`'${first.name}' ${first.outcome.reason}`, 'error');
        return null;
      }
      if (autoMount) await maybeBootFromRom(first.outcome.path);
      return first.outcome.path;
    }
    await Promise.all(chips.map((c) => rmPath(c.path)));
  }
  startActivity(file.name);
  let archive: string | undefined; // the archive an import left, staged
  try {
    if (
      (category === 'hd' || category === 'cdrom') &&
      (file.size > LARGE_IMPORT_BYTES || (await isQcow2File(file)))
    ) {
      const out = await importDiskFile(file, category, autoMount);
      if (out.handled) return out.path;
      archive = out.archive;
    }
    // A gzip is unpacked and what it holds stored, as a drop and Load ROM do.
    if (!archive && (await isGzipFile(file))) {
      const out = await importGzipAs(file, category);
      if (out.handled) {
        if (out.path && autoMount) await autoMountIfEmpty(out.path, category);
        return out.path;
      }
      archive = out.archive;
    }
    const staging = archive ?? (await stageUpload(file));
    let stored: PersistOutcome;
    try {
      // An archive (StuffIt, BinHex, zip, tar ...) holding a medium of this
      // kind: that member is stored, as a drop and Load ROM take one out.
      // Its own bytes would pass for a hard disk's, so it is asked first
      // there; for the other kinds a file that is one is no archive.
      const id = await identifyFile(gsEval, staging).catch(() => null);
      const isArchive = !!id?.archive && !isWrappedDisk(id);
      stored =
        isArchive && category === 'hd'
          ? { ok: false, reason: 'holds no hard-disk image' }
          : await persistAs(staging, file.name, category);
      if (!stored.ok && isArchive) {
        const inner = await probeArchive(staging, false, [category], true);
        if (inner?.stored) stored = { ok: true, path: inner.path };
        else if (inner === DAMAGED) stored = { ok: false, reason: DAMAGED.reason };
        if (inner) tellArchive(file.name, inner);
      }
    } finally {
      await rmPath(staging);
    }
    if (!stored.ok) {
      showNotification(`'${file.name}' ${stored.reason}`, 'error');
      return null;
    }
    if (!autoMount) return stored.path;
    if (category === 'rom') await maybeBootFromRom(stored.path);
    else await autoMountIfEmpty(stored.path, category);
    return stored.path;
  } catch (e) {
    if (!(e instanceof StageError)) throw e;
    showNotification(`'${file.name}' ${e.message}`, 'error');
    return null;
  } finally {
    endActivity();
  }
}

// Raw entry — used by the Filesystem-tab external file drop. NO
// validation, NO category routing; just writes the file at the given
// OPFS directory. The Filesystem view exists precisely so the user can
// poke at OPFS freely, including putting random files anywhere.
export async function acceptFilesRaw(files: File[], targetDir: string): Promise<void> {
  if (!files.length) return;
  if (!isModuleReady()) {
    showNotification('Emulator still starting; please retry', 'warning');
    return;
  }
  // The hard-disk and CD stores are the emulator's: what lands there is an
  // image it stores compactly, as an upload of that kind is.  Anywhere else
  // the user gets exactly the file they dropped.
  const dir = targetDir.replace(/\/+$/, '');
  const category: DiskCategory | null = dir === HD_DIR ? 'hd' : dir === CD_DIR ? 'cdrom' : null;
  for (const file of files) {
    if (category && (file.size > LARGE_IMPORT_BYTES || (await isQcow2File(file)))) {
      startActivity(file.name, 'Importing');
      try {
        const out = await importDiskFile(file, category);
        if (out.handled) continue;
        // An archive: the user gets the file as it is.
        if (out.archive) await rmPath(out.archive);
      } finally {
        endActivity();
      }
    }
    // Only what OPFS cannot hold is replaced (a ':' or '/'); spaces and
    // accented letters are kept.  A name that is taken gets a number: what
    // is stored is never replaced.  A changed name is said.
    const { path: finalPath } = await uniquePath(dir, opfsSafeName(file.name));
    const safe = finalPath.slice(dir.length + 1);
    startActivity(file.name);
    try {
      // Write straight to the chosen folder on the worker (Safari-safe, coherent
      // with its WasmFS). No staging/copy — targetDir may itself be /opfs/upload.
      await writeToOpfs(finalPath, file);
      const as = safe === file.name ? '' : ` as '${safe}'`;
      showNotification(`'${file.name}' saved to ${targetDir}${as}`, 'info');
    } catch (e) {
      showNotification(`'${file.name}' ${notStored(errorText(e), finalPath, file.name)}`, 'error');
    } finally {
      endActivity();
    }
  }
}

// A large file dropped or picked as `category`: streamed into a compact
// UDIF.  Its path null: nothing was stored (the user has been told); not
// handled: it is an archive the staged flow unpacks.
async function importDiskFile(
  file: File,
  category: DiskCategory,
  autoMount = true,
): Promise<ImportOutcome> {
  const out = await importImage({ kind: 'blob', blob: file }, file.name, {
    categories: [category],
    // Every disk of a zip that holds several: each says so as it is stored.
    onStored: () => undefined,
    keepArchive: true,
  });
  if (out.path && autoMount) await autoMountIfEmpty(out.path, category);
  return out;
}

// A gzip added to a section as `category`: unpacked on the way, and what it
// holds stored as that category (a hard disk or CD over LARGE_IMPORT_BYTES
// straight into a UDIF, anything smaller staged and validated).  The outcome
// as importDiskFile's.
async function importGzipAs(file: File, category: MediaTypeId): Promise<ImportOutcome> {
  let small: PersistOutcome | null = null;
  const out = await importImage({ kind: 'blob', blob: file }, file.name, {
    categories: category === 'hd' || category === 'cdrom' ? [category] : [],
    onSmall: async (path, name) => {
      small = await persistAs(path, name, category);
      return small.ok ? small.path : null;
    },
    keepArchive: true,
  });
  const s = small as PersistOutcome | null;
  if (s && !s.ok) showNotification(`'${file.name}' ${s.reason}`, 'error');
  return out;
}

// After a floppy / CD image lands in /opfs/images/{fd,cd}/, try to
// auto-insert it into an empty drive. Mirrors the physical metaphor of
// dropping a disk into a Mac — if a slot is free, the disk goes in.
// ROM uses maybeBootFromRom instead (full cold boot), a hard disk dropped on
// the display connectIfNoHardDisk; one added to its Images section stays on
// disk until mounted there, as a video ROM does. Toast on the
// outcome either way.
async function autoMountIfEmpty(
  persistedPath: string,
  category: MediaTypeId,
  justBooted = false,
): Promise<void> {
  // With no machine running, the image is stored and that is all (after a
  // Shut down the core has no machine, and no drive to insert it into).
  if (!justBooted && machine.status !== 'running' && machine.status !== 'paused') return;
  if (category === 'fd') {
    // The first empty drive of the ones the machine has (bus/media.ts).
    const r = await insertFloppy(persistedPath, null);
    if (r.ok) {
      setMounted(persistedPath, r.mount);
      showNotification(`Inserted into floppy drive ${r.mount.drive + 1}`, 'info');
    } else {
      showNotification(`Image saved but not inserted: ${r.reason}`, 'warning');
    }
    return;
  }
  if (category === 'cdrom') {
    // Into the running machine's first empty CD-ROM drive; refused on a
    // machine with none or with every drive full.
    const r = await mountImage('cd', persistedPath);
    if (r.ok) {
      setMounted(persistedPath, r.mount);
      showNotification('Inserted into CD-ROM drive', 'info');
    } else {
      showNotification(`Image saved but not mounted: ${r.reason}`, 'warning');
    }
  }
}

// Pull the active DataTransfer and feed it into acceptFiles. Used by
// DropOverlay's drop handler.
export async function processDataTransfer(dt: DataTransfer): Promise<void> {
  const files: File[] = [];
  if (dt.items?.length) {
    for (const item of dt.items) {
      if (item.kind !== 'file') continue;
      const f = item.getAsFile();
      if (f) files.push(f);
    }
  } else if (dt.files?.length) {
    for (const f of dt.files) files.push(f);
  }
  // On the New Machine form a dropped ROM is stored and selected there, not
  // booted at once with the form thrown away; dropped on Home it
  // still boots its machine.
  const onForm =
    layout.welcomeSlide === 'configuration' &&
    (machine.status === 'no-machine' || machine.status === 'stopped');
  const outcomes = await acceptFiles(files, onForm ? { autoBootOnRom: false } : {});
  const rom = outcomes.find((o) => o.stored && o.category === 'rom');
  if (onForm && rom?.stored) requestConfigRom(rom.path);
}

// Probe order.  The strict signature/size matchers come first; `hd` is the
// permissive fallback (it accepts anything that opens and isn't floppy-sized,
// so it would happily classify a 32 KB VROM — or a .zip — as a tiny "hard
// disk"), so it runs last, after archives have had their turn.
//   rom    — machine.rom.identify: content id against the core's ROM table
//   vrom   — catalog.vroms.identify: Format-Block CRC against the catalog
//   prom   — $55AA + a reachable PCIR + Open Firmware code type
//   fd     — exact floppy sizes (400/800/1440 KB ± DC42 header)
//   cdrom  — ISO 9660 inside the file (validateUnstated: a bare HFS or
//            partitioned image is a hard disk; only the CD-ROM section's own
//            Add takes one as a disc)
//   hd     — permissive fallback
//
// vrom and prom cannot claim each other's files even though both are
// commonly 32 KB: a vROM is identified by a NuBus Format-Block CRC in
// its trailing bytes, a PROM by a PCI Data Structure near its head, so
// whichever runs first the other still fails. They sit adjacent anyway.
const STRICT_ORDER: MediaTypeId[] = ['rom', 'vrom', 'prom', 'fd', 'cdrom'];
const ALL_ORDER: MediaTypeId[] = [...STRICT_ORDER, 'hd'];

// Try `order`'s media types on the file at `path` (named `name` for the
// store and the messages) and persist it as the first that validates.
// Null when none of them matched.
async function probeAs(
  path: string,
  name: string,
  order: MediaTypeId[],
  // stated: validated as the kind strictly (MEDIA_TYPES[id].validate), as a
  // section's own Add does, not as an upload of no stated kind.
  // evident: the permissive hd probe takes only what shows itself a disk.
  opts: {
    quiet: boolean;
    inArchive?: boolean;
    stated?: boolean;
    admit?: Admit;
    evident?: boolean;
  },
): Promise<FileOutcome | null> {
  for (const id of order) {
    // Half a Lisa ROM is never a disk, though the permissive hd probe would
    // take it (a chip inside an archive: a drop's own chips are paired first).
    if (id === 'hd') {
      const chip = await lisaChipOf(path);
      if (chip) return { stored: false, reason: loneChipReason(chip), severity: 'error' };
    }
    const descriptor = MEDIA_TYPES[id];
    const result = opts.stated
      ? await descriptor.validate(path, gsEval)
      : await validateUnstated(id, path, gsEval);
    // This IS that kind of file, refused: say why and stop, rather than
    // letting the permissive hd probe store it as a disk image.
    if (result.reject) return { stored: false, reason: result.reject, severity: 'error' };
    if (!result.valid) continue;
    if (id === 'hd' && opts.evident && !(await looksLikeDisk(path, name))) continue;
    // A drop onto a running machine with no drive for it: not stored.
    const refused = opts.admit ? await opts.admit(id, path) : null;
    if (refused) return { stored: false, reason: refused, severity: 'error' };
    const persisted = await persist(path, name, descriptor, result.info, opts);
    if (!persisted.ok) return { stored: false, reason: persisted.reason, severity: 'error' };
    return {
      stored: true,
      category: id,
      path: persisted.path,
      ...(persisted.already ? { already: true } : {}),
    };
  }
  return null;
}

// The names disk images go by, for one whose content shows nothing (a blank
// disk).
const DISK_NAME = /\.(img|image|dsk|hda|hfv|iso|toast|cdr|dmg|smi)$/i;

// Whether the file at `path`, which a hard-disk drive would take, shows itself
// to be a disk -- by a volume or partition map, a disk container, a ProFile's
// layout or its name -- and is not just any file of a disk's size.  Among
// several members of an archive the permissive hd probe needs more than size.
async function looksLikeDisk(path: string, name: string): Promise<boolean> {
  if (DISK_NAME.test(name)) return true;
  const id = await identifyFile(gsEval, path).catch(() => null);
  if (!id) return false;
  return (
    id.volumes.length > 0 ||
    id.fits.includes('cd') ||
    id.fits.includes('profile') ||
    hasDiskContainer(id)
  );
}

// What one medium of an archive (or file of a zip) came to, under its name.
interface ArchivePart {
  name: string;
  outcome: FileOutcome;
}

// The media of one archive as one outcome: the first stored, with the others
// and the refusals beside it; when none was stored, the first refusal, which
// names its member.  Files that are simply no medium are left out.  Null when
// that leaves nothing.
function joinParts(parts: ArchivePart[]): FileOutcome | null {
  const stored: StoredMember[] = [];
  const refused: string[] = [];
  let refusal: FileOutcome | null = null;
  for (const { name, outcome: o } of parts) {
    if (o.stored) {
      const { category, path, already } = o;
      stored.push({ name: o.member ?? name, category, path, ...(already ? { already } : {}) });
      stored.push(...(o.more ?? []));
      refused.push(...(o.refused ?? []));
    } else if (o.severity === 'error') {
      refused.push(`'${name}' ${o.reason}`);
      refusal ??= { ...o, reason: `holds '${name}', which ${o.reason}` };
    }
  }
  if (!stored.length) return refusal;
  const [{ name: member, ...first }, ...more] = stored;
  return {
    stored: true,
    ...first,
    member,
    ...(more.length ? { more } : {}),
    ...(refused.length ? { refused } : {}),
  };
}

// Probe a staged upload to figure out what kind of media it is, and store
// it as that.  The staged file is the caller's to discard.  `evident`: see
// probeAs.
async function probeStaged(
  path: string,
  name: string,
  quiet: boolean,
  admit?: Admit,
  evident = false,
): Promise<FileOutcome> {
  // The strict types first: a ROM dump named .bin is a ROM, not MacBinary.
  const strict = await probeAs(path, name, STRICT_ORDER, { quiet, admit });
  if (strict) return strict;

  // Then archives, before the permissive hd probe can claim them.  Whether a
  // file is one -- zip, StuffIt, Compact Pro, BinHex, MacBinary, gzip -- is
  // the core's format registry's call, from its content, not its name.  The
  // archive is a VFS namespace, so its members are probed where they are
  // and only the media among them are copied out: nothing else is unpacked.  A disk image in a single-file wrapper (a MacBinary NDIF) is
  // no archive of media but the disk itself, which the core reads through
  // the wrapper: it is stored as it is, as a hard disk, as the hard-disk
  // section's Load image stores it.  Searching its volume for media
  // inside found none, and took minutes on a large disk.
  const id = await identifyFile(gsEval, path).catch(() => null);
  if (id?.archive && !isWrappedDisk(id))
    return (
      (await probeArchive(path, quiet, ALL_ORDER, false, admit)) ?? {
        stored: false,
        reason: 'has no mountable media inside',
        severity: 'warning',
      }
    );

  return (
    (await probeAs(path, name, ['hd'], { quiet, admit, evident })) ?? {
      stored: false,
      reason: "doesn't look like a ROM, floppy, HD, CD, or archive",
      severity: 'warning',
    }
  );
}

// Probe the members of the archive staged at `stagingPath` through its VFS
// path: every file, in listing order, as the kinds of `order`, each medium
// stored (`stated`: as that kind strictly, for a section's own Add).  A file
// that only might be a disk by its size (looksLikeDisk) is taken when nothing
// else in the archive is a medium: the first such.  Dot files (AppleDouble
// "._" sidecars, which some zips carry) are never media.  Null when no member
// is a medium; an archive that cannot be read is refused as damaged.  An
// archive in it is copied out and searched too, when nothing beside it is a
// medium, one level deep (`nested`).
async function probeArchive(
  stagingPath: string,
  quiet: boolean,
  order: MediaTypeId[] = ALL_ORDER,
  stated = false,
  admit?: Admit,
  nested = false,
): Promise<FileOutcome | null> {
  let members: string[];
  try {
    members = await walkFiles(stagingPath);
  } catch (e) {
    // An unreadable or oversized listing is said, not taken for an empty one.
    const msg = errorText(e);
    // The archive itself, recognised by its head, does not open.
    if (/not a directory/i.test(msg)) return DAMAGED;
    console.error('upload: archive listing failed', e);
    const why = msg.split(': ').pop() ?? msg;
    return { stored: false, reason: `could not be read (${why})`, severity: 'error' };
  }
  const parts: ArchivePart[] = [];
  for (const evident of [true, false]) {
    for (const inner of members) {
      const base = inner.split('/').pop() ?? '';
      if (!base || base.startsWith('.')) continue;
      // The first one stored says so itself; the caller lists the others.
      // Stored under its member name, made safe for OPFS (an HFS-derived
      // name can carry ':').
      const first = !parts.some((p) => p.outcome.stored);
      if (!evident && (await isArchiveOfFiles(inner))) {
        const within = nested ? null : await probeMemberArchive(inner, quiet, order, stated, admit);
        if (within) parts.push({ name: base, outcome: within });
        if (within?.stored) break;
        // One that did not come out whole is refused as any damaged file is
        if (within !== undefined) continue;
      }
      const outcome = await probeAs(inner, opfsSafeName(base), order, {
        quiet: quiet || !first,
        inArchive: true,
        stated,
        admit,
        evident,
      });
      if (outcome) parts.push({ name: base, outcome });
      if (outcome && !evident) break;
    }
    if (parts.length) break;
  }
  // Nothing found: because a member cannot be read, in a damaged archive?
  if (!parts.length) for (const inner of members) if (!(await memberReads(inner))) return DAMAGED;
  return joinParts(parts);
}

// Whether the file at `path` is an archive of files, not a disk in a wrapper.
async function isArchiveOfFiles(path: string): Promise<boolean> {
  const id = await identifyFile(gsEval, path).catch(() => null);
  return !!id?.archive && !isWrappedDisk(id);
}

// An archive inside an archive: copied out, and searched as probeArchive
// does.  Undefined when it could not be copied.
async function probeMemberArchive(
  inner: string,
  quiet: boolean,
  order: MediaTypeId[],
  stated: boolean,
  admit?: Admit,
): Promise<FileOutcome | null | undefined> {
  const staged = scratchPath(opfsSafeName(inner.split('/').pop() ?? '') || 'archive');
  try {
    if ((await gsEval('files.cp', [inner, staged])) !== true) return undefined;
    return await probeArchive(staged, quiet, order, stated, admit, true);
  } finally {
    await rmPath(staged);
  }
}

// Whether an archive's member decodes to its end: reading its last byte makes
// the core decode all before it, and check it.
async function memberReads(path: string): Promise<boolean> {
  const size = await gsEval('files.path_size', [path]);
  if (typeof size !== 'number') return false;
  return xferRead(path, Math.max(0, size - 1), 1).then(
    () => true,
    () => false,
  );
}

const DAMAGED: FileOutcome = {
  stored: false,
  reason: 'is incomplete or damaged: download or copy it again',
  severity: 'error',
};

// The archive format of the file at `path` ("zip", "sit", "cpt", "hqx",
// "bin", "gz"), or '' when it is none -- decided by the core from the file's
// content (a bounded read of its head and tail), whatever it is called
// (files.identify).
export async function stagedArchiveFormat(path: string): Promise<string> {
  try {
    return (await identifyFile(gsEval, path))?.archive ?? '';
  } catch {
    return '';
  }
}

async function persist(
  sourcePath: string,
  originalName: string,
  descriptor: MediaTypeDescriptor,
  info:
    { persistDir?: string; checksum?: string; cardId?: string; [k: string]: unknown } | undefined,
  // inArchive: the source is a member of a (read-only) archive: copy it
  // out, and leave the archive for the caller to discard.  quiet: no
  // per-file message (a drop of several files ends with a summary).
  opts: { inArchive?: boolean; quiet?: boolean } = {},
): Promise<PersistOutcome> {
  const { inArchive = false, quiet = false } = opts;
  // A hard disk or CD of more than LARGE_IMPORT_BYTES is stored compressed,
  // as a UDIF, however it arrived (docs/user/disks-and-images.md §2.1): a
  // member of an archive, a gzip or MacBinary file added to a section, a
  // file under the size the streamed import takes.  One rule for every way
  // in, not the size of the file as uploaded.
  const compact = await compactTarget(sourcePath, descriptor.id);
  if (compact) {
    return persistCompact(sourcePath, originalName, descriptor, opts);
  }
  const finalName = descriptor.nameFn ? descriptor.nameFn(originalName, info) : originalName;
  const targetDir = info?.persistDir ?? descriptor.persistDir;
  // files.cp does not create parent directories, and the category dirs are
  // made once at startup — so a store added after a user's OPFS was first
  // laid down has nowhere to copy to, and every upload of that kind fails
  // with a bare "Failed to save". Create it here; it is a no-op when the
  // directory already exists.
  //
  // Through files.mkdir, NOT the main-thread opfs.mkdirP: the copy below runs
  // on the worker, and a main-thread OPFS mutation is not reliably visible
  // to the worker's WasmFS (the same asymmetry that forces staging onto the
  // worker — see stageUpload), so it is created on the side that copies.
  await gsEval('files.mkdir', [targetDir]);
  // The same file stored already, under whatever name, is the one kept (a
  // content-named ROM uploaded again, a floppy loaded under another name):
  // nothing new is stored.  A different one of that name keeps its place and
  // this one is stored beside it ("name 2.ext"), so two media of one name --
  // two floppies of a URL, two uploads -- never overwrite each other.
  const copy = await findStoredCopy(targetDir, sourcePath);
  const same = copy !== null;
  const finalPath = copy ?? (await uniquePath(targetDir, finalName)).path;
  // The same file stored already is left as it is: copying over it failed
  // ("could not be stored") when a drive had it open.  Anything else is
  // moved, not copied, so storing never holds the file twice.
  if (!same) {
    // files.mv answers nothing on success, files.cp true: gsOk covers both
    const r = await gsEval(inArchive ? 'files.cp' : 'files.mv', [sourcePath, finalPath]);
    if (!gsOk(r)) {
      await rmPath(finalPath); // a partial copy
      return { ok: false, reason: notStored(gsReason(r), sourcePath, originalName) };
    }
    // A member copied out of a Mac archive brings its resource fork and
    // Finder info along as an AppleDouble "._" sidecar (files.cp).  Only a
    // disk image can need one (an NDIF's block map is in its resource fork);
    // beside a ROM or a floppy it is no medium, and is not kept.
    const sidecar = adSidecarPath(finalPath);
    if (
      inArchive &&
      descriptor.id !== 'hd' &&
      descriptor.id !== 'cdrom' &&
      (await pathExists(sidecar))
    )
      await rmPath(sidecar);
  }
  if (!inArchive) await rmPath(sourcePath);
  // Offer a freshly stored vROM to the core's content-addressed registry.
  // The startup enumeration ran once at page load, so without this an
  // "(auto)" boot after a mid-session upload would not see the file until
  // the next reload.
  if (descriptor.id === 'vrom') {
    await gsEval('catalog.vroms.offer', [finalPath]);
  }
  // Same for a PCI expansion ROM, through its own registry.
  if (descriptor.id === 'prom') {
    await gsEval('catalog.proms.offer', [finalPath]);
  }
  // Notify inventory watchers (e.g. WelcomeConfigSlide's dropdown
  // refresh effect) that the OPFS image catalog has changed.
  bumpImagesRevision();
  // When the file was recognised as a vROM, surface the card it provides in
  // the toast — it tells the user we actually identified the file, not just
  // "it landed in OPFS". The card's human display name is shown later in the
  // config dialog (sourced from catalog.profile), so we don't duplicate that
  // knowledge here; the id is the identification signal.
  // Said as what it is, not by the card's internal id.
  const cardId = info?.cardId as string | undefined;
  const cardFor = descriptor.id === 'prom' ? 'a PCI card ROM' : 'a video card ROM';
  const shown = cardId ? `${originalName} (${cardFor})` : originalName;
  // The same file stored before is not news: it is said so.  Stored beside
  // another file of its name ("name 2.ext"): say the name it has now, which
  // is the one the lists show.
  const storedName = finalPath.split('/').pop() ?? finalName;
  const renamed = storedName !== finalName ? ` as '${storedName}'` : '';
  if (!quiet)
    showNotification(
      `${shown} ${same ? `already stored${renamed && ` (${renamed.trim()})`}` : 'added' + renamed}`,
      'info',
    );
  return { ok: true, path: finalPath, already: same };
}

// Whether the disk at `path`, stored as `id`, is one to store compressed:
// a hard disk or CD whose decoded disk is over LARGE_IMPORT_BYTES and that
// is not a UDIF already.
async function compactTarget(path: string, id: MediaTypeId): Promise<boolean> {
  if (id !== 'hd' && id !== 'cdrom') return false;
  const ident = await identifyFile(gsEval, path).catch(() => null);
  if (!ident?.opens || ident.size <= LARGE_IMPORT_BYTES) return false;
  return !ident.encoding.split('+').includes('udif');
}

// Store the disk at `sourcePath` as a UDIF in the category's directory
// (files.convert reads it through any wrapper or archive it is in), under
// the image's own name as .dmg.  The source is removed unless it is an
// archive member.
async function persistCompact(
  sourcePath: string,
  originalName: string,
  descriptor: MediaTypeDescriptor,
  opts: { inArchive?: boolean; quiet?: boolean },
): Promise<PersistOutcome> {
  const { inArchive = false, quiet = false } = opts;
  const dir = descriptor.persistDir;
  await gsEval('files.mkdir', [dir]);
  const part = scratchPath(`${sanitizeName(originalName) || 'disk'}.dmg.part`);
  try {
    const st = await gsEval('files.convert', [sourcePath, part]);
    if (!isGsObject(st))
      return { ok: false, reason: notStored(gsReason(st), sourcePath, originalName) };
    // The same disk stored already (its decoded content) is the one kept.
    const copy = await findStoredCopy(dir, part);
    const same = copy !== null;
    const dest = copy ?? (await uniquePath(dir, storedDmgName(originalName))).path;
    const moved = same ? true : await gsEval('files.mv', [part, dest]);
    if (!gsOk(moved)) return { ok: false, reason: notStored(gsReason(moved), part, originalName) };
    if (!inArchive) await rmPath(sourcePath);
    bumpImagesRevision();
    const { bytes_in: bytesIn, stored_bytes: storedBytes } = st as {
      bytes_in?: number;
      stored_bytes?: number;
    };
    if (!quiet)
      showNotification(
        same
          ? `${originalName} already stored`
          : `${originalName}: ${formatSize(bytesIn ?? 0)} disk stored in ${formatSize(storedBytes ?? 0)}${storedAsSuffix(originalName, dest)}`,
        'info',
      );
    return { ok: true, path: dest, already: same };
  } finally {
    await rmPath(part);
  }
}

// What storing a file as one category came to: where it was stored, or why
// it was not (completing "'<name>' …" in a message).
// `already`: the same file was stored before.
export type PersistOutcome =
  { ok: true; path: string; already?: boolean } | { ok: false; reason: string };

// Persist a file that is already on the worker's filesystem (in the scratch
// area) as `category`: validate it as that category, then move it into
// /opfs/images/<category>/ exactly as an upload of that kind is stored.  A
// file that is not valid as `category` is refused with the validator's
// reason, and is the caller's to discard, as one that could not be moved is.
// Category-strict uploads and URL media both store through here, so a
// download is accepted or rejected exactly as the same file dropped on its
// category is.
export async function persistAs(
  sourcePath: string,
  originalName: string,
  category: MediaTypeId,
  // quiet: no "added" message (a drop of several files ends with a summary).
  opts: { quiet?: boolean } = {},
): Promise<PersistOutcome> {
  const descriptor = MEDIA_TYPES[category];
  const result = await descriptor.validate(sourcePath, gsEval);
  // A refusal says why; anything else is simply not this kind of file, or one
  // nothing here reads (a 7-Zip archive).
  if (!result.valid) {
    const refusal =
      result.reject ?? (await identifyFile(gsEval, sourcePath).catch(() => null))?.refusal;
    const reason =
      result.reject ?? (refusal ? `is ${refusal}` : `is not a valid ${descriptor.label}`);
    return { ok: false, reason };
  }
  return persist(sourcePath, originalName, descriptor, result.info, opts);
}

// Interleave the two byte-wide chips of a ROM dumped as halves, staged at
// `pathA` and `pathB`, into one image and store it as a ROM named `name`
// (stored by content id, as every ROM is).  Which chip holds the even bytes
// is not for the caller to say: both orders are tried and the one whose own
// checksum verifies (machine.rom.identify) is stored.  Uploads and URL media
// (rom=…&rom=…) both pair through here.  The staged chips are the caller's
// to discard.
export async function storeRomPair(
  pathA: string,
  pathB: string,
  name: string,
  opts: { quiet?: boolean } = {},
): Promise<PersistOutcome> {
  const bytesA = await xferReadAll(pathA);
  const bytesB = await xferReadAll(pathB);
  if (bytesA.length !== bytesB.length)
    return {
      ok: false,
      reason: `are two halves that differ in size (${bytesA.length} and ${bytesB.length} bytes)`,
    };
  // The image is built at a scratch path of its own: the chips stay as they
  // are, so a caller can still try one with another partner.
  const combined = scratchPath(sanitizeName(name) || 'rom.bin');
  try {
    for (const [even, odd] of [
      [bytesA, bytesB],
      [bytesB, bytesA],
    ]) {
      if (!(await streamToOpfs(combined, interleaveHalves(even, odd))))
        return { ok: false, reason: 'could not be stored' };
      const id = (await gsEval('machine.rom.identify', [combined])) as { intact?: boolean } | null;
      if (id?.intact) return await persistAs(combined, name, 'rom', opts);
    }
    return { ok: false, reason: 'do not interleave into a ROM whose checksum verifies' };
  } finally {
    await rmPath(combined);
  }
}

// Which chip of a two-chip Lisa ROM: the high-byte one holds the even bytes.
type LisaChip = 'high' | 'low';

// One chip of a Lisa / Macintosh XL boot ROM, staged for pairing.
interface StagedChip {
  file: File;
  path: string;
  chip: LisaChip;
}

// Every Lisa / Macintosh XL ROM chip is half the 16 KB image.  Only a file of
// this size is staged to ask the core (rom.identify's lisa_chip) what it is.
const LISA_CHIP_BYTES = 8 * 1024;

// Which Lisa ROM chip the file at `path` is, or null when it is none -- the
// core's call, from the reset vectors every Lisa ROM opens with.
async function lisaChipOf(path: string): Promise<LisaChip | null> {
  const r = await gsEval('machine.rom.identify', [path]);
  const chip = r && typeof r === 'object' ? (r as { lisa_chip?: unknown }).lisa_chip : undefined;
  return chip === 'high' || chip === 'low' ? chip : null;
}

// Why one Lisa ROM chip on its own is not stored (completes "'<name>' …").
function loneChipReason(chip: LisaChip): string {
  return (
    `is one of the two chips of a Lisa / Macintosh XL boot ROM (the ${chip}-byte chip): ` +
    'add it together with the other chip, and the two are combined into the ROM'
  );
}

// Stage each of `files` that is one chip of a Lisa ROM, for storeLisaChips to
// pair; every other file is left, in order, for the single-file flow.
async function stageLisaChips(files: File[]): Promise<{ chips: StagedChip[]; rest: File[] }> {
  const chips: StagedChip[] = [];
  const rest: File[] = [];
  for (const file of files) {
    if (file.size !== LISA_CHIP_BYTES) {
      rest.push(file);
      continue;
    }
    // One that cannot be staged says so in the single-file flow.
    const path = await stageUpload(file).catch(() => null);
    const chip = path ? await lisaChipOf(path) : null;
    if (path && chip) {
      chips.push({ file, path, chip });
      continue;
    }
    // Not a chip: the single-file flow stages it again on its own.
    if (path) await rmPath(path);
    rest.push(file);
  }
  return { chips, rest };
}

// Pair the staged Lisa ROM chips -- each high-byte chip with the first
// low-byte one it interleaves with into a ROM -- and store each pair as one
// ROM, named after both files ("a+b").  A chip left without a partner is
// refused as the half of a ROM it is.  Every staged chip is discarded.
async function storeLisaChips(
  chips: StagedChip[],
  quiet: boolean,
): Promise<Array<{ name: string; outcome: FileOutcome }>> {
  const out: Array<{ name: string; outcome: FileOutcome }> = [];
  const used = new Set<StagedChip>();
  // The last refusal of a pair a chip was in, said instead of "alone".
  const failed = new Map<StagedChip, { partner: StagedChip; reason: string }>();
  try {
    for (const hi of chips.filter((c) => c.chip === 'high')) {
      for (const lo of chips.filter((c) => c.chip === 'low' && !used.has(c))) {
        const name = `${hi.file.name}+${lo.file.name}`;
        startActivity(name);
        let stored: PersistOutcome;
        try {
          stored = await storeRomPair(hi.path, lo.path, name, { quiet });
        } finally {
          endActivity();
        }
        if (stored.ok) {
          used.add(hi).add(lo);
          out.push({
            name,
            outcome: {
              stored: true,
              category: 'rom',
              path: stored.path,
              ...(stored.already ? { already: true } : {}),
            },
          });
          break;
        }
        failed.set(hi, { partner: lo, reason: stored.reason });
        failed.set(lo, { partner: hi, reason: stored.reason });
      }
    }
    // What is left over: a lone chip, or one whose pairing failed.
    for (const c of chips) {
      if (used.has(c)) continue;
      const f = failed.get(c);
      out.push({
        name: c.file.name,
        outcome: {
          stored: false,
          reason: f ? `and '${f.partner.file.name}' ${f.reason}` : loneChipReason(c.chip),
          severity: 'error',
        },
      });
    }
  } finally {
    await Promise.all(chips.map((c) => rmPath(c.path)));
  }
  return out;
}

// If the user dropped a ROM and no machine is running yet, boot a default
// configuration so they go straight to a usable Mac without going through
// the Configuration slide. Picks the first compatible model from the ROM
// info; the user can switch later.  True when it booted one.
async function maybeBootFromRom(romPath: string): Promise<boolean> {
  if (machine.status === 'running' || machine.status === 'paused') return false;
  const info = await identifyRom(gsEval, romPath);
  if (!info || !info.compatible.length) return false;
  const model = info.compatible[0];
  // One boot document — the core validates, installs the ROM itself and
  // boots the model's own default RAM.  A rejected document leaves the
  // previous machine (or none) in place, so stop here rather than configure
  // and "boot" it.
  const booted = await gsEval('machine.boot', { model, rom: romPath });
  if (booted !== true) {
    // In the UI's words; the core's text goes to the terminal.
    const name = await modelName(model);
    routePrintLine(`machine.boot refused: ${gsErrorText(booted)}`);
    showNotification(
      `Could not start the ${name}: ${gsReason(booted, { [model]: name })}`,
      'error',
    );
    return false;
  }
  clearMounts();
  await reconcileUiWithMachine('boot');
  await recordRecentBoot({ model, rom: romPath });
  await prepareFreshMachine();
  // By the machine's name (reconciled above), not its model id ("iisi").
  showNotification(
    `Started the ${machine.model ?? (await modelName(model))} from the loaded ROM`,
    'info',
  );
  return true;
}

// A checkpoint opened from a file carries its ROM (Save State, Create
// Checkpoint), so it runs in a browser that holds none.  Store that
// ROM like a loaded one when this browser does not have it, so the Images
// tab, New Machine and Recent can use it.  Its autosaves carry the ROM
// whether or not this works.  Returns the ROM's name when it was stored
// now, else null (stored already, no ROM, or it could not be stored).
export async function storeCarriedRom(): Promise<string | null> {
  const id = await gsEval('machine.rom.id');
  if (typeof id !== 'string' || !id) return null;
  if (await pathExists(`${ROMS_DIR}/${id}`)) return null;
  const staged = scratchPath(`rom-${id}`);
  try {
    if ((await gsEval('machine.rom.save', [staged])) !== true) return null;
    const stored = await persistAs(staged, id, 'rom', { quiet: true });
    if (!stored.ok || stored.already) return null;
    const name = await gsEval('machine.rom.name');
    return typeof name === 'string' && name ? name : id;
  } finally {
    await rmPath(staged);
  }
}

// What a load's message adds when it stored the checkpoint's ROM.
export function carriedRomText(rom: string | null): string {
  return rom ? `; its ROM (${rom}) is now stored in this browser too` : '';
}

async function loadCheckpointFile(file: File): Promise<void> {
  if (!(await confirmLoadCheckpoint(file.name))) return;
  // Staged like any upload, a chunk at a time, in the scratch area, and
  // deleted once loaded, not read whole into memory and left in the
  // memory-backed /tmp.
  const staged = scratchPath(sanitizeName(file.name) || 'checkpoint');
  let res: true | string;
  try {
    if (!(await streamToOpfs(staged, file))) {
      // Copying it into the browser's storage failed -- in practice a full
      // quota (a big Save State is hundreds of MB), so the message says
      // that, not that the emulator is "not ready".
      showNotification(
        `Could not copy ${file.name} into the browser's storage — is there enough free space? (Images and Checkpoints panels)`,
        'error',
      );
      return;
    }
    showNotification(`Loading checkpoint ${file.name}…`, 'info');
    res = await loadCheckpoint(staged);
  } finally {
    await rmPath(staged);
  }
  if (res === true) {
    await reconcileUiWithMachine('restore');
    const rom = await storeCarriedRom();
    showNotification(`Checkpoint loaded (${file.name})${carriedRomText(rom)}`, 'info');
  } else {
    showNotification(`Could not load the checkpoint ${file.name}: ${res}`, 'error');
  }
}

// Welcome's "Open Checkpoint...": pick a saved state from disk and load it
// through the path a dropped one takes.  The file's own signature decides,
// not its name -- Save State downloads a .bin, the store keeps
// state.checkpoint -- so the picker is not filtered by extension.
export async function pickAndLoadCheckpoint(): Promise<void> {
  const [file] = await openFilePicker('', false);
  if (!file) return;
  // The button shows before the core is up (right after a page load), and
  // the user has already picked the file: wait for the core rather than drop
  // the pick.  A core that failed to start has said so on the page.
  if (!isModuleReady()) {
    try {
      await whenModuleReady();
    } catch {
      return;
    }
  }
  if (!(await fileHasCheckpointSignature(file))) {
    showNotification(`'${file.name}' is not a Granny Smith checkpoint`, 'error');
    return;
  }
  startActivity(file.name);
  try {
    await loadCheckpointFile(file);
  } finally {
    endActivity();
  }
}

// Programmatic file-picker entry — Welcome's "Upload ROM..." button calls
// this. Wraps an invisible `<input type="file">` click.  Resolves with the
// chosen files, or [] when the user cancels the dialog: `cancel` fires
// instead of `change` then (every browser that can run the emulator has it),
// and without it the promise stayed pending and the input leaked.
// There is deliberately no focus-based fallback: a window refocus can land
// before `change` and would drop a real selection.
export function openFilePicker(accept = '', multiple = true): Promise<File[]> {
  return new Promise((resolve) => {
    const input = document.createElement('input');
    input.type = 'file';
    if (accept) input.accept = accept;
    input.multiple = multiple;
    input.style.display = 'none';
    let done = false;
    const cleanup = (files: File[]) => {
      if (done) return;
      done = true;
      input.removeEventListener('change', onChange);
      input.removeEventListener('cancel', onCancel);
      input.remove();
      resolve(files);
    };
    const onChange = () => cleanup(input.files ? Array.from(input.files) : []);
    const onCancel = () => cleanup([]);
    input.addEventListener('change', onChange);
    input.addEventListener('cancel', onCancel);
    document.body.appendChild(input);
    input.click();
  });
}

// Used by Welcome's "Upload ROM..." button — opens the picker and runs the
// full pipeline (which bumps the image revision the dialogs re-scan on).
//
// The Welcome button passes { autoBootOnRom: false }: that surface is a
// configuration entry point, not a "boot now" shortcut. The Display
// drag-and-drop path leaves the default on so dropping a ROM there
// still cold-boots straight away.
export async function pickAndUpload(accept = '', opts: AcceptFilesOptions = {}): Promise<void> {
  const files = await openFilePicker(accept);
  if (files.length) await acceptFiles(files, opts);
}

// Category-strict picker variant — the New Machine dialog uses this so
// picking "Upload image..." in (say) the floppy slot only accepts a
// floppy. One file.  Returns the path of the persisted file (when the
// upload succeeds), or null when the user cancelled or the file was
// rejected.
export async function pickAndUploadAs(
  category: MediaTypeId,
  accept = '',
  // onPicked hears the picked file's name before it is loaded.
  opts: { autoMount?: boolean; onPicked?: (name: string) => void } = {},
): Promise<string | null> {
  // A ROM may be picked as its two Lisa chips (acceptFilesAsCategory).
  const files = await openFilePicker(accept, category === 'rom');
  if (!files.length) return null;
  opts.onPicked?.(files[0].name);
  return acceptFilesAsCategory(files, category, opts);
}

export { ROMS_DIR };
