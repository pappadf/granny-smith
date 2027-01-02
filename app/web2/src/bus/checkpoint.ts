// Checkpoint resume orchestration. Port of app/web/js/checkpoint.js.
//
// Flow at boot (see main.ts):
//   1. After bus.bootstrap(), call maybeOfferBackgroundCheckpoint().
//   2. It probes via gsEval('checkpoint.probe'). If false, returns false.
//   3. Else it opens the prompt via state.showCheckpointPrompt(); the
//      CheckpointResumePrompt component renders, the user picks Resume or
//      Discard, the component calls state.resolveCheckpointPrompt(accept).
//   4. On Resume, gsEval('checkpoint.load') runs; the restored machine is
//      stopped, and reconcileUiWithMachine runs it and updates
//      machine.status from scheduler.running.

import { CHECKPOINT_DIR, scratchPath } from '@/lib/opfsPaths';
import { getOrCreateMachine } from '@/lib/machineId';
import { STORAGE_FULL_TEXT, isStorageFull } from '@/lib/storageFull';
import { opfs } from './opfs';
import { gsEval, gsEvalOutput, gsErrorText, gsOk, gsReason, printedError } from './emulator';
import { plainCoreError } from '@/lib/gsResult';
import { rmPath } from './vfs';
import { reconcileUiWithMachine } from './boot';
import { machine } from '@/state/machine.svelte';
import {
  checkpointPrompt,
  showCheckpointPrompt,
  resolveCheckpointPrompt,
} from '@/state/checkpointPrompt.svelte';
import { showNotification } from '@/state/toasts.svelte';
import { compactLocalStamp } from '@/lib/time';
import type { DebugPointCounts } from '@/lib/checkpointMeta';

export function isResumePending(): boolean {
  return checkpointPrompt.shown;
}

export function resolveResume(accept: boolean): void {
  resolveCheckpointPrompt(accept);
}

// Returns true when the user accepted the resume (i.e. machine is now live).
export async function maybeOfferBackgroundCheckpoint(): Promise<boolean> {
  const probe = await gsEval('checkpoint.probe');
  if (probe !== true) return false;

  const accept = await showCheckpointPrompt();
  // Withdrawn by a newer prompt: that one owns the checkpoint now
  if (accept === null) return false;
  if (!accept) {
    const cleared = await gsEval('checkpoint.clear');
    if (gsOk(cleared)) showNotification('Starting fresh (checkpoint discarded)', 'info');
    else
      showNotification(
        `Starting fresh, but the checkpoint could not be discarded: ${gsReason(cleared)}`,
        'warning',
      );
    return false;
  }

  const ok = await loadCheckpoint();
  if (ok !== true) {
    showNotification(`Could not resume the saved machine: ${ok}`, 'error');
    return false;
  }
  await reconcileUiWithMachine('restore');

  const running = machine.status === 'running';
  showNotification(
    machine.poweredOff
      ? 'Restored checkpoint (the machine is switched off)'
      : running
        ? 'Resumed from saved checkpoint'
        : 'Restored checkpoint (paused)',
    'info',
  );
  return true;
}

// How many breakpoints, watchpoints and logpoints the running machine has
// (none without a machine): a checkpoint load replaces the machine, and its
// debug points go with it.
export async function debugPointCounts(): Promise<DebugPointCounts> {
  const count = async (path: string) => {
    const n = await gsEval(path);
    return typeof n === 'number' ? n : 0;
  };
  return {
    breakpoints: await count('machine.debug.breakpoints.count'),
    watchpoints: await count('machine.debug.watchpoints.count'),
    logpoints: await count('machine.debug.logpoints.count'),
  };
}

// --- Save State (the toolbar's download) ---------------------------------

// Why a save that answered other than `true` failed: that the storage is full,
// the reason the core printed, or what it answered.
function saveFailure({ result, output }: { result: unknown; output: string }): string {
  if (output.split('\n').some((l) => isStorageFull(l.trim()))) return STORAGE_FULL_TEXT;
  return printedError(output) ?? gsReason(result);
}

// The outcome of Save State: the name the browser downloads the file as, or
// which step failed and why.
export type SaveCheckpointResult =
  { ok: true; name: string } | { ok: false; step: 'save' | 'save to computer'; message: string };

