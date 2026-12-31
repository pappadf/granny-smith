// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// The screen recorder's page side: starting and stopping a recording (the
// display toolbar's record button), the options it starts with, and what
// the page offers once one is finished.
//
// A recording is the core's `recorder` object (docs/internals/core/record/
// record.md): `recorder.start()` with no path writes
// /opfs/recordings/<model>-<YYYYmmdd-HHMMSS>.mkv, `recorder.stop()` returns
// once every file is closed.  What the page shows comes from the recorder's
// events (state/recorder.svelte), so a recording started or stopped in the
// terminal looks the same.  Hiding the page finalises the file and showing
// it again continues in the next one (em_main.c, recorder.suspend/resume).

import { gsEval, gsReason, isGsError } from './emulator';
import { downloadFiles } from './fsOps';
import { recorder, setRecordingFinishedHandler, type RecorderRate } from '@/state/recorder.svelte';
import { STORAGE_FULL_TEXT, storageReason } from '@/lib/storageFull';
import { storageHealth } from '@/state/storageHealth.svelte';
import { revealInFilesystem } from '@/state/filesystem.svelte';
import { showNotification, type ToastAction } from '@/state/toasts.svelte';
import { exportActionState, openExportDialog, probeExportSupport } from '@/recorder/mp4Export';

// Said before a recording starts when the browser's storage is not
// persistent (files.persistent false): the file lives in memory only.
export const VOLATILE_RECORDING_MESSAGE =
  'Browser storage is not persistent: this recording is lost when the page is closed, so download it before then.';

const basename = (p: string): string => p.slice(p.lastIndexOf('/') + 1);

// Start a recording with the chosen options.  The path, or null when the
// core refused (the reason is shown).
export async function startRecording(): Promise<string | null> {
  if (recorder.active) return recorder.path;
  // The options are the core's settings, fixed once a recording runs
  const rate = await gsEval('recorder.rate', [recorder.rate]);
  const audio = await gsEval('recorder.audio', [recorder.audio]);
  const failed = [rate, audio].find(isGsError);
  if (failed) {
    showNotification(`Recording failed to start: ${gsReason(failed)}`, 'error');
    return null;
  }
  if (storageHealth.volatile) showNotification(VOLATILE_RECORDING_MESSAGE, 'warning');
  const r = await gsEval('recorder.start');
  if (typeof r !== 'string') {
    showNotification(`Recording failed to start: ${gsReason(r)}`, 'error');
    return null;
  }
  return r;
}

// Stop the recording; resolves once its files are closed.  The files are
// offered when the `stopped` event arrives (offerRecording).
export async function stopRecording(): Promise<string[]> {
  const r = await gsEval('recorder.stop');
  if (!Array.isArray(r)) {
    showNotification(`Stopping the recording failed: ${gsReason(r)}`, 'error');
    return [];
  }
  return r.filter((p): p is string => typeof p === 'string');
}

// Change an option for the next recording.  The core refuses while one runs,
// and so does the menu.
export function setRecorderRate(rate: RecorderRate): void {
  if (!recorder.active) recorder.rate = rate;
}
export function setRecorderAudio(on: boolean): void {
  if (!recorder.active) recorder.audio = on;
}

// The actions on a finished recording's files, in the order the toast
// shows them: Download, Export MP4 (a WebCodecs export of the .mkv, read
// from OPFS by a worker: recorder/mp4Export.ts; disabled with the reason
// where this browser cannot encode H.264), Show in Files.  The last two read
// the browser's storage, where a file kept in memory is not.
export function recordingActions(paths: string[]): ToastAction[] {
  const stored = paths.every(inOpfs);
  const memory = { disabled: true, title: 'This file is in memory only: download it' };
  const exp = stored ? exportActionState() : memory;
  return [
    {
      label: paths.length > 1 ? `Download (${paths.length} files)` : 'Download',
      action: () => void downloadRecording(paths),
    },
    {
      label: 'Export MP4…',
      action: () => void openExportDialog(paths),
      disabled: exp.disabled,
      title: exp.title,
    },
    {
      label: 'Show in Files',
      action: () => revealInFilesystem(paths[paths.length - 1]),
      ...(stored ? {} : memory),
    },
  ];
}

// Whether a recording's file is in the browser's storage (/opfs), which the
// Filesystem panel reads; anywhere else it lives in the page's memory.
const inOpfs = (p: string): boolean => p.startsWith('/opfs/');

// Save each file of a recording to the host: one in /opfs through the
// Filesystem panel's download path, one elsewhere (a terminal's
// `recorder.start "/tmp/x.mkv"`) through the core's files.download.
export async function downloadRecording(paths: string[]): Promise<void> {
  const r = await downloadFiles(paths.filter(inOpfs));
  const failures = [...r.failures];
  for (const p of paths.filter((q) => !inOpfs(q))) {
    if ((await gsEval('files.download', [p])) !== true) failures.push(basename(p));
  }
  if (failures.length) showNotification(`Download failed: ${failures.join(', ')}`, 'error');
}

// Why the recorder failed, in the user's words: a refused write ("open: I/O
// error") is the browser's storage being full.
function writeFailure(error: string): string {
  return /^(open|write|close): (I\/O|input\/output) error/i.test(error)
    ? STORAGE_FULL_TEXT
    : storageReason(error);
}

// A recording ended (stopped, or ended by a failure): say so, and offer its files.
export function offerRecording(paths: string[], error: string): void {
  if (error) {
    const what = paths.length ? 'Recording stopped' : 'Recording failed to start';
    showNotification(`${what}: ${writeFailure(error)}`, 'error');
  }
  if (!paths.length) return;
  const name =
    paths.length > 1 ? `${basename(paths[0])} and ${paths.length - 1} more` : basename(paths[0]);
  // Outside /opfs the file is in the page's memory: say so, as a start on
  // storage that is not persistent does.
  const note = paths.every(inOpfs) ? '' : ' (in memory only: download it before closing the page)';
  showNotification(`Recording saved: ${name}${note}`, 'info', recordingActions(paths));
}

setRecordingFinishedHandler(offerRecording);

// Ask the browser early what it can encode, so a finished recording's
// Export MP4 is offered, or disabled with the reason, at once.
void probeExportSupport();
