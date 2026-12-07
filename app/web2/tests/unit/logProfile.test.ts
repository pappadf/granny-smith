// Profiles: validation, matching, and loading against a stand-in emulator
// (levels through log.set, logpoints at addresses and at the handler a
// trap dispatches to, the model filter), and unloading what was loaded.
import { describe, it, expect } from 'vitest';
import {
  builtinProfiles,
  displayName,
  loadProfile,
  matches,
  unloadProfile,
  validateProfile,
  type Profile,
  type ProfileHost,
} from '@/logstore/profile';
import type { SiteInfo } from '@/logstore/types';

// A stand-in emulator: memory for the trap tables, a logpoint list, calls
function fakeHost(model: string, mem: Record<number, number> = {}) {
  const calls: { path: string; args: unknown }[] = [];
  const lps: number[] = [];
  let next = 0;
  const host: ProfileHost = {
    async eval(path, args) {
      calls.push({ path, args });
      if (path === 'machine.id') return model;
      if (path === 'machine.memory.peek.l') return mem[(args as number[])[0]] ?? 0;
      if (path === 'machine.debug.logpoints.meta.indices') return lps.slice();
      if (path === 'machine.debug.logpoints.add') {
        lps.push(next++);
        return null;
      }
      const m = /^machine\.debug\.logpoints\.entries\[(\d+)\]\.remove$/.exec(path);
      if (m) {
        lps.splice(lps.indexOf(Number(m[1])), 1);
        return null;
      }
      if (path === 'log.set') {
        const a = args as Record<string, unknown>;
        return a.class === 'nope' ? { error: 'no such class' } : null;
      }
      return null;
    },
    ok: (v) => !(v && typeof v === 'object' && 'error' in v),
    errorText: (v) => String((v as { error: string }).error),
  };
  return { host, calls, lps };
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

describe('loadProfile and unloadProfile', () => {
  const profile: Profile = {
    v: 1,
    name: 'test',
    levels: [
      { role: 'scsi_bus', level: 4 },
      { class: 'nope', level: 1 },
    ],
    logpoints: [
      { addr: 0x1234, name: 'plain' },
      { addr: '0x4000', name: 'hex' },
      { addr: { trap: 0xa815 }, name: 'tool', call: true },
      { addr: { trap: '0xA002' }, name: 'os' },
      { addr: 0x10, name: 'other-model', models: ['iici'] },
    ],
  };

  it('sets levels, resolves traps through the right table, honours models', async () => {
    // Toolbox trap $A815 (index $15) on a Plus: table at $0C00; OS trap
    // $A002 (index 2): table at $0400
    const { host, calls, lps } = fakeHost('plus', {
      [0x0c00 + 4 * 0x15]: 0x40a000,
      [0x0400 + 4 * 2]: 0x401234,
    });
    const loaded = await loadProfile(host, profile);
    expect(loaded.levels).toEqual([{ role: 'scsi_bus', level: 4 }]);
    expect(loaded.warnings).toEqual(['level nope: no such class']);
    const adds = calls.filter((c) => c.path === 'machine.debug.logpoints.add').map((c) => c.args);
    expect(adds.map((a) => (a as { addr: number }).addr)).toEqual([
      0x1234, 0x4000, 0x40a000, 0x401234,
    ]);
    expect(adds[2]).toMatchObject({ name: 'tool', call: true });
    expect(adds.every((a) => !('models' in (a as object)))).toBe(true);
    expect(loaded.logpoints).toEqual([0, 1, 2, 3]);

    await unloadProfile(host, loaded);
    expect(lps).toEqual([]);
    expect(calls.at(-1)).toEqual({ path: 'log.set', args: { role: 'scsi_bus', level: 'inherit' } });
  });

  it('uses the $0E00 table on later models and warns of a trap with no handler', async () => {
    const { host, calls } = fakeHost('iici', { [0x0e00 + 4 * 0x15]: 0x40c000 });
    const loaded = await loadProfile(host, profile);
    const adds = calls.filter((c) => c.path === 'machine.debug.logpoints.add').map((c) => c.args);
    expect(adds.map((a) => (a as { addr: number }).addr)).toContain(0x40c000);
    expect(adds.map((a) => (a as { addr: number }).addr)).toContain(0x10);
    expect(loaded.warnings.some((w) => w.startsWith('trap 0xA002'))).toBe(true);
  });
});
