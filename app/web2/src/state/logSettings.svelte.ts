// The core's log settings as the Logs panel shows them: one row per gate
// (the classes that share it, their role, level and sinks), read from
// `log.levels(true)`, and the setters that write through `log.set` by
// class, role or path.  A setting made before any machine exists holds on
// the first boot (the gates belong to the core, not to a machine).

export interface GateRow {
  gate: string;
  classes: string[];
  role: string | null;
  level: number;
  from: 'default' | 'role' | 'class';
  stdout: boolean;
  file: string;
  filtered: boolean;
  present: boolean; // the running machine has an object of its class
}

// A role's own setting (log.set role=), apart from its classes' levels
export interface RoleSetting {
  role: string;
  level: number | null;
  stdout: boolean | null;
}

interface LogSettingsState {
  gates: GateRow[];
  roles: RoleSetting[];
  filters: string[];
  loaded: boolean;
}

export const logSettings: LogSettingsState = $state({
  gates: [],
  roles: [],
  filters: [],
  loaded: false,
});

// The levels' names, as docs/user/logs.md gives the scale
export const LEVEL_NAMES: readonly string[] = [
  'Errors only',
  'Warnings',
  'State changes',
  'Commands',
  'Detail',
  'Full detail',
];

// A level as the UI shows it: "3 · Commands"; past the named ones each
// adds yet more detail, counted so no two read alike: "7 · Full detail +2"
export function levelLabel(level: number): string {
  const name = LEVEL_NAMES[level];
  if (name) return `${level} · ${name}`;
  const top = LEVEL_NAMES.length - 1;
  return level > top ? `${level} · ${LEVEL_NAMES[top]} +${level - top}` : String(level);
}

// What a setting names: a class, a role, or every class under a path
export type LogTarget = { class: string } | { role: string } | { path: string };

// Rebuilds the rows from the core
export async function refreshLogSettings(): Promise<void> {
  const { gsEval, isModuleReady } = await import('@/bus/emulator');
  if (!isModuleReady()) return;
  const r = (await gsEval('log.levels', [true])) as {
    gates?: unknown;
    roles?: unknown;
    filters?: unknown;
  } | null;
  if (!r || typeof r !== 'object' || !Array.isArray(r.gates)) return;
  const rows: GateRow[] = [];
  for (const g of r.gates as Record<string, unknown>[]) {
    rows.push({
      gate: String(g.gate ?? ''),
      classes: Array.isArray(g.classes) ? g.classes.map(String) : [],
      role: typeof g.role === 'string' ? g.role : null,
      level: Number(g.level ?? 0),
      from: (g.from as GateRow['from']) ?? 'default',
      stdout: !!g.stdout,
      file: String(g.file ?? 'off'),
      filtered: !!g.filtered,
      present: g.present === undefined ? true : !!g.present,
    });
  }
  rows.sort((a, b) => a.gate.localeCompare(b.gate));
  logSettings.gates = rows;
  logSettings.roles = Array.isArray(r.roles)
    ? (r.roles as Record<string, unknown>[]).map((x) => ({
        role: String(x.role ?? ''),
        level: typeof x.level === 'number' ? x.level : null,
        stdout: typeof x.stdout === 'boolean' ? x.stdout : null,
      }))
    : [];
  logSettings.filters = Array.isArray(r.filters) ? r.filters.map(String) : [];
  logSettings.loaded = true;
}

// Sets a level ('inherit' clears a class's own setting), then re-reads
export async function setLogLevel(target: LogTarget, level: number | 'inherit'): Promise<boolean> {
  return logSet({ ...target, level });
}

// Turns the Terminal copy of a class's or role's records on or off
export async function setLogStdout(target: LogTarget, on: boolean): Promise<boolean> {
  return logSet({ ...target, stdout: on });
}

// Runs log.set with the given arguments, then re-reads the settings
async function logSet(args: Record<string, unknown>): Promise<boolean> {
  const { gsEval, gsOk, isModuleReady } = await import('@/bus/emulator');
  if (!isModuleReady()) return false;
  const ok = gsOk(await gsEval('log.set', args));
  await refreshLogSettings();
  return ok;
}

// The roles the gates carry, sorted: each with its own level (null: none
// set, its classes at the default), the level its classes get from it
// (`effective`: its own level, or the default 0), how many classes carry it
// (on the running machine when `presentOnly`), and how many of them differ
// from the role's level (a class level of their own).  A role whose setting
// the core does not list is known by its classes: one that follows its role
// carries the role's level
export function roleLevels(
  rows: readonly GateRow[],
  settings: readonly RoleSetting[] = [],
  presentOnly = false,
): { role: string; level: number | null; effective: number; gates: number; differ: number }[] {
  // A tally built and dropped within the call, not reactive state
  // eslint-disable-next-line svelte/prefer-svelte-reactivity
  const by = new Map<string, { gates: number; differ: number }>();
  // eslint-disable-next-line svelte/prefer-svelte-reactivity
  const own = new Map(settings.map((s) => [s.role, s.level]));
  // The level a class following its role has, over every gate (a role set
  // only on another model's classes still has its level)
  // eslint-disable-next-line svelte/prefer-svelte-reactivity
  const followed = new Map<string, number>();
  for (const g of rows) if (g.role && g.from === 'role') followed.set(g.role, g.level);
  for (const g of rows) {
    if (!g.role || (presentOnly && !g.present)) continue;
    const e = by.get(g.role) ?? { gates: 0, differ: 0 };
    e.gates++;
    if (g.from === 'class') e.differ++;
    by.set(g.role, e);
  }
  return [...by.entries()]
    .map(([role, e]) => {
      const level = own.get(role) ?? followed.get(role) ?? null;
      return { role, level, effective: level ?? 0, ...e };
    })
    .sort((a, b) => a.role.localeCompare(b.role));
}

// Puts every class and role back to its default (log.reset), then re-reads
export async function resetLogLevels(): Promise<boolean> {
  const { gsEval, gsOk, isModuleReady } = await import('@/bus/emulator');
  if (!isModuleReady()) return false;
  const ok = gsOk(await gsEval('log.reset'));
  await refreshLogSettings();
  return ok;
}
