// Confirmation before the actions that throw away a running session: Shut
// down (toolbar power button, Debug Stop) and Restart (Debug toolbar and
// panel menu).  The power button sits next to Run/Pause, so a slip of the
// mouse would end the session outright.  It always asks: Shut
// down discards the machine's work, so there is no "Don't ask again".
// Loading a checkpoint over a live machine discards it as well, and asks too.

import { askConfirm } from './dialogs.svelte';
import { machine } from './machine.svelte';

export type PowerAction = 'shutdown' | 'restart';

// Resolve true when the action should go ahead: confirmed, or nothing live
// to lose (no machine, or one already stopped).
export async function confirmPowerAction(action: PowerAction): Promise<boolean> {
  if (machine.status !== 'running' && machine.status !== 'paused') return true;
  const name = machine.model ?? 'the machine';
  const shutdown = action === 'shutdown';
  return askConfirm({
    title: shutdown ? 'Shut Down' : 'Restart',
    // Shut down deletes the machine's automatic checkpoint and what it wrote
    // to its disks (kept with the machine, never in the stored images:
    // checkpoint.clear, bus/boot.ts shutdownEmulator).
    message: shutdown
      ? `Shut down ${name}? Its automatic checkpoint is discarded, with everything it wrote to its disks, so it cannot be resumed. To keep it, use Save State or Create Checkpoint first.`
      : `Restart ${name}? Anything not saved in the guest is lost.`,
    confirmText: shutdown ? 'Shut Down' : 'Restart',
    danger: true,
  });
}

// Resolve true when the checkpoint named `label` may be loaded: confirmed, or
// no live machine to replace.  The load takes the live machine's place, its
// automatic checkpoint included: the next autosave is the loaded machine's.
export async function confirmLoadCheckpoint(label: string): Promise<boolean> {
  if (machine.status !== 'running' && machine.status !== 'paused') return true;
  const name = machine.model ?? 'the machine';
  return askConfirm({
    title: 'Load Checkpoint',
    message: `Load '${label}' in place of ${name}? The Mac that is on now is discarded, with its automatic checkpoint and everything it wrote to its disks. To keep it, use Save State or Create Checkpoint first.`,
    confirmText: 'Load',
    danger: true,
  });
}

// Run `fn` once the action is confirmed.
export async function confirmThen(action: PowerAction, fn: () => Promise<void>): Promise<void> {
  if (await confirmPowerAction(action)) await fn();
}
