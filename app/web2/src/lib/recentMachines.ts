// The Welcome page's Recent list: machines started in this browser, newest
// first, each the exact input initEmulator took (the machine.boot document —
// model id, ROM path, configuration — and the media attached after it), so a
// relaunch is the same call and cannot drift from what machine.boot takes.
// Pure helpers; the state and its persistence are state/recent.svelte.ts and
// state/persist.svelte.ts.

import type { MachineConfig, MediaImage, OpfsEntry } from '@/bus/types';

// One started machine.
export interface RecentMachine {
  /** What initEmulator was called with: the boot document plus its media. */
  config: MachineConfig;
  /** Readable summary ("Macintosh IIcx · 8 MB · 8•24 GC · System_7_1.img"). */
  label: string;
  /** The whole configuration, one line each (the row's tooltip); absent in
   *  an entry recorded before there was one. */
  detail?: string;
  /** When it was last started (ms since the epoch). */
  lastUsed: number;
}

// How many machines the list keeps.
export const RECENT_MAX = 8;

// Canonical JSON: object keys sorted at every level, so two configurations
// that differ only in key order are one entry.
function canonical(v: unknown): string {
  if (Array.isArray(v)) return `[${v.map(canonical).join(',')}]`;
  if (v && typeof v === 'object') {
    const o = v as Record<string, unknown>;
    const keys = Object.keys(o)
      .filter((k) => o[k] !== undefined)
      .sort();
    return `{${keys.map((k) => `${JSON.stringify(k)}:${canonical(o[k])}`).join(',')}}`;
  }
  return JSON.stringify(v);
}

// The identity of a configuration: equal keys boot the same machine.
export function recentKey(config: MachineConfig): string {
  return canonical(config);
}

// The list with `entry` on top: an identical configuration already in it
// moves up (taking the new label and time), and the list keeps `max`.
export function pushRecent(
  list: readonly RecentMachine[],
  entry: RecentMachine,
  max: number = RECENT_MAX,
): RecentMachine[] {
  const key = recentKey(entry.config);
  return [entry, ...list.filter((e) => recentKey(e.config) !== key)].slice(0, max);
}

// The list without the configuration whose key is `key`.
export function forgetRecent(list: readonly RecentMachine[], key: string): RecentMachine[] {
  return list.filter((e) => recentKey(e.config) !== key);
}

// `v` with every path that is `from`, or inside it, moved to `to`.
function moveIn(v: unknown, from: string, to: string): unknown {
  if (typeof v === 'string')
    return v === from || v.startsWith(`${from}/`) ? to + v.slice(from.length) : v;
  if (Array.isArray(v)) return v.map((x) => moveIn(x, from, to));
  if (v && typeof v === 'object')
    return Object.fromEntries(Object.entries(v).map(([k, x]) => [k, moveIn(x, from, to)]));
  return v;
}

// The list after the file or folder `from` became `to`: the configurations
// that use it name it there, and their label and detail show its new name.
export function moveFileInRecent(
  list: readonly RecentMachine[],
  from: string,
  to: string,
): RecentMachine[] {
  const [was, now] = [baseName(from), baseName(to)];
  return list.map((e) => {
    const config = moveIn(e.config, from, to) as MachineConfig;
    if (recentKey(config) === recentKey(e.config)) return e;
    const out: RecentMachine = {
      ...e,
      config,
      label: e.label
        .split(LABEL_SEPARATOR)
        .map((p, i) => (i && p === was ? now : p))
        .join(LABEL_SEPARATOR),
    };
    if (e.detail !== undefined)
      out.detail = e.detail
        .split('\n')
        .map((l) => (l.endsWith(`: ${was}`) ? l.slice(0, -was.length) + now : l))
        .join('\n');
    return out;
  });
}

// Whether every drive the entry names is named by its bay's path, as the
// core's configuration document does.  An entry saved before that (media by
// bus and unit, floppies by "fd0") names drives the boot no longer knows.
function byBayPath(config: MachineConfig): boolean {
  const isPath = (s: unknown) => typeof s === 'string' && s.startsWith('machine.');
  const hasBay = (d: unknown) =>
    !!d && typeof d === 'object' && isPath((d as { bay?: unknown }).bay);
  const doc = config.config;
  return (
    Object.keys(config.floppies ?? {}).every(isPath) &&
    (config.media ?? []).every(hasBay) &&
    (!doc ||
      (Object.keys(doc.floppies ?? {}).every(isPath) &&
        (doc.storage ?? []).every(hasBay) &&
        (!doc.startup || hasBay(doc.startup))))
  );
}

// A persisted list as read back: anything malformed or in an old format is
// dropped, not trusted.
export function parseRecent(raw: unknown, max: number = RECENT_MAX): RecentMachine[] {
  if (!Array.isArray(raw)) return [];
  const out: RecentMachine[] = [];
  for (const e of raw) {
    if (!e || typeof e !== 'object') continue;
    const { config, label, detail, lastUsed } = e as Partial<RecentMachine>;
    if (!config || typeof config !== 'object' || typeof config.model !== 'string') continue;
    if (typeof label !== 'string' || typeof lastUsed !== 'number') continue;
    if (!byBayPath(config)) continue;
    out.push({ config, label, lastUsed, ...(typeof detail === 'string' ? { detail } : {}) });
  }
  return out.slice(0, max);
}

// Every file a configuration needs: the ROM, then the floppy, hard disk and
// CD-ROM images.
export function referencedFiles(config: MachineConfig): string[] {
  const out: string[] = [];
  if (config.rom) out.push(config.rom);
  for (const p of Object.values(config.floppies ?? {})) if (p) out.push(p);
  for (const m of config.media ?? []) if (m.path) out.push(m.path);
  return out;
}

