import { render, waitFor, fireEvent } from '@testing-library/svelte';
import { describe, it, expect, beforeEach, vi } from 'vitest';

// Mock the emulator bridge so files.list returns canned partition / volume
// listings — exercises the Filesystem tree's descent into a disk image
// without a running WASM module. files.list returns a native array of
// {name,kind,size} objects (VK_LIST of VK_MAP through the gsEval bridge), so
// the mock returns arrays directly rather than JSON strings. Declared via
// vi.hoisted so the spy exists before the (hoisted) vi.mock factory runs.
const { gsEvalMock, mediaMock, core } = vi.hoisted(() => ({
  gsEvalMock: vi.fn(),
  core: { machineCreated: false, inUse: null as string | null },
  mediaMock: {
    insertFloppy: vi.fn(),
    mountImage: vi.fn(),
  },
}));

vi.mock('@/bus/emulator', () => ({
  gsEval: (path: string, args?: unknown[]) => gsEvalMock(path, args),
  gsErrorText: (res: unknown) => String(res),
  isModuleReady: () => true,
  getModule: () => null,
}));

// The drive helpers, so "Insert into floppy drive" on an in-image file can be
// checked for the path it hands over without a machine profile behind it.
vi.mock('@/bus/media', async (importOriginal) => ({
  // The real thin wrappers (machineCreated, fdDrivePresent, ...) over the
  // mocked gsEval; the attach helpers mocked.
  ...(await importOriginal<typeof import('@/bus/media')>()),
  insertFloppy: (...a: unknown[]) => mediaMock.insertFloppy(...a),
  mountImage: (...a: unknown[]) => mediaMock.mountImage(...a),
  imageInUseUnder: async () => core.inUse,
}));

import FilesystemView from '@/components/panel-views/filesystem/FilesystemView.svelte';
import { setOpfsBackend } from '@/bus/opfs';
import { MockOpfs } from '../helpers/mockOpfs';
import type { OpfsEntry } from '@/bus/types';
import { filesystem, setFsExpanded, clearFsSelection } from '@/state/filesystem.svelte';
import { pathKey } from '@/lib/treePath';
import { tick } from 'svelte';
import { closeContextMenu } from '@/components/common/ContextMenu.svelte';
import { images } from '@/state/images.svelte';
import { makeDataTransfer, labels, rowFor } from '../helpers/fsTree';
import { toasts, _resetForTests as resetToasts } from '@/state/toasts.svelte';

// Backend whose /opfs root holds a disk image, a plain file, and a target
// folder. Tracks readFile / delete / move so the download and drag tests can
// assert the flow.
class ImgRootOpfs extends MockOpfs {
  readFileCalls: string[] = [];
  deleteCalls: string[] = [];
  moveCalls: [string, string][] = [];
  async list(dir: string): Promise<OpfsEntry[]> {
    if (dir === '/opfs') {
      return [
        { name: 'extracted', path: '/opfs/extracted', kind: 'directory' },
        { name: 'disk.img', path: '/opfs/disk.img', kind: 'file' },
        { name: 'notes.txt', path: '/opfs/notes.txt', kind: 'file' },
      ];
    }
    return [];
  }
  async readFile(path: string): Promise<Blob> {
    this.readFileCalls.push(path);
    const blob = new Blob(['payload']);
    // jsdom's Blob lacks arrayBuffer(); downloadOne materialises the bytes
    // through it before deleting the scratch file, so shim the one method.
    if (typeof blob.arrayBuffer !== 'function') {
      (blob as unknown as { arrayBuffer: () => Promise<ArrayBuffer> }).arrayBuffer = async () =>
        new TextEncoder().encode('payload').buffer as ArrayBuffer;
    }
    return blob;
  }
  async delete(path: string): Promise<void> {
    this.deleteCalls.push(path);
  }
  async move(src: string, dst: string): Promise<void> {
    this.moveCalls.push([src, dst]);
  }
}

// The core's files.list of /opfs: the same entries, with the one file its
// format registry recognises marked expandable (the tree routes on the flag,
// not on the ".img" extension).
const OPFS_ROOT_LISTING = [
  { name: 'extracted', kind: 'directory', size: 0, expandable: false },
  { name: 'disk.img', kind: 'file', size: 819200, expandable: true },
  { name: 'notes.txt', kind: 'file', size: 12, expandable: false },
];

const createObjectURL = vi.fn(() => 'blob:mock');

let backend: ImgRootOpfs;

