import { describe, it, expect, beforeEach } from 'vitest';
import { BrowserOpfs, setOpfsBackend, opfs } from '@/bus/opfs';
import { MockOpfs } from '../helpers/mockOpfs';
import type { OpfsEntry } from '@/bus/types';

beforeEach(() => setOpfsBackend(new MockOpfs()));

describe('MockOpfs', () => {
  it('scanRoms returns at least one ROM with expected shape', async () => {
    const roms = await opfs.scanRoms();
    expect(roms.length).toBeGreaterThan(0);
    expect(roms[0]).toHaveProperty('name');
    expect(roms[0]).toHaveProperty('path');
    expect(roms[0]).toHaveProperty('size');
    expect(typeof roms[0].size).toBe('number');
  });

  it.each(['rom', 'vrom', 'fd', 'hd', 'cd'] as const)(
    'scanImages(%s) returns a non-empty list',
    async (cat) => {
      const list = await opfs.scanImages(cat);
      expect(list.length).toBeGreaterThan(0);
      expect(list[0].kind).toBe('file');
      expect(list[0].path).toContain(`/opfs/images/${cat}/`);
    },
  );

  it('readJson returns null for unknown paths', async () => {
    expect(await opfs.readJson('/opfs/does/not/exist.json')).toBeNull();
  });

  it('writeJson + readJson round-trips a value', async () => {
    await opfs.writeJson('/opfs/test/value.json', { hello: 'world' });
    const result = await opfs.readJson<{ hello: string }>('/opfs/test/value.json');
    expect(result).toEqual({ hello: 'world' });
  });
});

// BrowserOpfs.scanImages / scanRoms must hide AppleDouble "._<name>" sidecars:
// they are fork metadata for a data file, never insertable media, so they must
// not appear in the Images tab or the New Machine media dropdowns.
describe('scanImages/scanRoms hide AppleDouble sidecars', () => {
  class FakeListOpfs extends BrowserOpfs {
    entries: string[] = [];
    dirs: string[] = [];
    async list(dir: string): Promise<OpfsEntry[]> {
      return [
        ...this.entries.map((name) => ({
          name,
          path: `${dir}/${name}`,
          kind: 'file' as const,
        })),
        ...this.dirs.map((name) => ({
          name,
          path: `${dir}/${name}`,
          kind: 'directory' as const,
        })),
      ];
    }
  }

  // An Unpack inside /opfs/images/hd leaves "<base>_unpacked/" there (E4-06):
  // a folder is no image, and was listed with Mount / Save / Compact.
  it('excludes folders from an image category', async () => {
    const be = new FakeListOpfs();
    be.entries = ['hd1.img'];
    be.dirs = ['hd1_unpacked'];
    const names = (await be.scanImages('hd')).map((e) => e.name);
    expect(names).toEqual(['hd1.img']);
  });

  it('excludes "._<name>" from an image category', async () => {
    const be = new FakeListOpfs();
    be.entries = ['CD-ROM Setup.img', '._CD-ROM Setup.img', 'Disk Tools.dsk'];
    const names = (await be.scanImages('fd')).map((e) => e.name);
    expect(names).toContain('CD-ROM Setup.img');
    expect(names).toContain('Disk Tools.dsk');
    expect(names).not.toContain('._CD-ROM Setup.img');
  });

  it('excludes "._<name>" from the ROM listing', async () => {
    const be = new FakeListOpfs();
    be.entries = ['iix-iicx-se30-97221136.rom', '._iix-iicx-se30-97221136.rom'];
    const names = (await be.scanRoms()).map((r) => r.name);
    expect(names).toEqual(['iix-iicx-se30-97221136.rom']);
  });
});
