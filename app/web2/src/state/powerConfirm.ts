// Confirmation before the actions that throw away a running session: Shut
// down (toolbar power button, Debug Stop) and Restart (Debug toolbar and
// panel menu).  The power button sits next to Run/Pause, so a slip of the
// mouse used to end the session outright (#242).  "Don't ask again" is
// remembered in localStorage like the other UI preferences.

import { askConfirmWithOptOut } from './dialogs.svelte';
import { machine } from './machine.svelte';
import { KEYS, readLS, writeLS } from '@/lib/storage';

const OPT_OUT_KEY = KEYS.confirmPowerOff;

function optedOut(): boolean {
  return readLS(OPT_OUT_KEY) === '1';
}

function rememberOptOut(): void {
  // localStorage unavailable (private mode, quota): asked again next time.
  writeLS(OPT_OUT_KEY, '1');
}

export type PowerAction = 'shutdown' | 'restart';

// Resolve true when the action should go ahead: confirmed, opted out, or
// nothing live to lose (no machine, or one already stopped).
export async function confirmPowerAction(action: PowerAction): Promise<boolean> {
  if (machine.status !== 'running' && machine.status !== 'paused') return true;
  if (optedOut()) return true;
  const name = machine.model ?? 'the machine';
  const shutdown = action === 'shutdown';
  const { ok, optOut } = await askConfirmWithOptOut({
    title: shutdown ? 'Shut Down' : 'Restart',
    // Shut down deletes the machine's automatic checkpoint and what it wrote
    // to its disks (kept with the machine, never in the stored images:
    // checkpoint.clear, bus/boot.ts shutdownEmulator).
    message: shutdown
      ? `Shut down ${name}? Its automatic checkpoint is discarded, with everything it wrote to its disks, so it cannot be resumed. To keep it, use Save State or Create Checkpoint first.`
      : `Restart ${name}? Anything not saved in the guest is lost.`,
    confirmText: shutdown ? 'Shut Down' : 'Restart',
    danger: true,
    optOutLabel: "Don't ask again",
  });
  if (ok && optOut) rememberOptOut();
  return ok;
}

// Run `fn` once the action is confirmed.
export async function confirmThen(action: PowerAction, fn: () => Promise<void>): Promise<void> {
  if (await confirmPowerAction(action)) await fn();
}
