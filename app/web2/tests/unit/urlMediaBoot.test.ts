// URL media through the real pipeline (fetch -> scratch -> validate -> store
// -> boot), over a fake core filesystem: a download that does not validate as
// its slot's category is rejected with the validator's reason and never
// attached, every exit leaves the scratch area empty, each download writes a
// scratch file of its own, and the URL's vROM goes in the boot document.
import { describe, it, expect, vi, beforeEach, afterEach } from 'vitest';
import { bridge } from '../helpers/bridgeMock';
import { fakeHeap, installFakeCoreFs } from '../helpers/fakeCoreFs';
import { tree } from '../helpers/configTree';
import type { MachineProfile } from '@/bus/profile';
import { gunzipSync, gzipSync } from 'node:zlib';
import { makeZip } from '../helpers/zipWriter';

const heap = fakeHeap();

vi.mock('@/bus/emulator', async () => ({
  ...(await (await import('../helpers/bridgeMock')).emulatorModule()),
  getModuleHeap: () => heap,
}));
vi.mock('@/bus/boot', () => ({
  reconcileUiWithMachine: vi.fn(async () => {}),
  prepareFreshMachine: vi.fn(async () => {}),
  recordRecentBoot: vi.fn(async () => {}),
}));
// Two floppy drives, both present in the default configuration, and one
// hard disk (SCSI ID 0).
vi.mock('@/bus/profile', () => ({
  getActiveProfile: vi.fn(async () => null),
  modelName: vi.fn(async (id: string) => ({ plus: 'Macintosh Plus' })[id] ?? id),
  getProfile: vi.fn(async () => ({
    floppies: [
      {
        path: 'machine.floppy.drive[0]',
        label: 'Internal floppy drive',
        types: [{ id: '800k' }],
        default: '800k',
      },
      {
        path: 'machine.floppy.drive[1]',
        label: 'External floppy drive',
        types: [{ id: '800k' }],
        default: '800k',
      },
    ],
    storage: [
      {
        path: 'machine.scsi.bus',
        blank_disks: [],
        units: [{ unit: 0, bay: 'machine.scsi.bus.device[0]', label: 'ID 0' }],
      },
    ],
    defaults: {
      floppies: { 'machine.floppy.drive[0]': '800k', 'machine.floppy.drive[1]': '800k' },
      storage: [{ bay: 'machine.scsi.bus.device[0]', type: 'hd' }],
    },
  })),
}));
vi.mock('@/bus/media', () => ({
  detectFdDriveCount: vi.fn(async () => 2),
  insertFloppy: vi.fn(async (_p: string, _w: boolean | null, n = 0) => ({
    ok: true,
    mount: { kind: 'fd', bay: `machine.floppy.drive[${n}]`, drive: n },
  })),
  attachHardDisk: vi.fn(async (_p: string, n: number) => ({ ok: true, mount: { bay: n } })),
  attachCdrom: vi.fn(async () => ({ ok: true, mount: {} })),
  mountImage: vi.fn(async () => ({ ok: true, mount: {} })),
  bayAt: vi.fn(async () => null),
  machineDevices: vi.fn(async () => []),
}));

const { processUrlMedia, cancelUrlBoot, _setStallMsForTests, STALLED_TEXT } =
  await import('@/bus/urlMedia');
const { SCRATCH_DIR } = await import('@/lib/opfsPaths');
const { toasts, _resetForTests } = await import('@/state/toasts.svelte');
const media = await import('@/bus/media');
const { machine } = await import('@/state/machine.svelte');

// A ROM the fake core recognises: 64 KB whose first byte is 'R'.
const PLUS_ROM = new Uint8Array(64 * 1024).fill(0x52);
// An 800 KB floppy image (floppy-sized: a valid fd, an invalid hd).
const FLOPPY = new Uint8Array(819200).fill(0xa5);
// Neither a ROM nor any floppy size.
const JUNK = new Uint8Array(1000).fill(0x33);
// A declaration ROM the fake core recognises: 32 KB whose first byte is 'V'.
const VROM = new Uint8Array(32 * 1024).fill(0x56);

let files: Map<string, Uint8Array>;

// files.identify as the fake core answers it: an 800K file is a floppy,
// anything else a hard disk; `extra` overrides (an archive, a disc).
const identifyAs = (path: string, extra: Record<string, unknown> = {}) => {
  const f = files.get(path);
  const floppy = !!f && f.length === 819200;
  return {
    opens: !!f,
    refusal: '',
    archive: '',
    floppy: floppy ? 'gcr800' : '',
    fits: !f ? [] : floppy ? ['floppy'] : ['hd'],
    kind: !f ? '' : floppy ? 'floppy' : 'hd',
    volumes: [],
    ...extra,
  };
};
let served: Record<string, Uint8Array<ArrayBuffer>>;
const written: string[] = [];

