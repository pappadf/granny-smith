import { describe, it, expect } from 'vitest';
import {
  MEDIA_TYPES,
  isWrappedDisk,
  floppyFitRefusal,
  romSizeText,
  validateUnstated,
  type FileIdentity,
  type GsEval,
} from '@/lib/media';
import { VROMS_DIR } from '@/lib/opfsPaths';

// The OPFS store is content-addressed for both media types: CPU ROMs are
// stored by content id, vROMs by the declaration ROM's Format-Block CRC. Discovery is
// content-based (the core's offer registry), so the on-disk name never
// matters — but the stable hash name is what keeps re-uploads idempotent.

// gsEval stub returning a fixed vrom.identify payload (the current shape:
// content facts only, no canonical_name).
const vromIdentify: GsEval = async (evalPath: string, args?: unknown[]) => {
  expect(evalPath).toBe('catalog.vroms.identify');
  expect(args).toEqual(['/opfs/upload/my_weird.bin']);
  return {
    recognised: true,
    card_id: 'mdc_8_24',
    compatible: ['mdc_8_24'],
    size: 32768,
    crc: '0xd1629664',
  };
};

describe('vrom media descriptor', () => {
  it('validate() maps the identify payload to cardId/compatible/checksum', async () => {
    const result = await MEDIA_TYPES.vrom.validate('/opfs/upload/my_weird.bin', vromIdentify);
    expect(result.valid).toBe(true);
    expect(result.info?.cardId).toBe('mdc_8_24');
    expect(result.info?.compatible).toEqual(['mdc_8_24']);
    expect(result.info?.checksum).toBe('0xd1629664');
  });

  it('validate() rejects unrecognised files', async () => {
    const unrecognised: GsEval = async () => ({ recognised: false, size: 32768 });
    const result = await MEDIA_TYPES.vrom.validate('/opfs/upload/junk.bin', unrecognised);
    expect(result.valid).toBe(false);
  });

  it('nameFn stores an uploaded vROM under its content hash (CRC, no 0x)', async () => {
    const result = await MEDIA_TYPES.vrom.validate('/opfs/upload/my_weird.bin', vromIdentify);
    const name = MEDIA_TYPES.vrom.nameFn!('my_weird.bin', result.info);
    expect(name).toBe('d1629664');
    // The persisted path is content-addressed — the user's upload name is
    // discarded, exactly like the CPU-ROM store.
    expect(`${MEDIA_TYPES.vrom.persistDir}/${name}`).toBe(`${VROMS_DIR}/d1629664`);
  });

  it('nameFn falls back to the original name without identify info', () => {
    expect(MEDIA_TYPES.vrom.nameFn!('fallback.vrom', undefined)).toBe('fallback.vrom');
  });
});

// rom.identify payloads (src/core/memory/rom.c): an intact supported ROM, a
// damaged dump of the same ROM, and a known ROM of an unemulated machine.
const TNT = {
  recognised: true,
  supported: true,
  compatible: ['pm7500', 'pm8500', 'pm9500'],
  name: 'Power Macintosh 7500/8500/9500 ROM (v1)',
  size: 4 * 1024 * 1024,
  kind: 'ppc',
  id: '96cd923d-c241cd82bf90797a',
  intact: true,
  reason: '',
};
const romIdentify =
  (payload: object): GsEval =>
  async (evalPath: string) => {
    expect(evalPath).toBe('machine.rom.identify');
    return payload;
  };

