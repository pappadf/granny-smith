import { describe, it, expect } from 'vitest';
import {
  RECENT_MAX,
  findMissingFiles,
  forgetRecent,
  formatRelativeTime,
  parseRecent,
  pushRecent,
  recentKey,
  recentLabel,
  recentDetail,
  configFromMounts,
  moveFileInRecent,
  referencedFiles,
  type RecentMachine,
} from '@/lib/recentMachines';
import type { MachineConfig } from '@/bus/types';

const ROM = '/opfs/images/rom/iix-iicx-se30-97221136.rom';

// A IIcx with an 8•24 GC and a hard disk, as the New Machine dialog boots it.
function iicx(ram = '8192'): MachineConfig {
  return {
    model: 'iicx',
    rom: ROM,
    config: {
      model: 'iicx',
      options: { ram },
      floppies: { 'machine.floppy.drive[0]': '800k' },
      storage: [{ bay: 'machine.scsi.bus.device[0]', type: 'hd' }],
      startup: { bay: 'machine.scsi.bus.device[0]' },
      cards: [{ slot: '9', card: 'gc824', options: {} }],
      displays: {},
    },
    floppies: {},
    media: [
      { bay: 'machine.scsi.bus.device[0]', type: 'hd', path: '/opfs/images/hd/System_7_1.img' },
    ],
  };
}

function entry(config: MachineConfig, lastUsed = 0, label = config.model): RecentMachine {
  return { config, label, lastUsed };
}

