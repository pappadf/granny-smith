// Helpers for the Checkpoints panel view. Per docs/checkpointing.md, every
// checkpoint lives in a per-machine dir whose name is `<id>-<created>`:
//   <id>      — 16 hex chars (8 random bytes)
//   <created> — compact ISO 8601 (YYYYMMDDTHHMMSSZ)
// The dir also contains state.checkpoint (the quick-save) and a manifest.json
// the core writes (`machine: {model, ram_bytes}`, the build, the images); the
// UI adds a `label` to it.

import { formatRamKb } from './machine';
import { localStamp } from './time';

export interface ParsedCheckpointDir {
  id: string;
  created: string;
}

const DIR_RE = /^([0-9a-f]{16})-(\d{8}T\d{6}Z)$/;

export function parseCheckpointDirName(name: string): ParsedCheckpointDir | null {
  const m = DIR_RE.exec(name);
  if (!m) return null;
  return { id: m[1], created: m[2] };
}

// "YYYY-MM-DD HH:MM" in local time (with `seconds`, ":SS" too): the one
// clock the Checkpoints panel shows, in its names and its Date column alike
// (the stamps are UTC; the names a user creates were local).
export const formatLocalStamp = localStamp;

// Format a compact ISO 8601 timestamp (YYYYMMDDTHHMMSSZ) into a human label
// suitable for the Checkpoints table when no manifest is present.
export function formatCheckpointLabel(created: string): string {
  const d = checkpointCreatedToDate(created);
  return d ? `Checkpoint ${formatLocalStamp(d)}` : `Checkpoint ${created}`;
}

// Convert compact ISO 8601 back to a sortable Date.
export function checkpointCreatedToDate(created: string): Date | null {
  const m = /^(\d{4})(\d{2})(\d{2})T(\d{2})(\d{2})(\d{2})Z$/.exec(created);
  if (!m) return null;
  return new Date(
    Date.UTC(
      parseInt(m[1], 10),
      parseInt(m[2], 10) - 1,
      parseInt(m[3], 10),
      parseInt(m[4], 10),
      parseInt(m[5], 10),
      parseInt(m[6], 10),
    ),
  );
}

// The manifest's `machine`: the core writes `{model, ram_bytes}`; manifests
// written by older builds of this UI hold the model as a plain string.
export function manifestMachine(m: unknown): { model: string; ramBytes: number } | null {
  if (typeof m === 'string' && m) return { model: m, ramBytes: 0 };
  if (m && typeof m === 'object') {
    const o = m as { model?: unknown; ram_bytes?: unknown };
    if (typeof o.model === 'string' && o.model) {
      return { model: o.model, ramBytes: typeof o.ram_bytes === 'number' ? o.ram_bytes : 0 };
    }
  }
  return null;
}

// "Macintosh Plus · 4 MB" (the RAM left out when unknown).
export function describeMachine(name: string, ramBytes: number): string {
  if (ramBytes <= 0) return name;
  return `${name} · ${formatRamKb(ramBytes / 1024)}`;
}

// The debug points a machine had, by kind (bus/checkpoint.ts debugPointCounts)
export interface DebugPointCounts {
  breakpoints: number;
  watchpoints: number;
  logpoints: number;
}

// "2 breakpoints and 1 watchpoint", or '' when there were none: what a
// checkpoint load removed with the machine it replaced.
export function droppedPointsText(c: DebugPointCounts): string {
  const parts: string[] = [];
  const say = (n: number, one: string) => {
    if (n > 0) parts.push(`${n} ${one}${n === 1 ? '' : 's'}`);
  };
  say(c.breakpoints, 'breakpoint');
  say(c.watchpoints, 'watchpoint');
  say(c.logpoints, 'logpoint');
  if (parts.length <= 1) return parts.join('');
  return `${parts.slice(0, -1).join(', ')} and ${parts[parts.length - 1]}`;
}
