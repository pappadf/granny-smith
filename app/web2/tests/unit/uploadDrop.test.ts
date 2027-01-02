// A drop of several files: each runs the single-file flow on its own (stage,
// probe, store or reject, discard) over a fake core filesystem, and the drop
// ends with one truthful summary.  A checkpoint among them is refused; a ROM
// boots only when it is the drop's only ROM; only the first file of a
// category is mounted.
import { describe, it, expect, vi, beforeEach } from 'vitest';
import { bridge } from '../helpers/bridgeMock';
import { fakeHeap, installFakeCoreFs } from '../helpers/fakeCoreFs';
import { gzipSync } from 'node:zlib';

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
// The terminal: a drop's rejections are printed there too.
const printed = vi.hoisted(() => [] as string[]);
vi.mock('@/bus/logSink', () => ({
  routePrintLine: (line: string) => printed.push(line),
}));
vi.mock('@/bus/media', () => ({
  insertFloppy: vi.fn(async () => ({ ok: true, mount: { drive: 0 } })),
  mountImage: vi.fn(async () => ({ ok: true, mount: {} })),
  noDriveFor: vi.fn(async () => null),
  machineDevices: vi.fn(async () => []),
}));

const { acceptFiles, acceptFilesRaw, acceptFilesIntoCategory, dropSummary } =
  await import('@/bus/upload');
const { SCRATCH_DIR } = await import('@/lib/opfsPaths');
const { toasts, _resetForTests } = await import('@/state/toasts.svelte');
const media = await import('@/bus/media');
const boot = await import('@/bus/boot');
const { machine } = await import('@/state/machine.svelte');

// jsdom's Blob has no arrayBuffer(); the browser's does.
if (!Blob.prototype.arrayBuffer) {
  Blob.prototype.arrayBuffer = function (this: Blob) {
    return new Promise<ArrayBuffer>((resolve) => {
      const r = new FileReader();
      r.onload = () => resolve(r.result as ArrayBuffer);
      r.readAsArrayBuffer(this);
    });
  };
}

// A ROM the fake core recognises (first byte 'R'), with id `id`.
const rom = (name: string, id: number) => {
  const b = new Uint8Array(64 * 1024).fill(0x52);
  b[1] = id;
  return new File([b], name);
};
// Nor stream().
if (!Blob.prototype.stream) {
  Blob.prototype.stream = function (this: Blob) {
    const read = () => this.arrayBuffer();
    return new ReadableStream<Uint8Array>({
      async start(c) {
        c.enqueue(new Uint8Array(await read()));
        c.close();
      },
    });
  } as typeof Blob.prototype.stream;
}

// An 800 KB floppy image (of `fill` bytes: two of one fill are the same disk).
const floppy = (name: string, fill = 0xa5) => new File([new Uint8Array(819200).fill(fill)], name);
const notes = () => new File([new TextEncoder().encode('just some notes\n')], 'notes.txt');
const checkpoint = () =>
  new File([new TextEncoder().encode('GSCHKPT3'), new Uint8Array(100)], 'state.checkpoint');

let files: Map<string, Uint8Array>;

// files.identify as the fake core answers it: a floppy by its size; a disk
// of at least 400 KB the fake finds a filesystem in (HFS: 'H', ISO 9660: 'I')
// fits a hard disk and a CD-ROM drive, and is filed as a disc only for ISO.
const FLOPPY_SIZES = [409600, 819200, 737280, 1474560];
const fakeIdentify = (path: string) => {
  const f = files.get(path);
  const base = {
    opens: !!f,
    refusal: '',
    archive: '',
    floppy: '',
    fits: [] as string[],
    kind: '',
    volumes: [],
  };
  if (!f) return base;
  if (FLOPPY_SIZES.includes(f.length))
    return { ...base, floppy: 'gcr800', fits: ['floppy'], kind: 'floppy' };
  if (f.length >= 400 * 1024 && (f[0] === 0x48 || f[0] === 0x49))
    return { ...base, fits: ['hd', 'cd'], kind: f[0] === 0x49 ? 'cd' : 'hd' };
  return base;
};

beforeEach(() => {
  bridge.reset();
  _resetForTests();
  vi.clearAllMocks();
  files = installFakeCoreFs(heap);
  bridge.reply('machine.rom.identify', (args: unknown) => {
    const f = files.get((args as [string])[0]);
    if (!f || f[0] !== 0x52) return { recognised: false };
    return {
      recognised: true,
      supported: true,
      intact: true,
      id: `ROM${f[1]}`,
      name: 'Macintosh Plus',
      compatible: ['plus'],
      size: f.length,
    };
  });
  bridge.reply('catalog.vroms.identify', { recognised: false });
  bridge.reply('catalog.proms.identify', { recognised: false });
  bridge.reply('files.identify', (args: unknown) => fakeIdentify((args as [string])[0]));
  bridge.reply('machine.boot', true);
  bridge.reply('checkpoint.load', true);
  bridge.reply('catalog.vroms.offer', true);
});

