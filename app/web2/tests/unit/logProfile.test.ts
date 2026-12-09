// Profiles: validation, matching, and loading against a stand-in emulator
// (levels through log.set, logpoints at addresses and at the handler a
// trap dispatches to, the model filter), and unloading what was loaded.
import { describe, it, expect, afterEach } from 'vitest';
import { displayValue, formatValue, renderText, setDisplayNames } from '@/logstore/render';
import {
  builtinProfiles,
  displayName,
  loadProfile,
  matches,
  syncProfile,
  toNumber,
  unloadProfile,
  validateProfile,
  waitingLogpoints,
  type Profile,
  type ProfileHost,
} from '@/logstore/profile';
import type { SiteInfo } from '@/logstore/types';

// A stand-in emulator: memory for the trap tables (peek.l answers hex text,
// as the core does), a logpoint list, calls; `model` null is no machine
function fakeHost(model: string | null, mem: Record<number, number> = {}) {
  const calls: { path: string; args: unknown }[] = [];
  const lps = new Map<number, { name: string; addr: number }>();
  const state = { model, epoch: 1, os: true, next: 0, refuse: '' };
  const host: ProfileHost = {
    async eval(path, args) {
      calls.push({ path, args });
      if (path === 'machine.id') return state.model ?? { error: 'no machine' };
      if (path === 'log.epoch') return state.epoch;
      if (path === 'machine.debug.mac.os') return state.os;
      if (path === 'log.levels')
        return {
          gates: [{ classes: ['ncr53c96'], stdout: false }],
          roles: [{ role: 'scsi_bus', stdout: true }],
        };
      if (path === 'machine.memory.peek.l')
        return '0x' + (mem[(args as number[])[0]] ?? 0).toString(16);
      if (path === 'machine.debug.logpoints.meta.indices') return [...lps.keys()];
      if (path === 'machine.debug.logpoints.add') {
        const a = args as { name?: string; addr: number };
        if (state.refuse && a.name === state.refuse) return { error: 'refused' };
        lps.set(state.next++, { name: a.name ?? 'logpoint', addr: a.addr });
        return null;
      }
      const e = /^machine\.debug\.logpoints\.entries\[(\d+)\]\.(\w+)$/.exec(path);
      if (e) {
        const lp = lps.get(Number(e[1]));
        if (e[2] === 'remove') return lps.delete(Number(e[1])) ? null : { error: 'gone' };
        if (e[2] === 'name') return lp?.name;
        if (e[2] === 'addr') return lp ? '0x' + lp.addr.toString(16) : undefined;
      }
      if (path === 'log.set') {
        const a = args as Record<string, unknown>;
        if (a.class === 'nope') return { error: 'no such class' };
        if (a.path && !state.model) return { error: 'path does not resolve' };
        return null;
      }
      return null;
    },
    ok: (v) => !(v && typeof v === 'object' && 'error' in v),
    errorText: (v) => String((v as { error: string }).error),
  };
  return { host, calls, lps, state };
}

// The addresses logpoints.add was given
function added(calls: { path: string; args: unknown }[]): number[] {
  return calls
    .filter((c) => c.path === 'machine.debug.logpoints.add')
    .map((c) => (c.args as { addr: number }).addr);
}

describe('validateProfile', () => {
  it('accepts the in-tree profiles', () => {
    const names = builtinProfiles().map((p) => p.name);
    expect(names.length).toBeGreaterThanOrEqual(2);
    for (const p of builtinProfiles()) expect(validateProfile(p).ok).toBe(true);
  });

  it('names what is wrong', () => {
    const r = validateProfile({
      v: 2,
      levels: [{ class: 'a', role: 'b', level: 1 }],
      logpoints: [{ addr: 'zz' }],
    });
    expect(r.ok).toBe(false);
    if (!r.ok) {
      expect(r.errors).toContain('v must be 1');
      expect(r.errors).toContain('name is required');
      expect(r.errors.some((e) => e.includes('exactly one of class, role or path'))).toBe(true);
      expect(r.errors.some((e) => e.startsWith('logpoints[0]'))).toBe(true);
    }
  });
});

describe('hex end and value', () => {
  it('refuses end or value that is neither a number nor hex text', () => {
    const r = validateProfile({ v: 1, name: 'x', logpoints: [{ addr: 1, end: 'zz', value: [] }] });
    expect(r.ok).toBe(false);
    if (!r.ok) {
      expect(r.errors).toContain('logpoints[0]: end must be a number or a hex string');
      expect(r.errors).toContain('logpoints[0]: value must be a number or a hex string');
    }
  });

  it('hands the core end and value as numbers', async () => {
    const { host, calls } = fakeHost('plus', {});
    const p: Profile = {
      v: 1,
      name: 'hex-end',
      logpoints: [{ addr: '0x16A', end: '0x16D', value: '0xff', mode: 'write', name: 'ticks' }],
    };
    expect(validateProfile(p).ok).toBe(true);
    await loadProfile(host, p);
    const a = calls.find((c) => c.path === 'machine.debug.logpoints.add')?.args as Record<
      string,
      unknown
    >;
    expect(a).toMatchObject({ addr: 0x16a, end: 0x16d, value: 0xff });
  });
});

