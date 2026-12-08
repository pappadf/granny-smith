// The Levels drawer's labels and the parts' levels: every level has a
// readable name, a part's level is known from its classes when the core
// lists no setting for it, and counts read the same everywhere.
import { describe, it, expect } from 'vitest';
import { levelLabel, roleLevels, type GateRow } from '@/state/logSettings.svelte';
import { formatCount } from '@/components/panel-views/logs/logFilter.svelte';

// A gate row with the defaults filled in
function gate(p: Partial<GateRow> & { gate: string }): GateRow {
  return {
    classes: [p.gate],
    role: null,
    level: 0,
    from: 'default',
    stdout: true,
    file: 'off',
    filtered: false,
    present: true,
    ...p,
  };
}

describe('levelLabel', () => {
  it('names the scale, and the levels past it', () => {
    expect(levelLabel(3)).toBe('3 · Commands');
    expect(levelLabel(5)).toBe('5 · Full detail');
    expect(levelLabel(6)).toBe('6 · Full detail +1');
    expect(levelLabel(42)).toBe('42 · Full detail +37');
  });
});

describe('roleLevels', () => {
  it('takes a part’s own setting, or the level its following classes carry', () => {
    const rows = [
      gate({ gate: 'via6522', role: 'via', level: 2, from: 'role' }),
      gate({ gate: 'scsi_bus', role: 'scsi_bus', level: 3, from: 'class' }),
      gate({ gate: 'iwm', role: 'floppy_controller' }),
    ];
    const by = Object.fromEntries(roleLevels(rows, []).map((r) => [r.role, r]));
    expect(by.via).toMatchObject({ level: 2, effective: 2, gates: 1, differ: 0 });
    expect(by.scsi_bus).toMatchObject({ level: null, effective: 0, differ: 1 });
    expect(by.floppy_controller).toMatchObject({ level: null, effective: 0 });
    const own = roleLevels(rows, [{ role: 'scsi_bus', level: 4, stdout: null }]);
    expect(own.find((r) => r.role === 'scsi_bus')).toMatchObject({ level: 4, effective: 4 });
  });
});

describe('formatCount', () => {
  it('groups thousands', () => {
    expect(formatCount(2394)).toBe('2,394');
    expect(formatCount(7)).toBe('7');
  });
});
