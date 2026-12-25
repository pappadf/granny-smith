import { describe, it, expect, vi, beforeEach } from 'vitest';

// copyOutOfImage must never overwrite an existing destination. The worst case
// is dst resolving to the very image being read (a file inside X.img named
// "X.img" dropped into the image's own folder) — fopen("wb") would truncate
// the mounted image mid-read.
const { gsEvalMock } = vi.hoisted(() => ({ gsEvalMock: vi.fn() }));
vi.mock('@/bus/emulator', () => ({
  gsEval: (p: string, a?: unknown[]) => gsEvalMock(p, a),
  gsErrorText: (res: unknown) => String(res),
  isModuleReady: () => true,
}));

import {
  adSidecarPath,
  copyOutOfImage,
  deleteItems,
  moveItems,
  opfsSafeName,
  unpackArchive,
} from '@/bus/fsOps';
import { setOpfsBackend } from '@/bus/opfs';
import { MockOpfs } from '../helpers/mockOpfs';
import type { OpfsEntry } from '@/bus/types';

// Backend whose list() returns a configurable set of existing names.
class ListOpfs extends MockOpfs {
  existing: string[] = [];
  async list(dir: string): Promise<OpfsEntry[]> {
    return this.existing.map((n) => ({ name: n, path: `${dir}/${n}`, kind: 'file' as const }));
  }
}

let backend: ListOpfs;
beforeEach(() => {
  backend = new ListOpfs();
  setOpfsBackend(backend);
  gsEvalMock.mockReset();
  gsEvalMock.mockResolvedValue(true);
});

describe('copyOutOfImage collision guards', () => {
  it('copies when the destination is free', async () => {
    const res = await copyOutOfImage(
      [{ path: '/opfs/images/fd/X.img/partition1/Read Me', isDir: false }],
      '/opfs/upload',
    );
    expect(res.failures).toEqual([]);
    expect(gsEvalMock).toHaveBeenCalledWith('files.cp', [
      '/opfs/images/fd/X.img/partition1/Read Me',
      '/opfs/upload/Read Me',
    ]);
  });

  it('fails instead of overwriting an existing destination file', async () => {
    backend.existing = ['Read Me'];
    const res = await copyOutOfImage(
      [{ path: '/opfs/images/fd/X.img/partition1/Read Me', isDir: false }],
      '/opfs/upload',
    );
    expect(res.failures).toEqual(['Read Me']);
    expect(res.firstError).toMatch(/already exists/);
    expect(gsEvalMock).not.toHaveBeenCalled();
  });

  it('refuses a destination that is the source image itself', async () => {
    // File named like its containing image, dropped into the image's folder:
    // dst === the image path. The existing-name listing is empty here so only
    // the prefix guard stands between the drop and a truncated image.
    const res = await copyOutOfImage(
      [{ path: '/opfs/images/fd/X.img/partition1/X.img', isDir: false }],
      '/opfs/images/fd',
    );
    expect(res.failures).toEqual(['X.img']);
    expect(res.firstError).toMatch(/image being copied from/);
    expect(gsEvalMock).not.toHaveBeenCalled();
  });

  it('copies a disk image out via files.cp (fork preservation is handled C-side)', async () => {
    // files.cp now writes an AppleDouble "._<name>" sidecar whenever the
    // source carries a resource fork (e.g. an NDIF image, whose block map lives
    // there), so copy-out stays a single verb — no format sniffing here and no
    // implicit export_raw decode.
    const src = '/opfs/images/cd/Drivers.toast/partition2/GC for System 7.x.img';
    const res = await copyOutOfImage([{ path: src, isDir: false }], '/opfs/images/fd');
    expect(res.failures).toEqual([]);
    expect(gsEvalMock).toHaveBeenCalledWith('files.cp', [
      src,
      '/opfs/images/fd/GC for System 7.x.img',
    ]);
    expect(gsEvalMock).not.toHaveBeenCalledWith('files.export_raw', expect.anything());
  });

  it('fails the second of two batch items whose names sanitise identically', async () => {
    // HFS surfaces in-name '/' as ':'; opfsSafeName maps both to '_'.
    expect(opfsSafeName('Install 1:2')).toBe(opfsSafeName('Install 1_2'));
    const res = await copyOutOfImage(
      [
        { path: '/opfs/images/fd/X.img/partition1/Install 1:2', isDir: false },
        { path: '/opfs/images/fd/X.img/partition1/Install 1_2', isDir: false },
      ],
      '/opfs/upload',
    );
    expect(res.total).toBe(2);
    expect(res.failures).toEqual(['Install 1_2']);
    expect(gsEvalMock).toHaveBeenCalledTimes(1);
  });
});