describe('matches and display names', () => {
  const site = { cls: 'scsi_bus', event: 'cmd' } as SiteInfo;
  it('matches class, event and a source glob', () => {
    const src = { id: 1, path: 'machine.scsi.bus', cls: 'scsi_bus' };
    expect(matches({ cls: 'scsi_bus' }, site, src)).toBe(true);
    expect(matches({ event: 'done' }, site, src)).toBe(false);
    expect(matches({ source: 'machine.scsi.*' }, site, src)).toBe(true);
    expect(matches({ source: 'machine.via*' }, site, src)).toBe(false);
  });
  it('names values from the profile', () => {
    const p = { v: 1, name: 'x', names: { target: { '0': 'Boot disk' } } } as Profile;
    expect(displayName(p, 'target', '0')).toBe('Boot disk');
    expect(displayName(p, 'target', '3')).toBe('3');
    expect(displayName(null, 'target', '0')).toBe('0');
  });
});

describe('toNumber', () => {
  it('reads the forms the core answers numbers in', () => {
    expect(toNumber(5)).toBe(5);
    expect(toNumber('0xcb84')).toBe(0xcb84);
    expect(toNumber('42')).toBe(42);
    expect(toNumber({ value: '0x10' })).toBe(16);
    expect(toNumber('cb84')).toBe(null);
    expect(toNumber({ error: 'x' })).toBe(null);
  });
});

