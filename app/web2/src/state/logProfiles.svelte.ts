// Loading and unloading the Logs panel's profile (logstore/profile.ts) from
// the UI: an in-tree one by name, or a JSON file the user picks; and the
// panel's exports of records (CSV, JSON lines, Perfetto).  One profile is
// loaded at a time; loading another unloads the first.

import {
  builtinProfiles,
  loadProfile,
  unloadProfile,
  validateProfile,
  type Profile,
  type ProfileHost,
} from '@/logstore/profile';
import { lookupFromMeta, toCsv, toJsonLines, toPerfetto } from '@/logstore/export';
import { logViews } from './logViews.svelte';
import { logStore, logQuery } from './logStore.svelte';
import { showNotification } from './toasts.svelte';
import { saveBlob } from '@/lib/saveBlob';
import { compactLocalStamp } from '@/lib/time';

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

// --- Exports ------------------------------------------------------------

export type LogExportFormat = 'csv' | 'jsonl' | 'perfetto';

// The most records an export writes
const EXPORT_LIMIT = 2_000_000;

// Saves the records of `streams` (the table's filters) over the timeline's
// window (or all the store holds)
export async function exportLogs(format: LogExportFormat, streams: number[]): Promise<void> {
  const meta = logStore.meta;
  if (!meta || !streams.length) {
    showNotification('No records to export', 'error');
    return;
  }
  const w = logViews.window;
  const rows = await logQuery.rows({
    streams,
    t0: w?.t0,
    t1: w?.t1,
    limit: EXPORT_LIMIT,
    anchor: 'start',
  });
  const look = lookupFromMeta(meta);
  const stamp = compactLocalStamp();
  let text: string;
  let type = 'text/plain';
  let name: string;
  if (format === 'csv') {
    text = toCsv(rows, look);
    type = 'text/csv';
    name = `logs-${stamp}.csv`;
  } else if (format === 'jsonl') {
    text = toJsonLines(rows, look);
    type = 'application/x-ndjson';
    name = `logs-${stamp}.jsonl`;
  } else {
    const t0 = w?.t0 ?? meta.tmin;
    const t1 = w?.t1 ?? meta.tmax;
    const spans = await logQuery.spansIn({
      t0,
      t1,
      streams,
      limit: EXPORT_LIMIT,
      withValues: true,
    });
    text = toPerfetto(rows, spans, look, t1);
    type = 'application/json';
    name = `logs-${stamp}.perfetto.json`;
  }
  saveBlob(new Blob([text], { type }), name);
  if (rows.length >= EXPORT_LIMIT)
    showNotification(
      `Exported the first ${EXPORT_LIMIT} records; narrow the window for the rest`,
      'warning',
    );
}
