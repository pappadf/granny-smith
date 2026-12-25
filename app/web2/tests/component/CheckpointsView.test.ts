import { render, waitFor, fireEvent } from '@testing-library/svelte';
import { describe, it, expect, beforeEach } from 'vitest';
import CheckpointsView from '@/components/panel-views/checkpoints/CheckpointsView.svelte';
import { setOpfsBackend } from '@/bus/opfs';
import { MockOpfs } from '../helpers/mockOpfs';
import { checkpoints } from '@/state/checkpoints.svelte';
import type { CheckpointEntry } from '@/bus/types';

class CheckpointStubOpfs extends MockOpfs {
  fixtures: CheckpointEntry[] = [];
  async scanCheckpoints(): Promise<CheckpointEntry[]> {
    return this.fixtures;
  }
}

beforeEach(() => {
  checkpoints.selectedDir = null;
  checkpoints.sortColumn = 'date';
  checkpoints.sortDir = 'desc';
});

describe('CheckpointsView', () => {
  it('renders the empty hint when no checkpoints exist', async () => {
    setOpfsBackend(new MockOpfs());
    const { container } = render(CheckpointsView);
    await waitFor(() => {
      expect(container.querySelector('.empty')?.textContent ?? '').toMatch(/No checkpoints yet/i);
    });
  });

  it('a new background checkpoint re-scans the list', async () => {
    const stub = new CheckpointStubOpfs();
    setOpfsBackend(stub);
    const { container } = render(CheckpointsView);
    await waitFor(() => expect(container.querySelector('.empty')).not.toBeNull());
    stub.fixtures = [
      {
        path: '/opfs/checkpoints/aaaa-20260101T000000Z',
        dirName: 'aaaa-20260101T000000Z',
        id: 'aaaa000000000000',
        created: '20260101T000000Z',
        label: 'Autosave',
        model: 'plus',
        ramBytes: 4194304,
        sizeBytes: 1024,
        saved: false,
      },
    ];
    const { machine } = await import('@/state/machine.svelte');
    machine.checkpoint = { at: Date.now(), ms: 5 };
    try {
      await waitFor(() => expect(container.querySelectorAll('.tr').length).toBe(1));
    } finally {
      machine.checkpoint = null;
    }
  });

  it('a shut down (its autosave deleted) re-scans the list', async () => {
    const autosave: CheckpointEntry = {
      path: '/opfs/checkpoints/aaaa-20260101T000000Z',
      dirName: 'aaaa-20260101T000000Z',
      id: 'aaaa000000000000',
      created: '20260101T000000Z',
      label: 'Autosave',
      model: 'plus',
      ramBytes: 4194304,
      sizeBytes: 1024,
      saved: false,
    };
    const stub = new CheckpointStubOpfs();
    stub.fixtures = [autosave];
    setOpfsBackend(stub);
    const { machine } = await import('@/state/machine.svelte');
    machine.status = 'running';
    try {
      const { container } = render(CheckpointsView);
      await waitFor(() => expect(container.querySelectorAll('.tr').length).toBe(1));
      stub.fixtures = [];
      machine.status = 'no-machine';
      await waitFor(() => expect(container.querySelector('.empty')).not.toBeNull());
    } finally {
      machine.status = 'no-machine';
    }
  });

  it('renders one row per checkpoint with name/machine/date/size cells', async () => {
    const stub = new CheckpointStubOpfs();
    stub.fixtures = [
      {
        path: '/opfs/checkpoints/aaaa-20260101T000000Z',
        dirName: 'aaaa-20260101T000000Z',
        id: 'aaaa000000000000',
        created: '20260101T000000Z',
        label: 'Before format',
        model: 'plus',
        ramBytes: 4194304,
        sizeBytes: 4 * 1024 * 1024,
        saved: false,
      },
      {
        path: '/opfs/checkpoints/bbbb-20260201T000000Z',
        dirName: 'bbbb-20260201T000000Z',
        id: 'bbbb000000000000',
        created: '20260201T000000Z',
        label: 'After install',
        model: 'se30',
        ramBytes: 8388608,
        sizeBytes: 8 * 1024 * 1024,
        saved: false,
      },
    ];
    setOpfsBackend(stub);
    const { container } = render(CheckpointsView);
    await waitFor(() => {
      expect(container.querySelectorAll('.tr').length).toBe(2);
    });
    const allText = container.textContent ?? '';
    expect(allText).toContain('Before format');
    expect(allText).toContain('After install');
    expect(allText).toContain('plus · 4 MB');
    expect(allText).toContain('se30 · 8 MB');
  });

  it('right-click on a row opens a context menu with Load + Delete', async () => {
    const stub = new CheckpointStubOpfs();
    stub.fixtures = [
      {
        path: '/opfs/checkpoints/aaaa-20260101T000000Z',
        dirName: 'aaaa-20260101T000000Z',
        id: 'aaaa000000000000',
        created: '20260101T000000Z',
        label: 'X',
        model: 'plus',
        ramBytes: 4194304,
        sizeBytes: 1,
        saved: false,
      },
    ];
    setOpfsBackend(stub);
    const { container } = render(CheckpointsView);
    await waitFor(() => {
      expect(container.querySelector('.tr')).not.toBeNull();
    });
    await fireEvent.contextMenu(container.querySelector('.tr') as HTMLElement);
    await waitFor(() => {
      expect(document.querySelector('.context-menu')).not.toBeNull();
    });
    const items = Array.from(document.querySelectorAll('.context-menu .item')).map((e) =>
      e.textContent?.trim(),
    );
    expect(items).toContain('Load');
    expect(items).toContain('Delete');
    document.dispatchEvent(new KeyboardEvent('keydown', { key: 'Escape' }));
  });

  // E4-04: an autosave's date is its latest save, not its directory's stamp
  it('dates a row by its last save when it has one', async () => {
    const { checkpointCreatedToDate, formatLocalStamp } = await import('@/lib/checkpointMeta');
    const stub = new CheckpointStubOpfs();
    stub.fixtures = [
      {
        path: '/opfs/checkpoints/aaaa-20260101T000000Z',
        dirName: 'aaaa-20260101T000000Z',
        id: 'aaaa000000000000',
        created: '20260101T000000Z',
        label: 'Autosave',
        model: 'plus',
        ramBytes: 4194304,
        sizeBytes: 1,
        saved: false,
        savedAt: '20260102T120000Z',
      },
    ];
    setOpfsBackend(stub);
    const { container } = render(CheckpointsView);
    const want = formatLocalStamp(checkpointCreatedToDate('20260102T120000Z')!);
    await waitFor(() => expect(container.querySelector('.tr')?.textContent ?? '').toContain(want));
  });
});