const scratchLeft = () => [...files.keys()].filter((p) => p.startsWith(`${SCRATCH_DIR}/`));
const toastText = () => [...toasts.active, ...toasts.queued].map((t) => t.msg);

describe('a drop of several files', () => {
  it('stores each valid file, rejects the other with its reason, and leaves no scratch file', async () => {
    await acceptFiles([rom('plus.rom', 1), floppy('a.dsk'), floppy('b.dsk', 0xa6), notes()]);
    expect([...files.keys()].sort()).toEqual([
      '/opfs/images/fd/a.dsk',
      '/opfs/images/fd/b.dsk',
      '/opfs/images/rom/ROM1',
    ]);
    expect(scratchLeft()).toEqual([]);
    expect(toastText()).toContain(
      "3 stored (1 ROM, 2 floppies), 1 rejected: 'notes.txt' doesn't look like a ROM, floppy, HD, CD, or archive",
    );
    // No per-file "added" messages: the summary is the account.
    expect(toastText().some((m) => / added$/.test(m))).toBe(false);
    // The toast is one line; each rejection is in the terminal in full.
    expect(printed).toContain(
      "upload: 'notes.txt' doesn't look like a ROM, floppy, HD, CD, or archive",
    );
  });

  it("boots the drop's only ROM and mounts only the first floppy, into an empty drive", async () => {
    await acceptFiles([floppy('a.dsk'), rom('plus.rom', 1), floppy('b.dsk', 0xa6)]);
    const boots = bridge.calls.filter((c) => c.path === 'machine.boot');
    expect(boots.map((c) => c.args)).toEqual([{ model: 'plus', rom: '/opfs/images/rom/ROM1' }]);
    // A dropped ROM's boot goes on the Welcome page's Recent list.
    expect(boot.recordRecentBoot).toHaveBeenCalledWith({
      model: 'plus',
      rom: '/opfs/images/rom/ROM1',
    });
    expect(media.insertFloppy).toHaveBeenCalledTimes(1);
    expect(media.insertFloppy).toHaveBeenCalledWith('/opfs/images/fd/a.dsk', null);
  });

  it('boots nothing when the drop holds two ROMs', async () => {
    await acceptFiles([rom('one.rom', 1), rom('two.rom', 2)]);
    expect(bridge.paths()).not.toContain('machine.boot');
    expect([...files.keys()].filter((p) => p.startsWith('/opfs/images/rom/')).sort()).toEqual([
      '/opfs/images/rom/ROM1',
      '/opfs/images/rom/ROM2',
    ]);
  });

  it('refuses a checkpoint among other files, and still stores the rest', async () => {
    await acceptFiles([checkpoint(), floppy('a.dsk')]);
    expect(bridge.paths()).not.toContain('checkpoint.load');
    expect(files.has('/opfs/images/fd/a.dsk')).toBe(true);
    expect(toastText()).toContain(
      "1 stored (1 floppy), 1 rejected: 'state.checkpoint' is a checkpoint: load a checkpoint on its own",
    );
    expect(scratchLeft()).toEqual([]);
  });
});

describe('a single file', () => {
  it('keeps its own messages and auto-actions', async () => {
    machine.status = 'running';
    try {
      await acceptFiles([floppy('a.dsk')]);
    } finally {
      machine.status = 'no-machine';
    }
    expect(toastText()).toContain('a.dsk added');
    expect(media.insertFloppy).toHaveBeenCalledWith('/opfs/images/fd/a.dsk', null);
    expect(scratchLeft()).toEqual([]);
  });

  describe('a hard disk', () => {
    const disk = () => new File([new Uint8Array(1024 * 1024).fill(0x48)], 'Disk.img');
    const bays = (...present: boolean[]) =>
      vi.mocked(media.machineDevices).mockResolvedValue(
        present.map((p, unit) => ({
          bay: `b${unit}`,
          unit,
          position: '',
          type: 'hd',
          present: p,
        })),
      );
    async function dropLive(files: File[]) {
      machine.status = 'running';
      try {
        await acceptFiles(files);
      } finally {
        machine.status = 'no-machine';
      }
    }

    it('is connected to a machine that has none', async () => {
      bays(false);
      await dropLive([disk()]);
      expect(media.mountImage).toHaveBeenCalledExactlyOnceWith('hd', '/opfs/images/hd/Disk.img');
      expect(toastText().join()).toMatch(
        /Connected 'Disk\.img' as the hard disk\. .*starts from it/,
      );
    });

    it('is only stored when the machine has one, and the notice says what to do', async () => {
      bays(true, false);
      await dropLive([disk()]);
      expect(files.has('/opfs/images/hd/Disk.img')).toBe(true);
      expect(media.mountImage).not.toHaveBeenCalled();
      expect(toastText().join()).toMatch(
        /'Disk\.img' is stored, not connected: .*already has a hard disk\. To add it, choose Mount/,
      );
    });

    it('says why the machine did not take it', async () => {
      bays(false);
      vi.mocked(media.mountImage).mockResolvedValueOnce({ ok: false, reason: 'no such file' });
      await dropLive([disk()]);
      expect(toastText().join()).toContain("'Disk.img' is stored, not connected: no such file");
    });

    it('is only stored with no machine, or when added to the Images section', async () => {
      bays(false);
      await acceptFiles([disk()]);
      machine.status = 'running';
      try {
        await acceptFilesIntoCategory([disk()], 'hd');
      } finally {
        machine.status = 'no-machine';
      }
      expect(media.mountImage).not.toHaveBeenCalled();
    });
  });

  it('after Shut down a floppy is stored, not inserted into the stopped machine', async () => {
    machine.status = 'stopped';
    try {
      await acceptFiles([floppy('a.dsk')]);
    } finally {
      machine.status = 'no-machine';
    }
    expect(toastText()).toContain('a.dsk added');
    expect(media.insertFloppy).not.toHaveBeenCalled();
    expect(toastText().some((m) => /Inserted/.test(m))).toBe(false);
  });

  it('says why it was not stored', async () => {
    await acceptFiles([notes()]);
    expect(toastText()).toContain(
      "'notes.txt' doesn't look like a ROM, floppy, HD, CD, or archive",
    );
    expect(scratchLeft()).toEqual([]);
  });

  it('a checkpoint dropped alone is loaded', async () => {
    await acceptFiles([checkpoint()]);
    expect(bridge.paths()).toContain('checkpoint.load');
    expect(scratchLeft()).toEqual([]);
  });
});

