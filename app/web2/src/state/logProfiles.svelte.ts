// Loading and unloading the Logs panel's profile (logstore/profile.ts) from
// the UI: an in-tree one by name, or a JSON file the user picks.  One
// profile is loaded at a time; loading another unloads the first.  The
// exports are in logExport.svelte.ts.

import { untrack } from 'svelte';
import {
  builtinProfiles,
  loadProfile,
  syncProfile,
  unloadProfile,
  validateProfile,
  waitingLogpoints,
  type LoadedProfile,
  type Profile,
  type ProfileHost,
} from '@/logstore/profile';
import { setDisplayNames } from '@/logstore/render';
import { activeProfile, logViews } from './logViews.svelte';
import { logStore } from './logStore.svelte';
import { machine } from './machine.svelte';
import { showNotification } from './toasts.svelte';
import { saveBlob } from '@/lib/saveBlob';

// The Table's and the tooltips' text names values as the loaded profile does
setDisplayNames(() => activeProfile()?.names);

// How often a loaded profile looks for a new machine, or for the trap
// handlers its waiting logpoints need
const SYNC_MS = 2000;

// The loaded profile as the loader keeps it (logViews.loaded is the views'
// copy), and the log epoch whose waiting logpoints the user was told of
let current: LoadedProfile | null = null;
let toldEpoch: number | null = null;
let timer: ReturnType<typeof setInterval> | null = null;
let watching = false;

// Loads, syncs and unloads run one at a time, in order
let queue: Promise<void> = Promise.resolve();
function serial(job: () => Promise<void>): Promise<void> {
  queue = queue.then(job, job);
  return queue;
}

// The emulator, as the loader sees it
async function host(): Promise<ProfileHost> {
  const { gsEval, gsOk, gsErrorText } = await import('@/bus/emulator');
  return {
    eval: (path, args) => gsEval(path, args),
    ok: (v) => gsOk(v as never),
    errorText: (v) => gsErrorText(v as never),
  };
}

// Whether the bridge to the core is up
async function ready(): Promise<boolean> {
  const { isModuleReady } = await import('@/bus/emulator');
  return isModuleReady();
}

// Follows the machine while a profile is loaded: a boot or a checkpoint
// load (machine state, the log epoch) syncs at once, a timer catches the
// rest; a profile dropped elsewhere (the shut-down) is forgotten
function watch(): void {
  if (watching || typeof window === 'undefined') return;
  watching = true;
  $effect.root(() => {
    $effect(() => {
      void machine.status;
      void machine.model;
      void logStore.meta?.epoch;
      const loaded = logViews.loaded;
      untrack(() => {
        if (!loaded && current) forget();
        else if (current) void serial(sync);
      });
    });
  });
}

// Drops the loader's state without touching the core (it was reset)
function forget(): void {
  current = null;
  toldEpoch = null;
  if (timer !== null) clearInterval(timer);
  timer = null;
}

// Installs what the loaded profile can install on the machine now, and
// tells of what failed and, once per machine, of what waits
async function sync(): Promise<void> {
  const loaded = current;
  if (!loaded || !(await ready())) return;
  const r = await syncProfile(await host(), loaded);
  const name = loaded.profile.name;
  if (r.warnings.length) showNotification(`${name}: ${r.warnings.join('; ')}`, 'warning');
  if (r.waiting.length && toldEpoch !== loaded.epoch) {
    toldEpoch = loaded.epoch;
    showNotification(
      `${name}: ${r.waiting.join(', ')} will be installed once the guest OS has set up its traps`,
      'info',
    );
  }
}

// "1 level", "2 levels"
function count(n: number, what: string): string {
  return `${n} ${what}${n === 1 ? '' : 's'}`;
}

// Loads a profile, replacing the loaded one: its levels at once, its
// logpoints now or once a machine is up
export function useProfile(p: Profile): Promise<void> {
  return serial(async () => {
    if (!(await ready())) {
      showNotification(
        'The emulator is still starting; load the profile again in a moment',
        'error',
      );
      return;
    }
    await drop();
    const loaded = await loadProfile(await host(), p);
    current = loaded;
    logViews.loaded = loaded;
    watch();
    if (timer === null) timer = setInterval(() => void serial(sync), SYNC_MS);
    const waiting = waitingLogpoints(loaded);
    const parts = [count(loaded.levels.length + loaded.deferred.length, 'level')];
    if (loaded.epoch === null) {
      if (waiting.length) parts.push(`${count(waiting.length, 'logpoint')} when a machine boots`);
    } else {
      parts.push(count(loaded.logpoints.length, 'logpoint'));
      if (waiting.length) {
        toldEpoch = loaded.epoch;
        parts.push(`${waiting.join(', ')} once the guest OS has set up its traps`);
      }
    }
    if (loaded.warnings.length)
      showNotification(`${p.name}: ${loaded.warnings.join('; ')}`, 'warning');
    showNotification(`Loaded ${p.name}: ${parts.join('; ')}`, 'info');
  });
}

// Loads an in-tree profile by name
export async function useBuiltinProfile(name: string): Promise<void> {
  const p = builtinProfiles().find((x) => x.name === name);
  if (p) await useProfile(p);
}

// Loads a profile from a JSON file
export async function useProfileFile(file: File): Promise<void> {
  let parsed: unknown;
  try {
    parsed = JSON.parse(await file.text());
  } catch (e) {
    showNotification(`${file.name} is not JSON: ${String(e)}`, 'error');
    return;
  }
  const r = validateProfile(parsed);
  if (!r.ok) {
    showNotification(`${file.name}: ${r.errors.join('; ')}`, 'error');
    return;
  }
  await useProfile(r.profile);
}

// Unloads the loaded profile: its logpoints go, its levels inherit again
export function dropProfile(): Promise<void> {
  return serial(drop);
}

// Unloads the loaded profile (in the queue)
async function drop(): Promise<void> {
  const loaded = current;
  forget();
  logViews.loaded = null;
  if (loaded && (await ready())) await unloadProfile(await host(), loaded);
}

// Saves the loaded profile as a JSON file (to edit and load again)
export function saveProfile(): void {
  const p = logViews.loaded?.profile;
  if (!p) return;
  const blob = new Blob([JSON.stringify(p, null, 2) + '\n'], { type: 'application/json' });
  saveBlob(blob, `${p.name.replace(/[^A-Za-z0-9_-]+/g, '-')}.json`);
}
