import { describe, it, expect, vi, beforeEach } from 'vitest';
import { bridge, findReply } from '../helpers/bridgeMock';

vi.mock('@/bus/emulator', async () => (await import('../helpers/bridgeMock')).emulatorModule());

const {
  attachHardDisk,
  attachMedia,
  attachCdrom,
  insertFloppy,
  ejectMedia,
  detectFdDriveCount,
  mountImage,
  deviceLabel,
  noDriveFor,
  romInUseUnder,
} = await import('@/bus/media');
const { getProfile, clearProfileCache } = await import('@/bus/profile');
const { toasts, _resetForTests } = await import('@/state/toasts.svelte');

// A running one-drive machine: `find role=floppy_drive` answers the drives it
// was built with.
function q700(): void {
  bridge.reply('machine.id', 'q700');
  bridge.reply('find', findReply({ floppy_drive: ['machine.floppy.drive[0]'] }));
  bridge.reply('catalog.profile', {
    id: 'q700',
    name: 'Macintosh Quadra 700',
    floppies: [
      { path: 'machine.floppy.drive[0]', label: 'Internal floppy drive', types: [], default: 'hd' },
    ],
    storage: [
      {
        path: 'machine.scsi.bus',
        label: 'SCSI',
        kind: 'scsi',
        units: [{ unit: 0, bay: 'machine.scsi.bus.device[0]', label: 'ID 0' }],
      },
    ],
  });
}

// The running machine's storage bays, by role, each with its members.
function bays(
  list: Array<{
    bay: string;
    role: string;
    type: string;
    unit: number;
    position: string;
    present: boolean;
  }>,
): void {
  const byRole: Record<string, string[]> = {};
  for (const b of list) {
    (byRole[b.role] ??= []).push(b.bay);
    // An enum attribute: the bridge answers {enum, index}, as the core does.
    bridge.reply(`${b.bay}.type`, { enum: b.type, index: b.type === 'cd' ? 2 : 1 });
    bridge.reply(`${b.bay}.unit`, b.unit);
    bridge.reply(`${b.bay}.position`, b.position);
    bridge.reply(`${b.bay}.present`, b.present);
  }
  bridge.reply('find', findReply(byRole));
}

// The last call that did something: the image's notice, read after every
// attach, left out.
const lastVerb = () => bridge.calls.filter((c) => !c.path.endsWith('.image.notice')).at(-1);

