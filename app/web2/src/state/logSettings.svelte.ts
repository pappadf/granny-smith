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
}

interface LogSettingsState {
  gates: GateRow[];
  filters: string[];
  loaded: boolean;
}

export const logSettings: LogSettingsState = $state({ gates: [], filters: [], loaded: false });

// What a setting names: a class, a role, or every class under a path
export type LogTarget = { class: string } | { role: string } | { path: string };

// Rebuilds the rows from the core
export async function refreshLogSettings(): Promise<void> {
  const { gsEval, isModuleReady } = await import('@/bus/emulator');
  if (!isModuleReady()) return;
  const r = (await gsEval('log.levels', [true])) as { gates?: unknown; filters?: unknown } | null;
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
    });
  }
  rows.sort((a, b) => a.gate.localeCompare(b.gate));
  logSettings.gates = rows;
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

async function logSet(args: Record<string, unknown>): Promise<boolean> {
  const { gsEval, gsOk, isModuleReady } = await import('@/bus/emulator');
  if (!isModuleReady()) return false;
  const ok = gsOk(await gsEval('log.set', args));
  await refreshLogSettings();
  return ok;
}

// The roles the gates carry, sorted, with the highest level among them
export function roleLevels(
  rows: readonly GateRow[],
): { role: string; level: number; gates: number }[] {
  // A tally built and dropped within the call, not reactive state
  // eslint-disable-next-line svelte/prefer-svelte-reactivity
  const by = new Map<string, { level: number; gates: number }>();
  for (const g of rows) {
    if (!g.role) continue;
    const e = by.get(g.role) ?? { level: 0, gates: 0 };
    e.level = Math.max(e.level, g.level);
    e.gates++;
    by.set(g.role, e);
  }
  return [...by.entries()]
    .map(([role, e]) => ({ role, ...e }))
    .sort((a, b) => a.role.localeCompare(b.role));
}