// The last path segment ("System_7_1.img").
export function baseName(path: string): string {
  return path.split('/').pop() ?? path;
}

// Every disk image of a configuration, hard disks and CDs before floppies.
function diskPaths(config: MachineConfig): string[] {
  return [
    ...(config.media ?? []).map((m) => m.path),
    ...Object.values(config.floppies ?? {}).filter((p) => !!p),
  ];
}

// What joins a label's parts; the first is the machine's name.
const LABEL_SEPARATOR = ' · ';

// The row's label: the machine's name, its RAM, its slot cards and the
// first disk image (a hard disk or CD before a floppy), joined with " · ",
// and how many more disks it has ("+2 more disks"), so two machines that
// differ only in their other disks read differently.
export function recentLabel(parts: {
  name: string;
  ram?: string | null;
  cards?: string[];
  config: MachineConfig;
}): string {
  const disks = diskPaths(parts.config);
  const more = disks.length - 1;
  return [
    parts.name,
    parts.ram,
    ...(parts.cards ?? []),
    disks.length ? baseName(disks[0]) : null,
    more > 0 ? `+${more} more disk${more === 1 ? '' : 's'}` : null,
  ]
    .filter((s): s is string => !!s)
    .join(LABEL_SEPARATOR);
}

// The row's tooltip: the whole configuration, one line each -- the machine
// and its RAM, each option set (by its label), each card, and every disk
// by its drive ("Floppy disk 1: System_6_0_5.dsk", "Hard disk 2: …").
export function recentDetail(parts: {
  name: string;
  ram?: string | null;
  options?: string[];
  cards?: string[];
  config: MachineConfig;
}): string {
  const lines = [[parts.name, parts.ram].filter((s) => !!s).join(' · ')];
  lines.push(...(parts.options ?? []));
  for (const c of parts.cards ?? []) lines.push(`Card: ${c}`);
  Object.values(parts.config.floppies ?? {})
    .filter((p) => !!p)
    .forEach((p, i) => lines.push(`Floppy disk ${i + 1}: ${baseName(p)}`));
  const hds = (parts.config.media ?? []).filter((m) => m.type !== 'cd');
  const cds = (parts.config.media ?? []).filter((m) => m.type === 'cd');
  hds.forEach((m, i) => lines.push(`Hard disk ${i + 1}: ${baseName(m.path)}`));
  cds.forEach((m) => lines.push(`CD-ROM: ${baseName(m.path)}`));
  return lines.join('\n');
}

// The configuration a machine started from a link can be started again
// from (the Recent list): its boot document and the media the page
// attached after the boot (images.mounted: path -> its drive), each from
// where the link's download is stored.
export function configFromMounts(
  base: Pick<MachineConfig, 'model' | 'rom' | 'config'>,
  mounted: Record<string, { kind: string; bay: string }>,
): MachineConfig {
  const floppies: Record<string, string> = {};
  const media: MediaImage[] = [];
  for (const [path, m] of Object.entries(mounted)) {
    if (m.kind === 'fd') floppies[m.bay] = path;
    else if (m.kind === 'hd' || m.kind === 'cd') media.push({ bay: m.bay, type: m.kind, path });
  }
  const out: MachineConfig = { model: base.model };
  if (base.rom) out.rom = base.rom;
  if (base.config) out.config = base.config;
  if (Object.keys(floppies).length) out.floppies = floppies;
  if (media.length) out.media = media;
  return out;
}

// For each entry (by recentKey) whose ROM or an image is gone, the first
// missing file's name.  `list` is the storage's directory listing (opfs.list);
// each directory is listed once.  A path outside /opfs is not OPFS's to
// answer for and counts as present.
export async function findMissingFiles(
  entries: readonly RecentMachine[],
  list: (dir: string) => Promise<OpfsEntry[]>,
): Promise<Record<string, string>> {
  const listings = new Map<string, Promise<Set<string>>>();
  const filesIn = (dir: string) => {
    let p = listings.get(dir);
    if (!p) {
      p = list(dir)
        .then((es) => new Set(es.filter((e) => e.kind === 'file').map((e) => e.name)))
        .catch(() => new Set<string>());
      listings.set(dir, p);
    }
    return p;
  };
  const out: Record<string, string> = {};
  for (const e of entries) {
    for (const path of referencedFiles(e.config)) {
      if (!path.startsWith('/opfs/')) continue;
      const dir = path.slice(0, path.lastIndexOf('/'));
      if (!(await filesIn(dir)).has(baseName(path))) {
        out[recentKey(e.config)] =
          path === e.config.rom ? `the ${e.label.split(LABEL_SEPARATOR)[0]} ROM` : baseName(path);
        break;
      }
    }
  }
  return out;
}

const RELATIVE = new Intl.RelativeTimeFormat('en', { numeric: 'auto' });
// Unit thresholds, largest first: [unit, its length in seconds].
const UNITS: [Intl.RelativeTimeFormatUnit, number][] = [
  ['year', 365 * 86400],
  ['month', 30 * 86400],
  ['week', 7 * 86400],
  ['day', 86400],
  ['hour', 3600],
  ['minute', 60],
];

// "just now", "5 minutes ago", "2 hours ago", "yesterday", "3 weeks ago".
export function formatRelativeTime(then: number, now: number = Date.now()): string {
  const secs = Math.max(0, (now - then) / 1000);
  for (const [unit, len] of UNITS) {
    if (secs >= len) return RELATIVE.format(-Math.floor(secs / len), unit);
  }
  return 'just now';
}
