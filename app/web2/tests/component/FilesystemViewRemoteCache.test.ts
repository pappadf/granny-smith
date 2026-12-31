import { render, waitFor, fireEvent } from '@testing-library/svelte';
import { describe, it, expect, beforeEach, vi } from 'vitest';

const h = vi.hoisted(() => ({ why: null as string | null, cleared: 0 }));
vi.mock('@/bus/remoteAfp', () => ({
  clearRemoteCache: async () => {
    h.cleared++;
    return h.why;
  },
}));

import FilesystemView from '@/components/panel-views/filesystem/FilesystemView.svelte';
import { setOpfsBackend } from '@/bus/opfs';
import { MockOpfs } from '../helpers/mockOpfs';
import { filesystem, clearFsSelection } from '@/state/filesystem.svelte';
import { toasts, _resetForTests } from '@/state/toasts.svelte';

let backend: MockOpfs;
beforeEach(async () => {
  backend = new MockOpfs();
  await backend.mkdirP('/opfs/afp-remote');
  await backend.mkdirP('/opfs/afp-remote/internet-archive');
  await backend.mkdirP('/opfs/recordings');
  setOpfsBackend(backend);
  filesystem.expanded = { '/opfs': true, '/opfs//opfs/afp-remote': true };
  clearFsSelection();
  _resetForTests();
  h.why = null;
  h.cleared = 0;
});

async function pressDelete(container: HTMLElement, label: string) {
  const row = await waitFor(() => {
    const r = Array.from(container.querySelectorAll<HTMLElement>('.tree-row')).find(
      (e) => e.querySelector('.label')?.textContent === label,
    );
    expect(r).toBeTruthy();
    return r!;
  });
  await fireEvent.contextMenu(row);
  const item = await waitFor(() => {
    const i = Array.from(document.querySelectorAll<HTMLElement>('.context-menu *')).find(
      (e) => e.children.length === 0 && e.textContent?.trim() === 'Delete',
    );
    expect(i).toBeTruthy();
    return i!;
  });
  await fireEvent.click(item);
}
const confirm = async (container: HTMLElement) => {
  const button = await waitFor(() => {
    const b = Array.from(container.querySelectorAll<HTMLElement>('.modal-actions button')).find(
      (e) => e.textContent?.trim() === 'Delete',
    );
    expect(b).toBeTruthy();
    return b!;
  });
  await fireEvent.click(button);
};
const notices = () => toasts.active.map((t) => t.msg);

describe("the Internet Archive server's cache", () => {
  it('is emptied by the core, not deleted under it', async () => {
    const { container } = render(FilesystemView);
    await pressDelete(container, 'afp-remote');
    await confirm(container);
    await waitFor(() => expect(notices()).toEqual(["Emptied 'afp-remote'"]));
    expect(h.cleared).toBe(1);
    expect((await backend.list('/opfs')).map((e) => e.name)).toContain('afp-remote');
  });

  it('says why it cannot be emptied', async () => {
    h.why = "the Mac has 'HyperCard Stacks' mounted; put it in the Trash first";
    const { container } = render(FilesystemView);
    await pressDelete(container, 'afp-remote');
    await confirm(container);
    await waitFor(() => expect(notices()[0]).toContain("'HyperCard Stacks' mounted"));
  });

  it('and the recordings folder stay when Delete is asked for', async () => {
    const { container } = render(FilesystemView);
    await pressDelete(container, 'recordings');
    await waitFor(() => expect(notices()[0]).toContain("Can't delete '/opfs/recordings'"));
  });
});
