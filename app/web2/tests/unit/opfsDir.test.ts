// The free name an MP4 export takes beside the ones already there.
import { describe, it, expect, afterEach, vi } from 'vitest';
import { freeOpfsPath } from '@/lib/opfsDir';

function withFiles(files: string[], folders: string[] = []): void {
  const dir = {
    getDirectoryHandle: async () => dir,
    getFileHandle: async (name: string) => {
      if (folders.includes(name)) throw new DOMException('', 'TypeMismatchError');
      if (!files.includes(name)) throw new DOMException('', 'NotFoundError');
      return {};
    },
  };
  vi.stubGlobal('navigator', { storage: { getDirectory: async () => dir } });
}

afterEach(() => vi.unstubAllGlobals());

describe('freeOpfsPath', () => {
  it('keeps a free name, and numbers one that is taken', async () => {
    withFiles([]);
    expect(await freeOpfsPath('/opfs/recordings/a-2.mp4')).toBe('/opfs/recordings/a-2.mp4');
    withFiles(['a-2.mp4']);
    expect(await freeOpfsPath('/opfs/recordings/a-2.mp4')).toBe('/opfs/recordings/a-2 (2).mp4');
    withFiles(['a.mp4', 'a (3).mp4'], ['a (2).mp4']);
    expect(await freeOpfsPath('/opfs/recordings/a.mp4')).toBe('/opfs/recordings/a (4).mp4');
  });
});
