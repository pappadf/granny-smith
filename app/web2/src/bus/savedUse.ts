// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// The saved Macs that need a file, asked before it is deleted, renamed or
// moved.  A Mac whose tab is open holds its files (lib/fileLocks.ts); one that
// is only saved does not, and its autosave names its disks by path: without
// them it cannot be resumed.

import { opfs } from './opfs';
import { gsEval } from './emulator';
import { modelName } from './profile';
import { CHECKPOINT_DIR } from '@/lib/opfsPaths';
import { getOrCreateMachine } from '@/lib/machineId';
import { describeMachine, manifestMachine, parseCheckpointDirName } from '@/lib/checkpointMeta';
import { machine } from '@/state/machine.svelte';

const live = () => machine.status === 'running' || machine.status === 'paused';

// The running machine's autosave may still name a disk it has ejected since:
// save it once more, so the file can go without the next reload missing it.
// A failure (a full storage, which the user may be emptying) stops nothing.
export async function saveWithoutEjected(): Promise<void> {
  if (!live() || (await gsEval('checkpoint.auto')) !== true) return;
  await gsEval('checkpoint.snapshot', ['files']);
}

// The Macs saved with a file that is one of `paths` or lies under one, as the
// user knows them ("Macintosh IIci · 8 MB").  The running machine is none: its
// files are refused by name, and saveWithoutEjected settles the rest.
export async function savedMacsNeeding(paths: string[]): Promise<string[]> {
  const me = getOrCreateMachine();
  const names: string[] = [];
  for (const e of await opfs.list(CHECKPOINT_DIR).catch(() => [])) {
    if (e.kind !== 'directory' || !parseCheckpointDirName(e.name)) continue;
    if (live() && e.name === `${me.id}-${me.created}`) continue;
    const manifest = await opfs.readJson<{ machine?: unknown; images?: unknown }>(
      `${e.path}/manifest.json`,
    );
    const images = Array.isArray(manifest?.images)
      ? (manifest.images as { base_path?: unknown }[]).map((i) => i?.base_path)
      : [];
    const needs = images.some(
      (f) => typeof f === 'string' && paths.some((p) => f === p || f.startsWith(`${p}/`)),
    );
    if (!needs) continue;
    const files = await opfs.list(e.path).catch(() => []);
    if (!files.some((f) => f.name === 'state.checkpoint')) continue;
    const m = manifestMachine(manifest?.machine);
    names.push(m ? describeMachine(await modelName(m.model), m.ramBytes) : 'Mac');
  }
  return names;
}

// What a question adds when saved Macs need the file ('' with none): what
// `done` ("deleted", "renamed") means for them.
export function savedMacsText(names: string[], done: string): string {
  if (!names.length) return '';
  const who =
    names.length === 1
      ? `A saved ${names[0]} uses it`
      : `Saved machines use it (${names.join(', ')})`;
  return ` ${who}, and cannot be resumed once it is ${done}.`;
}
