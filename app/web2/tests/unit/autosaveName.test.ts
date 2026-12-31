// The name given to the machine's autosave outlives a load, which makes the
// core write a new manifest.
import { it, expect, vi } from 'vitest';
import { bridge } from '../helpers/bridgeMock';

vi.mock('@/bus/emulator', async () => (await import('../helpers/bridgeMock')).emulatorModule());

const { loadCheckpoint } = await import('@/bus/checkpoint');
const { opfs } = await import('@/bus/opfs');
const { getOrCreateMachine } = await import('@/lib/machineId');

it('keeps the name of the autosave', async () => {
  const me = getOrCreateMachine();
  const manifest = `/opfs/checkpoints/${me.id}-${me.created}/manifest.json`;
  await opfs.writeJson(manifest, { label: 'My autosave', machine: 'old' });
  bridge.reset();
  bridge.reply('checkpoint.load', () => {
    void opfs.writeJson(manifest, { machine: 'new' });
    return true;
  });
  expect(await loadCheckpoint()).toBe(true);
  expect(await opfs.readJson(manifest)).toEqual({ label: 'My autosave', machine: 'new' });
});
