// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// Save an attached disk as the Mac has it now: the image with everything the
// machine wrote to it (`<image>.export`), as one new file.  The System tab's
// Save image… asks for a name; Save to computer… and Export as raw image…
// (saveFiles, saveRawImage) do it for any file a drive of this machine holds.
// The export is of one moment, while the Mac may go on writing.
//
// The export goes to /opfs, never /tmp: on the WASM build /tmp is a
// MEMORY-backed filesystem, and WASMFS grows a memory file's buffer by
// reallocating it, so the old and the new buffer are both live at every step
// and the Emscripten heap never gives the space back (writing 512 MB costs
// 1.29 GB of heap and aborts).  /opfs is file-backed and costs no heap, and
// the browser gets the entry as a lazy File: createObjectURL streams it from
// storage, so the bytes never enter the wasm heap or the JS heap either.

import { sanitizeName } from '@/lib/fileName';
import { callStatement } from '@/lib/typeDescriptor';
import { consoleEcho } from '@/state/console.svelte';
import { askText } from '@/state/dialogs.svelte';
import { showNotification } from '@/state/toasts.svelte';
import { gsErrorText, gsEval, isGsError } from './emulator';
import { downloadFiles, downloadRawImage, type ProgressFn } from './fsOps';
import { exportImage, imageExportName, imageFileName, writableBays } from './media';
import { opfs } from './opfs';
import { rmPath } from './vfs';
import { saveBlob } from '@/lib/saveBlob';
import { scratchPath } from '@/lib/opfsPaths';

// A directory of its own keeps a 512 MB export out of the image categories the
// New Machine dialog offers.
const EXPORT_DIR = '/opfs/exports';

// Ask for a name, export the image at object path `target` under it, and
// download the file.
export async function saveAttachedImage(target: string): Promise<void> {
  const base = (await imageFileName(target)) || 'disk.img';
  const name = await askText({
    title: 'Save image as',
    label: 'File name',
    initial: base.split('/').pop() || 'disk.img',
    submitText: 'Save',
  });
  if (!name) return;

  const dest = `${EXPORT_DIR}/${sanitizeName(name)}`;
  showNotification(`Exporting to ${dest}…`, 'info');
  const ok = await exportImage(target, dest);
  if (ok !== true) {
    // The core's reason (an existing file, a full disk), in the toast:
    // nothing reaches the console.
    const why = isGsError(ok) ? gsErrorText(ok) : `${dest} may already exist`;
    showNotification(`Export failed — ${why}`, 'error');
    return;
  }
  consoleEcho(callStatement(`${target}.export`, [dest]));
  // The file is left in /opfs on purpose: the browser reads it after the
  // click, and a 512 MB disk is worth keeping until the user has it.
  const res = await downloadFiles([dest]);
  if (res.failures.length) {
    showNotification(
      `Exported to ${dest}, but saving it to your computer failed — save it from Files`,
      'error',
    );
    return;
  }
  showNotification(`Exported ${name} (also kept at ${dest})`, 'info');
}

// How long the exported copy stays for the browser to read after the click.
const KEEP_EXPORT_MS = 5 * 60_000;

// Export the disk in `bay` to a scratch file for `name`; throws the reason.
async function exportToScratch(
  bay: string,
  name: string,
  onProgress?: (done: number, total: number) => void,
): Promise<string> {
  const dest = scratchPath(sanitizeName(name) || 'disk.img');
  const ok = await exportImage(`${bay}.image`, dest, onProgress);
  if (ok === true) return dest;
  await rmPath(dest);
  throw new Error(isGsError(ok) ? gsErrorText(ok) : 'the disk could not be exported');
}

// Save the disk in `bay`, stored as `name`, as it is now, under the name the
// core gives its export.
async function saveLive(
  bay: string,
  name: string,
  onProgress?: (done: number, total: number) => void,
): Promise<void> {
  const as = (await imageExportName(`${bay}.image`)) || name;
  const from = await exportToScratch(bay, as, onProgress);
  setTimeout(() => void rmPath(from), KEEP_EXPORT_MS);
  if (!saveBlob(await opfs.readFile(from), as)) throw new Error(`cannot save ${as}`);
}