beforeEach(() => {
  bridge.reset();
  _resetForTests();
  vi.clearAllMocks();
  written.length = 0;
  files = installFakeCoreFs(heap, (p) => written.push(p));
  bridge.reply('machine.rom.identify', (args: unknown) => {
    const f = files.get((args as [string])[0]);
    if (!f || f[0] !== 0x52) return { recognised: false };
    return {
      recognised: true,
      supported: true,
      intact: true,
      id: '4D1F8172',
      name: 'Macintosh Plus',
      compatible: ['plus'],
      size: f.length,
    };
  });
  bridge.reply('files.identify', (args: unknown) => identifyAs((args as [string])[0]));
  bridge.reply('machine.boot', true);
  bridge.reply('machine.id', 'plus');
  bridge.reply('catalog.vroms.identify', (args: unknown) => {
    const f = files.get((args as [string])[0]);
    if (!f || f[0] !== 0x56) return { recognised: false };
    return { recognised: true, card_id: 'mdc_8_24', compatible: ['mdc_8_24'], crc: '0xd1629664' };
  });
  bridge.reply('catalog.vroms.offer', true);
  served = {};
  vi.stubGlobal(
    'fetch',
    vi.fn(async (url: string) => {
      const name = String(url).split('/').pop() ?? '';
      const body = served[name];
      return body ? new Response(body) : new Response('', { status: 404 });
    }),
  );
});
afterEach(() => vi.unstubAllGlobals());

// What is left in the scratch area.
const scratchLeft = () => [...files.keys()].filter((p) => p.startsWith(`${SCRATCH_DIR}/`));

const toastText = () => [...toasts.active, ...toasts.queued].map((t) => t.msg).join('\n');

