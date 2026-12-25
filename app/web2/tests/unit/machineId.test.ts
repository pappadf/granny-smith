import { describe, it, expect, beforeEach, afterEach, vi } from 'vitest';
import {
  claimMachine,
  getOrCreateMachine,
  heldByAnotherTab,
  resetMachineClaimForTests,
  rotateMachine,
} from '@/lib/machineId';

beforeEach(() => {
  localStorage.clear();
  sessionStorage.clear();
  resetMachineClaimForTests();
  vi.useRealTimers();
});

describe('machineId', () => {
  it('mints a fresh identity on first call', () => {
    const m = getOrCreateMachine();
    expect(m.id).toMatch(/^[0-9a-f]{16}$/);
    expect(m.created).toMatch(/^\d{8}T\d{6}Z$/);
  });

  it('returns the same identity on subsequent calls', () => {
    const a = getOrCreateMachine();
    const b = getOrCreateMachine();
    expect(b).toEqual(a);
  });

  it('persists across reads via localStorage', () => {
    const a = getOrCreateMachine();
    const raw = localStorage.getItem('gs.checkpoint.machine');
    expect(raw).not.toBeNull();
    const parsed = JSON.parse(raw!);
    expect(parsed.id).toBe(a.id);
    expect(parsed.created).toBe(a.created);
  });

  it('rotateMachine writes a new identity', () => {
    const a = getOrCreateMachine();
    const b = rotateMachine();
    expect(b.id).not.toBe(a.id);
    const c = getOrCreateMachine();
    expect(c.id).toBe(b.id);
  });

  it('recovers gracefully from malformed localStorage', () => {
    localStorage.setItem('gs.checkpoint.machine', 'not json');
    const m = getOrCreateMachine();
    expect(m.id).toMatch(/^[0-9a-f]{16}$/);
  });
});

// E1-14 / E2-13: two tabs share localStorage.  A Web Lock per identity
// tells them apart: the second tab runs under an identity of its own.
describe('claimMachine', () => {
  // A minimal navigator.locks: held names, ifAvailable, query
  function fakeLocks(held: Set<string>) {
    return {
      async request(
        name: string,
        _opts: { ifAvailable: boolean },
        cb: (lock: { name: string } | null) => unknown,
      ) {
        if (held.has(name)) return cb(null);
        held.add(name);
        void cb({ name });
      },
      async query() {
        return { held: [...held].map((name) => ({ name })) };
      },
    };
  }

  afterEach(() => {
    // @ts-expect-error test cleanup of the stub
    delete navigator.locks;
  });

  it('the first tab runs the stored machine', async () => {
    const held = new Set<string>();
    Object.defineProperty(navigator, 'locks', { value: fakeLocks(held), configurable: true });
    const stored = getOrCreateMachine();
    const { identity, shared } = await claimMachine();
    expect(shared).toBe(false);
    expect(identity).toEqual(stored);
    expect(held.has(`gs-machine:${stored.id}-${stored.created}`)).toBe(true);
  });

  it('a second tab gets its own identity, and leaves the stored one alone', async () => {
    const stored = getOrCreateMachine();
    const held = new Set<string>([`gs-machine:${stored.id}-${stored.created}`]);
    Object.defineProperty(navigator, 'locks', { value: fakeLocks(held), configurable: true });
    const { identity, shared } = await claimMachine();
    expect(shared).toBe(true);
    expect(identity.id).not.toBe(stored.id);
    // every later caller in this tab gets it, and the stored one is unchanged
    expect(getOrCreateMachine()).toEqual(identity);
    expect(JSON.parse(localStorage.getItem('gs.checkpoint.machine')!).id).toBe(stored.id);
    // the other tab's directory is held elsewhere; this tab's own is not
    expect(await heldByAnotherTab(`${stored.id}-${stored.created}`)).toBe(true);
    expect(await heldByAnotherTab(`${identity.id}-${identity.created}`)).toBe(false);
    // a reload of this tab comes back to its own identity
    resetMachineClaimForTests();
    held.delete(`gs-machine:${identity.id}-${identity.created}`);
    const again = await claimMachine();
    expect(again.identity).toEqual(identity);
  });
});
