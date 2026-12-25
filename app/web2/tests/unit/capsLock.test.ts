import { describe, it, expect, vi } from 'vitest';

vi.mock('@/bus/emulator', () => ({ setCapsLock: vi.fn() }));

const { capsLockTarget } = await import('@/lib/capslock');

describe('capsLockTarget', () => {
  it('keeps a chip latch while the host Caps Lock stays off (E2-01)', () => {
    // Keyboard without Caps Lock: every event reports "off"
    expect(capsLockTarget(false, false, true)).toBeNull();
    expect(capsLockTarget(false, null, true)).toBeNull();
  });

  it('follows a change of the host Caps Lock', () => {
    expect(capsLockTarget(true, false, false)).toBe(true);
    expect(capsLockTarget(false, true, true)).toBe(false);
    // The latch already says what the host now says: nothing to do
    expect(capsLockTarget(true, false, true)).toBeNull();
  });

  it('takes a lit host Caps Lock on the first event', () => {
    expect(capsLockTarget(true, null, false)).toBe(true);
    expect(capsLockTarget(false, null, false)).toBeNull();
  });

  it('lets the chip release a latch the host set, until the host changes again', () => {
    // Host lit, chip clicked off: further events with the host still lit leave it off
    expect(capsLockTarget(true, true, false)).toBeNull();
    // Host turned off and on again: on
    expect(capsLockTarget(false, true, false)).toBeNull();
    expect(capsLockTarget(true, false, false)).toBe(true);
  });
});