describe('rom media descriptor', () => {
  it('stores an intact, supported ROM under its content id', async () => {
    const result = await MEDIA_TYPES.rom.validate('/opfs/upload/x.rom', romIdentify(TNT));
    expect(result.valid).toBe(true);
    expect(result.reject).toBeUndefined();
    expect(MEDIA_TYPES.rom.nameFn?.('x.rom', result.info)).toBe('96cd923d-c241cd82bf90797a');
  });

  it('refuses a damaged dump of a known ROM, saying which part fails', async () => {
    const damaged = {
      ...TNT,
      intact: false,
      reason: 'PowerPC section does not verify (byte lanes 0)',
    };
    const result = await MEDIA_TYPES.rom.validate('/opfs/upload/x.rom', romIdentify(damaged));
    expect(result.valid).toBe(false);
    expect(result.reject).toContain('Power Macintosh 7500/8500/9500 ROM (v1)');
    expect(result.reject).toContain('PowerPC section does not verify');
  });

  it('refuses a known ROM of a machine that is not emulated, by name', async () => {
    const other = { ...TNT, supported: false, compatible: [], name: 'Power Mac 6500 ROM' };
    const result = await MEDIA_TYPES.rom.validate('/opfs/upload/x.rom', romIdentify(other));
    expect(result.valid).toBe(false);
    expect(result.reject).toContain('Power Mac 6500 ROM');
    expect(result.reject).toContain('does not emulate');
  });

  it('lets an unrecognised file fall through to the next media type', async () => {
    const result = await MEDIA_TYPES.rom.validate(
      '/opfs/upload/x.bin',
      romIdentify({ recognised: false }),
    );
    expect(result.valid).toBe(false);
    expect(result.reject).toBeUndefined();
  });
});

// S1018-26: a known ROM's id at the wrong size (the first 64 KB of a Plus
// ROM) is refused as a damaged dump, not stored as a hard disk.
describe('rom media descriptor — a cut-short dump', () => {
  it('names the ROM and both sizes', async () => {
    const result = await MEDIA_TYPES.rom.validate(
      '/opfs/upload/plus-trunc.rom',
      romIdentify({
        recognised: false,
        size: 64 * 1024,
        expected_name: 'Macintosh Plus (Rev 3, Loud Harmonicas)',
        expected_size: 128 * 1024,
      }),
    );
    expect(result.valid).toBe(false);
    expect(result.reject).toBe(
      'looks like the Macintosh Plus (Rev 3, Loud Harmonicas), but it is 64 KB where that ROM is 128 KB — the dump is probably damaged',
    );
  });

  it('a size that is not whole kilobytes is a byte count (E1-03)', () => {
    expect(romSizeText(100000)).toBe('100,000 bytes');
    expect(romSizeText(131088)).toBe('131,088 bytes');
    expect(romSizeText(512)).toBe('512 bytes');
    expect(romSizeText(128 * 1024)).toBe('128 KB');
  });
});

// A files.identify answer (src/core/storage/storage_class.c), defaults filled.
const identity = (o: Record<string, unknown>) => ({
  opens: true,
  refusal: '',
  archive: '',
  encoding: 'raw',
  floppy: '',
  fits: [],
  kind: '',
  volumes: [],
  ...o,
});
const identifies =
  (o: Record<string, unknown>): GsEval =>
  async (path: string) =>
    path === 'files.identify' ? identity(o) : '';

describe('hd media descriptor', () => {
  // S1018-26: a 32 KB PCI ROM is refused by the core, which measures the
  // disk.  The file's size is not the disk's: the UDIF the import stores for
  // a mostly empty 64 MB disk is a few hundred KB, and it is a hard disk.
  it("takes the core's verdict (files.identify fits), not the file's size", async () => {
    expect((await MEDIA_TYPES.hd.validate('/x.prom', identifies({ fits: [] }))).valid).toBe(false);
    expect(
      (await MEDIA_TYPES.hd.validate('/x.dmg', identifies({ fits: ['hd', 'cd'] }))).valid,
    ).toBe(true);
    expect((await MEDIA_TYPES.hd.validate('/x.img', identifies({ fits: ['hd'] }))).valid).toBe(
      true,
    );
  });

  // S1018-43: a QCOW2 / UDIF the core cannot read said only "is not a valid
  // Hard Disk image"; the reason was in the terminal.
  it('refuses a container image the core cannot read, with its reason', async () => {
    const why =
      'a UDIF image that cannot be read in place (it uses a compression this emulator does not decode)';
    const gsEval = identifies({ opens: false, refusal: why });
    for (const cat of ['hd', 'cdrom', 'fd'] as const) {
      const r = await MEDIA_TYPES[cat].validate('/x.dmg', gsEval);
      expect(r.valid).toBe(false);
      expect(r.reject).toBe(`is ${why}`);
    }
  });
});

