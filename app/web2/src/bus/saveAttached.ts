// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// Save an attached disk as the Mac has it now: the image with everything the
// machine wrote to it (`<image>.export`), as one new file.  Shared by the
// System tab's Save image… and the Images panel's Save with changes….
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
import { downloadFiles } from './fsOps';
import { exportImage, imageFileName } from './media';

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
