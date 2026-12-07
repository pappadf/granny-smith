// Loading and unloading the Logs panel's profile (logstore/profile.ts) from
// the UI: an in-tree one by name, or a JSON file the user picks.  One
// profile is loaded at a time; loading another unloads the first.  The
// exports are in logExport.svelte.ts.

import {
  builtinProfiles,
  loadProfile,
  unloadProfile,
  validateProfile,
  type Profile,
  type ProfileHost,
} from '@/logstore/profile';
import { logViews } from './logViews.svelte';
import { showNotification } from './toasts.svelte';
import { saveBlob } from '@/lib/saveBlob';

// The emulator, as the loader sees it
async function host(): Promise<ProfileHost> {
  const { gsEval, gsOk, gsErrorText } = await import('@/bus/emulator');
  return {
    eval: (path, args) => gsEval(path, args),
    ok: (v) => gsOk(v as never),
    errorText: (v) => gsErrorText(v as never),
  };
}

// Loads a profile, replacing the loaded one
export async function useProfile(p: Profile): Promise<void> {
  const { isModuleReady } = await import('@/bus/emulator');
  if (!isModuleReady()) {
    showNotification('Boot a machine before loading a profile', 'error');
    return;
  }
  await dropProfile();
  const h = await host();
  const loaded = await loadProfile(h, p);
  logViews.loaded = loaded;
  if (loaded.warnings.length)
    showNotification(`${p.name}: ${loaded.warnings.join('; ')}`, 'warning');
  else
    showNotification(
      `Loaded ${p.name}: ${loaded.levels.length} levels, ${loaded.logpoints.length} logpoints`,
      'info',
    );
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
export async function dropProfile(): Promise<void> {
  const loaded = logViews.loaded;
  if (!loaded) return;
  logViews.loaded = null;
  const { isModuleReady } = await import('@/bus/emulator');
  if (isModuleReady()) await unloadProfile(await host(), loaded);
}

// Saves the loaded profile as a JSON file (to edit and load again)
export function saveProfile(): void {
  const p = logViews.loaded?.profile;
  if (!p) return;
  const blob = new Blob([JSON.stringify(p, null, 2) + '\n'], { type: 'application/json' });
  saveBlob(blob, `${p.name.replace(/[^A-Za-z0-9_-]+/g, '-')}.json`);
}