describe('dropSummary', () => {
  it('names nothing stored and every rejection', () => {
    expect(
      dropSummary(
        ['x', 'y'],
        [
          { stored: false, reason: 'is not a valid ROM image', severity: 'error' },
          { stored: false, reason: 'could not be loaded', severity: 'error' },
        ],
      ),
    ).toEqual({
      msg: "0 stored, 2 rejected: 'x' is not a valid ROM image; 'y' could not be loaded",
      severity: 'error',
    });
  });

  it('is plain information when everything was stored', () => {
    expect(
      dropSummary(
        ['a', 'b'],
        [
          { stored: true, category: 'hd', path: '/opfs/images/hd/a.dmg' },
          { stored: true, category: 'cdrom', path: '/opfs/images/cd/b.dmg' },
        ],
      ),
    ).toEqual({ msg: '2 stored (1 hard disk, 1 CD-ROM)', severity: 'info' });
  });

  it('counts a file stored before as already stored, not as new (E1-04)', () => {
    const rom = { stored: true as const, category: 'rom' as const, path: '/opfs/images/rom/x' };
    expect(dropSummary(['a', 'b'], [rom, { ...rom, already: true }])).toEqual({
      msg: '1 stored (1 ROM), 1 already stored',
      severity: 'info',
    });
    expect(
      dropSummary(
        ['a', 'b'],
        [
          { ...rom, already: true },
          { ...rom, already: true },
        ],
      ),
    ).toEqual({ msg: '2 already stored', severity: 'info' });
  });
});

// A Filesystem-tab drop keeps the file's name; only what OPFS
// cannot hold is replaced, and then the toast says what it was saved as.
describe('a drop into the Filesystem tab', () => {
  it('keeps spaces and accents, and names a changed name', async () => {
    const text = (name: string) => new File([new TextEncoder().encode('hi')], name);
    await acceptFilesRaw([text('Read Me café.txt'), text('a:b.txt')], '/opfs/shared');
    expect(files.has('/opfs/shared/Read Me café.txt')).toBe(true);
    expect(files.has('/opfs/shared/a_b.txt')).toBe(true);
    expect(toastText()).toContain("'Read Me café.txt' saved to /opfs/shared");
    expect(toastText()).toContain("'a:b.txt' saved to /opfs/shared as 'a_b.txt'");
    // A name that is taken: both are kept.
    await acceptFilesRaw([text('a_b.txt')], '/opfs/shared');
    expect(files.has('/opfs/shared/a_b 2.txt')).toBe(true);
  });
});

// A drop of several files on one Images section stores each of them, not
// only the first.
describe('a drop of several files on an Images section', () => {
  it('stores every file, and inserts only the first', async () => {
    machine.status = 'running'; // with no machine the files are only stored
    expect(await acceptFilesIntoCategory([floppy('a.dsk'), floppy('b.dsk', 0xa6)], 'fd')).toBe(
      true,
    );
    expect([...files.keys()].filter((p) => p.startsWith('/opfs/images/')).sort()).toEqual([
      '/opfs/images/fd/a.dsk',
      '/opfs/images/fd/b.dsk',
    ]);
    expect(media.insertFloppy).toHaveBeenCalledTimes(1);
    expect(media.insertFloppy).toHaveBeenCalledWith('/opfs/images/fd/a.dsk', null);
  });
});

// A gzipped floppy is unpacked, and what it holds stored (staged as it is,
// it would hold "no mountable media").
describe('a gzipped floppy', () => {
  it('is unpacked and stored as the floppy it holds', async () => {
    const gz = new File([gzipSync(new Uint8Array(819200).fill(0xa5))], 'sys608.dsk.gz');
    await acceptFiles([gz]);
    expect([...files.keys()].filter((p) => p.startsWith('/opfs/images/'))).toEqual([
      '/opfs/images/fd/sys608.dsk',
    ]);
    expect(scratchLeft()).toEqual([]);
  });
});

