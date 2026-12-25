import { describe, it, expect, beforeEach } from 'vitest';
import { dispatchCoreEvent } from '@/bus/emulator';
import { EVT_STATE } from '@/bus/mailbox';
import { machine } from '@/state/machine.svelte';

// The core's `screen` state event: a display's geometry, or (present: false)
// that the machine has none, with the reason the boot left a card's seat
// empty when there is one (E2-14).
describe('the screen state event', () => {
  beforeEach(() => {
    machine.screen.width = 640;
    machine.screen.height = 870;
    machine.screen.present = true;
    machine.screen.why = '';
  });

  it('marks a machine with no display, keeping the last shape', () => {
    dispatchCoreEvent(
      EVT_STATE,
      '{"event":"screen","present":false,"why":"PCI slot 1: no expansion ROM available for the card"}',
    );
    expect(machine.screen.present).toBe(false);
    expect(machine.screen.why).toBe('PCI slot 1: no expansion ROM available for the card');
    expect(machine.screen.width).toBe(640);
    expect(machine.screen.height).toBe(870);
  });

  it('a geometry clears the mark', () => {
    dispatchCoreEvent(EVT_STATE, '{"event":"screen","present":false,"why":"x"}');
    dispatchCoreEvent(
      EVT_STATE,
      '{"event":"screen","present":true,"width":512,"height":342,"par_w":1,"par_h":1}',
    );
    expect(machine.screen.present).toBe(true);
    expect(machine.screen.why).toBe('');
    expect(machine.screen.width).toBe(512);
  });
});