describe('loadProfile and unloadProfile', () => {
  const profile: Profile = {
    v: 1,
    name: 'test',
    levels: [
      { role: 'scsi_bus', level: 4 },
      { class: 'ncr53c96', level: 3 },
      { class: 'nope', level: 1 },
    ],
    logpoints: [
      { addr: 0x1234, name: 'plain' },
      { addr: '0x4000', name: 'hex' },
      { addr: { trap: 0xa815 }, name: 'tool', call: true, fields: { sel: '${gs.mem(1, 2)}' } },
      { addr: { trap: '0xA002' }, name: 'os' },
      { addr: 0x10, name: 'other-model', models: ['iici'] },
    ],
  };

  it('sets levels without stdout, resolves traps through the right table, honours models', async () => {
    // Toolbox trap $A815 (index $15) on a Plus: table at $0C00; OS trap
    // $A002 (index 2): table at $0400
    const { host, calls, lps } = fakeHost('plus', {
      [0x0c00 + 4 * 0x15]: 0x40a000,
      [0x0400 + 4 * 2]: 0x401234,
    });
    const loaded = await loadProfile(host, profile);
    expect(loaded.levels).toEqual([
      { role: 'scsi_bus', level: 4 },
      { class: 'ncr53c96', level: 3 },
    ]);
    expect(loaded.stdout).toEqual([true, false]);
    expect(loaded.warnings).toEqual(['level nope: no such class']);
    const sets = calls.filter((c) => c.path === 'log.set').map((c) => c.args);
    expect(sets.every((a) => (a as { stdout: boolean }).stdout === false)).toBe(true);
    expect(added(calls)).toEqual([0x1234, 0x4000, 0x40a000, 0x401234]);
    const adds = calls.filter((c) => c.path === 'machine.debug.logpoints.add').map((c) => c.args);
    expect(adds[2]).toMatchObject({ name: 'tool', call: true, fields: { sel: '${gs.mem(1, 2)}' } });
    expect(adds.every((a) => !('models' in (a as object)))).toBe(true);
    expect(loaded.logpoints).toEqual([0, 1, 2, 3]);
    expect(waitingLogpoints(loaded)).toEqual([]);

    await unloadProfile(host, loaded);
    expect(lps.size).toBe(0);
    expect(calls.at(-1)).toEqual({
      path: 'log.set',
      args: { class: 'ncr53c96', level: 'inherit', stdout: false },
    });
  });

  it('reports a refused logpoint and installs the others', async () => {
    const { host, calls, state } = fakeHost('plus', { [0x0c00 + 4 * 0x15]: 0x40a000 });
    state.refuse = 'hex';
    const loaded = await loadProfile(host, profile);
    expect(loaded.warnings).toContain('logpoint hex: refused');
    expect(added(calls)).toEqual(expect.arrayContaining([0x1234, 0x40a000]));
    expect(loaded.logpoints.length).toBe(2);
  });

  it('uses the $0E00 table on later models; a trap with no handler waits', async () => {
    const mem: Record<number, number> = { [0x0e00 + 4 * 0x15]: 0x40c000 };
    const { host, calls } = fakeHost('iici', mem);
    const loaded = await loadProfile(host, profile);
    expect(added(calls)).toContain(0x40c000);
    expect(added(calls)).toContain(0x10);
    expect(loaded.warnings).toEqual(['level nope: no such class']);
    expect(waitingLogpoints(loaded)).toEqual(['os']);
    // The OS fills its entry: the next sync installs it
    mem[0x0400 + 4 * 2] = 0x40d000;
    const r = await syncProfile(host, loaded);
    expect(r.installed).toBe(1);
    expect(added(calls).at(-1)).toBe(0x40d000);
    expect(waitingLogpoints(loaded)).toEqual([]);
  });

  it('moves a trap logpoint when the OS patches the trap', async () => {
    const mem: Record<number, number> = {
      [0x0c00 + 4 * 0x15]: 0x40a000,
      [0x0400 + 4 * 2]: 0x401234,
    };
    const { host, calls, lps } = fakeHost('plus', mem);
    const loaded = await loadProfile(host, profile);
    const before = [...lps.values()].find((l) => l.name === 'tool');
    expect(before?.addr).toBe(0x40a000);
    // System 7 patches _SCSIDispatch: the next sync follows it
    mem[0x0c00 + 4 * 0x15] = 0x01acd8;
    await syncProfile(host, loaded);
    const tools = [...lps.values()].filter((l) => l.name === 'tool');
    expect(tools.map((l) => l.addr)).toEqual([0x01acd8]);
    expect(added(calls).at(-1)).toBe(0x01acd8);
    expect(loaded.logpoints.length).toBe(4);
  });

  it('gives a level back to what the user had set before loading', async () => {
    const { host, calls } = fakeHost('plus');
    const own = host.eval.bind(host);
    host.eval = async (path, args) =>
      path === 'log.levels'
        ? { gates: [], roles: [{ role: 'scsi_bus', level: 5, stdout: true }] }
        : own(path, args);
    const loaded = await loadProfile(host, {
      v: 1,
      name: 'p',
      levels: [{ role: 'scsi_bus', level: 4 }],
    });
    await unloadProfile(host, loaded);
    expect(calls.at(-1)).toEqual({
      path: 'log.set',
      args: { role: 'scsi_bus', level: 5, stdout: true },
    });
  });

  it('waits for the OS before reading trap tables', async () => {
    const { host, calls, state } = fakeHost('plus', { [0x0c00 + 4 * 0x15]: 0x40a000 });
    state.os = false;
    const loaded = await loadProfile(host, profile);
    expect(added(calls)).toEqual([0x1234, 0x4000]);
    expect(waitingLogpoints(loaded)).toEqual(['tool', 'os']);
    state.os = true;
    const r = await syncProfile(host, loaded);
    expect(r.installed).toBe(1);
    expect(r.waiting).toEqual(['os']);
  });

  it('keeps a profile loaded before boot and installs it on each new machine', async () => {
    const withPath: Profile = { ...profile, levels: [{ path: 'appletalk', level: 3 }] };
    const { host, calls, state, lps } = fakeHost(null, {
      [0x0c00 + 4 * 0x15]: 0x40a000,
      [0x0400 + 4 * 2]: 0x401234,
    });
    const loaded = await loadProfile(host, withPath);
    expect(loaded.warnings).toEqual([]);
    expect(loaded.deferred).toEqual([{ path: 'appletalk', level: 3 }]);
    expect(waitingLogpoints(loaded).length).toBe(5);
    expect(added(calls)).toEqual([]);

    state.model = 'plus';
    await syncProfile(host, loaded);
    expect(loaded.levels).toEqual([{ path: 'appletalk', level: 3 }]);
    expect(lps.size).toBe(4);
    // Nothing new on the same machine: nothing added twice
    await syncProfile(host, loaded);
    expect(lps.size).toBe(4);

    // A checkpoint load: a new machine (epoch), its logpoints gone
    state.epoch = 2;
    lps.clear();
    await syncProfile(host, loaded);
    expect(lps.size).toBe(4);
    expect(loaded.logpoints).toEqual([4, 5, 6, 7]);
  });
});

describe('display names in the text', () => {
  const field = { name: 'selector', type: 0, flags: 0, width: 4, names: [] };
  afterEach(() => setDisplayNames(null));
  it('names values from the registered profile', () => {
    expect(formatValue(field, 3)).toBe('3');
    setDisplayNames(() => ({ selector: { '3': 'SCSICmd' } }));
    expect(formatValue(field, 3)).toBe('SCSICmd');
    expect(formatValue(field, 3, true)).toBe('3');
    expect(displayValue('selector', '3')).toBe('SCSICmd');
    expect(displayValue('selector', 4)).toBe('4');
    const site = { kind: 0, tmpl: 'call {selector}', fields: [field] } as unknown as SiteInfo;
    expect(renderText(site, [3])).toBe('call SCSICmd');
  });

  it('shows the control characters a value carries as escapes, the raw text kept', () => {
    const app = { name: 'app', type: 0, flags: 0, width: 0, names: [] };
    expect(displayValue('app', 'Sinder\u0001')).toBe('Sinder\\x01');
    expect(formatValue(app, 'a\tb\u007f')).toBe('a\\x09b\\x7f');
    // The exports keep the core's own text
    expect(formatValue(app, 'Sinder\u0001', true)).toBe('Sinder\u0001');
    expect(displayValue('app', 'Finder')).toBe('Finder');
  });
});
