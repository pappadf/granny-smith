// E4-05, E4-08, E4-10 #7 / #9: a listing that fails says why once, in place;
// a Mac file kept in OPFS warns about its resource fork and can be saved as
// MacBinary; Delete, F2 and ← work in the tree; the scratch area is hidden.
import { render, waitFor, fireEvent } from '@testing-library/svelte';
import { describe, it, expect, beforeEach, vi } from 'vitest';

const { gsEvalMock } = vi.hoisted(() => ({ gsEvalMock: vi.fn() }));

vi.mock('@/bus/emulator', () => ({
  gsEval: (path: string, args?: unknown[]) => gsEvalMock(path, args),
  gsErrorText: (res: unknown) =>
    res && typeof res === 'object' && 'error' in res ? String(res.error) : String(res),
  isModuleReady: () => true,
  getModule: () => null,
}));

import FilesystemView from '@/components/panel-views/filesystem/FilesystemView.svelte';
import { setOpfsBackend } from '@/bus/opfs';
import { MockOpfs } from '../helpers/mockOpfs';
import type { OpfsEntry } from '@/bus/types';
import { filesystem, setFsExpanded, clearFsSelection } from '@/state/filesystem.svelte';
import { labels, rowFor } from '../helpers/fsTree';
import { toasts, _resetForTests as resetToasts } from '@/state/toasts.svelte';

// An AppleDouble sidecar holding a 100-byte resource fork.
function sidecar(): Uint8Array {
  const out = new Uint8Array(26 + 12 + 100);
  const v = new DataView(out.buffer);
  v.setUint32(0, 0x00051607);
  v.setUint32(4, 0x00020000);
  v.setUint16(24, 1);
  v.setUint32(26, 2);
  v.setUint32(30, 38);
  v.setUint32(34, 100);
  return out;
}

class StorageOpfs extends MockOpfs {
  async list(dir: string): Promise<OpfsEntry[]> {
    if (dir === '/opfs')
      return [
        { name: 'upload', path: '/opfs/upload', kind: 'directory' },
        { name: 'busy.img', path: '/opfs/busy.img', kind: 'file' },
        { name: 'Finder', path: '/opfs/Finder', kind: 'file', size: 0 },
        { name: '._Finder', path: '/opfs/._Finder', kind: 'file', size: 138 },
      ];
    if (dir === '/opfs/upload')
      return [
        { name: '.scratch', path: '/opfs/upload/.scratch', kind: 'directory' },
        { name: 'disk.dsk', path: '/opfs/upload/disk.dsk', kind: 'file' },
      ];
    return [];
  }
  async readFile(path: string): Promise<Blob> {
    const bytes = path.endsWith('._Finder') ? sidecar() : new Uint8Array(0);
    const blob = new Blob([bytes as BlobPart]);
    (blob as unknown as { arrayBuffer: () => Promise<ArrayBuffer> }).arrayBuffer = async () =>
      bytes.buffer as ArrayBuffer;
    return blob;
  }
}

let listCalls = 0;
beforeEach(() => {
  setOpfsBackend(new StorageOpfs());
  filesystem.expanded = { '/opfs': true };
  clearFsSelection();
  resetToasts();
  listCalls = 0;
  (URL as unknown as { createObjectURL: unknown }).createObjectURL = () => 'blob:x';
  (URL as unknown as { revokeObjectURL: unknown }).revokeObjectURL = () => {};
  vi.spyOn(HTMLAnchorElement.prototype, 'click').mockImplementation(() => {});
  gsEvalMock.mockReset();
  gsEvalMock.mockImplementation(async (path: string, args?: unknown[]) => {
    const dir = (args?.[0] as string) ?? '';
    if (path === 'machine.created') return false;
    if (path !== 'files.list') return null;
    if (dir === '/opfs')
      return [
        { name: 'busy.img', kind: 'file', size: 1024, expandable: true },
        { name: 'Finder', kind: 'file', size: 0 },
        { name: '._Finder', kind: 'file', size: 138 },
      ];
    if (dir === '/opfs/busy.img') {
      listCalls++;
      return {
        error: "files.list: cannot open directory '/opfs/busy.img': Device or resource busy",
      };
    }
    return [];
  });
});

