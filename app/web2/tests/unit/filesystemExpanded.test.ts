// The Filesystem tree's open folders: closing a folder closes the folders
// inside it too, so reopening it does not bring them back open (#470 D).
import { describe, it, expect, beforeEach } from 'vitest';
import { filesystem, toggleFsExpanded } from '@/state/filesystem.svelte';
import { pathKey } from '@/lib/treePath';

const opfs = pathKey(['/opfs']);
const images = pathKey(['/opfs', '/opfs/images']);
const fd = pathKey(['/opfs', '/opfs/images', '/opfs/images/fd']);
const other = pathKey(['/opfs', '/opfs/images2']);

describe('toggleFsExpanded', () => {
  beforeEach(() => {
    filesystem.expanded = { [opfs]: true };
  });

  it('opens a closed folder', () => {
    toggleFsExpanded(images);
    expect(filesystem.expanded[images]).toBe(true);
  });

  it('closing a folder closes the folders inside it', () => {
    toggleFsExpanded(images);
    toggleFsExpanded(fd);
    toggleFsExpanded(images); // close the parent
    expect(filesystem.expanded[images]).toBeFalsy();
    expect(filesystem.expanded[fd]).toBeFalsy();
    toggleFsExpanded(images); // reopen it: the subfolder stays closed
    expect(filesystem.expanded[images]).toBe(true);
    expect(filesystem.expanded[fd]).toBeFalsy();
  });

  it('leaves siblings and ancestors open, even one whose name extends it', () => {
    toggleFsExpanded(images);
    toggleFsExpanded(other);
    toggleFsExpanded(images);
    expect(filesystem.expanded[opfs]).toBe(true);
    expect(filesystem.expanded[other]).toBe(true);
  });
});
