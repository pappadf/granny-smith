// The Levels drawer's 0: a level of its own only for a class whose part is
// raised; anywhere else it clears the setting, so a profile's or the part's
// level applies later.
import { describe, it, expect, beforeEach, afterEach, vi } from 'vitest';
import { render, fireEvent, waitFor } from '@testing-library/svelte';

const { sets, reply } = vi.hoisted(() => ({
  sets: [] as unknown[],
  reply: { value: null as unknown },
}));
vi.mock('@/bus/emulator', async (orig) => ({
  ...(await orig<Record<string, unknown>>()),
  isModuleReady: () => true,
  gsOk: () => true,
  gsEval: async (path: string, args: unknown) => {
    if (path === 'log.set') sets.push(args);
    return path === 'log.levels' ? reply.value : true;
  },
}));

import LogLevelsDrawer from '@/components/panel-views/logs/LogLevelsDrawer.svelte';
import { refreshLogSettings, logSettings } from '@/state/logSettings.svelte';
import { machine } from '@/state/machine.svelte';

const gate = (name: string, role: string) => ({
  gate: name,
  classes: [name],
  role,
  level: 3,
  from: 'class',
  stdout: true,
  file: 'off',
  filtered: false,
  present: true,
});

beforeEach(async () => {
  sets.length = 0;
  reply.value = {
    gates: [gate('scsi_bus', 'bus'), gate('via6522', 'via')],
    roles: [{ role: 'via', level: 2, stdout: null }],
    filters: [],
  };
  machine.status = 'running';
  await refreshLogSettings();
});
afterEach(() => {
  machine.status = 'no-machine';
  logSettings.gates = [];
  logSettings.roles = [];
  logSettings.loaded = false;
});

describe('LogLevelsDrawer', () => {
  it.each([
    ['Level for scsi_bus', { class: 'scsi_bus', level: 'inherit' }],
    ['Level for via6522', { class: 'via6522', level: 0 }],
    ['Level for part via', { role: 'via', level: 'inherit' }],
  ])('0 in "%s"', async (name, args) => {
    const { getByRole } = render(LogLevelsDrawer, { onClose: () => {} });
    const group = await waitFor(() => getByRole('group', { name }));
    const zero = [...group.querySelectorAll('button')].find((b) => b.textContent?.trim() === '0');
    await fireEvent.click(zero as HTMLElement);
    await waitFor(() => expect(sets).toEqual([args]));
  });
});
