// "Load image…" in a New Machine media dropdown: a successful upload
// selects the uploaded image, and a cancelled or rejected one leaves the
// previous pick -- in the state AND in the <select> the user sees.  The
// picker itself is mocked (tests/unit/filePicker.test.ts covers it).
import { render, waitFor } from '@testing-library/svelte';
import { describe, it, expect, vi, beforeEach } from 'vitest';
import WelcomeConfigSlide from '@/components/display/WelcomeConfigSlide.svelte';
import { machine } from '@/state/machine.svelte';
import { setWelcomeSlide } from '@/state/layout.svelte';
import { bumpImagesRevision } from '@/state/images.svelte';
import { _resetForTests, toasts } from '@/state/toasts.svelte';
import { setOpfsBackend } from '@/bus/opfs';
import { MockOpfs } from '../helpers/mockOpfs';

const pick = vi.hoisted(() => ({
  result: null as string | null,
  calls: 0,
  floppy: '', // files.identify's layout of the picked file
  wait: null as Promise<void> | null, // the load, while it runs
}));
let opfs: MockOpfs;

vi.mock('@/bus/upload', () => ({
  pickAndUploadAs: async (
    _category: string,
    _accept: string,
    opts: { onPicked?: (name: string) => void },
  ) => {
    pick.calls++;
    if (pick.result) opts.onPicked?.(pick.result.split('/').pop()!);
    await pick.wait;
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
      if (path === 'files.identify') return { opens: true, floppy: pick.floppy, fits: ['hd'] };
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
  pick.floppy = '';
  pick.wait = null;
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

  it('Start waits for a disk that is still loading, and the menu names it', async () => {
    const { container } = render(WelcomeConfigSlide);
    const sel = await hdSelect(container);
    let done = () => {};
    pick.wait = new Promise((r) => (done = r));
    pick.result = '/opfs/images/hd/uploaded.img';
    const startButton = container.querySelector('.primary-button') as HTMLButtonElement;
    expect(startButton.disabled).toBe(false);
    choose(sel, 'Load image...');
    await waitFor(() => expect(startButton.disabled).toBe(true));
    expect(sel.selectedOptions[0].textContent?.trim()).toBe('Loading uploaded.img…');
    done();
    await waitFor(() => expect(hdValue(container)).toBe('uploaded.img'));
    await waitFor(() => expect(startButton.disabled).toBe(false));
  });

  it('a floppy the drive cannot read is refused when picked, and the pick kept', async () => {
    const { container } = render(WelcomeConfigSlide);
    await hdSelect(container);
    const fd = () => container.querySelector('#cfg-fd0') as HTMLSelectElement;
    pick.result = '/opfs/images/fd/hd-floppy.img';
    pick.floppy = 'mfm1440';
    choose(fd(), 'Load image...');
    await waitFor(() => expect(toasts.active.length).toBe(1));
    expect(toasts.active[0].msg).toMatch(
      /^'hd-floppy.img' is a 1.4 MB disk; this drive reads 400K and 800K disks/,
    );
    expect(fd().value).toBe('(no disk)');
  });

  it('an image deleted while the form is open is chosen no more', async () => {
    const { container } = render(WelcomeConfigSlide);
    choose(await hdSelect(container), 'hd2.img');
    await waitFor(() => expect(hdValue(container)).toBe('hd2.img'));
    const scan = opfs.scanImages.bind(opfs);
    opfs.scanImages = async (cat) => (await scan(cat)).filter((e) => e.name !== 'hd2.img');
    bumpImagesRevision();
    await waitFor(() => expect(hdValue(container)).toBe('Choose image…'));
  });
});
