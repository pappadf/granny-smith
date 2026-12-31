// Per-machine identity for the checkpoint directory layout
// (/opfs/checkpoints/<id>-<created>/).
// The id+timestamp pair lives in localStorage; the C side reads it via
// `machine.register(id, created)` so it can root delta/journal files
// underneath the right directory.

import { utcCompactStamp } from './time';
import { KEYS, readLS, writeLS } from './storage';

const KEY = KEYS.checkpointMachine;

export interface MachineIdentity {
  id: string;
  created: string;
}

// 8 random bytes encoded as 16 hex characters.
function randomId(): string {
  const bytes = new Uint8Array(8);
  crypto.getRandomValues(bytes);
  return [...bytes].map((b) => b.toString(16).padStart(2, '0')).join('');
}

// Compact ISO 8601 UTC: "20260430T153045Z".
export function nowStamp(): string {
  return utcCompactStamp();
}

function read(): MachineIdentity | null {
  try {
    const raw = readLS(KEY);
    if (!raw) return null;
    const parsed = JSON.parse(raw) as Partial<MachineIdentity>;
    if (parsed && typeof parsed.id === 'string' && typeof parsed.created === 'string') {
      return { id: parsed.id, created: parsed.created };
    }
  } catch {
    // Malformed JSON or localStorage unavailable.
  }
  return null;
}

function write(m: MachineIdentity): void {
  writeLS(KEY, JSON.stringify(m));
}

// The identity this tab claimed (claimMachine), when it claimed one: what
// every caller of getOrCreateMachine is to use from then on.
let claimed: MachineIdentity | null = null;

// Return the existing machine record, minting one (and persisting it) if none.
// After claimMachine, the identity this tab claimed.
export function getOrCreateMachine(): MachineIdentity {
  if (claimed) return claimed;
  const existing = read();
  if (existing) return existing;
  const fresh: MachineIdentity = { id: randomId(), created: nowStamp() };
  write(fresh);
  return fresh;
}

// Replace the persisted machine record with a fresh one and return it.
// The C side does not support in-process rotation; callers typically
// follow this with location.reload().
export function rotateMachine(): MachineIdentity {
  const fresh: MachineIdentity = { id: randomId(), created: nowStamp() };
  write(fresh);
  return fresh;
}

// --- One machine per tab ---------------------------------------------------
//
// Every tab of the page shares localStorage, so a second tab would take the
// first one's identity: offered the first tab's live autosave (whose disks
// the other tab holds open), its Start fresh would delete that autosave, and
// both tabs would write one checkpoint directory.  A tab holds a Web Lock named after the identity
// it runs under for as long as it lives; a tab that finds the lock taken
// runs under an identity of its own instead, kept in sessionStorage so a
// reload of that tab finds its own autosave again.  Which machine a second
// tab should show is a product decision this does not make: it starts with
// none, and says why.

const SESSION_KEY = 'gs.checkpoint.machine.tab';

function lockName(m: MachineIdentity): string {
  return `gs-machine:${m.id}-${m.created}`;
}

// Hold the lock named for `m` until the page goes, if no other tab holds it.
// Resolves to whether this tab got it; true when the browser has no Web
// Locks (nothing can be told apart then, as before).
async function tryHold(m: MachineIdentity): Promise<boolean> {
  const locks = (globalThis.navigator as Navigator | undefined)?.locks;
  if (!locks?.request) return true;
  return new Promise<boolean>((resolve) => {
    locks
      .request(lockName(m), { ifAvailable: true }, (lock) => {
        resolve(lock !== null);
        // Held for the page's lifetime: the promise never settles.
        return lock ? new Promise<void>(() => {}) : undefined;
      })
      .catch(() => resolve(true));
  });
}

function readSession(): MachineIdentity | null {
  try {
    const raw = sessionStorage.getItem(SESSION_KEY);
    if (!raw) return null;
    const p = JSON.parse(raw) as Partial<MachineIdentity>;
    if (typeof p.id === 'string' && typeof p.created === 'string')
      return { id: p.id, created: p.created };
  } catch {
    // Malformed, or sessionStorage unavailable
  }
  return null;
}

function writeSession(m: MachineIdentity): void {
  try {
    sessionStorage.setItem(SESSION_KEY, JSON.stringify(m));
  } catch {
    // Best effort: the tab still runs under it, a reload just will not find it
  }
}

// Claim the identity this tab runs under (once, before machine.register).
// `shared` says another tab of this browser holds the stored identity, so
// this one runs a separate machine with its own saved state.
export async function claimMachine(): Promise<{ identity: MachineIdentity; shared: boolean }> {
  if (claimed) return { identity: claimed, shared: false };
  // A tab that already ran under an identity of its own keeps it
  const own = readSession();
  if (own && (await tryHold(own))) {
    claimed = own;
    return { identity: own, shared: false };
  }
  const stored = getOrCreateMachine();
  if (await tryHold(stored)) {
    claimed = stored;
    return { identity: stored, shared: false };
  }
  // Another tab holds it (and the one a duplicated tab copied, if any)
  const fresh: MachineIdentity = { id: randomId(), created: nowStamp() };
  await tryHold(fresh);
  writeSession(fresh);
  claimed = fresh;
  return { identity: fresh, shared: true };
}

// Whether the machine directory `dirName` (`<id>-<created>`) belongs to a
// machine another tab is running: its autosave is that tab's live state,
// which this tab must neither load (its disks are held open there) nor
// delete.
export async function heldByAnotherTab(dirName: string): Promise<boolean> {
  if (claimed && `${claimed.id}-${claimed.created}` === dirName) return false;
  const locks = (globalThis.navigator as Navigator | undefined)?.locks;
  if (!locks?.query) return false;
  try {
    const { held } = await locks.query();
    return (held ?? []).some((l) => l.name === `gs-machine:${dirName}`);
  } catch {
    return false;
  }
}

// Whether another tab runs the machine with this id, whenever it was created.
export async function runningInAnotherTab(id: string): Promise<boolean> {
  if (claimed?.id === id) return false;
  const locks = (globalThis.navigator as Navigator | undefined)?.locks;
  if (!locks?.query) return false;
  try {
    const { held } = await locks.query();
    return (held ?? []).some((l) => l.name?.startsWith(`gs-machine:${id}-`));
  } catch {
    return true; // cannot tell: assume it may
  }
}

// Tests only: forget the claim.
export function resetMachineClaimForTests(): void {
  claimed = null;
}