beforeEach(() => {
  backend = new ImgRootOpfs();
  setOpfsBackend(backend);
  filesystem.expanded = { '/opfs': true };
  filesystem.dragSourcePath = null;
  clearFsSelection();
  createObjectURL.mockClear();
  // jsdom lacks these; stub so saveBlob() runs without navigating.
  (URL as unknown as { createObjectURL: unknown }).createObjectURL = createObjectURL;
  (URL as unknown as { revokeObjectURL: unknown }).revokeObjectURL = () => {};
  vi.spyOn(HTMLAnchorElement.prototype, 'click').mockImplementation(() => {});
  core.machineCreated = false;
  core.inUse = null;
  for (const m of Object.values(mediaMock)) {
    m.mockReset();
    m.mockResolvedValue({ ok: true, mount: { kind: 'fd', bus: 'floppy', drive: 0 } });
  }
  gsEvalMock.mockReset();
  gsEvalMock.mockImplementation(async (path: string, args?: unknown[]) => {
    if (path === 'files.cp') return true;
    if (path === 'machine.created') return core.machineCreated;
    const target = (args?.[0] as string) ?? '';
    if (path === 'files.path_size')
      return target.endsWith('.img') ? (target.endsWith('HD.img') ? 20971520 : 819200) : 4522;
    if (path === 'files.identify') {
      const floppy = target.endsWith('.img') && !target.endsWith('HD.img');
      const hd = target.endsWith('HD.img');
      return {
        opens: floppy || hd,
        refusal: '',
        archive: '',
        floppy: floppy ? 'gcr800' : '',
        fits: floppy ? ['floppy'] : hd ? ['hd'] : [],
        kind: floppy ? 'floppy' : hd ? 'hd' : '',
        volumes: [],
      };
    }
    if (path !== 'files.list') return null;
    const dir = (args?.[0] as string) ?? '';
    if (dir === '/opfs') return OPFS_ROOT_LISTING;
    if (dir === '/opfs/disk.img') {
      return [
        { name: 'partition1', kind: 'directory', size: 0 },
        { name: 'partition2', kind: 'directory', size: 0 },
      ];
    }
    if (dir === '/opfs/disk.img/partition1') {
      return [
        { name: 'System Folder', kind: 'directory', size: 0 },
        { name: 'Read Me', kind: 'file', size: 4522 },
        // A name the HFS reader surfaced from an in-name '/': OPFS rejects ':'.
        { name: 'Install 1:2.img', kind: 'file', size: 819200 },
        { name: 'HD.img', kind: 'file', size: 20971520 },
      ];
    }
    return [];
  });
});