// Padding after the last member, which the browser's inflate refuses.
describe('a gzipped floppy padded at its end', () => {
  it('is unpacked by the core', async () => {
    const gz = Buffer.concat([gzipSync(new Uint8Array(819200).fill(0xa5)), Buffer.alloc(700)]);
    const list = [{ name: 'data', kind: 'file' }];
    bridge.reply('files.list', (a: unknown) => (/\.gz$/.test((a as [string])[0]) ? list : []));
    bridge.reply('files.cp', (a: unknown) => {
      const [from, to] = a as [string, string];
      files.set(to, from.endsWith('/data') ? new Uint8Array(819200).fill(0xa5) : files.get(from)!);
      return true;
    });
    const { opfs } = await import('@/bus/opfs');
    const read = vi
      .spyOn(opfs, 'readFile')
      .mockImplementation(async (p) => new Blob([files.get(p) as BlobPart]));
    await acceptFiles([new File([gz], 'sys608.dsk.gz')]);
    read.mockRestore();
    expect([...files.keys()].filter((p) => p.startsWith('/opfs/images/'))).toEqual([
      '/opfs/images/fd/sys608.dsk',
    ]);
    expect(scratchLeft()).toEqual([]);
  });
});

// Adding a file stored already leaves it as it is (copying it over itself
// fails, "could not be stored", once a drive has held it); a different file
// of that name is stored beside it.
describe('adding a file of a name stored already', () => {
  it('leaves the same file as it is, and stores a different one beside it', async () => {
    await acceptFilesIntoCategory([floppy('sys.dsk')], 'fd');
    bridge.calls.length = 0;
    await acceptFilesIntoCategory([floppy('sys.dsk')], 'fd');
    const writes = bridge.calls.filter(
      (c) =>
        (c.path === 'files.cp' || c.path === 'files.mv') &&
        (c.args as string[])[1] === '/opfs/images/fd/sys.dsk',
    );
    expect(writes).toEqual([]);
    expect(toastText().some((m) => /Failed|could not/.test(m))).toBe(false);
    expect(scratchLeft()).toEqual([]);

    const other = new File([new Uint8Array(819200).fill(0x5a)], 'sys.dsk');
    await acceptFilesIntoCategory([other], 'fd');
    expect([...files.keys()].filter((p) => p.startsWith('/opfs/images/')).sort()).toEqual([
      '/opfs/images/fd/sys 2.dsk',
      '/opfs/images/fd/sys.dsk',
    ]);
  });
});

// A dropped HFS or partitioned hard disk is not a CD-ROM, though it has an
// HFS/APM signature.  A drop files an image as a CD only
// when it holds ISO 9660; the CD-ROM section's own Add still takes the disk.
describe('a dropped disk image', () => {
  // A 2 MB image the fake core finds a disk (HFS: 'H', ISO 9660: 'I').
  const disk = (name: string, kind: 'H' | 'I') =>
    new File([new Uint8Array(2 * 1024 * 1024).fill(kind.charCodeAt(0))], name);
  const stored = () => [...files.keys()].filter((p) => p.startsWith('/opfs/images/')).sort();

  it('is a hard disk when it holds no ISO 9660', async () => {
    await acceptFiles([disk('hfs.img', 'H')]);
    expect(stored()).toEqual(['/opfs/images/hd/hfs.img']);
  });

  it('is a CD-ROM when it holds ISO 9660', async () => {
    await acceptFiles([disk('disc.iso', 'I')]);
    expect(stored()).toEqual(['/opfs/images/cd/disc.iso']);
  });

  it('is still a disc when added to the CD-ROM section', async () => {
    await acceptFilesIntoCategory([disk('hfs.img', 'H')], 'cdrom');
    expect(stored()).toEqual(['/opfs/images/cd/hfs.img']);
  });
});

// A floppy taken out of a dropped Mac archive is stored without the
// AppleDouble "._" sidecar files.cp writes for its Finder info.
describe('a floppy in a dropped Mac archive', () => {
  it('is stored without its AppleDouble sidecar', async () => {
    const archive = new File(
      [new TextEncoder().encode('(This file must be converted')],
      'm.sit.hqx',
    );
    const isArchive = (p: string) => /m\.sit\.hqx$/.test(p);
    bridge.reply('files.identify', (a: unknown) => {
      const p = (a as [string])[0];
      return isArchive(p) ? { ...fakeIdentify(p), opens: false, archive: 'hqx' } : fakeIdentify(p);
    });
    bridge.reply('files.list', (a: unknown) => {
      const dir = (a as [string])[0];
      if (!isArchive(dir)) return [];
      files.set(`${dir}/MacTest Disk.image`, new Uint8Array(819200).fill(0xa5));
      return [{ name: 'MacTest Disk.image', kind: 'file' }];
    });
    // As the core's cp does for a file with Finder info.
    bridge.reply('files.cp', (a: unknown) => {
      const [from, to] = a as [string, string];
      const f = files.get(from);
      if (!f) return false;
      files.set(to, f.slice());
      files.set(
        to.replace(/[^/]+$/, (n) => `._${n}`),
        new Uint8Array(82),
      );
      return true;
    });
    await acceptFiles([archive]);
    expect([...files.keys()].filter((p) => p.startsWith('/opfs/images/'))).toEqual([
      '/opfs/images/fd/MacTest Disk.image',
    ]);
  });
});