describe('bus/media: one attach helper over the core verbs', () => {
  beforeEach(() => {
    bridge.reset();
    clearProfileCache();
  });

  it("attaches an image to the configuration's device at a position, through its bay", async () => {
    q700();
    bays([
      {
        bay: 'machine.scsi.bus.device[0]',
        role: 'scsi_device',
        type: 'hd',
        unit: 0,
        position: 'SCSI · ID 0',
        present: false,
      },
    ]);
    bridge.reply('machine.scsi.bus.device[0].insert', true);
    const r = await attachMedia('machine.scsi.bus.device[0]', '/opfs/images/hd/a.img');
    expect(lastVerb()).toEqual({
      path: 'machine.scsi.bus.device[0].insert',
      args: ['/opfs/images/hd/a.img'],
    });
    expect(r).toEqual({
      ok: true,
      mount: { kind: 'hd', bay: 'machine.scsi.bus.device[0]', drive: 0 },
    });
  });

  it("attaches a hard disk to the default configuration's Nth disk and answers where it went", async () => {
    bridge.reply('machine.attach_hd', {
      object: 'scsi_device',
      name: '',
      path: 'machine.scsi[1].bus.device[4]',
    });
    const r = await attachHardDisk('/opfs/images/hd/a.img', 3);
    expect(bridge.calls).toEqual([
      { path: 'machine.attach_hd', args: ['/opfs/images/hd/a.img', 3] },
      { path: 'machine.scsi[1].bus.device[4].image.notice', args: undefined },
    ]);
    expect(r).toEqual({
      ok: true,
      mount: { kind: 'hd', bay: 'machine.scsi[1].bus.device[4]', drive: 0 },
    });
  });

  it("mounts into the running machine's first empty device that takes the image", async () => {
    bays([
      {
        bay: 'machine.scsi[0].bus.device[0]',
        role: 'scsi_device',
        type: 'hd',
        unit: 0,
        position: 'SCSI · ID 0 · Bay',
        present: true,
      },
      {
        bay: 'machine.scsi[0].bus.device[3]',
        role: 'scsi_device',
        type: 'cd',
        unit: 3,
        position: 'SCSI · ID 3',
        present: false,
      },
      {
        bay: 'machine.scsi[1].bus.device[5]',
        role: 'scsi_device',
        type: 'hd',
        unit: 5,
        position: 'External SCSI · ID 5',
        present: false,
      },
    ]);
    bridge.reply('machine.scsi[1].bus.device[5].insert', true);
    const r = await mountImage('hd', '/opfs/images/hd/b.img');
    expect(lastVerb()).toEqual({
      path: 'machine.scsi[1].bus.device[5].insert',
      args: ['/opfs/images/hd/b.img'],
    });
    expect(r.ok).toBe(true);
  });

  it('says every device is in use rather than trying an occupied one', async () => {
    bays([
      {
        bay: 'machine.scsi.bus.device[0]',
        role: 'scsi_device',
        type: 'hd',
        unit: 0,
        position: 'SCSI · ID 0',
        present: true,
      },
    ]);
    const r = await mountImage('hd', '/opfs/images/hd/b.img');
    expect(r).toEqual({ ok: false, full: true, reason: 'every hard disk is in use' });
    expect(bridge.calls.some((c) => c.path.endsWith('.insert'))).toBe(false);
  });

  it('labels a device by its position, bus included', () => {
    expect(
      deviceLabel({
        bay: 'machine.scsi.bus.device[0]',
        unit: 0,
        position: 'Internal SCSI · ID 0 · Internal hard disk bay',
        type: 'hd',
        present: false,
      }),
    ).toBe('Internal SCSI · ID 0 · Internal hard disk bay');
  });

  it("reports the core's refusal instead of a success", async () => {
    bridge.reply('machine.attach_cdrom', {
      error: 'machine.attach_cdrom: Macintosh Plus has no CD-ROM bay',
    });
    const r = await attachCdrom('/opfs/images/cd/x.iso');
    expect(r.ok).toBe(false);
    if (!r.ok) expect(r.reason).toContain('no CD-ROM bay');
    // The CD goes to the model's bay, never a hardcoded id 3.
    expect(bridge.calls[0]).toEqual({
      path: 'machine.attach_cdrom',
      args: ['/opfs/images/cd/x.iso'],
    });
  });

  it('inserts a floppy into the first empty drive the machine has, and no phantom one', async () => {
    q700();
    bridge.reply('machine.floppy.drive[0].present', true);
    const r = await insertFloppy('/opfs/images/fd/a.dsk', true);
    expect(r).toEqual({ ok: false, full: true, reason: 'every floppy drive is full' });
    expect(bridge.paths()).not.toContain('machine.floppy.drive[1].insert');
    expect(await detectFdDriveCount()).toBe(1);
  });

  it("inserts the disk as it is unless told otherwise: a locked original's capture stays locked", async () => {
    q700();
    bridge.reply('machine.floppy.drive[0].present', false);
    bridge.reply('machine.floppy.drive[0].insert', true);
    expect((await insertFloppy('/opfs/images/fd/a.moof', null, 0)).ok).toBe(true);
    expect(lastVerb()).toEqual({
      path: 'machine.floppy.drive[0].insert',
      args: ['/opfs/images/fd/a.moof'],
    });
    await insertFloppy('/opfs/images/fd/a.moof', true, 0);
    expect(lastVerb()).toEqual({
      path: 'machine.floppy.drive[0].insert',
      args: ['/opfs/images/fd/a.moof', true],
    });
  });

  it('an empty drive that refuses means the image could not be opened', async () => {
    q700();
    bridge.reply('machine.floppy.drive[0].present', false);
    bridge.reply('machine.floppy.drive[0].insert', false);
    const r = await insertFloppy('/opfs/images/fd/bad.dsk', true);
    expect(r.ok).toBe(false);
    if (!r.ok) expect(r.full).toBeUndefined();
  });

  // A disk a drive cannot read is refused with the reason,
  // never inserted for the Mac to spit out.
  function plus(): void {
    bridge.reply('machine.id', 'plus');
    bridge.reply('find', findReply({ floppy_drive: ['machine.floppy.drive[0]'] }));
    bridge.reply('catalog.profile', {
      id: 'plus',
      name: 'Macintosh Plus',
      floppies: [
        {
          path: 'machine.floppy.drive[0]',
          label: 'Internal',
          types: [{ id: '800k' }],
          default: '800k',
        },
      ],
      storage: [],
    });
    bridge.reply('machine.floppy.drive[0].present', false);
    bridge.reply('machine.floppy.drive[0].insert', true);
    bridge.reply('files.identify', (args: unknown) => ({
      opens: true,
      floppy: /1440/.test((args as [string])[0]) ? 'mfm1440' : 'gcr800',
      fits: ['floppy'],
    }));
  }

  it('refuses a 1.4 MB disk for an 800K drive, saying why', async () => {
    plus();
    const r = await insertFloppy('/opfs/images/fd/sys1440.image', null, 0);
    expect(r).toEqual({
      ok: false,
      reason: 'sys1440.image is a 1.4 MB disk; this drive reads 400K and 800K disks',
    });
    expect(bridge.paths()).not.toContain('machine.floppy.drive[0].insert');
    expect((await insertFloppy('/opfs/images/fd/sys1440.image', null)).ok).toBe(false);
    expect((await insertFloppy('/opfs/images/fd/sys800.dsk', null)).ok).toBe(true);
  });

  it('says what a running machine has no drive for', async () => {
    plus();
    expect(await noDriveFor('fd', '/opfs/images/fd/sys800.dsk')).toBeNull();
    expect(await noDriveFor('fd', '/opfs/images/fd/sys1440.image')).toMatch(
      /1\.4 MB disk; this drive reads 400K and 800K disks: not stored/,
    );
    expect(await noDriveFor('cdrom', '/x.iso')).toMatch(/no CD-ROM drive: not stored/);
    expect(await noDriveFor('hd', '/x.img')).toMatch(/has no free place for one: not stored/);
    expect(await noDriveFor('rom', '/x.rom')).toBeNull();
  });

  // A partitioned hard disk also "fits" a CD-ROM drive: the advice leads with
  // the Hard Disk section, and speaks of the CD-ROM one only for a CD image.
  it('sends a hard disk that finds no free place to Images › Hard Disk', async () => {
    plus();
    const advice = 'not stored. Add it in Images › Hard Disk to use it in New Machine';
    expect((await noDriveFor('hd', '/x.img'))?.endsWith(advice)).toBe(true);
    bridge.reply('find', findReply({ scsi_device: ['machine.scsi.device[3]'] }));
    bridge.reply('machine.scsi.device[3].type', 'cd');
    bridge.reply('files.identify', { opens: true, fits: ['hd', 'cd'] });
    expect(await noDriveFor('hd', '/x.img')).toContain(
      `${advice}. If it is a CD image, add it in Images › CD-ROM`,
    );
  });

  // The running machine's ROM file (machine.config's root params).
  it("finds the running machine's ROM under a path", async () => {
    bridge.reply('machine.config', {
      class: 'machine',
      params: { rom: { path: '/opfs/images/rom/4d1f8172', path2: '' } },
      children: [],
    });
    expect(await romInUseUnder(['/opfs/images/rom/4d1f8172'])).toBe('/opfs/images/rom/4d1f8172');
    expect(await romInUseUnder(['/opfs/images'])).toBe('/opfs/images');
    expect(await romInUseUnder(['/opfs/images/rom/other'])).toBeNull();
    bridge.reply('machine.config', { error: 'no machine' });
    expect(await romInUseUnder(['/opfs/images/rom/4d1f8172'])).toBeNull();
  });

  it("ejects with the bay's own eject, wherever the mount put it", async () => {
    bridge.reply('machine.scsi[1].bus.device[4].eject', true);
    bridge.reply('machine.floppy.drive[0].eject', true);
    expect(
      await ejectMedia({ kind: 'hd', bay: 'machine.scsi[1].bus.device[4]', drive: 4 }),
    ).toEqual({
      ok: true,
    });
    expect(await ejectMedia({ kind: 'fd', bay: 'machine.floppy.drive[0]', drive: 0 })).toEqual({
      ok: true,
    });
    expect(bridge.calls).toEqual([
      { path: 'machine.scsi[1].bus.device[4].eject', args: undefined },
      { path: 'machine.floppy.drive[0].eject', args: undefined },
    ]);
  });
});