describe('recent machines', () => {
  it('puts a new machine on top', () => {
    const list = pushRecent([entry({ model: 'plus', rom: 'a' })], entry(iicx()));
    expect(list.map((e) => e.config.model)).toEqual(['iicx', 'plus']);
  });

  it('moves an identical configuration to the top instead of adding it', () => {
    const plus = entry({ model: 'plus', rom: 'a' }, 1);
    let list = pushRecent([], entry(iicx(), 1));
    list = pushRecent(list, plus);
    list = pushRecent(list, entry(iicx(), 2, 'again'));
    expect(list).toHaveLength(2);
    expect(list[0]).toMatchObject({ label: 'again', lastUsed: 2 });
    expect(list[1]).toBe(plus);
  });

  it('treats key order as the same configuration, other values as different', () => {
    const a = iicx();
    const b = { media: a.media, floppies: a.floppies, config: a.config, rom: a.rom, model: 'iicx' };
    expect(recentKey(a)).toBe(recentKey(b));
    expect(recentKey(iicx('4096'))).not.toBe(recentKey(a));
    expect(pushRecent([entry(iicx('4096'))], entry(a))).toHaveLength(2);
  });

  it(`keeps the last ${RECENT_MAX}`, () => {
    let list: RecentMachine[] = [];
    for (let i = 0; i < RECENT_MAX + 3; i++) list = pushRecent(list, entry({ model: `m${i}` }));
    expect(list).toHaveLength(RECENT_MAX);
    expect(list[0].config.model).toBe(`m${RECENT_MAX + 2}`);
    expect(list.at(-1)?.config.model).toBe('m3');
  });

  it('forgets one entry by key', () => {
    const list = [entry(iicx()), entry({ model: 'plus', rom: 'a' })];
    const left = forgetRecent(list, recentKey(iicx()));
    expect(left.map((e) => e.config.model)).toEqual(['plus']);
    expect(forgetRecent(left, 'no such key')).toEqual(left);
  });

  it('drops malformed persisted entries', () => {
    const good = entry(iicx(), 5, 'IIcx');
    expect(parseRecent([good, null, { label: 'x', lastUsed: 1 }, { config: {} }])).toEqual([good]);
    expect(parseRecent('nonsense')).toEqual([]);
    expect(parseRecent(Array(RECENT_MAX + 2).fill(good))).toHaveLength(RECENT_MAX);
  });

  it('drops entries that name drives the old way, not by bay path', () => {
    const good = entry(iicx(), 5, 'IIcx');
    const oldMedia = entry({
      model: 'iicx',
      media: [{ bus: 'scsi', unit: 0, type: 'hd', path: 'x' }],
    } as never);
    const oldFloppy = entry({ model: 'plus', floppies: { fd0: '/opfs/images/fd/a.dsk' } });
    expect(parseRecent([oldMedia, good, oldFloppy])).toEqual([good]);
  });

  it('lists every referenced file, ROM first', () => {
    const c = { ...iicx(), floppies: { 'machine.floppy.drive[0]': '/opfs/images/fd/Tools.dsk' } };
    expect(referencedFiles(c)).toEqual([
      ROM,
      '/opfs/images/fd/Tools.dsk',
      '/opfs/images/hd/System_7_1.img',
    ]);
  });

  it('names the first missing file, listing each directory once', async () => {
    const dirs: string[] = [];
    const list = async (dir: string) => {
      dirs.push(dir);
      const names = dir.endsWith('/rom') ? [ROM.split('/').pop()!] : [];
      return names.map((name) => ({ name, path: `${dir}/${name}`, kind: 'file' as const }));
    };
    const ok = entry({ model: 'plus', rom: ROM });
    const outside = entry({ model: 'se', rom: '/rom/elsewhere.rom' });
    const missing = await findMissingFiles([ok, entry(iicx()), outside], list);
    expect(missing).toEqual({ [recentKey(iicx())]: 'System_7_1.img' });
    expect(dirs.sort()).toEqual(['/opfs/images/hd', '/opfs/images/rom']);
  });

  it('names a missing ROM by its machine, not by its checksum', async () => {
    const e = { ...entry(iicx()), label: 'Macintosh IIcx · 8 MB · System_7_1.img' };
    const missing = await findMissingFiles([e], async () => []);
    expect(missing).toEqual({ [recentKey(iicx())]: 'the Macintosh IIcx ROM' });
  });

  it('labels a machine with its name, RAM, cards and first disk', () => {
    const label = recentLabel({
      name: 'Macintosh IIcx',
      ram: '8 MB',
      cards: ['8•24 GC'],
      config: iicx(),
    });
    expect(label).toBe('Macintosh IIcx · 8 MB · 8•24 GC · System_7_1.img');
    expect(recentLabel({ name: 'Macintosh Plus', ram: null, config: { model: 'plus' } })).toBe(
      'Macintosh Plus',
    );
  });

  // Two Plus machines, one with two more disks, read differently.
  it('counts the disks past the first: "+2 more disks"', () => {
    const plus: MachineConfig = {
      model: 'plus',
      rom: ROM,
      floppies: {
        'machine.floppy.drive[0]': '/opfs/images/fd/Tools.dsk',
        'machine.floppy.drive[1]': '/opfs/images/fd/Apps.dsk',
      },
      media: [{ bay: 'machine.scsi.bus.device[0]', type: 'hd', path: '/opfs/images/hd/Sys.img' }],
    };
    expect(recentLabel({ name: 'Macintosh Plus', ram: '4 MB', config: plus })).toBe(
      'Macintosh Plus · 4 MB · Sys.img · +2 more disks',
    );
    const one = { ...plus, floppies: { 'machine.floppy.drive[0]': '/opfs/images/fd/Tools.dsk' } };
    expect(recentLabel({ name: 'Macintosh Plus', ram: '4 MB', config: one })).toBe(
      'Macintosh Plus · 4 MB · Sys.img · +1 more disk',
    );
  });

  it('details the whole configuration, one line each, for the tooltip', () => {
    const c: MachineConfig = {
      ...iicx(),
      floppies: { 'machine.floppy.drive[0]': '/opfs/images/fd/Tools.dsk' },
      media: [
        { bay: 'machine.scsi.bus.device[0]', type: 'hd', path: '/opfs/images/hd/A.img' },
        { bay: 'machine.scsi.bus.device[1]', type: 'hd', path: '/opfs/images/hd/B.img' },
        { bay: 'machine.scsi.bus.device[3]', type: 'cd', path: '/opfs/images/cd/C.iso' },
      ],
    };
    expect(
      recentDetail({
        name: 'Macintosh IIcx',
        ram: '8 MB',
        options: ['AppleTalk: Active'],
        cards: ['8•24 GC'],
        config: c,
      }).split('\n'),
    ).toEqual([
      'Macintosh IIcx · 8 MB',
      'AppleTalk: Active',
      'Card: 8•24 GC',
      'Floppy disk 1: Tools.dsk',
      'Hard disk 1: A.img',
      'Hard disk 2: B.img',
      'CD-ROM: C.iso',
    ]);
  });

  it('keeps the tooltip through a reload, and reads an entry without one', () => {
    const e = { ...entry(iicx()), detail: 'Macintosh IIcx · 8 MB' };
    expect(parseRecent([e])[0].detail).toBe('Macintosh IIcx · 8 MB');
    expect(parseRecent([entry(iicx())])[0]).not.toHaveProperty('detail');
  });

  // A machine started from a link is listed too, with the
  // stored media the page attached.
  it("a link's machine: its document and the media that went in", () => {
    const c = configFromMounts(
      { model: 'plus', rom: ROM },
      {
        '/opfs/images/fd/System_6_0_5.dsk': { kind: 'fd', bay: 'machine.floppy.drive[0]' },
        '/opfs/images/hd/Sys.img': { kind: 'hd', bay: 'machine.scsi.bus.device[0]' },
        '/opfs/images/cd/C.iso': { kind: 'cd', bay: 'machine.scsi.bus.device[3]' },
      },
    );
    expect(c).toEqual({
      model: 'plus',
      rom: ROM,
      floppies: { 'machine.floppy.drive[0]': '/opfs/images/fd/System_6_0_5.dsk' },
      media: [
        { bay: 'machine.scsi.bus.device[0]', type: 'hd', path: '/opfs/images/hd/Sys.img' },
        { bay: 'machine.scsi.bus.device[3]', type: 'cd', path: '/opfs/images/cd/C.iso' },
      ],
    });
    // Nothing attached: the model's default, from the ROM.
    expect(configFromMounts({ model: 'plus', rom: ROM }, {})).toEqual({ model: 'plus', rom: ROM });
    // A stored entry of it passes the format check.
    expect(parseRecent([entry(c)])).toHaveLength(1);
  });

  it('follows a renamed image and a renamed folder', () => {
    const path = '/opfs/images/hd/a/old.img';
    const e: RecentMachine = {
      config: { model: 'plus', rom: ROM, media: [{ bay: 'machine.b', type: 'hd', path }] },
      label: 'Macintosh Plus · 4 MB · old.img',
      detail: 'Macintosh Plus · 4 MB\nHard disk 1: old.img',
      lastUsed: 1,
    };
    const other = entry(iicx());
    const [moved, same] = moveFileInRecent([e, other], path, '/opfs/images/hd/a/new.img');
    expect(moved.config.media?.[0].path).toBe('/opfs/images/hd/a/new.img');
    expect(moved.label).toBe('Macintosh Plus · 4 MB · new.img');
    expect(moved.detail).toBe('Macintosh Plus · 4 MB\nHard disk 1: new.img');
    expect(same).toBe(other);
    const [inside] = moveFileInRecent([e], '/opfs/images/hd/a', '/opfs/images/hd/b');
    expect(inside.config.media?.[0].path).toBe('/opfs/images/hd/b/old.img');
    expect(inside.label).toBe(e.label);
  });

  it('formats relative times', () => {
    const now = 1_000_000_000_000;
    expect(formatRelativeTime(now - 10_000, now)).toBe('just now');
    expect(formatRelativeTime(now - 5 * 60_000, now)).toBe('5 minutes ago');
    expect(formatRelativeTime(now - 2 * 3600_000, now)).toBe('2 hours ago');
    expect(formatRelativeTime(now - 86400_000, now)).toBe('yesterday');
    expect(formatRelativeTime(now + 60_000, now)).toBe('just now');
  });
});