// The ways in -- a drop or Load ROM, an
// Images section's Add -- store the same file the same way.  One rule:
// a hard disk or CD whose disk is over 16 MB is stored compressed as a .dmg
// whatever wraps it; an archive or gzip holding a medium gives that medium
// to a section as it does to a drop.
describe('one import rule for every way in', () => {
  const MB = 1024 * 1024;
  const stored = () => [...files.keys()].filter((p) => p.startsWith('/opfs/images/')).sort();
  // The fake core's files.convert: a small UDIF at the destination.
  const replyConvert = () =>
    bridge.reply('files.convert', (a: unknown) => {
      const [, to] = a as [string, string];
      files.set(to, new TextEncoder().encode('koly-udif'));
      return { bytes_in: 20 * MB, stored_bytes: 1.2 * MB };
    });

  it('stores a 20 MB disk inside a small zip compressed, through Load ROM', async () => {
    const zip = new File([new TextEncoder().encode('PK\x03\x04 zip of hd1.img')], 'hd1.zip');
    const isZip = (p: string) => /hd1\.zip$/.test(p);
    bridge.reply('files.identify', (a: unknown) => {
      const p = (a as [string])[0];
      if (isZip(p)) return { ...fakeIdentify(p), opens: false, archive: 'zip' };
      // The member: a 20 MB HFS disk, raw.
      if (/hd1\.zip\/hd1\.img$/.test(p))
        return {
          ...fakeIdentify(p),
          fits: ['hd', 'cd'],
          kind: 'hd',
          size: 20 * MB,
          encoding: 'raw',
        };
      return fakeIdentify(p);
    });
    bridge.reply('files.list', (a: unknown) => {
      const dir = (a as [string])[0];
      if (!isZip(dir)) return [];
      files.set(`${dir}/hd1.img`, new Uint8Array(1024).fill(0x48));
      return [{ name: 'hd1.img', kind: 'file' }];
    });
    replyConvert();
    await acceptFiles([zip]);
    expect(stored()).toEqual(['/opfs/images/hd/hd1.dmg']);
    expect(bridge.paths()).toContain('files.convert');
    expect(toastText().some((m) => /^hd1.img: .* disk stored in /.test(m))).toBe(true);
    expect(scratchLeft()).toEqual([]);
  });

  it('stores a small file whose disk is over 16 MB compressed, through the Hard Disk section', async () => {
    // A 43 MB disk in a MacBinary file under the streamed import's size.
    const bin = new File([new Uint8Array(1024).fill(0x48)], 'OpenGL.img_.bin');
    bridge.reply('files.identify', (a: unknown) => ({
      ...fakeIdentify((a as [string])[0]),
      opens: true,
      fits: ['hd'],
      kind: 'hd',
      size: 43 * MB,
      encoding: 'macbinary+ndif',
    }));
    replyConvert();
    await acceptFilesIntoCategory([bin], 'hd');
    expect(stored()).toEqual(['/opfs/images/hd/OpenGL.img_.dmg']);
    expect(scratchLeft()).toEqual([]);
  });

  it('keeps a disk that is a UDIF already as it is', async () => {
    const dmg = new File([new Uint8Array(1024).fill(0x48)], 'big.dmg');
    bridge.reply('files.identify', (a: unknown) => ({
      ...fakeIdentify((a as [string])[0]),
      opens: true,
      fits: ['hd'],
      kind: 'hd',
      size: 100 * MB,
      encoding: 'udif',
    }));
    await acceptFilesIntoCategory([dmg], 'hd');
    expect(stored()).toEqual(['/opfs/images/hd/big.dmg']);
    expect(bridge.paths()).not.toContain('files.convert');
  });

  it('gives the Floppy section the floppy inside an archive, as a drop does', async () => {
    const archive = new File(
      [new TextEncoder().encode('(This file must be converted with BinHex')],
      'MacTest_Disk.image_.sit_.hqx',
    );
    const isArchive = (p: string) => /\.sit_\.hqx$/.test(p);
    bridge.reply('files.identify', (a: unknown) => {
      const p = (a as [string])[0];
      return isArchive(p) ? { ...fakeIdentify(p), opens: false, archive: 'hqx' } : fakeIdentify(p);
    });
    bridge.reply('files.list', (a: unknown) => {
      const dir = (a as [string])[0];
      if (!isArchive(dir)) return [];
      files.set(`${dir}/MacTest Disk.image`, new Uint8Array(819200).fill(0xa5));
      return [{ name: 'MacTest Disk.image', kind: 'file' }];
    });
    expect(await acceptFilesIntoCategory([archive], 'fd')).toBe(true);
    expect(stored()).toEqual(['/opfs/images/fd/MacTest Disk.image']);
    expect(scratchLeft()).toEqual([]);
  });

  it('unpacks a gzipped floppy added to the Floppy section, as a drop does', async () => {
    const gz = new File([gzipSync(new Uint8Array(819200).fill(0xa5))], 'sys608.dsk.gz');
    await acceptFilesIntoCategory([gz], 'fd');
    expect(stored()).toEqual(['/opfs/images/fd/sys608.dsk']);
    expect(scratchLeft()).toEqual([]);
  });
});

