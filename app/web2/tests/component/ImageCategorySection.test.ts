import { render, waitFor, fireEvent, cleanup } from '@testing-library/svelte';
import { describe, it, expect, beforeEach, vi } from 'vitest';

// The floppy section's context menu: with several drives, each one by
// number, so a disk can go into drive 2 while drive 1 is empty.  The drive
// helpers are mocked so the test sees which drive the insert asks for.
const { mediaMock, drives, removed } = vi.hoisted(() => ({
  mediaMock: { insertFloppy: vi.fn(), convertImage: vi.fn() },
  removed: [] as string[],
  drives: { count: 2, present: [false, false] },
}));

vi.mock('@/bus/emulator', () => ({
  gsEval: async (path: string) => {
    // find role=floppy_drive: the machine's drives, as object references
    if (path === 'find')
      return Array.from({ length: drives.count }, (_, i) => ({
        object: 'floppy_drive',
        name: '',
        path: `machine.floppy.drive[${i}]`,
      }));
    const m = /^machine\.floppy\.drive\[(\d+)\]\.present$/.exec(path);
    return m ? drives.present[Number(m[1])] : null;
  },
  gsErrorText: (res: unknown) => String(res),
  gsEvalWithProgress: vi.fn(),
  isModuleReady: () => true,
  getModule: () => null,
}));

vi.mock('@/bus/vfs', async (importOriginal) => ({
  ...(await importOriginal<typeof import('@/bus/vfs')>()),
  pathSize: async () => 500 * 1024 * 1024,
  pathExists: async () => false,
  rmPath: async (p: string) => removed.push(p),
}));

vi.mock('@/bus/media', async (importOriginal) => ({
  // The real thin wrappers (machineCreated, fdDrivePresent, ...) over the
  // mocked gsEval; the attach helpers mocked.
  ...(await importOriginal<typeof import('@/bus/media')>()),
  insertFloppy: (...a: unknown[]) => mediaMock.insertFloppy(...a),
  detectFdDriveCount: async () => drives.count,
  convertImage: (...a: unknown[]) => mediaMock.convertImage(...a),
  ejectMedia: vi.fn(),
  mountImage: vi.fn(),
  machineDevices: async () => [],
  deviceLabel: () => '',
  imageInUseUnder: async (paths: string[]) => paths.find((p) => images.mounted[p]) ?? null,
}));

import ImageCategorySection from '@/components/panel-views/images/ImageCategorySection.svelte';
import { setOpfsBackend } from '@/bus/opfs';
import { MockOpfs } from '../helpers/mockOpfs';
import { images } from '@/state/images.svelte';
import { dialogs } from '@/state/dialogs.svelte';
import { _resetForTests as resetToasts } from '@/state/toasts.svelte';
import { machine } from '@/state/machine.svelte';
import { ejectMedia } from '@/bus/media';
import { closeContextMenu } from '@/components/common/ContextMenu.svelte';

beforeEach(() => {
  setOpfsBackend(new MockOpfs());
  dialogs.current = null;
  closeContextMenu();
  resetToasts();
  images.mounted = {};
  drives.count = 2;
  drives.present = [false, false];
  mediaMock.insertFloppy.mockReset();
  mediaMock.insertFloppy.mockResolvedValue({
    ok: true,
    mount: { kind: 'fd', bus: 'floppy', drive: 1 },
  });
});

async function menuFor(name: string, cat: 'fd' | 'hd' = 'fd'): Promise<HTMLElement[]> {
  const { container } = render(ImageCategorySection, {
    cat,
    open: true,
    onToggle: () => {},
  });
  let row: HTMLElement | undefined;
  await waitFor(() => {
    row = Array.from(container.querySelectorAll<HTMLElement>('.image-row')).find((r) =>
      r.querySelector('.name')?.textContent?.includes(name),
    );
    expect(row).toBeTruthy();
  });
  await fireEvent.contextMenu(row!);
  await waitFor(() => expect(document.querySelector('.context-menu')).not.toBeNull());
  return Array.from(document.querySelectorAll<HTMLElement>('.context-menu .item'));
}

const labelsOf = (items: HTMLElement[]) => items.map((e) => e.textContent?.trim() ?? '');

