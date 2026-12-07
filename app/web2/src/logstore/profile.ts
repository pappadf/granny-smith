// Profiles: a view's rules plus the logpoints and levels it needs, as one
// JSON document shared by the Timeline, Sequence and Pivot views.  All
// guest-OS knowledge lives in profiles; the emulator knows nothing of what
// a profile's addresses mean.
//
// Loading a profile sets its levels (by class, role or path), installs its
// logpoints and hands its rules to the views; unloading removes the
// logpoints it installed and returns its levels to inheriting.  A rule that
// matches nothing draws nothing, so a wrong profile is harmless.

import type { PivotConfig } from '@granny-smith/pivot';
import type { SiteInfo, SourceInfo } from './types';

export const PROFILE_VERSION = 1;

// Where a logpoint sits: an address, or the handler a trap dispatches to now
export type LogpointAddr = number | string | { trap: number | string };

// One logpoint, as machine.debug.logpoints.add takes it
export interface LogpointSpec {
  addr: LogpointAddr;
  mode?: string; // pc (default), read, write, rw
  width?: string;
  end?: number;
  message?: string;
  level?: number;
  name?: string;
  value?: number;
  space?: string;
  kind?: 'instant' | 'state' | 'counter';
  field?: string;
  fields?: Record<string, string>;
  sample?: number;
  call?: boolean;
  // Install only on these machines (machine.id); all when absent
  models?: string[];
}

// A level setting: exactly one of class, role or path
export interface LevelSpec {
  class?: string;
  role?: string;
  path?: string;
  level: number;
}

// Which records a rule applies to; every given part must match.  `source`
// is an object path, `*` matching any run of characters.
export interface Match {
  cls?: string;
  event?: string;
  source?: string;
}

// A timeline rule: how the records it matches are drawn
export interface LaneRule {
  match: Match;
  // Draw them as this kind instead of their declared one
  kind?: 'instant' | 'state' | 'span' | 'counter';
  // A state's or counter's value field (a logpoint's, say)
  field?: string;
  // One sub-lane per value of this field
  split?: string;
  // The lane's name
  lane?: string;
  // Colour by a field; for a span, of its begin record or of the record that
  // closed it (how a task's run ended)
  colorBy?: string;
  colorFrom?: 'begin' | 'end';
  // Fields shown inside a span (a template: "{op} {lba}")
  label?: string;
  hidden?: boolean;
}

// Markers across the lanes, from records of any source (the user's clicks)
export interface MarkerRule {
  match: Match;
  label?: string; // template
  color?: string;
}

// Nest a span under the span of another source that contains it in time,
// where the core cannot know the parent (a guest call around a bus command)
export interface ContainRule {
  inner: Match;
  outer: Match;
}

export interface Profile {
  v: number;
  name: string;
  doc?: string;
  levels?: LevelSpec[];
  logpoints?: LogpointSpec[];
  // Display names: per field (or 'source'), per value
  names?: Record<string, Record<string, string>>;
  timeline?: {
    lanes?: LaneRule[];
    markers?: MarkerRule[];
    contain?: ContainRule[];
    frames?: boolean; // show the frame lane
  };
  pivot?: {
    streams?: Match[]; // the records the pivot reads; every stream when absent
    asOf?: { name: string; match: Match; field: string }[]; // as-of joined attributes
    config?: PivotConfig;
  };
  sequence?: {
    depth?: number;
    time?: 'scaled' | 'compressed';
  };
}

// --- Validation --------------------------------------------------------------

export type ProfileResult = { ok: true; profile: Profile } | { ok: false; errors: string[] };

const isObj = (v: unknown): v is Record<string, unknown> =>
  !!v && typeof v === 'object' && !Array.isArray(v);

// Checks a parsed JSON document is a profile this version reads
export function validateProfile(input: unknown): ProfileResult {
  const errors: string[] = [];
  if (!isObj(input)) return { ok: false, errors: ['a profile is a JSON object'] };
  if (input.v !== PROFILE_VERSION) errors.push(`v must be ${PROFILE_VERSION}`);
  if (typeof input.name !== 'string' || !input.name) errors.push('name is required');
  const arr = (k: string): unknown[] => {
    const v = input[k];
    if (v === undefined) return [];
    if (!Array.isArray(v)) {
      errors.push(`${k} must be a list`);
      return [];
    }
    return v;
  };
  arr('levels').forEach((l, i) => {
    if (!isObj(l)) return errors.push(`levels[${i}] is not an object`);
    const keys = ['class', 'role', 'path'].filter((k) => typeof l[k] === 'string' && l[k]);
    if (keys.length !== 1) errors.push(`levels[${i}]: give exactly one of class, role or path`);
    if (typeof l.level !== 'number') errors.push(`levels[${i}]: level must be a number`);
  });
  arr('logpoints').forEach((p, i) => {
    if (!isObj(p)) return errors.push(`logpoints[${i}] is not an object`);
    const a = p.addr;
    const okAddr =
      typeof a === 'number' ||
      (typeof a === 'string' && /^(0x)?[0-9a-f]+$/i.test(a)) ||
      (isObj(a) && (typeof a.trap === 'number' || typeof a.trap === 'string'));
    if (!okAddr) errors.push(`logpoints[${i}]: addr must be a number, a hex string or {trap}`);
  });
  if (input.timeline !== undefined && !isObj(input.timeline))
    errors.push('timeline must be an object');
  if (input.pivot !== undefined && !isObj(input.pivot)) errors.push('pivot must be an object');
  return errors.length ? { ok: false, errors } : { ok: true, profile: input as unknown as Profile };
}

// --- Matching -----------------------------------------------------------------