// A different file of a name stored already goes in beside it as
// "name 2", and the message says so (not "name added").
describe('the name a file is stored under', () => {
  it('is the one the message gives', async () => {
    await acceptFilesIntoCategory([floppy('sys.dsk')], 'fd');
    const other = new File([new Uint8Array(819200).fill(0x5a)], 'sys.dsk');
    await acceptFilesIntoCategory([other], 'fd');
    expect(toastText()).toContain("sys.dsk added as 'sys 2.dsk'");
  });
});

// A MacBinary-wrapped NDIF disk image is the disk it holds, not an archive
// to search for media inside: stored as it is, as a hard disk.
describe('a dropped disk image in a MacBinary wrapper', () => {
  const stored = () => [...files.keys()].filter((p) => p.startsWith('/opfs/images/')).sort();
  // As files.identify answers for OpenGL_SDK_1.2.img_.bin; `inner` is what
  // the wrapper holds.
  const wrapped = (inner: 'ndif' | 'sit') => {
    bridge.reply('files.identify', (a: unknown) => {
      const p = (a as [string])[0];
      if (!files.has(p) || !/\.bin$/.test(p)) return fakeIdentify(p);
      return inner === 'ndif'
        ? {
            ...fakeIdentify(p),
            archive: 'bin',
            encoding: 'bin+ndif',
            fits: ['hd', 'cd'],
            kind: 'hd',
            volumes: [{ partition: 3, name: 'OpenGL_SDK_1.2', filesystem: 'HFS+' }],
          }
        : // A StuffIt archive's data fork opens as raw bytes too.
          { ...fakeIdentify(p), archive: 'bin', encoding: 'bin', fits: ['hd'], kind: 'hd' };
    });
    bridge.reply('files.list', []);
  };
  const file = () => new File([new Uint8Array(2 * 1024 * 1024).fill(0x4e)], 'SDK.img_.bin');

  it('is stored as a hard disk, without searching it for media', async () => {
    wrapped('ndif');
    await acceptFiles([file()]);
    expect(stored()).toEqual(['/opfs/images/hd/SDK.img_.bin']);
    // The store's own directory is listed (is the disk there already?);
    // the wrapper is not searched.
    expect(
      bridge.calls.filter(
        (c) => c.path === 'files.list' && !(c.args as string[])[0].startsWith('/opfs/images/'),
      ),
    ).toEqual([]);
    expect(toastText().some((m) => /no mountable media/.test(m))).toBe(false);
    expect(scratchLeft()).toEqual([]);
  });

  it('is stored the same through Load ROM, with no machine booted', async () => {
    wrapped('ndif');
    await acceptFiles([file()], { autoBootOnRom: false });
    expect(stored()).toEqual(['/opfs/images/hd/SDK.img_.bin']);
  });

  it('a wrapped archive is still searched for media', async () => {
    wrapped('sit');
    await acceptFiles([file()]);
    expect(stored()).toEqual([]);
    expect(toastText()).toContain("'SDK.img_.bin' has no mountable media inside");
  });
});

// Files nothing here can open say what they are, whichever way they come in.
describe('an archive that cannot be opened', () => {
  const file = (name: string) => new File([new Uint8Array(3000).fill(0x37)], name);
  const identify = (over: Record<string, unknown>) =>
    bridge.reply('files.identify', (a: unknown) => ({
      ...fakeIdentify((a as [string])[0]),
      opens: false,
      ...over,
    }));

  it('of an unsupported format is named, with what to do', async () => {
    identify({ refusal: 'a 7-Zip archive: extract it first' });
    await acceptFiles([file('Disk.7z')]);
    await acceptFilesIntoCategory([file('Disk.7z')], 'hd');
    await acceptFilesIntoCategory([file('Disk.7z')], 'rom');
    expect(toastText().every((m) => m === "'Disk.7z' is a 7-Zip archive: extract it first")).toBe(
      true,
    );
    expect(toastText().length).toBeGreaterThan(0);
    expect(scratchLeft()).toEqual([]);
  });

  it('is said to be damaged when it does not list, without its scratch path', async () => {
    identify({ archive: 'sit' });
    bridge.reply('files.list', (a: unknown) => ({
      error: `files.list: cannot open directory '${(a as [string])[0]}': Not a directory`,
    }));
    await acceptFiles([file('Game.sit')]);
    await acceptFilesIntoCategory([file('Game.sit')], 'fd');
    const damaged = "'Game.sit' is incomplete or damaged: download or copy it again";
    expect(new Set(toastText())).toEqual(new Set([damaged]));
  });

  it('is said to be damaged when its one file cannot be read', async () => {
    identify({ archive: 'hqx' });
    bridge.reply('files.list', [{ name: 'Game.sit', kind: 'file', size: 2000 }]);
    await acceptFiles([file('Game.hqx')]);
    expect(toastText()).toEqual(["'Game.hqx' is incomplete or damaged: download or copy it again"]);
  });
});

