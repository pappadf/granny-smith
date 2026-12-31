import { describe, it, expect, beforeEach } from 'vitest';
import { confirmLoadCheckpoint, confirmPowerAction } from '@/state/powerConfirm';
import { answerConfirm, dialogs } from '@/state/dialogs.svelte';
import { machine } from '@/state/machine.svelte';

// Shut down discards the machine's work, so it always asks: there is no
// "Don't ask again", and a preference stored by an older build is ignored.
describe('the Shut down confirmation', () => {
  beforeEach(() => {
    localStorage.clear();
    dialogs.current = null;
    machine.status = 'running';
  });

  it('asks even when an old "Don\'t ask again" is stored', async () => {
    localStorage.setItem('gs-confirm-power-off', '1');
    const answer = confirmPowerAction('shutdown');
    expect(dialogs.current?.kind).toBe('confirm');
    expect(dialogs.current).not.toHaveProperty('optOutLabel');
    answerConfirm(true);
    expect(await answer).toBe(true);
  });

  it('asks again after a confirmed Shut down', async () => {
    const first = confirmPowerAction('shutdown');
    answerConfirm(true);
    await first;
    const second = confirmPowerAction('shutdown');
    expect(dialogs.current?.kind).toBe('confirm');
    answerConfirm(false);
    expect(await second).toBe(false);
  });

  it('does not ask when there is nothing live to lose', async () => {
    machine.status = 'no-machine';
    expect(await confirmPowerAction('shutdown')).toBe(true);
    expect(dialogs.current).toBeNull();
  });
});

describe('loading a checkpoint over a live machine', () => {
  beforeEach(() => {
    dialogs.current = null;
  });

  it('asks first, running or paused, and says what goes', async () => {
    for (const status of ['running', 'paused'] as const) {
      machine.status = status;
      const answer = confirmLoadCheckpoint('Base');
      expect(JSON.stringify(dialogs.current)).toContain('everything it wrote to its disks');
      answerConfirm(false);
      expect(await answer).toBe(false);
    }
  });

  it('does not ask with no machine to lose', async () => {
    machine.status = 'no-machine';
    expect(await confirmLoadCheckpoint('Base')).toBe(true);
    expect(dialogs.current).toBeNull();
  });
});
