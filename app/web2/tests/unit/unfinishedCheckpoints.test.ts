// The startup cleanup of a Create Checkpoint that never finished.
import { describe, it, expect, vi, beforeEach, afterEach } from 'vitest';
import { bridge } from '../helpers/bridgeMock';

vi.mock('@/bus/emulator', async () => (await import('../helpers/bridgeMock')).emulatorModule());
const rmPath = vi.hoisted(() => vi.fn(async () => {}));
vi.mock('@/bus/vfs', () => ({ rmPath }));

const { removeUnfinishedCheckpoints } = await import('@/bus/scratch');

const SAVED = '/opfs/checkpoints/saved';
const whole = 'aaaaaaaaaaaaaaaa-20261230T010101Z';
const cut = 'bbbbbbbbbbbbbbbb-20261230T020202Z';
const elsewhere = 'cccccccccccccccc-20261230T030303Z';

beforeEach(() => {
  bridge.reset();
  rmPath.mockClear();
});
afterEach(() => {
  // @ts-expect-error test cleanup of the stub
  delete navigator.locks;
});

describe('unfinished checkpoints', () => {
  it('are removed at startup, but not a whole one nor one another tab may be writing', async () => {
    Object.defineProperty(navigator, 'locks', {
      value: {
        query: async () => ({ held: [{ name: 'gs-machine:cccccccccccccccc-20261201T000000Z' }] }),
      },
      configurable: true,
    });
    const files: Record<string, unknown[]> = {
      [SAVED]: [whole, cut, elsewhere].map((name) => ({ name, kind: 'directory' })),
      [`${SAVED}/${whole}`]: [{ name: 'state.checkpoint', kind: 'file' }],
      [`${SAVED}/${cut}`]: [{ name: 'state.checkpoint.tmp', kind: 'file' }],
      [`${SAVED}/${elsewhere}`]: [{ name: 'state.checkpoint.tmp', kind: 'file' }],
    };
    bridge.reply('files.list', (args: unknown) => files[(args as [string])[0]]);
    await removeUnfinishedCheckpoints();
    expect(rmPath.mock.calls).toEqual([[`${SAVED}/${cut}`]]);
  });
});
