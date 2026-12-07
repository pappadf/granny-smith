// "Load image…" in a New Machine media dropdown: a successful upload
// selects the uploaded image, and a cancelled or rejected one leaves the
// previous pick -- in the state AND in the <select> the user sees.  The
// picker itself is mocked (tests/unit/filePicker.test.ts covers it).
import { render, waitFor } from '@testing-library/svelte';
import { describe, it, expect, vi, beforeEach } from 'vitest';
import WelcomeConfigSlide from '@/components/display/WelcomeConfigSlide.svelte';
import { machine } from '@/state/machine.svelte';
import { setWelcomeSlide } from '@/state/layout.svelte';
import { _resetForTests } from '@/state/toasts.svelte';
import { setOpfsBackend } from '@/bus/opfs';
import { MockOpfs } from '../helpers/mockOpfs';

const pick = vi.hoisted(() => ({ result: null as string | null, calls: 0 }));
let opfs: MockOpfs;

vi.mock('@/bus/upload', () => ({
  pickAndUploadAs: async () => {
    pick.calls++;
    if (pick.result) opfs.addFile(pick.result, 40 << 20);
    return pick.result;
  },
}));

vi.mock('@/bus/emulator', async (importOriginal) => {
  const actual = await importOriginal<typeof import('@/bus/emulator')>();
  return {
    ...actual,
    whenModuleReady: () => Promise.resolve(),
    gsEval: async (path: string, args?: unknown[]) => {
      if (path === 'machine.rom.identify') {
        const p = (args?.[0] as string) ?? '';
        if (p.endsWith('plus-v3-4d1f8172.rom'))
          return {
            recognised: true,
            supported: true,
            intact: true,
            id: 'plus-checksum',
            name: 'Macintosh Plus ROM',
            compatible: ['plus'],
            size: 128 * 1024,
          };
        return null;
      }
      if (path === 'catalog.profile') {
        const { tree } = await import('../helpers/configTree');
        return tree('plus');
      }
      return null;
    },
  };
});

beforeEach(() => {
  _resetForTests();
  opfs = new MockOpfs();
  setOpfsBackend(opfs);
  machine.status = 'no-machine';
  pick.result = null;
  pick.calls = 0;
  setWelcomeSlide('configuration');
});

async function hdSelect(container: HTMLElement): Promise<HTMLSelectElement> {
  await waitFor(() => {
    const sel = container.querySelector(
      '#cfg-media-machine-scsi-bus-device-0',
    ) as HTMLSelectElement | null;
    if (!sel || !Array.from(sel.options).some((o) => o.value === 'hd1.img'))
      throw new Error('not ready');
  });
  return container.querySelector('#cfg-media-machine-scsi-bus-device-0') as HTMLSelectElement;
}

// The Plus's default hard disk, SCSI ID 0.  The form re-renders around the rescan an upload triggers: query afresh.
const hdValue = (container: HTMLElement) =>
  (container.querySelector('#cfg-media-machine-scsi-bus-device-0') as HTMLSelectElement | null)
    ?.value;

function choose(sel: HTMLSelectElement, value: string) {
  sel.value = value;
  sel.dispatchEvent(new Event('change', { bubbles: true }));
}

describe('WelcomeConfigSlide upload', () => {
  it('selects the image a successful upload stored', async () => {
    const { container } = render(WelcomeConfigSlide);
    const sel = await hdSelect(container);
    pick.result = '/opfs/images/hd/uploaded.img';
    choose(sel, 'Load image...');
    await waitFor(() => expect(hdValue(container)).toBe('uploaded.img'));
    expect(pick.calls).toBe(1);
  });

  it('a cancelled upload keeps the previous pick on screen', async () => {
    const { container } = render(WelcomeConfigSlide);
    const sel = await hdSelect(container);
    choose(sel, 'hd2.img');
    await waitFor(() => expect(hdValue(container)).toBe('hd2.img'));
    choose(sel, 'Load image...');
    await waitFor(() => expect(pick.calls).toBe(1));
    await waitFor(() => expect(hdValue(container)).toBe('hd2.img'));
  });
});
