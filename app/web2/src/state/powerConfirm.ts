// Confirmation before the actions that throw away a running session: Shut
// down (toolbar power button, Debug Stop) and Restart (Debug toolbar and
// panel menu).  The power button sits next to Run/Pause, so a slip of the
// mouse used to end the session outright (#242).  It always asks: Shut
// down discards the machine's work, so there is no "Don't ask again".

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

// Run `fn` once the action is confirmed.
export async function confirmThen(action: PowerAction, fn: () => Promise<void>): Promise<void> {
  if (await confirmPowerAction(action)) await fn();
}
