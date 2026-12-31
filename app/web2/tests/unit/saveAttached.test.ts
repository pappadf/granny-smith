// Save to computer… and Export as raw image… of a disk in a drive: the disk as
// the machine has it (the image's export), never the stored file, whose
// contents are the disk as first loaded.
import { describe, it, expect, vi, beforeEach } from 'vitest';
import { bridge, findReply } from '../helpers/bridgeMock';
import { MockOpfs } from '../helpers/mockOpfs';

vi.mock('@/bus/emulator', async () => (await import('../helpers/bridgeMock')).emulatorModule());
const { saved, rawReads } = vi.hoisted(() => ({
  saved: [] as { name: string }[],
  rawReads: [] as string[],
}));
vi.mock('@/lib/saveBlob', () => ({
  saveBlob: (_b: Blob, name: string) => saved.push({ name }) > 0,
}));
vi.mock('@/bus/xfer', async (importOriginal) => ({
  ...(await importOriginal<typeof import('@/bus/xfer')>()),
  xferReadDisk: async (path: string, at: number) => {
    rawReads.push(path);
    return new Uint8Array(at ? 0 : 1024);
  },
}));

const { saveFiles, saveRawImage, liveFileName } = await import('@/bus/saveAttached');
const { setOpfsBackend } = await import('@/bus/opfs');
const { images } = await import('@/state/images.svelte');
const { SCRATCH_DIR } = await import('@/lib/opfsPaths');

const HD = '/opfs/images/hd/My Disk.dmg';
const BAY = 'machine.scsi.bus.device[0]';
const reads: string[] = [];
class ReadsOpfs extends MockOpfs {
  async readFile(path: string): Promise<File> {
    reads.push(path);
    return new File([new Uint8Array(4)], 'x');
  }
}
const exports = () =>
  bridge.calls.filter((c) => c.path === `${BAY}.image.export`).map((c) => c.args![0] as string);

beforeEach(() => {
  bridge.reset();
  setOpfsBackend(new ReadsOpfs());
  saved.length = rawReads.length = reads.length = 0;
  images.mounted = { [HD]: { kind: 'hd', bay: BAY, drive: 0 } };
  bridge
    .reply('find', findReply({}))
    .reply(`${BAY}.image.kind`, 'hd')
    .reply(`${BAY}.image.encoding`, 'udif')
    .reply(`${BAY}.image.export`, true)
    .reply('files.udif_info', { bytes: 1024 })
    .reply('files.rm', true);
});

describe('saving a disk that is in a drive', () => {
  it('saves its export under its own name, and any other file as stored', async () => {
    const r = await saveFiles([HD, '/opfs/images/hd/hd1.img']);
    expect(r).toMatchObject({ failures: [], live: ['My Disk.dmg'] });
    expect(exports()).toHaveLength(1);
    expect(exports()[0].startsWith(`${SCRATCH_DIR}/`)).toBe(true);
    expect(reads).toContain(exports()[0]);
    expect(reads).not.toContain(HD);
    expect(saved.map((s) => s.name)).toEqual(['My Disk.dmg', 'hd1.img']);
  });

  it('fails with the reason, never giving the stored file instead', async () => {
    bridge.reply(`${BAY}.image.export`, { error: 'the disk is full' });
    const r = await saveFiles([HD]);
    expect(r).toMatchObject({ failures: ['My Disk.dmg'], firstError: 'the disk is full' });
    expect(saved).toEqual([]);
  });

  it('exports the raw image from the disk as it is now, and tidies up', async () => {
    expect(await saveRawImage(HD)).toMatchObject({ ok: true, live: true });
    const [scratch] = exports();
    expect(scratch).toMatch(/\.dmg$/);
    expect(new Set(rawReads)).toEqual(new Set([scratch]));
    expect(saved.map((s) => s.name)).toEqual(['My Disk.img']);
    expect(bridge.calls.some((c) => c.path === 'files.rm' && c.args![0] === scratch)).toBe(true);
  });

  it('reads the stored file of one that is in no drive, or a CD', async () => {
    images.mounted = { [HD]: { kind: 'cd', bay: BAY, drive: 3 } };
    expect((await saveRawImage(HD)).live).toBeUndefined();
    expect(new Set(rawReads)).toEqual(new Set([HD]));
    expect(exports()).toEqual([]);
  });
});

describe('the name a disk is saved under', () => {
  it.each([
    ['HD.dmg', 'hd', 'udif', 'HD.dmg'],
    ['HD.hda', 'hd', 'raw', 'HD.hda'],
    ['HD', 'hd', 'raw', 'HD.dmg'],
    ['SDK.img.bin', 'hd', 'bin+ndif', 'SDK.img'],
    ['Tools.dsk', 'floppy', 'raw', 'Tools.dsk'],
    ['Tools.dsk', 'floppy', 'dc42', 'Tools.dc42'], // keeps its tags
    ['Tools.image', 'floppy', 'dc42', 'Tools.image'],
    ['Game.moof', 'floppy', 'moof+dc42', 'Game.moof'],
    ['Office.dc42', 'profile', 'dc42', 'Office.img'],
  ])('%s (%s, %s): %s', (name, kind, encoding, want) => {
    expect(liveFileName(name, { kind, encoding })).toBe(want);
  });
});