describe('fd media descriptor', () => {
  // Whatever wraps it -- a DiskCopy 4.2 header and tags, a MOOF (1.3 MB for
  // an 800K disk), a floppy inside a .dmg -- the image layer says what it
  // opens as.
  it('takes the image layer word for what is a floppy', async () => {
    expect((await MEDIA_TYPES.fd.validate('/x.moof', identifies({ fits: ['floppy'] }))).valid).toBe(
      true,
    );
    expect((await MEDIA_TYPES.fd.validate('/x.img', identifies({ fits: ['hd'] }))).valid).toBe(
      false,
    );
    expect((await MEDIA_TYPES.fd.validate('/x.txt', identifies({ opens: false }))).valid).toBe(
      false,
    );
  });
});

describe('an upload of no stated kind', () => {
  // A disc only when it holds ISO 9660 (S1018-06): a bare HFS or partitioned
  // image fits a CD-ROM drive but is filed as a hard disk.
  it('is a CD-ROM only when the core files it as one', async () => {
    expect(
      (await validateUnstated('cdrom', '/a.iso', identifies({ fits: ['hd', 'cd'], kind: 'cd' })))
        .valid,
    ).toBe(true);
    expect(
      (await validateUnstated('cdrom', '/b.img', identifies({ fits: ['hd', 'cd'], kind: 'hd' })))
        .valid,
    ).toBe(false);
  });
});

// catalog.proms.identify payloads (src/core/memory/prom.c).  A structurally
// valid expansion ROM the emulator cannot use is refused with its reason
// instead of falling through to the permissive hard-disk probe, which stored
// two 128 KB Rage 128 ROMs as "hard disks".
describe('prom media descriptor', () => {
  const promIdentify =
    (payload: object): GsEval =>
    async (evalPath: string) => {
      expect(evalPath).toBe('catalog.proms.identify');
      return payload;
    };

  it('refuses a valid ROM of a card it does not emulate', async () => {
    const result = await MEDIA_TYPES.prom.validate(
      '/opfs/upload/rage128.prom',
      promIdentify({
        recognised: false,
        id: '1002-5245-7935',
        intact: true,
        size: 131072,
        reason: 'a valid Open Firmware expansion ROM, but no catalog row claims it',
      }),
    );
    expect(result.valid).toBe(false);
    expect(result.reject).toBe(
      'is a PCI expansion ROM (1002-5245-7935) for a card Granny Smith does not emulate',
    );
  });

  it('refuses a PC option ROM with the reason', async () => {
    const reason =
      'an expansion ROM, but its code type is not Open Firmware (a PC/x86 option ROM cannot drive a Macintosh card)';
    const result = await MEDIA_TYPES.prom.validate(
      '/opfs/upload/pc.rom',
      promIdentify({ recognised: false, size: 32768, reason }),
    );
    expect(result.reject).toBe(`is ${reason}`);
  });

  it('lets anything else go on to the other probes', async () => {
    const result = await MEDIA_TYPES.prom.validate(
      '/opfs/upload/disk.img',
      promIdentify({ recognised: false, size: 131072, reason: 'not a PCI expansion ROM' }),
    );
    expect(result.valid).toBe(false);
    expect(result.reject).toBeUndefined();
  });
});