describe('URL media: an unvalidated download is rejected, never attached from scratch', () => {
  it('a ROM that is not a ROM does not boot, and leaves no scratch file', async () => {
    served['bad.rom'] = JUNK;
    expect(await processUrlMedia(new URLSearchParams('rom=bad.rom'))).toBe(false);
    expect(bridge.paths()).not.toContain('machine.boot');
    expect(scratchLeft()).toEqual([]);
    expect(written.every((p) => p.startsWith(`${SCRATCH_DIR}/`))).toBe(true);
  });

  it('a floppy that is not a floppy is rejected with its reason; the boot goes ahead without it', async () => {
    served['plus.rom'] = PLUS_ROM;
    served['bad.dsk'] = JUNK;
    expect(await processUrlMedia(new URLSearchParams('rom=plus.rom&fd0=bad.dsk'))).toBe(true);
    const boot = bridge.calls.find((c) => c.path === 'machine.boot');
    expect(boot?.args).toEqual({ model: 'plus', rom: '/opfs/images/rom/4D1F8172' });
    expect(media.insertFloppy).not.toHaveBeenCalled();
    expect(toastText()).toMatch(/Floppy disk 1: 'bad.dsk' is not a valid Floppy Disk image/);
    expect(scratchLeft()).toEqual([]);
  });

  it('a hard disk that fails validation is rejected; the boot goes ahead without it', async () => {
    served['plus.rom'] = PLUS_ROM;
    served['floppy.img'] = FLOPPY;
    expect(await processUrlMedia(new URLSearchParams('rom=plus.rom&hd0=floppy.img'))).toBe(true);
    expect(media.attachHardDisk).not.toHaveBeenCalled();
    expect(toastText()).toMatch(/Hard disk 1: 'floppy.img' is not a valid Hard Disk image/);
    expect(scratchLeft()).toEqual([]);
    expect([...files.keys()].some((p) => p.startsWith('/opfs/images/hd/'))).toBe(false);
  });

  // A gzip body is not a zip, though its Content-Type has "zip" in it (the
  // zip reader would say "Can't find end of central directory").
  it('a gzipped floppy is unpacked, stored and inserted', async () => {
    served['plus.rom'] = PLUS_ROM;
    served['sys.dsk.gz'] = gzipSync(FLOPPY) as Uint8Array<ArrayBuffer>;
    bridge.reply('files.identify', (args: unknown) => {
      const f = files.get((args as [string])[0]);
      return identifyAs(
        (args as [string])[0],
        f && f[0] === 0x1f && f[1] === 0x8b ? { archive: 'gz' } : {},
      );
    });
    // The core lists the gzip as an archive of one file, and copies it out.
    bridge.reply('files.list', [{ name: 'data', kind: 'file' }]);
    bridge.reply('files.cp', (args: unknown) => {
      const [from, to] = args as [string, string];
      const gz = files.get(from.replace(/\/data$/, ''))!;
      files.set(to, new Uint8Array(from.endsWith('/data') ? gunzipSync(gz) : gz));
      return true;
    });
    await processUrlMedia(new URLSearchParams('rom=plus.rom&fd0=sys.dsk.gz'));
    const stored = [...files.keys()].find((p) => p.startsWith('/opfs/images/fd/'));
    // Stored as what it holds, not as the .gz.
    expect(stored).toBe('/opfs/images/fd/sys.dsk');
    expect(files.get(stored!)?.length).toBe(819200);
    expect(media.insertFloppy).toHaveBeenCalledWith(stored, null, 0);
    expect(scratchLeft()).toEqual([]);
    // Listed under Recent, to start again from the stored floppy.
    const { recordRecentBoot } = await import('@/bus/boot');
    expect(recordRecentBoot).toHaveBeenLastCalledWith({
      model: 'plus',
      rom: expect.stringMatching(/^\/opfs\/images\/rom\//),
      floppies: { 'machine.floppy.drive[0]': stored },
    });
  });

  // Drives named by a bus id, as links once did: the boot would come up
  // without them.
  it.each([
    ['storage=ata0:0:hd,scsi:3:cd', 'storage=ata0:0:hd'],
    ['startup=ata0:0:3', 'startup=ata0:0:3'],
    [`config=${btoa('{"storage":[{"bus":"scsi","unit":0,"type":"hd"}]}')}`, 'config='],
  ])('a link with %s stops before it downloads', async (param, named) => {
    served['plus.rom'] = PLUS_ROM;
    const { beginUrlBoot, urlBoot, _resetUrlBootForTests } = await import('@/state/urlBoot.svelte');
    beginUrlBoot(null);
    try {
      expect(await processUrlMedia(new URLSearchParams(`rom=plus.rom&${param}`))).toBe(false);
      expect(urlBoot.stage).toBe('failed');
    } finally {
      _resetUrlBootForTests();
    }
    expect(toastText()).toContain(`names its disk drives in an old way (${named})`);
    expect(bridge.paths()).not.toContain('machine.boot');
    expect(files.size).toBe(0);
  });

  // A file that is not a zip, named as one with a member path.
  it('a member of a file that is not a zip says so', async () => {
    served['plus.rom'] = PLUS_ROM;
    served['disks.zip'] = JUNK;
    await processUrlMedia(new URLSearchParams('rom=plus.rom&fd0=disks.zip/sys.dsk'));
    expect(toastText()).toMatch(/disks[.]zip is not an archive this page can read/);
    expect(toastText()).not.toMatch(/central directory/);
    expect(media.insertFloppy).not.toHaveBeenCalled();
    expect(scratchLeft()).toEqual([]);
  });

  it('a valid floppy is stored and inserted from its store, not from scratch', async () => {
    served['plus.rom'] = PLUS_ROM;
    served['sys.dsk'] = FLOPPY;
    await processUrlMedia(new URLSearchParams('rom=plus.rom&fd0=sys.dsk'));
    // Stored under the file's name from the URL.
    const stored = [...files.keys()].find((p) => p.startsWith('/opfs/images/fd/'));
    expect(stored).toBe('/opfs/images/fd/sys.dsk');
    expect(media.insertFloppy).toHaveBeenCalledWith(stored, null, 0);
    expect(scratchLeft()).toEqual([]);
  });
  it('a hard disk position the model lacks is said as fd1= says it, and its row fails', async () => {
    served['plus.rom'] = PLUS_ROM;
    served['disk.img'] = new Uint8Array(1 << 20).fill(0x11); // over the 400 KB floor
    const { beginUrlBoot, urlBoot, _resetUrlBootForTests } = await import('@/state/urlBoot.svelte');
    beginUrlBoot(null);
    try {
      expect(await processUrlMedia(new URLSearchParams('rom=plus.rom&hd1=disk.img'))).toBe(true);
      expect(urlBoot.files.find((f) => f.slot === 'hd1')?.status).toBe('failed');
    } finally {
      _resetUrlBootForTests();
    }
    expect(media.attachHardDisk).not.toHaveBeenCalled();
    expect(toastText()).toMatch(
      /Started the Macintosh Plus without Hard disk 2: this machine has no hard disk 2/,
    );
    expect(toastText()).not.toMatch(/machine\.attach_hd/);
  });

  it('two ROM halves of different sizes are both discarded', async () => {
    served['a.bin'] = new Uint8Array(32 * 1024).fill(0x52);
    served['b.bin'] = new Uint8Array(16 * 1024).fill(0x52);
    expect(await processUrlMedia(new URLSearchParams('rom=a.bin&rom=b.bin'))).toBe(false);
    expect(toastText()).toMatch(/two halves that differ in size/);
    expect(scratchLeft()).toEqual([]);
  });

  it('a failed download leaves nothing behind', async () => {
    served['plus.rom'] = PLUS_ROM;
    expect(await processUrlMedia(new URLSearchParams('rom=plus.rom&fd0=missing.dsk'))).toBe(true);
    expect(toastText()).toMatch(/missing\.dsk: not found/);
    expect(scratchLeft()).toEqual([]);
  });

  it("a second URL boot of the same slot writes its own scratch file, never the first machine's media", async () => {
    served['plus.rom'] = PLUS_ROM;
    served['one.dsk'] = FLOPPY;
    await processUrlMedia(new URLSearchParams('rom=plus.rom&fd0=one.dsk'));
    const first = written.filter((p) => p.includes('url_fd0'));
    const firstPath = [...files.keys()].find((p) => p.startsWith('/opfs/images/fd/')) ?? '';
    const mounted = files.get(firstPath);
    expect(mounted).toBeDefined();
    written.length = 0;

    served['two.dsk'] = new Uint8Array(819200).fill(0x5a);
    await processUrlMedia(new URLSearchParams('rom=plus.rom&fd0=two.dsk'));
    const second = written.filter((p) => p.includes('url_fd0'));
    expect(first.length).toBeGreaterThan(0);
    expect(second.length).toBeGreaterThan(0);
    expect(new Set(second).has(first[0])).toBe(false);
    expect(written).not.toContain(firstPath);
    expect(files.get(firstPath)).toBe(mounted);
    expect(scratchLeft()).toEqual([]);
  });
});

// A zip is unpacked by the core's archive reader (files.archive.extract), the
// one that unpacks every other archive: the page never reads it itself.
describe('URL media: a zip member comes out through the core', () => {
  // What files.archive.extract writes for each served zip, keyed by its bytes.
  const zips = new Map<string, Record<string, Uint8Array>>();
  const key = (b: Uint8Array) => b.join(',');
  async function serveZip(name: string, members: Record<string, Uint8Array>): Promise<void> {
    const body = await makeZip(Object.entries(members).map(([n, data]) => ({ name: n, data })));
    served[name] = body as Uint8Array<ArrayBuffer>;
    zips.set(key(body), members);
  }
  beforeEach(() => {
    zips.clear();
    bridge.reply('files.identify', (args: unknown) => {
      const f = files.get((args as [string])[0]);
      return identifyAs((args as [string])[0], f && zips.has(key(f)) ? { archive: 'zip' } : {});
    });
    bridge.reply('files.archive.extract', (args: unknown) => {
      const [from, dir] = args as [string, string];
      const f = files.get(from);
      const members = f && zips.get(key(f));
      if (!members) return false;
      for (const [n, data] of Object.entries(members)) files.set(`${dir}/${n}`, data.slice());
      return true;
    });
    // A directory's children: the files under it, and the folders they are in.
    bridge.reply('files.list', (args: unknown) => {
      const [dir] = args as [string];
      const kinds = new Map<string, string>();
      for (const p of files.keys()) {
        if (!p.startsWith(`${dir}/`)) continue;
        const rest = p.slice(dir.length + 1).split('/');
        kinds.set(rest[0], rest.length > 1 ? 'directory' : 'file');
      }
      return [...kinds].map(([name, kind]) => ({ name, kind }));
    });
  });

  it('a member path picks that member, not the first file', async () => {
    served['plus.rom'] = PLUS_ROM;
    await serveZip('disks.zip', { 'decoy.dsk': JUNK, 'System Disks/sys.dsk': FLOPPY });
    await processUrlMedia(
      new URLSearchParams(
        `rom=plus.rom&fd0=${encodeURIComponent('disks.zip/System Disks/sys.dsk')}`,
      ),
    );
    expect(bridge.paths()).toContain('files.archive.extract');
    const stored = [...files.keys()].find((p) => p.startsWith('/opfs/images/fd/'));
    expect(stored).toBeDefined();
    expect(files.get(stored!)).toEqual(FLOPPY);
    expect(media.insertFloppy).toHaveBeenCalledWith(stored, null, 0);
    expect(scratchLeft()).toEqual([]);
  });

  it('a member that is not there is reported with what is', async () => {
    served['plus.rom'] = PLUS_ROM;
    await serveZip('disks.zip', { 'other.dsk': FLOPPY });
    await processUrlMedia(new URLSearchParams('rom=plus.rom&fd0=disks.zip/sys.dsk'));
    expect(toastText()).toMatch(/"sys.dsk" is not in disks.zip \(it has other.dsk\)/);
    expect(media.insertFloppy).not.toHaveBeenCalled();
    expect(scratchLeft()).toEqual([]);
  });

  it('a bare zip gives its first file, never a "._" sidecar', async () => {
    served['plus.rom'] = PLUS_ROM;
    await serveZip('sys.zip', { '._sys.dsk': JUNK, 'sys.dsk': FLOPPY, 'later.dsk': JUNK });
    await processUrlMedia(new URLSearchParams('rom=plus.rom&fd0=sys.zip'));
    const stored = [...files.keys()].find((p) => p.startsWith('/opfs/images/fd/'));
    expect(stored).toBeDefined();
    expect(files.get(stored!)).toEqual(FLOPPY);
    expect(scratchLeft()).toEqual([]);
  });
});

describe('URL media without rom=: into the running machine, or said to be unused', () => {
  afterEach(() => {
    machine.status = 'no-machine';
  });

  it('with a machine running (a resumed one), the floppy goes into it', async () => {
    machine.status = 'running';
    served['sys.dsk'] = FLOPPY;
    expect(await processUrlMedia(new URLSearchParams('fd0=sys.dsk'))).toBe(false);
    expect(media.insertFloppy).toHaveBeenCalledWith('/opfs/images/fd/sys.dsk', null, 0);
    expect(toastText()).not.toMatch(/not attached/);
  });

  it('with no machine, the floppy is stored and the toast says why it is not inserted', async () => {
    served['sys.dsk'] = FLOPPY;
    expect(await processUrlMedia(new URLSearchParams('fd0=sys.dsk'))).toBe(false);
    expect(media.insertFloppy).not.toHaveBeenCalled();
    expect(toastText()).toMatch(
      /Floppy disk 1: stored in Images, not attached: no machine is running/,
    );
    expect(toastText()).not.toMatch(/no floppy drive/);
  });
});

describe("the URL's vROM is the boot's", () => {
  it('goes in the machine.boot document', async () => {
    served['plus.rom'] = PLUS_ROM;
    served['card.vrom'] = VROM;
    expect(await processUrlMedia(new URLSearchParams('rom=plus.rom&vrom=card.vrom'))).toBe(true);
    const boot = bridge.calls.find((c) => c.path === 'machine.boot');
    expect(boot?.args).toEqual({
      model: 'plus',
      rom: '/opfs/images/rom/4D1F8172',
      vrom: '/opfs/images/vrom/d1629664',
    });
    expect(scratchLeft()).toEqual([]);
  });

  it('one for a card the machine lacks is left out, saying so', async () => {
    served['plus.rom'] = PLUS_ROM;
    served['card.vrom'] = VROM;
    bridge.reply('machine.boot', (args: unknown) =>
      (args as { vrom?: string }).vrom
        ? { error: "machine.boot: '/opfs/images/vrom/d1' no" }
        : true,
    );
    expect(await processUrlMedia(new URLSearchParams('rom=plus.rom&vrom=card.vrom'))).toBe(true);
    const boots = bridge.calls.filter((c) => c.path === 'machine.boot');
    expect(boots.length).toBe(2);
    expect(toastText()).toMatch(/Video card ROM: not attached: 'd1' no/);
  });

  it('one that is not a vROM is rejected, and the boot goes ahead without it, saying so', async () => {
    served['plus.rom'] = PLUS_ROM;
    served['junk.vrom'] = JUNK;
    expect(await processUrlMedia(new URLSearchParams('rom=plus.rom&vrom=junk.vrom'))).toBe(true);
    const boot = bridge.calls.find((c) => c.path === 'machine.boot');
    expect(boot?.args).toEqual({ model: 'plus', rom: '/opfs/images/rom/4D1F8172' });
    expect(toastText()).toMatch(/Video card ROM: 'junk.vrom' is not a valid Video ROM image/);
    expect(toastText()).toMatch(/Starting the Macintosh Plus without the link’s video card ROM/);
    expect(scratchLeft()).toEqual([]);
  });
});

describe('URL media: a disk an earlier download stored is used, not fetched again', () => {
  const URL_HD = 'https://h/disks/big.img';
  // One stored image in /opfs/images/hd whose UDIF records `origin`.
  function storedImage(origin: string): string {
    const path = '/opfs/images/hd/hd0_2026-10-01_10-00-00.dmg';
    files.set(path, new Uint8Array(4096).fill(0x11));
    bridge.reply('files.list', (args: unknown) =>
      (args as [string])[0] === '/opfs/images/hd'
        ? [
            { name: 'hd0_2026-10-01_10-00-00.dmg', kind: 'file' },
            { name: 'notes.txt', kind: 'file' },
          ]
        : [],
    );
    bridge.reply('files.udif_info', (args: unknown) =>
      (args as [string])[0] === path ? { gs_profile: true, origin } : { error: 'not a UDIF' },
    );
    return path;
  }

  it('an image whose origin is the URL is attached, and the disk is not downloaded', async () => {
    const path = storedImage(URL_HD);
    served['plus.rom'] = PLUS_ROM;
    expect(await processUrlMedia(new URLSearchParams(`rom=plus.rom&hd0=${URL_HD}`))).toBe(true);
    const asked = (fetch as unknown as { mock: { calls: unknown[][] } }).mock.calls.map((c) =>
      String(c[0]),
    );
    expect(asked.some((u) => u.endsWith('plus.rom'))).toBe(true);
    expect(asked.some((u) => u.includes('big.img'))).toBe(false);
    expect(media.attachHardDisk).toHaveBeenCalledWith(path, 0);
    expect(scratchLeft()).toEqual([]);
  });

  // The row says the disk's size, not the compressed file's ("1.2 MB" for a
  // 20 MB disk).
  it("the row of an image used again says the disk's size, not the file's", async () => {
    const path = storedImage(URL_HD);
    bridge.reply('files.udif_info', (args: unknown) =>
      (args as [string])[0] === path
        ? { gs_profile: true, origin: URL_HD, bytes: 20 * 1024 * 1024 }
        : { error: 'not a UDIF' },
    );
    served['plus.rom'] = PLUS_ROM;
    const { beginUrlBoot, urlBoot, _resetUrlBootForTests } = await import('@/state/urlBoot.svelte');
    beginUrlBoot(null);
    try {
      await processUrlMedia(new URLSearchParams(`rom=plus.rom&hd0=${URL_HD}`));
      const row = urlBoot.files.find((f) => f.slot === 'hd0');
      expect(row?.reused).toBe(true);
      expect(row?.received).toBe(20 * 1024 * 1024);
    } finally {
      _resetUrlBootForTests();
    }
  });

  it('an image with another origin is left alone: the URL is downloaded', async () => {
    storedImage('https://h/disks/other.img');
    served['plus.rom'] = PLUS_ROM;
    await processUrlMedia(new URLSearchParams(`rom=plus.rom&hd0=${URL_HD}`));
    const asked = (fetch as unknown as { mock: { calls: unknown[][] } }).mock.calls.map((c) =>
      String(c[0]),
    );
    expect(asked.some((u) => u.includes('big.img'))).toBe(true);
  });

  it('a small disk is stored as a UDIF recording the URL, so the next boot finds it', async () => {
    // The fake core converts by copying, and remembers the origin it was given.
    const origins = new Map<string, string>();
    bridge.reply('files.convert', (args: unknown) => {
      const [src, dst, , , , , origin] = args as string[];
      const f = files.get(src);
      if (!f) return { error: 'no such file' };
      files.set(dst, f);
      origins.set(dst, origin);
      return { sectors: f.length / 512 };
    });
    served['plus.rom'] = PLUS_ROM;
    served['big.img'] = new Uint8Array(1024 * 1024).fill(0x44);
    await processUrlMedia(new URLSearchParams(`rom=plus.rom&hd0=${URL_HD}`));
    const stored = [...files.keys()].filter((p) => p.startsWith('/opfs/images/hd/'));
    expect(stored).toHaveLength(1);
    expect(stored[0]).toBe('/opfs/images/hd/big.dmg');
    expect(media.attachHardDisk).toHaveBeenCalledWith(stored[0], 0);
    expect([...origins.values()]).toEqual([URL_HD]);
    expect(scratchLeft()).toEqual([]);
  });
});

describe('URL media: blank: creates a blank disk, reused on reload', () => {
  // The Plus's shape: one SCSI bus whose hd0 is ID 0, taking hard disks.
  async function scsiProfile(): Promise<void> {
    const profile = await import('@/bus/profile');
    vi.mocked(profile.getProfile).mockResolvedValueOnce({
      floppies: [
        {
          path: 'machine.floppy.drive[0]',
          label: 'Internal',
          types: [{ id: '800k' }],
          default: '800k',
        },
      ],
      storage: [
        {
          path: 'machine.scsi.bus',
          units: [{ unit: 0, bay: 'machine.scsi.bus.device[0]', label: 'ID 0' }],
          blank_disks: [
            {
              label: '20 MB',
              kind: 'hd',
              size: 21411840,
              name: 'blank_20MB',
              ext: '.dmg',
            },
          ],
        },
      ],
      defaults: {
        floppies: { 'machine.floppy.drive[0]': '800k' },
        storage: [{ bay: 'machine.scsi.bus.device[0]', type: 'hd' }],
      },
    } as never);
  }
  // files.create: a small file, or the core's refusal of a hard disk's spec.
  function creators(): void {
    bridge.reply('files.create', (args: unknown) => {
      const [path, kind, size] = args as [string, string, string];
      if (kind === 'hd' && !/^\d+mb?$/i.test(size))
        return { error: `files.create: could not create '${path}'` };
      files.set(path, new Uint8Array(kind === 'floppy' ? 819200 : 2048));
      return true;
    });
  }
  const BLANK_HD = /^\/opfs\/images\/hd\/blank_20mb_hd0_[0-9a-f]{8}\.dmg$/;
  const createdOf = (kind: string) =>
    bridge.calls.filter((c) => c.path === 'files.create' && (c.args as string[])[1] === kind);
  const created = () => createdOf('hd');

  it('hd0=blank:20mb is created by files.create with the spec, then attached', async () => {
    served['plus.rom'] = PLUS_ROM;
    await scsiProfile();
    creators();
    expect(await processUrlMedia(new URLSearchParams('rom=plus.rom&hd0=blank:20mb'))).toBe(true);
    expect(created()).toHaveLength(1);
    const [path, , size] = created()[0].args as [string, string, string];
    expect(path).toMatch(BLANK_HD);
    expect(size).toBe('20mb');
    expect(media.attachHardDisk).toHaveBeenCalledWith(path, 0);
    // Only the ROM is fetched.
    expect((fetch as unknown as { mock: { calls: unknown[][] } }).mock.calls).toHaveLength(1);
  });

  it('a reload of the same URL reuses the disk; blank!: replaces it', async () => {
    served['plus.rom'] = PLUS_ROM;
    creators();
    await scsiProfile();
    await processUrlMedia(new URLSearchParams('rom=plus.rom&hd0=blank:20mb'));
    const first = (created()[0].args as [string])[0];
    bridge.calls = [];
    await scsiProfile();
    await processUrlMedia(new URLSearchParams('rom=plus.rom&hd0=blank:20mb'));
    expect(created()).toHaveLength(0);
    expect(media.attachHardDisk).toHaveBeenLastCalledWith(first, 0);
    bridge.calls = [];
    await scsiProfile();
    await processUrlMedia(new URLSearchParams('rom=plus.rom&hd0=blank!:20mb'));
    const removed = bridge.calls.filter((c) => c.path === 'files.rm').map((c) => c.args);
    expect(removed).toContainEqual([first]);
    expect((created()[0].args as [string])[0]).toBe(first);
    expect(media.attachHardDisk).toHaveBeenLastCalledWith(first, 0);
  });

  it('a spec the core refuses is reported; the boot goes ahead without the disk', async () => {
    served['plus.rom'] = PLUS_ROM;
    await scsiProfile();
    creators();
    expect(await processUrlMedia(new URLSearchParams('rom=plus.rom&hd0=blank:HD999SC'))).toBe(true);
    expect(media.attachHardDisk).not.toHaveBeenCalled();
    expect(toastText()).toMatch(/Hard disk 1: could not create a blank disk of "HD999SC"/);
    expect(bridge.paths()).toContain('machine.boot');
  });

  it('fd0=blank:800k is created by files.create and inserted', async () => {
    served['plus.rom'] = PLUS_ROM;
    creators();
    await processUrlMedia(new URLSearchParams('rom=plus.rom&fd0=blank:800k'));
    const [path, , size] = createdOf('floppy')[0]?.args as [string, string, string];
    expect(path).toMatch(/^\/opfs\/images\/fd\/blank_800k_fd0_[0-9a-f]{8}\.dsk$/);
    expect(size).toBe('800K');
    expect(media.insertFloppy).toHaveBeenCalledWith(path, null, 0);
  });

  it('fd0=blank:500k is refused with its reason, and nothing is inserted', async () => {
    served['plus.rom'] = PLUS_ROM;
    creators();
    expect(await processUrlMedia(new URLSearchParams('rom=plus.rom&fd0=blank:500k'))).toBe(true);
    expect(media.insertFloppy).not.toHaveBeenCalled();
    expect(toastText()).toMatch(/Floppy disk 1: "500k" is not a floppy size/);
  });

  // The profile's drives are 800K ones: they read no MFM disk.
  it.each(['blank:1440k', 'blank!:1440k', 'blank:720k'])(
    'fd0=%s, which the 800K drive cannot read, is refused with nothing created or removed',
    async (value) => {
      served['plus.rom'] = PLUS_ROM;
      creators();
      expect(await processUrlMedia(new URLSearchParams(`rom=plus.rom&fd0=${value}`))).toBe(true);
      expect(createdOf('floppy')).toHaveLength(0);
      // An earlier load's disk of that name is neither looked for nor removed.
      expect(JSON.stringify(bridge.calls)).not.toMatch(/images\/fd\/blank_/);
      expect(media.insertFloppy).not.toHaveBeenCalled();
      expect(toastText()).toMatch(/this drive reads 400K and 800K disks/);
    },
  );

  it('a blank floppy for a drive the machine does not have is not created', async () => {
    served['plus.rom'] = PLUS_ROM;
    creators();
    await processUrlMedia(new URLSearchParams('rom=plus.rom&fd2=blank:800k'));
    expect(createdOf('floppy')).toHaveLength(0);
    expect(toastText()).toMatch(/this machine has no floppy drive 3/);
  });

  it('without rom=, the running machine’s drive decides', async () => {
    const profile = await import('@/bus/profile');
    vi.mocked(profile.getActiveProfile).mockResolvedValue({
      floppies: [{ path: 'machine.floppy.drive[0]', types: [{ id: '800k' }] }],
    } as never);
    machine.status = 'running';
    try {
      creators();
      await processUrlMedia(new URLSearchParams('fd0=blank:1440k'));
      expect(createdOf('floppy')).toHaveLength(0);
      expect(toastText()).toMatch(/this drive reads 400K and 800K disks/);
      await processUrlMedia(new URLSearchParams('fd0=blank:800k'));
      expect(createdOf('floppy')).toHaveLength(1);
      expect(media.insertFloppy).toHaveBeenCalledTimes(1);
    } finally {
      machine.status = 'no-machine';
      vi.mocked(profile.getActiveProfile).mockResolvedValue(null as never);
    }
  });
});

describe("URL media: cd= is the configuration's CD-ROM drive", () => {
  // An ISO 9660 disc: 2 KB blocks, as the fake core's identify sees it.
  const DISC = new Uint8Array(4096).fill(0x43);
  beforeEach(() => {
    bridge.reply('files.identify', (args: unknown) =>
      identifyAs((args as [string])[0], { fits: ['hd', 'cd'], kind: 'cd' }),
    );
  });
  afterEach(() => vi.mocked(media.machineDevices).mockImplementation(async () => []));

  it("without config=, the default configuration's drive (machine.attach_cdrom)", async () => {
    served['plus.rom'] = PLUS_ROM;
    served['disc.iso'] = DISC;
    expect(await processUrlMedia(new URLSearchParams('rom=plus.rom&cd=disc.iso'))).toBe(true);
    expect(media.attachCdrom).toHaveBeenCalledTimes(1);
    expect(media.mountImage).not.toHaveBeenCalled();
  });

  it("with config=, the drive the configuration places (a G3's on ATA)", async () => {
    served['plus.rom'] = PLUS_ROM;
    served['disc.iso'] = DISC;
    vi.mocked(media.machineDevices).mockImplementation(async (type) =>
      type === 'cd'
        ? [
            {
              bay: 'machine.board.grackle.heathrow.ata.channel[1].device[0]',
              unit: 0,
              position: 'Secondary ATA bus \u00b7 Master',
              type,
              present: false,
            },
          ]
        : [],
    );
    const config = btoa(
      JSON.stringify({
        storage: [{ bay: 'machine.board.grackle.heathrow.ata.channel[1].device[0]', type: 'cd' }],
      }),
    )
      .replace(/\+/g, '-')
      .replace(/\//g, '_')
      .replace(/=+$/, '');
    expect(
      await processUrlMedia(new URLSearchParams(`rom=plus.rom&cd=disc.iso&config=${config}`)),
    ).toBe(true);
    expect(media.attachCdrom).not.toHaveBeenCalled();
    expect(media.mountImage).toHaveBeenCalledWith(
      'cd',
      expect.stringMatching(/^\/opfs\//),
      expect.objectContaining({ bay: 'machine.board.grackle.heathrow.ata.channel[1].device[0]' }),
    );
  });
  it('with storage=, likewise', async () => {
    served['plus.rom'] = PLUS_ROM;
    served['disc.iso'] = DISC;
    // The G3's tree, its secondary ATA bus taking a CD-ROM drive.
    const g3 = tree('pmg3dt') as unknown as MachineProfile;
    g3.storage
      .find((b) => b.path === 'machine.board.grackle.heathrow.ata.channel[1]')!
      .accepts.push({ id: 'cd', label: 'CD-ROM drive' });
    const profile = await import('@/bus/profile');
    vi.mocked(profile.getProfile).mockResolvedValueOnce(g3);
    vi.mocked(media.machineDevices).mockImplementation(async (type) =>
      type === 'cd'
        ? [
            {
              bay: 'machine.board.grackle.heathrow.ata.channel[1].device[0]',
              unit: 0,
              position: '',
              type,
              present: false,
            },
          ]
        : [],
    );
    expect(
      await processUrlMedia(
        new URLSearchParams(
          'rom=plus.rom&cd=disc.iso&storage=machine.board.grackle.heathrow.ata.channel[1].device[0]:cd',
        ),
      ),
    ).toBe(true);
    expect(media.attachCdrom).not.toHaveBeenCalled();
    expect(media.mountImage).toHaveBeenCalledWith(
      'cd',
      expect.stringMatching(/^\/opfs\//),
      expect.objectContaining({ bay: 'machine.board.grackle.heathrow.ata.channel[1].device[0]' }),
    );
  });
});

// A stalled download does not leave the page on the progress view for good,
// and the view has a Cancel.
describe('URL media: cancel and stall', () => {
  // A body that sends `first` and then nothing, erroring when the fetch is
  // aborted (as the browser's fetch does).
  function hanging(first: Uint8Array, init?: RequestInit): Response {
    const body = new ReadableStream<Uint8Array>({
      start(c) {
        c.enqueue(first);
        init?.signal?.addEventListener('abort', () => c.error(init.signal!.reason));
      },
    });
    return new Response(body);
  }
  function serveHanging(name: string, first: Uint8Array, onFetch?: () => void) {
    vi.stubGlobal(
      'fetch',
      vi.fn(async (url: string, init?: RequestInit) => {
        const n = String(url).split('/').pop() ?? '';
        if (n === name) {
          onFetch?.();
          return hanging(first, init);
        }
        const body = served[n];
        return body ? new Response(body) : new Response('', { status: 404 });
      }),
    );
  }

  afterEach(() => _setStallMsForTests(60_000));

  it('a ROM that stops coming fails as stalled, and leaves nothing behind', async () => {
    _setStallMsForTests(30);
    serveHanging('slow.rom', PLUS_ROM.subarray(0, 1024));
    const { beginUrlBoot, urlBoot, _resetUrlBootForTests } = await import('@/state/urlBoot.svelte');
    beginUrlBoot(null);
    try {
      expect(await processUrlMedia(new URLSearchParams('rom=slow.rom'))).toBe(false);
      expect(urlBoot.stage).toBe('failed');
      expect(urlBoot.files.find((f) => f.slot === 'rom')?.error).toBe(STALLED_TEXT);
    } finally {
      _resetUrlBootForTests();
    }
    expect(bridge.paths()).not.toContain('machine.boot');
    expect(scratchLeft()).toEqual([]);
  });

  it('Cancel stops the downloads, boots nothing, removes the partial file and goes Home', async () => {
    served['plus.rom'] = PLUS_ROM;
    serveHanging('big.dsk', new Uint8Array(4096), () => setTimeout(cancelUrlBoot, 10));
    const { beginUrlBoot, urlBoot, _resetUrlBootForTests } = await import('@/state/urlBoot.svelte');
    beginUrlBoot(null);
    try {
      expect(await processUrlMedia(new URLSearchParams('rom=plus.rom&fd0=big.dsk'))).toBe(false);
      expect(urlBoot.showProgress).toBe(false);
    } finally {
      _resetUrlBootForTests();
    }
    expect(bridge.paths()).not.toContain('machine.boot');
    expect(scratchLeft()).toEqual([]);
    expect(toastText()).toMatch(/Download cancelled/);
    // The cancelled download is not reported as a failure of its own.
    expect(toastText()).not.toMatch(/cancelled\b.*error|FD0: cancelled|Floppy disk 1: cancelled/);
  });
});

// Notices name models by name, not id ("Booted mac512ke", "model=iici: this
// ROM boots plus, mac512ke"), and do not pass on the core's raw refusal.
describe('URL media: notices in the UI’s words', () => {
  it('a model= the ROM cannot boot is said with model names', async () => {
    served['plus.rom'] = PLUS_ROM;
    await processUrlMedia(new URLSearchParams('rom=plus.rom&model=iici'));
    expect(toastText()).toMatch(
      /The link asks for a iici, but its ROM is for the Macintosh Plus; starting a Macintosh Plus/,
    );
    expect(toastText()).toMatch(/Started the Macintosh Plus from the link/);
    expect(toastText()).not.toMatch(/model=|boots plus|Booted plus/);
  });

  it("a refused boot says why in plain words; the core's text goes to the terminal", async () => {
    served['plus.rom'] = PLUS_ROM;
    bridge.reply('machine.boot', {
      error: "machine.boot: nvram: model 'plus' has no Open Firmware NVRAM a configuration can set",
    });
    expect(await processUrlMedia(new URLSearchParams('rom=plus.rom'))).toBe(false);
    expect(toastText()).toMatch(
      /Could not start the Macintosh Plus from the link: the Macintosh Plus has no Open Firmware NVRAM/,
    );
    expect(toastText()).not.toMatch(/machine\.boot|nvram:/);
  });
});