// A good archive of a program or documents is not a damaged one.
describe('an archive with no disk or ROM in it', () => {
  const member = 'Read Me.txt';
  const arrive = async (damaged: boolean) => {
    bridge.reply('files.identify', (a: unknown) => {
      const path = (a as [string])[0];
      return { ...fakeIdentify(path), ...(path.endsWith('.zip') ? { archive: 'zip' } : {}) };
    });
    bridge.reply('files.list', (a: unknown) =>
      (a as [string])[0].startsWith('/opfs/images/')
        ? []
        : [{ name: member, kind: 'file', size: 5000 }],
    );
    bridge.reply('files.path_size', 5000);
    // A damaged member fails where its data does, not at its first byte
    bridge.reply('files.xfer_read', (a: unknown) =>
      damaged && (a as [string, number])[1] > 4000 ? { error: 'read failed' } : 1,
    );
    await acceptFiles([new File([new Uint8Array(3000).fill(0x50)], 'Notes.zip')]);
  };

  it('is said to hold no media', async () => {
    await arrive(false);
    expect(toastText()).toEqual(["'Notes.zip' has no mountable media inside"]);
  });

  it('is said to be damaged when a member does not read to its end', async () => {
    await arrive(true);
    expect(toastText()).toEqual([
      "'Notes.zip' is incomplete or damaged: download or copy it again",
    ]);
  });
});

// The same disk loaded again, under another name or from
// another place, is the copy stored already -- nothing new is stored, and the
// user is told so.
describe('a disk stored already under another name', () => {
  it('is reused, and said to be stored already', async () => {
    await acceptFilesIntoCategory([floppy('sys.dsk')], 'fd');
    await acceptFilesIntoCategory([floppy('System 6.dsk')], 'fd');
    expect([...files.keys()].filter((p) => p.startsWith('/opfs/images/'))).toEqual([
      '/opfs/images/fd/sys.dsk',
    ]);
    expect(toastText().some((m) => /System 6\.dsk already stored \(as 'sys\.dsk'\)/.test(m))).toBe(
      true,
    );
    expect(scratchLeft()).toEqual([]);
  });
});