const errorToasts = () =>
  [...toasts.active, ...toasts.queued].filter((t) => t.severity === 'error' || /list/i.test(t.msg));

describe('FilesystemView — storage state', () => {
  it('says once, in place, why an image in use cannot be listed', async () => {
    const { container } = render(FilesystemView);
    setFsExpanded('/opfs', true);
    await waitFor(() => expect(labels(container)).toContain('busy.img'));
    await fireEvent.click(rowFor(container, 'busy.img'));
    await waitFor(() =>
      expect(container.textContent).toContain(
        'In use by the running machine: eject or unmount it to look inside',
      ),
    );
    expect(container.textContent).not.toContain('(empty)');
    expect(errorToasts()).toEqual([]);
    expect(listCalls).toBe(1);
  });

  it('warns that an OPFS Mac file leaves its resource fork out, and offers MacBinary', async () => {
    const { container } = render(FilesystemView);
    setFsExpanded('/opfs', true);
    await waitFor(() => expect(labels(container)).toContain('Finder'));
    // The sidecar is one Mac file with its data file: not a row of its own.
    expect(labels(container)).not.toContain('._Finder');
    await fireEvent.contextMenu(rowFor(container, 'Finder'));
    await waitFor(() => expect(document.querySelector('.context-menu')).not.toBeNull());
    const items = Array.from(document.querySelectorAll('.context-menu .item'));
    expect(items.map((e) => e.textContent?.trim())).toContain('Save as MacBinary…');
    const save = items.find((e) => e.textContent?.trim() === 'Save to computer…') as HTMLElement;
    await fireEvent.click(save);
    await waitFor(() =>
      expect(
        toasts.active.some((t) => /data fork only: 'Finder' also has a resource fork/.test(t.msg)),
      ).toBe(true),
    );
  });

  it('hides the importer’s scratch area', async () => {
    const { container } = render(FilesystemView);
    setFsExpanded('/opfs', true);
    await waitFor(() => expect(labels(container)).toContain('upload'));
    await fireEvent.click(rowFor(container, 'upload'));
    await waitFor(() => expect(labels(container)).toContain('disk.dsk'));
    expect(labels(container)).not.toContain('.scratch');
  });

  it('Delete asks to delete the selection, F2 renames it, ← goes to the parent', async () => {
    const { container } = render(FilesystemView);
    setFsExpanded('/opfs', true);
    await waitFor(() => expect(labels(container)).toContain('upload'));
    const key = (k: string) =>
      fireEvent.keyDown(document.activeElement ?? document.body, { key: k });
    await fireEvent.click(rowFor(container, 'Finder'));
    rowFor(container, 'Finder').focus();
    await key('Delete');
    await waitFor(() => expect(document.body.textContent).toContain("Delete 'Finder'?"));
    await fireEvent.keyDown(document.activeElement ?? document.body, { key: 'Escape' });
    rowFor(container, 'Finder').focus();
    await key('F2');
    await waitFor(() => expect(document.querySelector('input')).not.toBeNull());
    expect((document.querySelector('input') as HTMLInputElement).value).toBe('Finder');
    await fireEvent.keyDown(document.querySelector('input') as HTMLInputElement, {
      key: 'Escape',
    });
    // ← on a closed folder: its parent.
    await fireEvent.click(rowFor(container, 'upload'));
    await fireEvent.click(rowFor(container, 'upload')); // closed again
    rowFor(container, 'upload').focus();
    await key('ArrowLeft');
    await waitFor(() =>
      expect(
        Array.from(container.querySelectorAll('.tree-row.selected .label')).map(
          (e) => e.textContent,
        ),
      ).toEqual(['/opfs']),
    );
  });
});
