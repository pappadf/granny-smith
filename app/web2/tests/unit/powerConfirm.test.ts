import { describe, it, expect, beforeEach } from 'vitest';
import { confirmPowerAction } from '@/state/powerConfirm';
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