describe('ImageCategorySection — floppy drive choice', () => {
  it('offers each drive by number, and inserts into the one chosen', async () => {
    const items = await menuFor('Disk_Tools.dsk');
    expect(labelsOf(items)).toEqual(
      expect.arrayContaining(['Insert', 'Insert into drive 1', 'Insert into drive 2']),
    );
    await fireEvent.click(items.find((e) => e.textContent?.trim() === 'Insert into drive 2')!);
    await waitFor(() =>
      expect(mediaMock.insertFloppy).toHaveBeenCalledWith(
        '/opfs/images/fd/Disk_Tools.dsk',
        null,
        1,
      ),
    );
  });

  it('marks a drive that holds a disk as unavailable', async () => {
    drives.present = [true, false];
    const items = await menuFor('Disk_Tools.dsk');
    const drive1 = items.find((e) => e.textContent?.trim() === 'Insert into drive 1')!;
    expect(drive1.getAttribute('aria-disabled')).toBe('true');
    const drive2 = items.find((e) => e.textContent?.trim() === 'Insert into drive 2')!;
    expect(drive2.hasAttribute('aria-disabled')).toBe(false);
  });

  it('offers no drive list on a one-drive machine', async () => {
    drives.count = 1;
    const items = labelsOf(await menuFor('Disk_Tools.dsk'));
    expect(items).toContain('Insert');
    expect(items.some((l) => l.startsWith('Insert into drive'))).toBe(false);
  });
});

describe('ImageCategorySection — the disk as the Mac has it', () => {
  it('is offered for a disk in a drive, and asks for a name', async () => {
    expect(labelsOf(await menuFor('Disk_Tools.dsk'))).not.toContain('Save with the Mac’s changes…');
    closeContextMenu();
    images.mounted = {
      '/opfs/images/fd/Disk_Tools.dsk': { kind: 'fd', bay: 'machine.floppy.drive[0]', drive: 0 },
    };
    const items = await menuFor('Disk_Tools.dsk');
    const save = items.find((e) => e.textContent?.trim() === 'Save with the Mac’s changes…')!;
    await fireEvent.click(save);
    await waitFor(() => expect(dialogs.current).not.toBeNull());
  });
});

describe('ImageCategorySection — rename and delete', () => {
  const click = (items: HTMLElement[], label: string) =>
    fireEvent.click(items.find((e) => e.textContent?.trim() === label)!);

  // A rename or delete under a running machine would make every later
  // checkpoint, Save State and Resume fail.
  // The items are greyed, with the reason, so the refusal is seen before a
  // click (decision 8).
  it.each(['Rename', 'Delete'])('refuses %s of a mounted image', async (label) => {
    images.mounted['/opfs/images/fd/Disk_Tools.dsk'] = {
      kind: 'fd',
      bay: 'machine.floppy.drive[0]',
      drive: 0,
    };
    try {
      const item = (await menuFor('Disk_Tools.dsk')).find((e) => e.textContent?.trim() === label)!;
      expect(item.getAttribute('aria-disabled')).toBe('true');
      expect(item.getAttribute('title')).toMatch(/eject it first/);
      await fireEvent.click(item);
      expect(dialogs.current).toBeNull();
    } finally {
      closeContextMenu();
      delete images.mounted['/opfs/images/fd/Disk_Tools.dsk'];
    }
  });

  // Another tab's machine holds the image's lock (lib/fileLocks).
  it.each(['Rename', 'Delete'])('refuses %s of an image another tab uses', async (label) => {
    const held = [{ name: 'gs-file:/opfs/images/fd/Disk_Tools.dsk' }];
    Object.defineProperty(navigator, 'locks', {
      value: { query: async () => ({ held }) },
      configurable: true,
    });
    try {
      const item = (await menuFor('Disk_Tools.dsk')).find((e) => e.textContent?.trim() === label)!;
      expect(item.getAttribute('aria-disabled')).toBe('true');
      expect(item.getAttribute('title')).toMatch(/another tab/);
    } finally {
      closeContextMenu();
      // @ts-expect-error test cleanup of the stub
      delete navigator.locks;
    }
  });

  // A name another image has is refused under the field.
  it('refuses a name another image already has', async () => {
    await click(await menuFor('Disk_Tools.dsk'), 'Rename');
    await waitFor(() => expect(dialogs.current?.kind).toBe('text'));
    const q = dialogs.current as { validate: (v: string) => string };
    expect(q.validate('System_7.0_Install.dsk')).toMatch(/already exists/);
    expect(q.validate('Disk_Tools.dsk')).toBe('');
    expect(q.validate('fresh.dsk')).toBe('');
  });
});

