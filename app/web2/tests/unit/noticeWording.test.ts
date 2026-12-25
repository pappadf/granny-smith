// E1-23: notices that kept the reason back ("the operation reported
// failure") or used the core's names ("machine.boot: nvram: model 'iici'").
import { describe, it, expect, vi, beforeEach } from 'vitest';
import { printedError, plainCoreError } from '@/lib/gsResult';
import { orList } from '@/lib/format';

const out = vi.hoisted(() => ({ result: false as unknown, output: '' }));
vi.mock('@/bus/emulator', async () => ({
  ...(await (await import('../helpers/bridgeMock')).emulatorModule()),
  gsEvalOutput: async () => ({ result: out.result, output: out.output }),
}));
vi.mock('@/bus/boot', () => ({ reconcileUiWithMachine: vi.fn(async () => {}) }));

const { loadCheckpoint } = await import('@/bus/checkpoint');

beforeEach(() => {
  out.result = false;
  out.output = '';
});

describe('printedError', () => {
  it("takes the last Error: line a leaf printed, without the 'Error:'", () => {
    expect(
      printedError(
        "Loading checkpoint...\nError: the checkpoint's image disk.img is gone\nnothing restored\n",
      ),
    ).toBe("the checkpoint's image disk.img is gone");
    expect(printedError('all fine\n')).toBeNull();
  });
});

describe('plainCoreError', () => {
  it('drops the method and subsystem prefixes and names the model', () => {
    expect(
      plainCoreError(
        "machine.boot: nvram: model 'iici' has no Open Firmware NVRAM a configuration can set",
        { iici: 'Macintosh IIci' },
      ),
    ).toBe('the Macintosh IIci has no Open Firmware NVRAM a configuration can set');
    expect(plainCoreError('the disk is full')).toBe('the disk is full');
    // A sentence that merely contains a colon keeps it.
    expect(plainCoreError('Could not read: the file is gone')).toBe(
      'Could not read: the file is gone',
    );
  });
});

describe('orList', () => {
  it('lists choices in a sentence', () => {
    expect(orList(['A'])).toBe('A');
    expect(orList(['A', 'B'])).toBe('A or B');
    expect(orList(['A', 'B', 'C'])).toBe('A, B or C');
  });
});

describe('loadCheckpoint', () => {
  it('a failed load gives the reason the core printed', async () => {
    out.output = "Error: the checkpoint's image disk.img is gone\n";
    expect(await loadCheckpoint('/opfs/checkpoints/x')).toBe(
      "the checkpoint's image disk.img is gone",
    );
  });

  it('with no reason printed, points at the Terminal, never "reported failure"', async () => {
    expect(await loadCheckpoint()).toBe('the Terminal tab says why');
  });

  it('a core error loses its method prefix', async () => {
    out.result = { error: 'checkpoint.load: this state was saved by another version' };
    expect(await loadCheckpoint()).toBe('this state was saved by another version');
  });

  it('a load that worked is true', async () => {
    out.result = true;
    expect(await loadCheckpoint()).toBe(true);
  });
});
