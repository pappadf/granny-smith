// Notices give the reason (not "the operation reported failure") in the
// UI's words (not the core's: "machine.boot: nvram: model 'iici'").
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
    expect(printedError('[checkpoint] 0 Error: x.bin has a corrupt checkpoint header\n')).toBe(
      'x.bin has a corrupt checkpoint header',
    );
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
    // The variable a link set is named as the link names it.
    expect(plainCoreError('machine.boot: nvram.nosuch: no such Open Firmware variable')).toBe(
      'nvram.nosuch: no such Open Firmware variable',
    );
    // No storage path, and a card by its name.
    expect(
      plainCoreError("'/opfs/images/vrom/9e9857e8' is card '824gc''s ROM", { '824gc': '8•24 GC' }),
    ).toBe("'9e9857e8' is the 8•24 GC's ROM");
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