export async function saveCheckpoint(): Promise<SaveCheckpointResult> {
  const name = `saved-state-${compactLocalStamp()}.bin`;
  // Written in the OPFS scratch area, not the memory-backed /tmp: a machine
  // with a large modified disk would otherwise hold its whole state in the
  // wasm heap while the download is made.  In a directory of its own, so no
  // other Save State shares the path and the download keeps the file's name.
  const dir = scratchPath('save');
  const tmpPath = `${dir}/${name}`;
  try {
    await gsEval('files.mkdir', [dir]);
    // Both methods return VK_BOOL false on failure (a full quota, no machine,
    // a download that could not read the file back) — check each.
    const saved = await gsEvalOutput('checkpoint.save', [tmpPath]);
    if (saved.result !== true) return { ok: false, step: 'save', message: saveFailure(saved) };
    const downloaded = await gsEval('files.download', [tmpPath]);
    if (downloaded !== true)
      return { ok: false, step: 'save to computer', message: gsReason(downloaded) };
    return { ok: true, name };
  } finally {
    // The download has already copied it out, so remove it on every exit
    // (one left by a closed tab goes when the scratch area is emptied at
    // the next startup).
    await rmPath(dir);
  }
}

// --- The Checkpoints panel ------------------------------------------------

// Save a labelled checkpoint into `dir` (made under `parent`): the machine's
// own checkpoint first, so its autosave (what a reload resumes) is this
// moment too -- checkpoint.snapshot returns once the file is complete --
// then a copy at `dir`/state.checkpoint.  A failed copy leaves no
// directory behind.  The reason is the core's, when it gave one.
export async function saveLabelledCheckpoint(
  label: string,
  parent: string,
  dir: string,
): Promise<{ ok: true } | { ok: false; reason?: string }> {
  const own = await gsEvalOutput('checkpoint.snapshot', [label]);
  if (own.result !== true) return { ok: false, reason: saveFailure(own) };
  await gsEval('files.mkdir', [parent]);
  await gsEval('files.mkdir', [dir]);
  const copy = await gsEvalOutput('checkpoint.save', [`${dir}/state.checkpoint`]);
  if (copy.result !== true) {
    await rmPath(dir);
    return { ok: false, reason: saveFailure(copy) };
  }
  return { ok: true };
}

// Load the checkpoint in `dir`: true, or the core's reason.  gsEval never
// rejects: a transport failure is an {error} result too.
export async function loadCheckpointFrom(dir: string): Promise<true | string> {
  return loadCheckpointFile(`${dir}/state.checkpoint`);
}

// Load the checkpoint file `file`: true, or the core's reason.
export async function loadCheckpointFile(file: string): Promise<true | string> {
  return loadCheckpoint(file);
}

// checkpoint.load (the latest checkpoint, or `file`): true, or why not in
// plain words.  The core answers a failed load with `false` and prints the
// reason ("Error: the checkpoint's image x.img is gone"): that reason is
// the notice's, not "the operation reported failure"; with none
// printed, the notice points at the Terminal, where the core's lines are.
export async function loadCheckpoint(file?: string): Promise<true | string> {
  // The core writes this machine's manifest anew on a load, without the name
  // the user gave its autosave (Rename in the Checkpoints tab): kept here for
  // the same Mac resumed.  Another checkpoint is another Mac, or moment.
  const me = getOrCreateMachine();
  const manifest = `${CHECKPOINT_DIR}/${me.id}-${me.created}/manifest.json`;
  const label =
    file === undefined ? (await opfs.readJson<{ label?: unknown }>(manifest))?.label : undefined;
  const { result, output } = await gsEvalOutput(
    'checkpoint.load',
    file === undefined ? undefined : [file],
  );
  if (result === true) {
    const written =
      typeof label === 'string' ? await opfs.readJson<Record<string, unknown>>(manifest) : null;
    if (written) await opfs.writeJson(manifest, { ...written, label });
    return true;
  }
  if (result === false) return printedError(output) ?? 'the Terminal tab says why';
  return plainCoreError(gsErrorText(result));
}