// files.identify of a known ROM (S1018-26): the core says what it is and that
// no drive takes it; the hard-disk and CD-ROM validates say so in words.
describe('a ROM offered as a disk', () => {
  const romFile: GsEval = async (evalPath: string) => {
    expect(evalPath).toBe('files.identify');
    return {
      opens: true,
      refusal: '',
      archive: '',
      floppy: '',
      fits: [],
      kind: '',
      volumes: [],
      rom: 'Macintosh IIci ROM',
    };
  };

  it('is refused as a hard disk with the ROM named', async () => {
    const r = await MEDIA_TYPES.hd.validate('/opfs/upload/iici.rom', romFile);
    expect(r.valid).toBe(false);
    expect(r.reject).toBe('is the Macintosh IIci ROM, not a disk: load it with Load ROM…');
  });

  it('is refused as a CD-ROM the same way', async () => {
    const r = await MEDIA_TYPES.cdrom.validate('/opfs/upload/iici.rom', romFile);
    expect(r.valid).toBe(false);
    expect(r.reject).toContain('is the Macintosh IIci ROM');
  });
});

// #437: a MacBinary-wrapped NDIF reports archive "bin" as well as the disk
// it holds; it is that disk, not an archive of media to search.
describe('isWrappedDisk', () => {
  const id = (o: Partial<FileIdentity>): FileIdentity => ({
    opens: true,
    refusal: '',
    archive: 'bin',
    encoding: 'bin',
    size: 0,
    rom: '',
    floppy: '',
    fits: ['hd'],
    kind: 'hd',
    volumes: [],
    ...o,
  });

  it('is a disk container under a wrapper', () => {
    expect(isWrappedDisk(id({ encoding: 'bin+ndif', fits: ['hd', 'cd'] }))).toBe(true);
    expect(isWrappedDisk(id({ archive: 'hqx', encoding: 'hqx+dc42' }))).toBe(true);
  });

  it('is a wrapped disk that holds a Mac OS volume or ISO 9660', () => {
    expect(isWrappedDisk(id({ volumes: [{ partition: 3, name: 'X', filesystem: 'HFS' }] }))).toBe(
      true,
    );
    expect(isWrappedDisk(id({ fits: ['hd', 'cd'], kind: 'cd' }))).toBe(true);
  });

  it('is not a wrapper whose data fork merely opens as raw bytes', () => {
    expect(isWrappedDisk(id({}))).toBe(false);
    expect(isWrappedDisk(id({ encoding: 'bin+raw' }))).toBe(false);
  });

  it('is not an archive, nor a file no drive takes, nor a plain image', () => {
    expect(
      isWrappedDisk(id({ archive: 'sit', opens: false, encoding: '', fits: [], kind: '' })),
    ).toBe(false);
    expect(isWrappedDisk(id({ encoding: 'bin+ndif', fits: [], kind: '' }))).toBe(false);
    expect(isWrappedDisk(id({ archive: '', encoding: 'ndif' }))).toBe(false);
    expect(isWrappedDisk(null)).toBe(false);
  });
});

// Which floppies a drive reads (E1-11): its own kind's and the smaller ones of
// its family; a 720K disk is MFM, which the GCR drives do not read.
describe('floppyFitRefusal', () => {
  it('lets each drive read its family and refuses the rest with the reason', () => {
    expect(floppyFitRefusal('gcr400', '400k')).toBeNull();
    expect(floppyFitRefusal('gcr800', '400k')).toBe('is an 800K disk; this drive reads 400K disks');
    expect(floppyFitRefusal('gcr800', '800k')).toBeNull();
    expect(floppyFitRefusal('mfm720', '800k')).toMatch(/720K disk; this drive reads 400K and 800K/);
    expect(floppyFitRefusal('mfm1440', 'hd')).toBeNull();
    // Not known: the core decides.
    expect(floppyFitRefusal('', '800k')).toBeNull();
    expect(floppyFitRefusal('mfm1440', '')).toBeNull();
  });
});