describe('FilesystemView — disk-image descent', () => {
  it('collapses a lone synthetic partition (floppy shows volume contents directly)', async () => {
    // A floppy has no partition map — the VFS reports a single partition1.
    gsEvalMock.mockImplementation(async (path: string, args?: unknown[]) => {
      if (path !== 'files.list') return null;
      const dir = (args?.[0] as string) ?? '';
      if (dir === '/opfs') return OPFS_ROOT_LISTING;
      if (dir === '/opfs/disk.img') return [{ name: 'partition1', kind: 'directory', size: 0 }];
      if (dir === '/opfs/disk.img/partition1')
        return [
          { name: 'System Folder', kind: 'directory', size: 0 },
          { name: 'Read Me', kind: 'file', size: 4522 },
        ];
      return [];
    });

    const { container } = render(FilesystemView);
    setFsExpanded('/opfs', true);
    await waitFor(() => expect(labels(container)).toContain('disk.img'));
    await fireEvent.click(rowFor(container, 'disk.img'));

    await waitFor(() => {
      const l = labels(container);
      expect(l).toContain('System Folder');
      expect(l).toContain('Read Me');
    });
    // The redundant partition level is hidden.
    expect(labels(container)).not.toContain('partition1');
  });

  it('expands a disk image into its partitions, then the volume contents', async () => {
    const { container } = render(FilesystemView);
    setFsExpanded('/opfs', true);
    await waitFor(() => expect(labels(container)).toContain('disk.img'));

    // disk.img is expandable (a twistie row), notes.txt is a plain leaf.
    await fireEvent.click(rowFor(container, 'disk.img'));
    await waitFor(() => {
      expect(labels(container)).toContain('partition1');
      expect(labels(container)).toContain('partition2');
    });
    expect(gsEvalMock).toHaveBeenCalledWith('files.list', ['/opfs/disk.img']);

    await fireEvent.click(rowFor(container, 'partition1'));
    await waitFor(() => {
      expect(labels(container)).toContain('System Folder');
      expect(labels(container)).toContain('Read Me');
    });
    expect(gsEvalMock).toHaveBeenCalledWith('files.list', ['/opfs/disk.img/partition1']);
  });

  it("shows each entry's size and modification date", async () => {
    const mtime = new Date(2026, 9, 4, 14, 32).getTime() / 1000; // local time
    gsEvalMock.mockImplementation(async (path: string, args?: unknown[]) => {
      if (path !== 'files.list') return null;
      const dir = (args?.[0] as string) ?? '';
      if (dir === '/opfs') return OPFS_ROOT_LISTING;
      if (dir === '/opfs/disk.img') return [{ name: 'partition1', kind: 'directory', size: 0 }];
      if (dir === '/opfs/disk.img/partition1')
        return [
          { name: 'System Folder', kind: 'directory', size: 0, mtime },
          { name: 'Read Me', kind: 'file', size: 4522, mtime: 0 },
        ];
      return [];
    });

    const { container } = render(FilesystemView);
    const cols = (label: string) =>
      Array.from(rowFor(container, label).querySelectorAll('.tree-col')).map((e) => e.textContent);
    setFsExpanded('/opfs', true);
    await waitFor(() => expect(labels(container)).toContain('disk.img'));
    // OPFS gave the mock no size: the core's listing fills it in.
    expect(cols('disk.img')).toEqual(['800 KB', '']);
    expect(cols('extracted')).toEqual(['', '']);

    await fireEvent.click(rowFor(container, 'disk.img'));
    await waitFor(() => expect(labels(container)).toContain('Read Me'));
    // A directory has no size; an unknown date (0) is blank.
    expect(cols('System Folder')).toEqual(['', '2026-10-04 14:32']);
    expect(cols('Read Me')).toEqual(['4.4 KB', '']);
  });

  it('shows no context menu for a read-only node inside an image', async () => {
    const { container } = render(FilesystemView);
    setFsExpanded('/opfs', true);
    await waitFor(() => expect(labels(container)).toContain('disk.img'));
    await fireEvent.click(rowFor(container, 'disk.img'));
    await waitFor(() => expect(labels(container)).toContain('partition1'));

    await fireEvent.contextMenu(rowFor(container, 'partition1'));
    // Give any menu a chance to mount, then assert none did.
    await Promise.resolve();
    expect(document.querySelector('.context-menu')).toBeNull();
  });

  it('still offers a full context menu on the image file itself', async () => {
    const { container } = render(FilesystemView);
    setFsExpanded('/opfs', true);
    await waitFor(() => expect(labels(container)).toContain('disk.img'));

    await fireEvent.contextMenu(rowFor(container, 'disk.img'));
    await waitFor(() => expect(document.querySelector('.context-menu')).not.toBeNull());
    const items = Array.from(document.querySelectorAll('.context-menu .item')).map((e) =>
      e.textContent?.trim(),
    );
    expect(items).toContain('Delete');
    expect(items).toContain('Rename');
    document.dispatchEvent(new KeyboardEvent('keydown', { key: 'Escape' }));
  });

  it('downloads a file inside an image by extracting it via files.cp', async () => {
    const { container } = render(FilesystemView);
    setFsExpanded('/opfs', true);
    await waitFor(() => expect(labels(container)).toContain('disk.img'));
    await fireEvent.click(rowFor(container, 'disk.img'));
    await waitFor(() => expect(labels(container)).toContain('partition1'));
    await fireEvent.click(rowFor(container, 'partition1'));
    await waitFor(() => expect(labels(container)).toContain('Read Me'));

    await fireEvent.contextMenu(rowFor(container, 'Read Me'));
    await waitFor(() => expect(document.querySelector('.context-menu')).not.toBeNull());
    const download = Array.from(document.querySelectorAll('.context-menu .item')).find(
      (e) => e.textContent?.trim() === 'Save to computer…',
    ) as HTMLElement;
    expect(download).toBeTruthy();
    await fireEvent.click(download);

    await waitFor(() => {
      const cp = gsEvalMock.mock.calls.find((c) => c[0] === 'files.cp');
      expect(cp).toBeTruthy();
      const [src, scratch] = cp![1] as [string, string];
      expect(src).toBe('/opfs/disk.img/partition1/Read Me');
      // The data fork is copied to a scratch path, read, then cleaned up.
      expect(backend.readFileCalls).toContain(scratch);
      expect(backend.deleteCalls).toContain(scratch);
      expect(createObjectURL).toHaveBeenCalled();
    });
  });

  // An application comes out whole, not as a 0-byte file with nothing said.
  // (The mock answers every in-image path_size, the resource fork's too.)
  it('says when a download leaves out a resource fork, and removes its sidecar', async () => {
    resetToasts();
    const { container } = render(FilesystemView);
    setFsExpanded('/opfs', true);
    await waitFor(() => expect(labels(container)).toContain('disk.img'));
    await fireEvent.click(rowFor(container, 'disk.img'));
    await waitFor(() => expect(labels(container)).toContain('partition1'));
    await fireEvent.click(rowFor(container, 'partition1'));
    await waitFor(() => expect(labels(container)).toContain('Read Me'));
    await fireEvent.contextMenu(rowFor(container, 'Read Me'));
    await waitFor(() => expect(document.querySelector('.context-menu')).not.toBeNull());
    const download = Array.from(document.querySelectorAll('.context-menu .item')).find(
      (e) => e.textContent?.trim() === 'Save to computer…',
    ) as HTMLElement;
    await fireEvent.click(download);
    await waitFor(() =>
      expect(
        toasts.active.some((t) => /data fork only: 'Read Me' also has a resource fork/.test(t.msg)),
      ).toBe(true),
    );
    expect(backend.deleteCalls.some((p) => /\/\._[^/]*Read_Me$/.test(p))).toBe(true);
  });

  it('downloads a plain OPFS file by reading it directly (no files.cp)', async () => {
    const { container } = render(FilesystemView);
    setFsExpanded('/opfs', true);
    await waitFor(() => expect(labels(container)).toContain('notes.txt'));

    await fireEvent.contextMenu(rowFor(container, 'notes.txt'));
    await waitFor(() => expect(document.querySelector('.context-menu')).not.toBeNull());
    const download = Array.from(document.querySelectorAll('.context-menu .item')).find(
      (e) => e.textContent?.trim() === 'Save to computer…',
    ) as HTMLElement;
    expect(download).toBeTruthy();
    await fireEvent.click(download);

    await waitFor(() => {
      expect(backend.readFileCalls).toContain('/opfs/notes.txt');
      expect(createObjectURL).toHaveBeenCalled();
    });
    expect(gsEvalMock.mock.calls.find((c) => c[0] === 'files.cp')).toBeUndefined();
  });

  it('copies a file OUT of an image when dragged to an OPFS folder', async () => {
    const { container } = render(FilesystemView);
    setFsExpanded('/opfs', true);
    await waitFor(() => expect(labels(container)).toContain('disk.img'));
    await fireEvent.click(rowFor(container, 'disk.img'));
    await waitFor(() => expect(labels(container)).toContain('partition1'));
    await fireEvent.click(rowFor(container, 'partition1'));
    await waitFor(() => expect(labels(container)).toContain('Read Me'));

    const dt = makeDataTransfer();
    await fireEvent.dragStart(rowFor(container, 'Read Me'), { dataTransfer: dt });
    // A read-only image source copies (it can't be moved out).
    expect(dt.effectAllowed).toBe('copy');
    await fireEvent.drop(rowFor(container, 'extracted'), { dataTransfer: dt });

    await waitFor(() => {
      const cp = gsEvalMock.mock.calls.find((c) => c[0] === 'files.cp');
      expect(cp).toBeTruthy();
      expect(cp![1]).toEqual(['/opfs/disk.img/partition1/Read Me', '/opfs/extracted/Read Me']);
    });
    // The source is never deleted — the image is read-only.
    expect(backend.deleteCalls).toHaveLength(0);
  });

  it('copies a folder OUT of an image recursively (-r)', async () => {
    const { container } = render(FilesystemView);
    setFsExpanded('/opfs', true);
    await waitFor(() => expect(labels(container)).toContain('disk.img'));
    await fireEvent.click(rowFor(container, 'disk.img'));
    await waitFor(() => expect(labels(container)).toContain('partition1'));
    await fireEvent.click(rowFor(container, 'partition1'));
    await waitFor(() => expect(labels(container)).toContain('System Folder'));

    const dt = makeDataTransfer();
    await fireEvent.dragStart(rowFor(container, 'System Folder'), { dataTransfer: dt });
    await fireEvent.drop(rowFor(container, 'extracted'), { dataTransfer: dt });

    await waitFor(() => {
      const cp = gsEvalMock.mock.calls.find((c) => c[0] === 'files.cp');
      expect(cp).toBeTruthy();
      expect(cp![1]).toEqual([
        '/opfs/disk.img/partition1/System Folder',
        '/opfs/extracted/System Folder',
        true,
      ]);
    });
  });

  it('sanitises an OPFS-hostile name (colon) when copying out of an image', async () => {
    const { container } = render(FilesystemView);
    setFsExpanded('/opfs', true);
    await waitFor(() => expect(labels(container)).toContain('disk.img'));
    await fireEvent.click(rowFor(container, 'disk.img'));
    await waitFor(() => expect(labels(container)).toContain('partition1'));
    await fireEvent.click(rowFor(container, 'partition1'));
    await waitFor(() => expect(labels(container)).toContain('Install 1:2.img'));

    const dt = makeDataTransfer();
    await fireEvent.dragStart(rowFor(container, 'Install 1:2.img'), { dataTransfer: dt });
    await fireEvent.drop(rowFor(container, 'extracted'), { dataTransfer: dt });

    await waitFor(() => {
      const cp = gsEvalMock.mock.calls.find((c) => c[0] === 'files.cp');
      expect(cp).toBeTruthy();
      // Source keeps its ':'; destination is sanitised so the OPFS write
      // succeeds instead of silently failing.
      expect(cp![1]).toEqual([
        '/opfs/disk.img/partition1/Install 1:2.img',
        '/opfs/extracted/Install 1_2.img',
      ]);
    });
  });

  it('moves (not copies) a plain OPFS file dragged within OPFS', async () => {
    const { container } = render(FilesystemView);
    setFsExpanded('/opfs', true);
    await waitFor(() => expect(labels(container)).toContain('notes.txt'));

    const dt = makeDataTransfer();
    await fireEvent.dragStart(rowFor(container, 'notes.txt'), { dataTransfer: dt });
    expect(dt.effectAllowed).toBe('move');
    await fireEvent.drop(rowFor(container, 'extracted'), { dataTransfer: dt });

    await waitFor(() => {
      expect(backend.moveCalls).toContainEqual(['/opfs/notes.txt', '/opfs/extracted/notes.txt']);
    });
    expect(gsEvalMock.mock.calls.find((c) => c[0] === 'files.cp')).toBeUndefined();
  });

  // dragOver must set a dropEffect compatible with the dragStart
  // effectAllowed, or the browser silently rejects the drop. The source path
  // here ("Read Me") contains a space, which a path re-derived from the
  // space-joined key would mangle, flipping copy → move.
  it('sets dropEffect=copy when dragging a spaced in-image file over OPFS', async () => {
    const { container } = render(FilesystemView);
    setFsExpanded('/opfs', true);
    await waitFor(() => expect(labels(container)).toContain('disk.img'));
    await fireEvent.click(rowFor(container, 'disk.img'));
    await waitFor(() => expect(labels(container)).toContain('partition1'));
    await fireEvent.click(rowFor(container, 'partition1'));
    await waitFor(() => expect(labels(container)).toContain('Read Me'));

    const dt = makeDataTransfer();
    await fireEvent.dragStart(rowFor(container, 'Read Me'), { dataTransfer: dt });
    expect(dt.effectAllowed).toBe('copy');
    await fireEvent.dragOver(rowFor(container, 'extracted'), { dataTransfer: dt });
    expect(dt.dropEffect).toBe('copy');
  });

  it('sets dropEffect=move when dragging an OPFS file over an OPFS folder', async () => {
    const { container } = render(FilesystemView);
    setFsExpanded('/opfs', true);
    await waitFor(() => expect(labels(container)).toContain('notes.txt'));

    const dt = makeDataTransfer();
    await fireEvent.dragStart(rowFor(container, 'notes.txt'), { dataTransfer: dt });
    await fireEvent.dragOver(rowFor(container, 'extracted'), { dataTransfer: dt });
    expect(dt.dropEffect).toBe('move');
  });

  // Moving or deleting an image the machine is using would leave it
  // writing to a vanished path, and every later checkpoint would fail.
  it('refuses to move or delete an image the machine is using', async () => {
    resetToasts();
    core.inUse = '/opfs/notes.txt';
    const { container } = render(FilesystemView);
    setFsExpanded('/opfs', true);
    await waitFor(() => expect(labels(container)).toContain('notes.txt'));

    const dt = makeDataTransfer();
    await fireEvent.dragStart(rowFor(container, 'notes.txt'), { dataTransfer: dt });
    await fireEvent.drop(rowFor(container, 'extracted'), { dataTransfer: dt });
    await waitFor(() =>
      expect(toasts.active.some((t) => /while the machine is using it/.test(t.msg))).toBe(true),
    );
    expect(backend.moveCalls).toEqual([]);

    await fireEvent.contextMenu(rowFor(container, 'notes.txt'));
    await waitFor(() => expect(document.querySelector('.context-menu')).not.toBeNull());
    const del = Array.from(document.querySelectorAll('.context-menu .item')).find(
      (e) => e.textContent?.trim() === 'Delete',
    ) as HTMLElement;
    await fireEvent.click(del);
    await new Promise((r) => setTimeout(r, 20));
    expect(document.body.textContent).not.toContain("This can't be undone");
    expect(backend.deleteCalls).toEqual([]);
  });
});

