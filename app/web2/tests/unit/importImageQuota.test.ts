// A write the browser refuses for room is said as that, with what to do about
// it, not as the I/O error on a scratch file that the core sees.
import { describe, it, expect } from 'vitest';
import { STORAGE_FULL_TEXT, storageReason } from '@/lib/storageFull';

describe('storageReason', () => {
  it('names a full storage from the ways a write reports it', () => {
    for (const core of [
      "write '/opfs/upload/.scratch/x/Big.img.dmg.part' failed: I/O error",
      "not enough storage to write '/opfs/upload/.scratch/x/Big.img.dmg.part'",
      "write to '/opfs/upload/a' at 262144 failed",
      "write '/opfs/upload/a' failed: No space left on device",
    ])
      expect(storageReason(core)).toBe(STORAGE_FULL_TEXT);
  });

  it('leaves any other reason as it is', () => {
    for (const core of ["cannot open 'a.img' as a disk image", "read of 'a' failed: I/O error"])
      expect(storageReason(core)).toBe(core);
  });
});
