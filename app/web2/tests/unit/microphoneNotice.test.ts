// The "recording, but no microphone" notice (state/microphone.svelte.ts):
// once at a time, however often the guest switches its input on (E5-08).

import { describe, it, expect, beforeEach } from 'vitest';
import { onAudioInState, microphone } from '@/state/microphone.svelte';
import { machine } from '@/state/machine.svelte';
import { toasts, _resetForTests as resetToasts, dismissToast } from '@/state/toasts.svelte';

const NOTICE = /recording, but no microphone is connected/;
const notices = () => [...toasts.active, ...toasts.queued].filter((t) => NOTICE.test(t.msg));

describe('no-microphone notice', () => {
  beforeEach(() => {
    resetToasts();
    machine.audioIn = true;
    microphone.enabled = false;
    onAudioInState(false);
  });

  it('is shown once while the guest switches its input on and off', () => {
    for (let i = 0; i < 3; i++) {
      onAudioInState(true);
      onAudioInState(false);
    }
    expect(notices()).toHaveLength(1);
  });

  it('is shown again once the first is gone', () => {
    onAudioInState(true);
    onAudioInState(false);
    dismissToast(notices()[0].id);
    onAudioInState(true);
    expect(notices()).toHaveLength(1);
  });
});