describe('AppleDouble sidecar path', () => {
  it('derives "._<name>" next to the data file', () => {
    expect(adSidecarPath('/opfs/images/fd/CD-ROM Setup.img')).toBe(
      '/opfs/images/fd/._CD-ROM Setup.img',
    );
    expect(adSidecarPath('bare.img')).toBe('._bare.img');
  });
});

describe('sidecar pairing on move/delete', () => {
  it('moves the "._<name>" sidecar alongside the data file', async () => {
    const be = new MockOpfs();
    setOpfsBackend(be);
    const moves: [string, string][] = [];
    vi.spyOn(be, 'move').mockImplementation(async (src: string, dst: string) => {
      moves.push([src, dst]);
    });
    const res = await moveItems(['/opfs/images/fd/CD-ROM Setup.img'], '/opfs/upload');
    expect(res.failures).toEqual([]);
    expect(moves).toContainEqual([
      '/opfs/images/fd/CD-ROM Setup.img',
      '/opfs/upload/CD-ROM Setup.img',
    ]);
    expect(moves).toContainEqual([
      '/opfs/images/fd/._CD-ROM Setup.img',
      '/opfs/upload/._CD-ROM Setup.img',
    ]);
  });

  it('deletes the "._<name>" sidecar with the data file', async () => {
    const be = new MockOpfs();
    setOpfsBackend(be);
    const deletes: string[] = [];
    vi.spyOn(be, 'delete').mockImplementation(async (p: string) => {
      deletes.push(p);
    });
    const res = await deleteItems(['/opfs/upload/CD-ROM Setup.img']);
    expect(res.failures).toEqual([]);
    expect(deletes).toContain('/opfs/upload/CD-ROM Setup.img');
    expect(deletes).toContain('/opfs/upload/._CD-ROM Setup.img');
  });

  it('counts an item inside a selected folder as deleted with it', async () => {
    const be = new MockOpfs();
    setOpfsBackend(be);
    const deletes: string[] = [];
    vi.spyOn(be, 'delete').mockImplementation(async (p: string) => {
      // files.rm of a path already gone is an error
      if (deletes.some((d) => p === d || p.startsWith(`${d}/`))) throw new Error('No such file');
      deletes.push(p);
    });
    const res = await deleteItems(['/opfs/upload/dir', '/opfs/upload/dir/a.img']);
    expect(res.failures).toEqual([]);
    expect(deletes).not.toContain('/opfs/upload/dir/a.img');
  });
});

// E4-10 #10: a .moof (no partition map) unpacked into "partition1/" while
// browsing it shows the files directly.  The lone synthetic partition is
// unpacked instead; a partitioned disk unpacks as it is.
describe('unpackArchive', () => {
  it('unpacks the volume of a disk with one synthetic partition', async () => {
    gsEvalMock.mockImplementation(async (p: string) =>
      p === 'files.list' ? [{ name: 'partition1', kind: 'directory' }] : true,
    );
    expect(await unpackArchive('/opfs/upload/Game.moof')).toEqual({ ok: true, base: 'Game' });
    expect(gsEvalMock).toHaveBeenCalledWith('files.archive.extract', [
      '/opfs/upload/Game.moof/partition1',
      '/opfs/upload/Game_unpacked',
    ]);
  });

  it('unpacks an archive or a partitioned disk from its top', async () => {
    gsEvalMock.mockImplementation(async (p: string) =>
      p === 'files.list'
        ? [
            { name: 'partition1', kind: 'directory' },
            { name: 'partition2', kind: 'directory' },
          ]
        : true,
    );
    await unpackArchive('/opfs/upload/hd1.img');
    expect(gsEvalMock).toHaveBeenCalledWith('files.archive.extract', [
      '/opfs/upload/hd1.img',
      '/opfs/upload/hd1_unpacked',
    ]);
  });
});