describe('FilesystemView — files added elsewhere', () => {
  it('shows a file another writer put in an open folder', async () => {
    let added = false;
    const list = backend.list.bind(backend);
    backend.list = async (dir) =>
      added && dir === '/opfs/extracted'
        ? [{ name: 'New.txt', path: '/opfs/extracted/New.txt', kind: 'file' }]
        : list(dir);
    filesystem.expanded = { '/opfs': true, [pathKey(['/opfs', '/opfs/extracted'])]: true };
    const { container } = render(FilesystemView);
    await waitFor(() => expect(labels(container)).toContain('extracted'));
    added = true;
    await waitFor(() => expect(labels(container)).toContain('New.txt'), { timeout: 5000 });
  });
});

describe('FilesystemView — media inside an image or archive', () => {
  async function menuFor(name: string): Promise<string[]> {
    const { container } = render(FilesystemView);
    setFsExpanded('/opfs', true);
    await waitFor(() => expect(labels(container)).toContain('disk.img'));
    await fireEvent.click(rowFor(container, 'disk.img'));
    await waitFor(() => expect(labels(container)).toContain('partition1'));
    await fireEvent.click(rowFor(container, 'partition1'));
    await waitFor(() => expect(labels(container)).toContain(name));
    closeContextMenu(); // the last test's
    await tick();
    await fireEvent.contextMenu(rowFor(container, name));
    await waitFor(() => expect(document.querySelector('.context-menu')).not.toBeNull());
    return Array.from(document.querySelectorAll('.context-menu .item')).map(
      (e) => e.textContent?.trim() ?? '',
    );
  }

  function clickItem(label: string) {
    const el = Array.from(document.querySelectorAll('.context-menu .item')).find(
      (e) => e.textContent?.trim() === label,
    ) as HTMLElement;
    expect(el).toBeTruthy();
    return fireEvent.click(el);
  }

  it('offers no drive action without a machine', async () => {
    expect(await menuFor('Install 1:2.img')).toEqual(['Save to computer…', 'Save as MacBinary…']);
  });

  it('inserts a floppy image into a drive by its in-image path', async () => {
    core.machineCreated = true;
    const items = await menuFor('Install 1:2.img');
    expect(items).toContain('Insert into floppy drive');
    expect(items).not.toContain('Attach as hard disk');
    await clickItem('Insert into floppy drive');
    await waitFor(() =>
      expect(mediaMock.insertFloppy).toHaveBeenCalledWith(
        '/opfs/disk.img/partition1/Install 1:2.img',
        null,
      ),
    );
  });

  it('attaches a hard-disk image, and offers nothing for a file that is no medium', async () => {
    core.machineCreated = true;
    const items = await menuFor('HD.img');
    expect(items).toContain('Attach as hard disk');
    expect(items).not.toContain('Insert into CD-ROM drive');
    await clickItem('Attach as hard disk');
    await waitFor(() =>
      expect(mediaMock.mountImage).toHaveBeenCalledWith('hd', '/opfs/disk.img/partition1/HD.img'),
    );
  });

  it('offers no second drive for a disk that is in one', async () => {
    core.machineCreated = true;
    const path = '/opfs/disk.img/partition1/HD.img';
    images.mounted[path] = { kind: 'hd', bay: 'machine.scsi.bus.device[0]', drive: 0 };
    try {
      expect(await menuFor('HD.img')).toEqual(['Save to computer…', 'Save as MacBinary…']);
    } finally {
      delete images.mounted[path];
    }
  });

  it('offers only the saves for a file that is no medium', async () => {
    core.machineCreated = true;
    expect(await menuFor('Read Me')).toEqual(['Save to computer…', 'Save as MacBinary…']);
  });
});
