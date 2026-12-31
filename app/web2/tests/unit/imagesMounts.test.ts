import { beforeEach, describe, expect, it } from 'vitest';
import {
  clearMounts,
  isMounted,
  onFloppyDriveChange,
  onScsiMediaChange,
  setMounted,
} from '@/state/images.svelte';

const BUS = 'machine.scsi.bus';

describe('the mount mirror follows an eject by the Mac', () => {
  beforeEach(() => {
    clearMounts();
    setMounted('/a.iso', { kind: 'cd', bay: `${BUS}.device[3]`, drive: 3 });
    setMounted('/b.img', { kind: 'hd', bay: `${BUS}.device[0]`, drive: 0 });
    setMounted('/c.dsk', { kind: 'fd', bay: 'machine.floppy.drive[0]', drive: 0 });
  });

  it('forgets the disc of the drive it left, and nothing else', () => {
    onScsiMediaChange(BUS, 3, true);
    expect(isMounted('/a.iso')).toBe(true);
    onScsiMediaChange(BUS, 3, false);
    expect(isMounted('/a.iso')).toBe(false);
    expect(isMounted('/b.img')).toBe(true);
    expect(isMounted('/c.dsk')).toBe(true);
  });

  it('forgets a floppy the same way', () => {
    onFloppyDriveChange(0, false);
    expect(isMounted('/c.dsk')).toBe(false);
    expect(isMounted('/a.iso')).toBe(true);
  });
});
