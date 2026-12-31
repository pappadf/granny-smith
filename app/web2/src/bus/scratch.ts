// The scratch area's housekeeping (lib/opfsPaths.ts): this tab's part of it,
// and the parts no live tab holds.

import { gsEval } from './emulator';
import { rmPath } from './vfs';
import {
  SAVED_CHECKPOINT_DIR,
  SCRATCH_DIR,
  SCRATCH_ID,
  SCRATCH_LOCK_PREFIX,
  TAB_SCRATCH_DIR,
} from '@/lib/opfsPaths';
import { parseCheckpointDirName } from '@/lib/checkpointMeta';
import { runningInAnotherTab } from '@/lib/machineId';

// Take this tab's part of the scratch area, then remove what no live tab
// holds.  The lock is held before the directory exists, so a tab starting at
// the same moment never takes this one's part for an abandoned one.  Without
// Web Locks (an old browser) nothing is removed: a leftover costs quota,
// removing a live tab's file breaks its operation.
export async function claimScratch(): Promise<void> {
  const locks = typeof navigator !== 'undefined' ? navigator.locks : undefined;
  if (locks) {
    await new Promise<void>((granted) => {
      void locks.request(SCRATCH_LOCK_PREFIX + SCRATCH_ID, () => {
        granted();
        return new Promise<void>(() => {}); // held for the tab's life
      });
    });
  }
  await gsEval('files.mkdir', [TAB_SCRATCH_DIR]);
  if (!locks) return;

  const held = new Set(((await locks.query()).held ?? []).map((l) => l.name ?? ''));
  const others = [...held].some(
    (n) => n.startsWith(SCRATCH_LOCK_PREFIX) && n !== SCRATCH_LOCK_PREFIX + SCRATCH_ID,
  );
  const entries = await gsEval('files.list', [SCRATCH_DIR]);
  if (!Array.isArray(entries)) return;
  for (const e of entries as { name?: unknown; kind?: unknown }[]) {
    if (typeof e?.name !== 'string' || e.name === '.' || e.name === '..' || e.name === SCRATCH_ID)
      continue;
    // A tab's part goes when nobody holds its lock; a loose file (written
    // before parts existed) only when no other tab is alive to own it.
    const abandoned = e.kind === 'directory' ? !held.has(SCRATCH_LOCK_PREFIX + e.name) : !others;
    if (abandoned) await rmPath(`${SCRATCH_DIR}/${e.name}`);
  }
}

// Remove what a Create Checkpoint that never finished (the tab closed or
// died) left: a directory under SAVED_CHECKPOINT_DIR with no whole checkpoint
// in it, which the Checkpoints tab does not list.  One of a machine another
// tab runs may be being written now, and stays.
export async function removeUnfinishedCheckpoints(): Promise<void> {
  const entries = await gsEval('files.list', [SAVED_CHECKPOINT_DIR]);
  if (!Array.isArray(entries)) return;
  for (const e of entries as { name?: unknown; kind?: unknown }[]) {
    if (typeof e?.name !== 'string' || e.kind !== 'directory') continue;
    const id = parseCheckpointDirName(e.name)?.id;
    if (!id) continue;
    const dir = `${SAVED_CHECKPOINT_DIR}/${e.name}`;
    const files = await gsEval('files.list', [dir]);
    if (!Array.isArray(files)) continue;
    if ((files as { name?: unknown }[]).some((f) => f?.name === 'state.checkpoint')) continue;
    if (!(await runningInAnotherTab(id))) await rmPath(dir);
  }
}