// Eject of a floppy the Mac is using would lose its unsaved writes, so it
// asks first, and ejects only when confirmed.
describe('ImageCategorySection — eject of a floppy in use', () => {
  const where = { kind: 'fd', bay: 'machine.floppy.drive[0]', drive: 0 } as const;
  beforeEach(() => {
    images.mounted['/opfs/images/fd/Disk_Tools.dsk'] = where;
    vi.mocked(ejectMedia).mockReset();
    vi.mocked(ejectMedia).mockResolvedValue({ ok: true } as Awaited<ReturnType<typeof ejectMedia>>);
  });
  const eject = async () =>
    fireEvent.click(
      (await menuFor('Disk_Tools.dsk')).find((e) => e.textContent?.trim() === 'Eject')!,
    );

  it.each([
    [true, 1],
    [false, 0],
  ])('asks first, warning of lost writes (confirmed: %s)', async (answer, ejects) => {
    machine.status = 'running';
    try {
      await eject();
      await waitFor(() => expect(dialogs.current?.kind).toBe('confirm'));
      const q = dialogs.current as { message: string; resolve: (ok: boolean) => void };
      expect(q.message).toMatch(/not yet written to it is lost/);
      expect(ejectMedia).not.toHaveBeenCalled();
      dialogs.current = null;
      q.resolve(answer);
      await waitFor(() => expect(ejectMedia).toHaveBeenCalledTimes(ejects));
      if (!answer) await new Promise((r) => setTimeout(r, 0));
      expect(ejectMedia).toHaveBeenCalledTimes(ejects);
      expect(images.mounted['/opfs/images/fd/Disk_Tools.dsk'] ? 0 : 1).toBe(ejects);
    } finally {
      machine.status = 'no-machine';
    }
  });

  // The question speaks of the Lisa on a Lisa, not of the Mac and ⌘E.
  it('on a Lisa, speaks of the Lisa, not the Mac and ⌘E', async () => {
    machine.status = 'running';
    machine.mmuKind = 'lisa_segment';
    try {
      await eject();
      await waitFor(() => expect(dialogs.current?.kind).toBe('confirm'));
      const q = dialogs.current as { message: string; resolve: (ok: boolean) => void };
      expect(q.message).toMatch(/The Lisa may be using/);
      expect(q.message).not.toMatch(/Mac|⌘E/);
      dialogs.current = null;
      q.resolve(false);
    } finally {
      machine.status = 'no-machine';
      machine.mmuKind = 'none';
    }
  });

  it('ejects without asking when no machine is running', async () => {
    machine.status = 'no-machine';
    await eject();
    await waitFor(() => expect(ejectMedia).toHaveBeenCalledWith(where));
    expect(dialogs.current).toBeNull();
  });
});

// A medium a drive holds from outside the store (a floppy or CD
// inserted from an archive in /opfs/upload) is listed, to be ejected here.
describe('ImageCategorySection — media from outside the store', () => {
  it('lists what a drive holds from elsewhere, with Eject only', async () => {
    images.mounted = {
      '/opfs/upload/Games.sit/Lode Runner.dsk': {
        kind: 'fd',
        bay: 'machine.floppy.drive[0]',
        drive: 0,
      },
    };
    const items = await menuFor('Lode Runner.dsk');
    expect(labelsOf(items)).toEqual(['Eject']);
    expect(document.body.textContent).toContain('in Games.sit');
  });
});

// The core's refusal names the bay and a SCSI command.
describe('ejectRefusalText', () => {
  it('says a locked disc in words', async () => {
    const { ejectRefusalText } = await vi.importActual<typeof import('@/bus/media')>('@/bus/media');
    expect(
      ejectRefusalText('device[3].eject: the guest has locked the drive (PREVENT MEDIUM REMOVAL)'),
    ).toBe('the Mac is using this disc. Eject it in the Mac (drag it to the Trash or press ⌘E)');
    expect(ejectRefusalText('machine.scsi.bus.device[3].eject: no medium present')).toBe(
      'no medium present',
    );
  });
});

// A Compact runs on when the user looks at another tab, which takes this
// view away.
describe('ImageCategorySection — compacting', () => {
  const raw = '/opfs/images/hd/hd1.img';
  const mount = { kind: 'hd', bay: 'machine.scsi.bus.device[0]', drive: 0 } as const;

  async function compact(during: () => void | Promise<void>): Promise<void> {
    removed.length = 0;
    let finished = false;
    mediaMock.convertImage.mockImplementation(async () => {
      await during();
      finished = true;
      return { bytes_in: 500, stored_bytes: 100 };
    });
    const items = await menuFor('hd1.img', 'hd');
    await fireEvent.click(items.find((e) => e.textContent?.trim().startsWith('Compact'))!);
    await waitFor(() => expect(dialogs.current?.kind).toBe('confirm'));
    const q = dialogs.current as unknown as { resolve: (ok: boolean) => void };
    dialogs.current = null;
    q.resolve(true);
    await waitFor(() => expect(finished && !images.busy[raw]).toBe(true));
  }

  it('keeps the disk locked in a view opened meanwhile, then removes the raw file', async () => {
    await compact(async () => {
      cleanup();
      const items = await menuFor('hd1.img', 'hd');
      expect(labelsOf(items)).toEqual(['Compacting…']);
      closeContextMenu();
    });
    expect(removed).toEqual([raw]);
  });

  it('keeps the raw file when a machine took it meanwhile, and drops the copy', async () => {
    await compact(() => void (images.mounted[raw] = mount));
    expect(removed).toEqual(['/opfs/images/hd/hd1.dmg']);
  });
});
