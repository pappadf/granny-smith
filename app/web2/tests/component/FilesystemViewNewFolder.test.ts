import { render, waitFor, fireEvent } from '@testing-library/svelte';
import { describe, it, expect, beforeEach, vi } from 'vitest';

// Decision 29: "New Folder" in the Filesystem tab's context menu -- on a
// folder and on the empty area -- makes an "untitled folder" (numbered when
// the name is taken) and opens it for rename at once.  The core's answers
// are mocked: "sub" already holds an "untitled folder".
const { gsEvalMock } = vi.hoisted(() => ({ gsEvalMock: vi.fn() }));
vi.mock('@/bus/emulator', async (importOriginal) => {
  const actual = await importOriginal<typeof import('@/bus/emulator')>();
  return { ...actual, gsEval: (p: string, a?: unknown[]) => gsEvalMock(p, a) };
});

import FilesystemView from '@/components/panel-views/filesystem/FilesystemView.svelte';
import { setOpfsBackend } from '@/bus/opfs';
import { MockOpfs } from '../helpers/mockOpfs';
import type { OpfsEntry } from '@/bus/types';
import { filesystem, clearFsSelection } from '@/state/filesystem.svelte';
import { pathKey } from '@/lib/treePath';

const made: string[] = [];

// /opfs holds one folder, "sub", and one file, "notes.txt".
class FixtureOpfs extends MockOpfs {
  async list(dir: string): Promise<OpfsEntry[]> {
    if (dir === '/opfs')
      return [
        { name: 'sub', path: '/opfs/sub', kind: 'directory' },
        { name: 'notes.txt', path: '/opfs/notes.txt', kind: 'file' },
      ];
    return [];
  }
}

beforeEach(() => {
  setOpfsBackend(new FixtureOpfs());
  filesystem.expanded = { '/opfs': true };
  filesystem.dragSourcePath = null;
  clearFsSelection();
  made.length = 0;
  gsEvalMock.mockReset();
  gsEvalMock.mockImplementation(async (p: string, a?: unknown[]) => {
    const path = a?.[0];
    if (p === 'files.path_exists')
      return path === '/opfs/sub/untitled folder' || made.includes(path as string);
    if (p === 'files.mkdir') {
      made.push(path as string);
      return true;
    }
    return null;
  });
});

// The context menu's item labelled `label`, once it is open.
async function menuItem(label: string): Promise<HTMLElement> {
  return waitFor(() => {
    const item = Array.from(document.querySelectorAll('.context-menu .item')).find(
      (e) => e.textContent?.trim() === label,
    );
    expect(item).toBeTruthy();
    return item as HTMLElement;
  });
}

// The rename dialog's input, once it is open.
async function renameInput(): Promise<HTMLInputElement> {
  return waitFor(() => {
    const input = document.getElementById('rename-input') as HTMLInputElement | null;
    expect(input).not.toBeNull();
    return input as HTMLInputElement;
  });
}

describe('FilesystemView New Folder', () => {
  it('makes an untitled folder in a folder, numbered when taken, and opens it for rename', async () => {
    const { container } = render(FilesystemView);
    const row = await waitFor(() => {
      const r = Array.from(container.querySelectorAll('.tree-row')).find(
        (e) => e.querySelector('.label')?.textContent === 'sub',
      );
      expect(r).toBeTruthy();
      return r as HTMLElement;
    });
    await fireEvent.contextMenu(row);
    await fireEvent.click(await menuItem('New Folder'));
    await waitFor(() => expect(made).toEqual(['/opfs/sub/untitled folder 2']));
    expect((await renameInput()).value).toBe('untitled folder 2');
    // The folder it went into is open.
    expect(filesystem.expanded[pathKey(['/opfs', '/opfs/sub'])]).toBe(true);
  });

  it('makes one in /opfs from the empty area', async () => {
    const { container } = render(FilesystemView);
    await waitFor(() => expect(container.querySelector('.tree-row')).not.toBeNull());
    await fireEvent.contextMenu(container.querySelector('.fs-view') as HTMLElement);
    await fireEvent.click(await menuItem('New Folder'));
    await waitFor(() => expect(made).toEqual(['/opfs/untitled folder']));
    expect((await renameInput()).value).toBe('untitled folder');
  });

  it('offers no New Folder on a file', async () => {
    const { container } = render(FilesystemView);
    const row = await waitFor(() => {
      const r = Array.from(container.querySelectorAll('.tree-row')).find(
        (e) => e.querySelector('.label')?.textContent === 'notes.txt',
      );
      expect(r).toBeTruthy();
      return r as HTMLElement;
    });
    await fireEvent.contextMenu(row);
    await menuItem('Rename');
    const labels = Array.from(document.querySelectorAll('.context-menu .item')).map((e) =>
      e.textContent?.trim(),
    );
    expect(labels).not.toContain('New Folder');
    document.dispatchEvent(new KeyboardEvent('keydown', { key: 'Escape' }));
  });
});