// Save the disk stored at `path`, which the machine has ejected with its
// writes kept, as it was ejected.
async function saveEjected(path: string): Promise<void> {
  const as = fileName(path);
  const dest = scratchPath(sanitizeName(as) || 'disk.img');
  const ok = await gsEval('machine.export_ejected', [path, dest]);
  if (ok !== true) {
    await rmPath(dest);
    throw new Error(isGsError(ok) ? gsErrorText(ok) : 'the disk could not be exported');
  }
  setTimeout(() => void rmPath(dest), KEEP_EXPORT_MS);
  if (!saveBlob(await opfs.readFile(dest), as)) throw new Error(`cannot save ${as}`);
}

// The stored files of the disks this machine ejected with writes of its own,
// which it keeps (machine.ejected).
async function ejectedPaths(): Promise<Set<string>> {
  const list = await gsEval('machine.ejected');
  return new Set(
    (Array.isArray(list) ? (list as { source?: unknown }[]) : [])
      .map((e) => e?.source)
      .filter((s): s is string => typeof s === 'string'),
  );
}

// What a notice adds to "Saving 'x'" for a disk saved with the Mac's work in
// it: a Mac writes to its disks late.
export function savedStateText(r: { live: string[]; ejected: string[] }): string {
  if (r.ejected.length) return ' as the Mac left it when it was ejected';
  return r.live.length
    ? ' as the Mac has written it so far. To be sure of its latest changes, shut the Mac down first'
    : '';
}

const fileName = (path: string) => path.split('/').pop() ?? path;

// Save stored files to the computer (downloadFiles), a disk that is in a
// drive of this machine with everything the machine wrote to it (`live`
// names those), and one it has ejected as it was then (`ejected`).
export async function saveFiles(
  paths: string[],
  onItem?: ProgressFn,
  onProgress?: (done: number, total: number) => void,
): Promise<Awaited<ReturnType<typeof downloadFiles>> & { live: string[]; ejected: string[] }> {
  const bays = await writableBays();
  const kept = await ejectedPaths();
  const out = {
    total: paths.length,
    failures: [] as string[],
    firstError: '',
    forkless: [] as string[],
    live: [] as string[],
    ejected: [] as string[],
  };
  for (const [i, path] of paths.entries()) {
    const name = fileName(path);
    onItem?.(name, i, paths.length);
    const bay = bays.get(path);
    if (bay || kept.has(path)) {
      try {
        if (bay) await saveLive(bay, name, onProgress);
        else await saveEjected(path);
        (bay ? out.live : out.ejected).push(name);
      } catch (e) {
        console.error('saving an attached disk failed', e);
        out.failures.push(name);
        out.firstError ||= e instanceof Error ? e.message : String(e);
      }
      continue;
    }
    const r = await downloadFiles([path]);
    out.failures.push(...r.failures);
    out.firstError ||= r.firstError;
    out.forkless.push(...r.forkless);
  }
  return out;
}

// Save the disk of the .dmg at `path` as a flat raw image, with everything
// the machine wrote to it when it is in a drive.
export async function saveRawImage(
  path: string,
  onProgress?: (done: number, total: number) => void,
): Promise<{ ok: boolean; error?: string; live?: boolean }> {
  const bay = (await writableBays()).get(path);
  if (!bay) return downloadRawImage(path, onProgress);
  // Compressed first, so the storage never holds the flat image
  let scratch = '';
  try {
    const r = await downloadRawImage(path, onProgress, async () => {
      scratch = await exportToScratch(bay, 'disk.dmg');
      return scratch;
    });
    return { ...r, live: true };
  } finally {
    if (scratch) await rmPath(scratch);
  }
}