describe('bus/profile: one reader, memoised', () => {
  beforeEach(() => {
    bridge.reset();
    clearProfileCache();
  });

  it('asks the core once per model and fills what a consumer iterates', async () => {
    q700();
    const a = await getProfile('q700');
    const b = await getProfile('q700');
    expect(a).toBe(b);
    expect(bridge.paths().filter((p) => p === 'catalog.profile')).toHaveLength(1);
    // What the core left out, a consumer can still iterate.
    expect(a?.slots).toEqual([]);
    expect(a?.cards).toEqual([]);
    expect(a?.storage[0].reserved).toEqual([]);
    expect(a?.storage[0].accepts).toEqual([]);
    expect(a?.displays).toEqual({ builtin: null, max_connected: 1 });
    expect(a?.defaults.storage).toEqual([]);
    expect(a?.defaults.startup).toBeNull();
  });

  it('does not cache a failed lookup', async () => {
    expect(await getProfile('nope')).toBeNull();
    q700();
    expect((await getProfile('nope'))?.id).toBe('q700');
  });
});

describe('the notice of a repaired image', () => {
  const bay = 'machine.scsi.bus.device[3]';
  const cd = {
    bay,
    role: 'scsi_device',
    type: 'cd',
    unit: 3,
    position: 'Internal SCSI · ID 3 · Internal CD-ROM bay',
    present: false,
  };

  beforeEach(() => {
    _resetForTests();
    q700();
    bays([cd]);
    bridge.reply(`${bay}.insert`, true);
  });

  it('is shown once the image is attached', async () => {
    bridge.reply(`${bay}.image.notice`, 'The startup signature was missing and has been put back.');
    expect((await attachMedia(bay, '/opfs/images/cd/install.toast')).ok).toBe(true);
    expect(toasts.active.map((t) => [t.severity, t.msg])).toEqual([
      ['info', 'install.toast: The startup signature was missing and has been put back.'],
    ]);
  });

  it('is a warning when the system still cannot start', async () => {
    bridge.reply(`${bay}.image.notice`, '“X” holds a system, but it cannot start the Macintosh: …');
    await attachMedia(bay, '/opfs/images/cd/x.iso');
    expect(toasts.active[0]?.severity).toBe('warning');
  });

  it('is not shown for a sound image, or one that did not attach', async () => {
    bridge.reply(`${bay}.image.notice`, '');
    await attachMedia(bay, '/opfs/images/cd/sound.iso');
    bridge.reply(`${bay}.image.notice`, 'of the disc before');
    bridge.reply(`${bay}.insert`, { error: 'cannot open' });
    expect((await attachMedia(bay, '/opfs/images/cd/bad.iso')).ok).toBe(false);
    expect(toasts.active).toEqual([]);
  });
});
