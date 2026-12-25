// bus/vfs.ts's path helpers: the one de-duplicating name scheme every store
// route uses ("name 2.ext", with the same-contents check), the one recursive
// file walk, and the one files.rm wrapper.
import { describe, it, expect, vi, beforeEach } from 'vitest';
import { bridge } from '../helpers/bridgeMock';
import { fakeHeap, installFakeCoreFs } from '../helpers/fakeCoreFs';

const heap = fakeHeap();
vi.mock('@/bus/emulator', async () => ({
  ...(await (await import('../helpers/bridgeMock')).emulatorModule()),
  getModuleHeap: () => heap,
}));

const { uniquePath, walkFiles, rmPath, vfsList, findStoredCopy } = await import('@/bus/vfs');

let files: Map<string, Uint8Array>;
beforeEach(() => {
  bridge.reset();
  files = installFakeCoreFs(heap);
});

describe('uniquePath', () => {
  it('is the name itself when nothing is there', async () => {
    expect(await uniquePath('/d', 'disk.dmg')).toEqual({ path: '/d/disk.dmg', same: false });
  });

  it('numbers the stem Finder style past every name taken', async () => {
    files.set('/d/disk.dmg', new Uint8Array([1]));
    files.set('/d/disk 2.dmg', new Uint8Array([2]));
    expect(await uniquePath('/d', 'disk.dmg')).toEqual({ path: '/d/disk 3.dmg', same: false });
    files.set('/d/README', new Uint8Array([1]));
    expect((await uniquePath('/d', 'README')).path).toBe('/d/README 2');
  });

  it('answers a byte-identical file already there with sameAs', async () => {
    files.set('/d/disk.dmg', new Uint8Array([1]));
    files.set('/d/disk 2.dmg', new Uint8Array([2]));
    files.set('/s/new', new Uint8Array([2]));
    expect(await uniquePath('/d', 'disk.dmg', { sameAs: '/s/new' })).toEqual({
      path: '/d/disk 2.dmg',
      same: true,
    });
  });
});

describe('walkFiles', () => {
  beforeEach(() => {
    const tree: Record<string, unknown> = {
      '/a': [
        { name: '.', kind: 'directory' },
        { name: '..', kind: 'directory' },
        { name: 'x', kind: 'file' },
        { name: 'sub', kind: 'directory' },
        { name: 'y', kind: 'file' },
      ],
      '/a/sub': [{ name: 'z', kind: 'file' }],
      '/bad': [{ name: 'unreadable', kind: 'directory' }],
      '/bad/unreadable': { error: 'image is busy' },
    };
    bridge.reply('files.list', (args: unknown) => tree[(args as [string])[0]]);
  });

  it('lists every file depth first, skipping . and ..', async () => {
    expect(await walkFiles('/a')).toEqual(['/a/x', '/a/sub/z', '/a/y']);
  });

  it('gives paths relative to the root on request', async () => {
    expect(await walkFiles('/a', { relative: true })).toEqual(['x', 'sub/z', 'y']);
  });

  it('throws, naming the directory, when one cannot be listed', async () => {
    await expect(walkFiles('/bad')).rejects.toThrow('cannot list /bad/unreadable: image is busy');
  });
});

describe('vfsList', () => {
  it("keeps a Mac file's resource-fork size apart from its data size (#416)", async () => {
    bridge.reply('files.list', () => [
      { name: 'Finder', kind: 'file', size: 0, rsrc_size: 102400, mtime: 1 },
      { name: 'System', kind: 'file', size: 860, rsrc_size: 0, mtime: 1 },
    ]);
    const [finder, system] = await vfsList('/img/System Folder');
    expect(finder).toMatchObject({ name: 'Finder', size: 0, rsrcSize: 102400 });
    expect(system.size).toBe(860);
    expect(system.rsrcSize).toBeUndefined();
  });
});

describe('rmPath', () => {
  it('removes the tree and says so', async () => {
    files.set('/d/a', new Uint8Array(1));
    files.set('/d/b/c', new Uint8Array(1));
    expect(await rmPath('/d')).toBe(true);
    expect([...files.keys()]).toEqual([]);
  });

  it('is quiet about a refusal by default, and throws its reason when checked', async () => {
    bridge.reply('files.rm', { error: "refusing to remove '/opfs'" });
    expect(await rmPath('/opfs')).toBe(false);
    await expect(rmPath('/opfs', { checked: true })).rejects.toThrow(/refusing to remove/);
  });
});

// E6-05, E7-07: a stored .dmg records its origin and name, so two imports of
// one disk never compare equal byte for byte; they are matched by the disk
// they decode to (files.udif_info's size and CRC-32).
describe('findStoredCopy', () => {
  // The fake UDIFs: a file's first byte is its CRC, its length its disk.
  beforeEach(() => {
    bridge.reply('files.udif_info', (args: unknown) => {
      const f = files.get((args as [string])[0]);
      if (!f || f[0] === 0) return { error: 'not a UDIF' };
      return { bytes: f.length * 1000, crc: f[0], tables: 1 };
    });
  });

  it('finds a stored .dmg of the same disk, whatever its bytes and name', async () => {
    files.set('/d/other.dmg', new Uint8Array([7, 1]));
    files.set('/d/disk.dmg', new Uint8Array([9, 1, 2]));
    files.set('/s/new.dmg.part', new Uint8Array([9, 5, 5]));
    expect(await findStoredCopy('/d', '/s/new.dmg.part')).toBe('/d/disk.dmg');
  });

  it('answers null for another disk of the same size', async () => {
    files.set('/d/disk.dmg', new Uint8Array([9, 1, 2]));
    files.set('/s/new.dmg.part', new Uint8Array([8, 1, 2]));
    expect(await findStoredCopy('/d', '/s/new.dmg.part')).toBeNull();
  });

  it('compares any other file byte for byte with the files of its size', async () => {
    files.set('/d/a.dsk', new Uint8Array([0, 1, 2]));
    files.set('/d/b.dsk', new Uint8Array([0, 1, 3]));
    files.set('/d/c.dsk', new Uint8Array([0, 1]));
    files.set('/s/x', new Uint8Array([0, 1, 3]));
    expect(await findStoredCopy('/d', '/s/x')).toBe('/d/b.dsk');
    files.set('/s/y', new Uint8Array([0, 2, 3]));
    expect(await findStoredCopy('/d', '/s/y')).toBeNull();
  });
});