// A glob ('*' any run) as a regular expression, cached
const globs = new Map<string, RegExp>();
function glob(pattern: string): RegExp {
  let re = globs.get(pattern);
  if (!re) {
    re = new RegExp(
      '^' +
        pattern
          .split('*')
          .map((p) => p.replace(/[.+?^${}()|[\]\\]/g, '\\$&'))
          .join('.*') +
        '$',
    );
    globs.set(pattern, re);
  }
  return re;
}

// Whether a stream's site and source match
export function matches(m: Match, site: SiteInfo, source: SourceInfo | undefined): boolean {
  const cls = source?.cls || site.cls;
  if (m.cls && m.cls !== cls && m.cls !== site.cls) return false;
  if (m.event && m.event !== site.event) return false;
  if (m.source && !glob(m.source).test(source?.path ?? '')) return false;
  return true;
}

// The display name of a value of `field` (or of a source path)
export function displayName(p: Profile | null | undefined, field: string, value: string): string {
  return p?.names?.[field]?.[value] ?? value;
}

// --- Load and unload -------------------------------------------------------

// What the loader needs of the emulator (gsEval and its error test)
export interface ProfileHost {
  eval(path: string, args?: unknown[] | Record<string, unknown>): Promise<unknown>;
  ok(v: unknown): boolean;
  errorText(v: unknown): string;
}

// A loaded profile and what loading it did
export interface LoadedProfile {
  profile: Profile;
  logpoints: number[]; // ids of the logpoints it installed
  levels: LevelSpec[]; // the settings it made
  warnings: string[];
}

// The 68K toolbox trap table: $0C00 (512 entries) on the 128K-ROM
// machines, $0E00 (1024 entries) from the SE and the II on
const SMALL_TRAP_TABLE = new Set(['plus', 'mac512ke']);

// The handler a trap dispatches to now
async function trapAddress(host: ProfileHost, trap: number, model: string): Promise<number | null> {
  const os = (trap & 0x0800) === 0;
  const index = os ? trap & 0xff : trap & 0x3ff;
  const base = os ? 0x0400 : SMALL_TRAP_TABLE.has(model) ? 0x0c00 : 0x0e00;
  const v = await host.eval('machine.memory.peek.l', [base + 4 * index]);
  return typeof v === 'number' && v !== 0 && v !== 0xffffffff ? v : null;
}

// A trap's word: a number, or hex text ("0xA815")
function trapWord(t: number | string): number | null {
  if (typeof t === 'number') return t;
  return /^(0x)?[0-9a-f]+$/i.test(t) ? parseInt(t, 16) : null;
}

// The ids of the logpoints installed now
async function logpointIds(host: ProfileHost): Promise<number[]> {
  const ids = await host.eval('machine.debug.logpoints.meta.indices', ['entries']);
  return Array.isArray(ids) ? ids.map(Number).filter((n) => Number.isFinite(n)) : [];
}

// Loads a profile: its levels, then its logpoints
export async function loadProfile(host: ProfileHost, profile: Profile): Promise<LoadedProfile> {
  const loaded: LoadedProfile = { profile, logpoints: [], levels: [], warnings: [] };
  for (const l of profile.levels ?? []) {
    const r = await host.eval('log.set', { ...l });
    if (host.ok(r)) loaded.levels.push(l);
    else loaded.warnings.push(`level ${l.class ?? l.role ?? l.path}: ${host.errorText(r)}`);
  }
  if (!profile.logpoints?.length) return loaded;
  const model = String((await host.eval('machine.id')) ?? '');
  for (const spec of profile.logpoints) {
    if (spec.models && !spec.models.includes(model)) continue;
    let addr: number | null;
    if (typeof spec.addr === 'number') addr = spec.addr;
    else if (typeof spec.addr === 'string') addr = parseInt(spec.addr, 16);
    else {
      const word = trapWord(spec.addr.trap);
      addr = word === null ? null : await trapAddress(host, word, model);
      if (addr === null) {
        loaded.warnings.push(
          `trap ${String(spec.addr.trap)}: no handler found on ${model || 'this machine'}`,
        );
        continue;
      }
    }
    const args: Record<string, unknown> = { ...spec, addr };
    delete args.models;
    const before = new Set(await logpointIds(host));
    const r = await host.eval('machine.debug.logpoints.add', args);
    if (!host.ok(r)) {
      loaded.warnings.push(
        `logpoint ${spec.name ?? '0x' + addr.toString(16)}: ${host.errorText(r)}`,
      );
      continue;
    }
    for (const id of await logpointIds(host)) if (!before.has(id)) loaded.logpoints.push(id);
  }
  return loaded;
}

// Undoes what loading did: removes its logpoints, its levels inherit again
export async function unloadProfile(host: ProfileHost, loaded: LoadedProfile): Promise<void> {
  for (const id of loaded.logpoints)
    await host.eval(`machine.debug.logpoints.entries[${id}].remove`);
  for (const l of loaded.levels) {
    const key = l.class ? { class: l.class } : l.role ? { role: l.role } : { path: l.path };
    await host.eval('log.set', { ...key, level: 'inherit' });
  }
}

// --- In-tree profiles ---------------------------------------------------------

const builtins = import.meta.glob('./profiles/*.json', {
  eager: true,
  import: 'default',
}) as Record<string, unknown>;

// The profiles that ship with the UI, by name
export function builtinProfiles(): Profile[] {
  const out: Profile[] = [];
  for (const v of Object.values(builtins)) {
    const r = validateProfile(v);
    if (r.ok) out.push(r.profile);
  }
  return out.sort((a, b) => a.name.localeCompare(b.name));
}