// A zip of several ROMs stores the first and says what it did with the rest.
describe('an archive of several ROMs', () => {
  it('stores every ROM in it and lists them', async () => {
    const archive = new File([new TextEncoder().encode('PK not really')], 'roms.zip');
    const isArchive = (p: string) => /roms\.zip$/.test(p);
    bridge.reply('files.identify', (a: unknown) => {
      const p = (a as [string])[0];
      return isArchive(p) ? { ...fakeIdentify(p), opens: false, archive: 'zip' } : fakeIdentify(p);
    });
    bridge.reply('files.list', (a: unknown) => {
      const dir = (a as [string])[0];
      if (!isArchive(dir)) return [];
      const se = new Uint8Array(64 * 1024).fill(0x52);
      se[1] = 1;
      const classic = new Uint8Array(64 * 1024).fill(0x52);
      classic[1] = 2;
      files.set(`${dir}/se.rom`, se);
      files.set(`${dir}/classic.rom`, classic);
      files.set(`${dir}/notes.txt`, new TextEncoder().encode('notes'));
      return [
        { name: 'se.rom', kind: 'file' },
        { name: 'classic.rom', kind: 'file' },
        { name: 'notes.txt', kind: 'file' },
      ];
    });
    await acceptFiles([archive], { autoBootOnRom: false });
    expect([...files.keys()].filter((p) => p.startsWith('/opfs/images/')).sort()).toEqual([
      '/opfs/images/rom/ROM1',
      '/opfs/images/rom/ROM2',
    ]);
    expect(
      toastText().some((m) => m === "'roms.zip' holds 2 ROMs, all stored: se.rom, classic.rom"),
    ).toBe(true);
    expect(bridge.paths()).not.toContain('machine.boot');
  });

  // The members of a fake zip at `kit.zip`: its media in the zip's own order.
  const serveZip = (members: Record<string, Uint8Array>) => {
    const isArchive = (p: string) => /kit\.zip$/.test(p);
    bridge.reply('files.identify', (a: unknown) => {
      const p = (a as [string])[0];
      if (isArchive(p)) return { ...fakeIdentify(p), opens: false, archive: 'zip' };
      // A file of a disk's size, with nothing in it a disk has.
      if (/\.mov$/.test(p)) return { ...fakeIdentify(p), fits: ['hd'], kind: 'hd' };
      return fakeIdentify(p);
    });
    bridge.reply('files.list', (a: unknown) => {
      const dir = (a as [string])[0];
      if (!isArchive(dir)) return [];
      for (const [name, bytes] of Object.entries(members)) files.set(`${dir}/${name}`, bytes);
      return Object.keys(members).map((name) => ({ name, kind: 'file' }));
    });
    return new File([new TextEncoder().encode('PK not really')], 'kit.zip');
  };
  const romBytes = (id: number) => new Uint8Array(64 * 1024).fill(0x52).fill(id, 1, 2);
  const images = () => [...files.keys()].filter((p) => p.startsWith('/opfs/images/')).sort();

  it('stores a ROM and disks from one zip, and no other file, and lists them', async () => {
    const zip = serveZip({
      'intro.mov': new Uint8Array(500 * 1024),
      'mac.rom': romBytes(1),
      'disk 1.img': new Uint8Array(819200).fill(0xa1),
      'disk 2.img': new Uint8Array(819200).fill(0xa2),
    });
    await acceptFiles([zip], { autoBootOnRom: false });
    expect(images()).toEqual([
      '/opfs/images/fd/disk 1.img',
      '/opfs/images/fd/disk 2.img',
      '/opfs/images/rom/ROM1',
    ]);
    expect(toastText()).toContain(
      "'kit.zip' holds 3 media (1 ROM, 2 floppies), all stored: mac.rom, disk 1.img, disk 2.img",
    );
  });

  it('names what it did not store, with the reason', async () => {
    bridge.reply('catalog.proms.identify', (a: unknown) =>
      /x86/.test((a as [string])[0])
        ? { recognised: false, reason: 'an expansion ROM for a PC' }
        : { recognised: false },
    );
    const zip = serveZip({
      'x86.bin': new Uint8Array(32768),
      'disk 1.img': new Uint8Array(819200).fill(0xa1),
    });
    await acceptFiles([zip], { autoBootOnRom: false });
    expect(images()).toEqual(['/opfs/images/fd/disk 1.img']);
    expect(toastText()).toContain(
      "'kit.zip': 1 stored (1 floppy): disk 1.img; not stored: 'x86.bin' is an expansion ROM for a PC",
    );
  });
});

// A tar file's bytes are a whole number of sectors, which a hard-disk drive
// would take as they are.
describe('a disk in a tar', () => {
  const MB = 1024 * 1024;
  // A tar header for `name`, then `size` bytes of data it declares.
  const tar = (name: string, size: number) => {
    const out = new Uint8Array(512 + size);
    const put = (at: number, t: string) => out.set(new TextEncoder().encode(t), at);
    put(0, name);
    put(124, size.toString(8).padStart(11, '0'));
    out[156] = 0x30;
    out.fill(0x20, 148, 156);
    const sum = out.subarray(0, 512).reduce((a, b) => a + b, 0);
    put(148, sum.toString(8).padStart(6, '0') + '\0 ');
    return out;
  };
  // The core sees the staged tar as an archive with one 20 MB HFS disk.
  const serveTar = () => {
    const isTar = (p: string) => files.has(p) && /\.tar$/.test(p);
    bridge.reply('files.identify', (a: unknown) => {
      const p = (a as [string])[0];
      if (isTar(p)) return { ...fakeIdentify(p), opens: true, archive: 'tar', fits: ['hd'] };
      if (/\.tar\/big\.img$/.test(p))
        return { ...fakeIdentify(p), opens: true, fits: ['hd', 'cd'], kind: 'hd', size: 20 * MB };
      return { ...fakeIdentify(p), opens: true };
    });
    bridge.reply('files.list', (a: unknown) => {
      const dir = (a as [string])[0];
      return isTar(dir) ? [{ name: 'big.img', kind: 'file' }] : [];
    });
    bridge.reply('files.convert', (a: unknown) => {
      const [, to] = a as [string, string];
      files.set(to, new TextEncoder().encode('koly-udif'));
      return { bytes_in: 20 * MB, stored_bytes: MB };
    });
  };
  const images = () => [...files.keys()].filter((p) => p.startsWith('/opfs/images/')).sort();
  const bytes = tar('big.img', 4096);
  // A file of `bytes` that says it is over the streamed import's size.
  const big = () =>
    Object.defineProperty(new File([bytes], 'Disk.tar'), 'size', { value: 17 * MB });

  it('is what is stored, whether the tar is dropped, gzipped or added to a section', async () => {
    serveTar();
    await acceptFiles([big()]);
    expect(images()).toEqual(['/opfs/images/hd/big.dmg']);
    files.clear();
    await acceptFiles([new File([gzipSync(bytes)], 'Disk.tar.gz')]);
    expect(images()).toEqual(['/opfs/images/hd/big.dmg']);
    files.clear();
    await acceptFilesIntoCategory([big()], 'hd');
    expect(images()).toEqual(['/opfs/images/hd/big.dmg']);
    expect(scratchLeft()).toEqual([]);
  });
});
