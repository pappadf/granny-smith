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
import { recordClass, type SiteInfo, type SourceInfo } from './types';

export const PROFILE_VERSION = 1;

// Hex text, as JSON has no hex numbers (an address, a range's end, a value)
const HEX = /^(0x)?[0-9a-f]+$/i;

// Where a logpoint sits: an address, or the handler a trap dispatches to now
export type LogpointAddr = number | string | { trap: number | string };

// One logpoint, as machine.debug.logpoints.add takes it
export interface LogpointSpec {
  addr: LogpointAddr;
  mode?: string; // pc (default), read, write, rw
  width?: string;
  end?: number | string; // a number or hex text, as addr
  message?: string;
  level?: number;
  name?: string;
  value?: number | string; // a number or hex text, as addr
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
      (typeof a === 'string' && HEX.test(a)) ||
      (isObj(a) && (typeof a.trap === 'number' || typeof a.trap === 'string'));
    if (!okAddr) errors.push(`logpoints[${i}]: addr must be a number, a hex string or {trap}`);
    for (const k of ['end', 'value']) {
      const v = p[k];
      if (v !== undefined && !(typeof v === 'number' || (typeof v === 'string' && HEX.test(v))))
        errors.push(`logpoints[${i}]: ${k} must be a number or a hex string`);
    }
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

// Whether a stream's site and source match, by the record's class
// (recordClass)
export function matches(m: Match, site: SiteInfo, source: SourceInfo | undefined): boolean {
  if (m.cls && m.cls !== recordClass(site, source)) return false;
  if (m.event && m.event !== site.event) return false;
  if (m.source && !glob(m.source).test(source?.path ?? '')) return false;
  return true;
}

// The display name of a value of `field` (or of a source path)
export function displayName(p: Profile | null | undefined, field: string, value: string): string {
  return p?.names?.[field]?.[value] ?? value;
}

// --- Load and unload -------------------------------------------------------
//
// Levels are the core's, kept across machines, so they are set at once (by
// path only where the objects exist: else when a machine is up).
// Logpoints belong to a machine: they are installed when one is up, and
// again on each new one (a boot, a checkpoint load: a new log epoch).  A
// trap's logpoint waits until the guest OS has its trap table
// (machine.debug.mac.os) and the trap a handler; syncProfile installs what
// can be installed now and is called again until nothing waits.

// What the loader needs of the emulator (gsEval and its error test)
export interface ProfileHost {
  eval(path: string, args?: unknown[] | Record<string, unknown>): Promise<unknown>;
  ok(v: unknown): boolean;
  errorText(v: unknown): string;
}

// A loaded profile and what loading it did
export interface LoadedProfile {
  profile: Profile;
  logpoints: number[]; // ids of the logpoints it installed on this machine
  levels: LevelSpec[]; // the settings it made
  stdout: boolean[]; // per setting, its console copy before (restored on unload)
  prior: (number | null)[]; // per setting, the level of its own before (null: none)
  // Trap logpoints as installed: re-placed when the OS patches the trap
  traps: { spec: number; id: number; addr: number }[];
  deferred: LevelSpec[]; // path settings waiting for a machine
  // The logpoint class's console copy before, when its logpoints turned it
  // off (null: untouched)
  logpointStdout: boolean | null;
  epoch: number | null; // the log epoch (machine) its logpoints are on
  todo: number[]; // indices of the logpoints still to install on it
  warnings: string[];
}

// What one sync did
export interface SyncResult {
  installed: number; // logpoints installed now
  waiting: string[]; // logpoints waiting for their trap's handler
  warnings: string[]; // logpoints (or deferred levels) that failed now
  machine: boolean; // whether a machine is up
}

// A number as the core answers it: a number, hex or decimal text
// ("0xcb84"), or a {value}
export function toNumber(v: unknown): number | null {
  if (typeof v === 'number') return Number.isFinite(v) ? v : null;
  if (typeof v === 'bigint') return Number(v);
  if (typeof v === 'string') {
    const t = v.trim();
    if (/^0x[0-9a-f]+$/i.test(t)) return parseInt(t.slice(2), 16);
    if (/^-?\d+$/.test(t)) return Number(t);
    return null;
  }
  if (v && typeof v === 'object' && 'value' in v) return toNumber((v as { value: unknown }).value);
  return null;
}

// The 68K toolbox trap table: $0C00 (512 entries) on the 128K-ROM
// machines, $0E00 (1024 entries) from the SE and the II on (Inside
// Macintosh IV-13, V)
const SMALL_TRAP_TABLE = new Set(['plus', 'mac512ke']);

// The handler a trap dispatches to now, or null while it has none
async function trapAddress(host: ProfileHost, trap: number, model: string): Promise<number | null> {
  const os = (trap & 0x0800) === 0;
  const small = SMALL_TRAP_TABLE.has(model);
  const index = os ? trap & 0xff : trap & (small ? 0x1ff : 0x3ff);
  const base = os ? 0x0400 : small ? 0x0c00 : 0x0e00;
  const v = toNumber(await host.eval('machine.memory.peek.l', [base + 4 * index]));
  return v !== null && v !== 0 && v !== 0xffffffff ? v >>> 0 : null;
}

// A trap's word: a number, or hex text ("0xA815")
function trapWord(t: number | string): number | null {
  if (typeof t === 'number') return t;
  return /^(0x)?[0-9a-f]+$/i.test(t) ? parseInt(t, 16) : null;
}

// The ids of the logpoints installed now
async function logpointIds(host: ProfileHost): Promise<number[]> {
  const ids = await host.eval('machine.debug.logpoints.meta.indices', ['entries']);
  if (!Array.isArray(ids)) return [];
  return ids.map(toNumber).filter((n): n is number => n !== null);
}

// A plain address: a number, or hex text with or without 0x
function plainAddress(a: number | string): number | null {
  if (typeof a === 'number') return a;
  return HEX.test(a) ? parseInt(a.replace(/^0x/i, ''), 16) : null;
}

// The running machine's model (machine.id), or null when there is none
async function machineModel(host: ProfileHost): Promise<string | null> {
  const id = await host.eval('machine.id');
  return host.ok(id) && typeof id === 'string' && id ? id : null;
}

// A logpoint's name for messages
function logpointLabel(spec: LogpointSpec): string {
  if (spec.name) return spec.name;
  const a = spec.addr;
  if (typeof a === 'object') return `trap ${String(a.trap)}`;
  return typeof a === 'number' ? '0x' + a.toString(16) : a;
}

// The console copy (stdout) of each class's gate, and of each role setting
// and the level each class and role has of its own (restored on unload)
async function stdoutNow(host: ProfileHost): Promise<{
  classes: Map<string, boolean>;
  roles: Map<string, boolean>;
  classLevels: Map<string, number>;
  roleLevels: Map<string, number>;
}> {
  const classes = new Map<string, boolean>();
  const roles = new Map<string, boolean>();
  const classLevels = new Map<string, number>();
  const roleLevels = new Map<string, number>();
  const r = await host.eval('log.levels', { all: true });
  if (!isObj(r)) return { classes, roles, classLevels, roleLevels };
  for (const g of Array.isArray(r.gates) ? r.gates : []) {
    if (!isObj(g)) continue;
    for (const c of Array.isArray(g.classes) ? g.classes : []) {
      if (typeof c !== 'string') continue;
      if (typeof g.stdout === 'boolean') classes.set(c, g.stdout);
      if (g.from === 'class' && typeof g.level === 'number') classLevels.set(c, g.level);
    }
  }
  for (const s of Array.isArray(r.roles) ? r.roles : []) {
    if (!isObj(s) || typeof s.role !== 'string') continue;
    if (typeof s.stdout === 'boolean') roles.set(s.role, s.stdout);
    if (typeof s.level === 'number') roleLevels.set(s.role, s.level);
  }
  return { classes, roles, classLevels, roleLevels };
}

// The key of a level setting (class, role or path), as log.set takes it
function levelKey(l: LevelSpec): Record<string, string> {
  if (l.class) return { class: l.class };
  if (l.role) return { role: l.role };
  return { path: l.path ?? '' };
}

// Makes one level setting, without the console copy (the Logs panel
// collects the records; a console copy of a busy class stalls the page)
async function setLevel(host: ProfileHost, l: LevelSpec): Promise<unknown> {
  return host.eval('log.set', { ...levelKey(l), level: l.level, stdout: false });
}

// Loads a profile: its levels at once, its logpoints if a machine is up
// (else at syncProfile once one is)
export async function loadProfile(host: ProfileHost, profile: Profile): Promise<LoadedProfile> {
  const loaded: LoadedProfile = {
    profile,
    logpoints: [],
    levels: [],
    stdout: [],
    prior: [],
    traps: [],
    deferred: [],
    logpointStdout: null,
    epoch: null,
    todo: [],
    warnings: [],
  };
  const up = (await machineModel(host)) !== null;
  const before = profile.levels?.length || profile.logpoints?.length ? await stdoutNow(host) : null;
  // Its logpoints' records go to the Logs panel, not the Terminal too
  if (profile.logpoints?.length) {
    const r = await host.eval('log.set', { class: 'logpoint', stdout: false });
    if (host.ok(r)) loaded.logpointStdout = before?.classes.get('logpoint') ?? true;
  }
  for (const l of profile.levels ?? []) {
    const r = await setLevel(host, l);
    if (host.ok(r)) {
      loaded.levels.push(l);
      // The default is on; a path's classes are not known here
      const was = l.class
        ? before?.classes.get(l.class)
        : l.role
          ? before?.roles.get(l.role)
          : true;
      loaded.stdout.push(was ?? true);
      loaded.prior.push(
        (l.class
          ? before?.classLevels.get(l.class)
          : l.role
            ? before?.roleLevels.get(l.role)
            : undefined) ?? null,
      );
    } else if (l.path && !up) loaded.deferred.push(l);
    else loaded.warnings.push(`level ${l.class ?? l.role ?? l.path}: ${host.errorText(r)}`);
  }
  const r = await syncProfile(host, loaded);
  loaded.warnings.push(...r.warnings);
  return loaded;
}

// Brings the profile onto the running machine: on a new one (another log
// epoch) its deferred levels and all its logpoints for this model; the
// logpoints still waiting for a trap's handler once it has one.  One that
// fails is reported and not tried again on this machine.
export async function syncProfile(host: ProfileHost, loaded: LoadedProfile): Promise<SyncResult> {
  const result: SyncResult = { installed: 0, waiting: [], warnings: [], machine: false };
  const model = await machineModel(host);
  if (model === null) return result;
  result.machine = true;
  const epoch = toNumber(await host.eval('log.epoch'));
  if (epoch === null || epoch !== loaded.epoch) {
    loaded.epoch = epoch;
    loaded.logpoints = [];
    loaded.traps = [];
    loaded.todo = [];
    (loaded.profile.logpoints ?? []).forEach((spec, i) => {
      if (!spec.models || spec.models.includes(model)) loaded.todo.push(i);
    });
    for (const l of loaded.deferred.splice(0)) {
      const r = await setLevel(host, l);
      if (host.ok(r)) {
        loaded.levels.push(l);
        loaded.stdout.push(true);
        loaded.prior.push(null);
      } else result.warnings.push(`level ${l.path}: ${host.errorText(r)}`);
    }
  }
  // A trap the OS patched after its logpoint went in (System 7 patches
  // _SCSIDispatch once it is up): move the logpoint to the new handler
  if (loaded.traps.length) await followTraps(host, loaded, model, result);
  if (!loaded.todo.length) return result;
  // Traps resolve only once the OS has its trap table (an error: not a
  // Macintosh world, so the table is read all the same)
  const osUp = (await host.eval('machine.debug.mac.os')) !== false;
  const existing = await installedNow(host);
  const specs = loaded.profile.logpoints ?? [];
  const todo: number[] = [];
  for (const i of loaded.todo) {
    const spec = specs[i];
    const label = logpointLabel(spec);
    let addr: number | null;
    if (typeof spec.addr === 'object') {
      const word = trapWord(spec.addr.trap);
      if (word === null) {
        result.warnings.push(`logpoint ${label}: ${String(spec.addr.trap)} is not a trap word`);
        continue;
      }
      addr = osUp ? await trapAddress(host, word, model) : null;
      if (addr === null) {
        todo.push(i);
        result.waiting.push(label);
        continue;
      }
    } else addr = plainAddress(spec.addr);
    if (addr === null) {
      result.warnings.push(`logpoint ${label}: bad address ${String(spec.addr)}`);
      continue;
    }
    try {
      const id = await installLogpoint(host, spec, addr, existing);
      loaded.logpoints.push(...id);
      if (typeof spec.addr === 'object' && id.length)
        loaded.traps.push({ spec: i, id: id[0], addr });
      result.installed++;
    } catch (e) {
      result.warnings.push(`logpoint ${label}: ${e instanceof Error ? e.message : String(e)}`);
    }
  }
  loaded.todo = todo;
  return result;
}

// The logpoints on the machine now, by name and address (so one already
// there is not added twice)
async function installedNow(host: ProfileHost): Promise<Map<string, number>> {
  const out = new Map<string, number>();
  for (const id of await logpointIds(host)) {
    const name = await host.eval(`machine.debug.logpoints.entries[${id}].name`);
    const addr = toNumber(await host.eval(`machine.debug.logpoints.entries[${id}].addr`));
    if (typeof name === 'string' && addr !== null) out.set(`${name}@${addr}`, id);
  }
  return out;
}

// Installs one logpoint at `addr` (or finds it there already); its ids.
// Throws the core's reason when it refuses.
async function installLogpoint(
  host: ProfileHost,
  spec: LogpointSpec,
  addr: number,
  existing: Map<string, number>,
): Promise<number[]> {
  const have = existing.get(`${spec.name ?? 'logpoint'}@${addr}`);
  if (have !== undefined) return [have];
  // Named arguments; fields stays an object (a map argument)
  const args: Record<string, unknown> = { ...spec, addr };
  delete args.models;
  // end and value may be hex text like addr; the core takes numbers
  for (const k of ['end', 'value'] as const) {
    const v = spec[k];
    if (v === undefined) continue;
    const n = plainAddress(v);
    if (n === null) throw new Error(`bad ${k} ${String(v)}`);
    args[k] = n;
  }
  if (spec.fields) args.fields = { ...spec.fields };
  const before = new Set(await logpointIds(host));
  const r = await host.eval('machine.debug.logpoints.add', args);
  if (!host.ok(r)) throw new Error(host.errorText(r));
  return (await logpointIds(host)).filter((id) => !before.has(id));
}

// Re-reads the trap table for the installed trap logpoints, and moves each
// whose trap now dispatches elsewhere (patched by the OS) to the new handler
async function followTraps(
  host: ProfileHost,
  loaded: LoadedProfile,
  model: string,
  result: SyncResult,
): Promise<void> {
  const specs = loaded.profile.logpoints ?? [];
  for (const t of loaded.traps) {
    const spec = specs[t.spec];
    if (!spec || typeof spec.addr !== 'object') continue;
    const word = trapWord(spec.addr.trap);
    const now = word === null ? null : await trapAddress(host, word, model);
    if (now === null || now === t.addr) continue;
    try {
      const id = await installLogpoint(host, spec, now, new Map());
      if (!id.length) continue;
      await host.eval(`machine.debug.logpoints.entries[${t.id}].remove`);
      loaded.logpoints = loaded.logpoints.filter((x) => x !== t.id).concat(id);
      t.id = id[0];
      t.addr = now;
    } catch (e) {
      result.warnings.push(
        `logpoint ${logpointLabel(spec)}: ${e instanceof Error ? e.message : String(e)}`,
      );
    }
  }
}

// The logpoints waiting for a machine (all of them, before the first) or
// for their trap's handler, by name
export function waitingLogpoints(loaded: LoadedProfile): string[] {
  const specs = loaded.profile.logpoints ?? [];
  if (loaded.epoch === null) return specs.map(logpointLabel);
  return loaded.todo.map((i) => logpointLabel(specs[i]));
}

// Undoes what loading did: removes its logpoints (when it is on the machine
// it installed them on), its levels inherit again and print as before
export async function unloadProfile(host: ProfileHost, loaded: LoadedProfile): Promise<void> {
  const epoch = loaded.logpoints.length ? toNumber(await host.eval('log.epoch')) : null;
  if (epoch === loaded.epoch)
    for (const id of loaded.logpoints)
      await host.eval(`machine.debug.logpoints.entries[${id}].remove`);
  loaded.logpoints = [];
  if (loaded.logpointStdout !== null)
    await host.eval('log.set', { class: 'logpoint', stdout: loaded.logpointStdout });
  for (const [i, l] of loaded.levels.entries())
    await host.eval('log.set', {
      ...levelKey(l),
      level: loaded.prior[i] ?? 'inherit',
      stdout: loaded.stdout[i] ?? true,
    });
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
