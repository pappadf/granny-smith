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
import { gsErrorText, isGsError } from './emulator';
import { downloadFiles, downloadRawImage, type ProgressFn } from './fsOps';
import { exportImage, imageFileName, imageForm, writableBays } from './media';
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

// The names an export writes as what they say (image.c, image_export_begin).
const EXPORT_NAME = /\.(dmg|img|image|dsk|hda|hfv|iso|toast|cdr|raw|dc42|diskcopy|moof)$/i;
const DISKCOPY_NAME = /\.(dc42|diskcopy|image)$/i;

// The file name for the disk stored as `name`, saved with its changes: its
// own, unless the export cannot write what that name says (a BinHex or gzip
// wrapper), or would lose a DiskCopy floppy's tags, which a Lisa needs.
export function liveFileName(name: string, form: { kind: string; encoding: string }): string {
  const stem = name.replace(/(\.(gz|bin|hqx|sit|sea|zip|smi|qcow2|dc42|diskcopy|moof))+$/i, '');
  const floppy = form.kind === 'floppy';
  // A ProFile is written as its raw blocks
  if (form.kind === 'profile') return `${stem.replace(EXPORT_NAME, '')}.img`;
  if (floppy && form.encoding.split('+').at(-1) === 'dc42' && !form.encoding.includes('moof'))
    return DISKCOPY_NAME.test(name) ? name : `${stem.replace(EXPORT_NAME, '')}.dc42`;
  if (EXPORT_NAME.test(name)) return name;
  return EXPORT_NAME.test(stem) ? stem : `${stem}${floppy ? '.img' : '.dmg'}`;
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

// Save the disk in `bay`, stored as `name`, as it is now.
async function saveLive(
  bay: string,
  name: string,
  onProgress?: (done: number, total: number) => void,
): Promise<void> {
  const as = liveFileName(name, await imageForm(`${bay}.image`));
  const from = await exportToScratch(bay, as, onProgress);
  setTimeout(() => void rmPath(from), KEEP_EXPORT_MS);
  if (!saveBlob(await opfs.readFile(from), as)) throw new Error(`cannot save ${as}`);
}

const fileName = (path: string) => path.split('/').pop() ?? path;

// Save stored files to the computer (downloadFiles), a disk that is in a
// drive of this machine with everything the machine wrote to it: `live`
// names those.
export async function saveFiles(
  paths: string[],
  onItem?: ProgressFn,
  onProgress?: (done: number, total: number) => void,
): Promise<Awaited<ReturnType<typeof downloadFiles>> & { live: string[] }> {
  const bays = await writableBays();
  const out = {
    total: paths.length,
    failures: [] as string[],
    firstError: '',
    forkless: [] as string[],
    live: [] as string[],
  };
  for (const [i, path] of paths.entries()) {
    const name = fileName(path);
    onItem?.(name, i, paths.length);
    const bay = bays.get(path);
    if (bay) {
      try {
        await saveLive(bay, name, onProgress);
        out.live.push(name);
      } catch (e) {
        console.error('saving a disk in a drive failed', e);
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
