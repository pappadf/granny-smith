import { describe, it, expect, beforeEach } from 'vitest';
import { loadPersistedState } from '@/state/persist.svelte';
import { appearance } from '@/state/appearance.svelte';
import { layout } from '@/state/layout.svelte';
import { debug } from '@/state/debug.svelte';
import { logViews } from '@/state/logViews.svelte';
import { filesystem } from '@/state/filesystem.svelte';
import { images } from '@/state/images.svelte';
import { checkpoints } from '@/state/checkpoints.svelte';

const V1 = (data: unknown) => JSON.stringify({ v: 1, data });

beforeEach(() => {
  localStorage.clear();
});

describe('loadPersistedState — view-state keys', () => {
  it('restores Debug section expansion from gs-debug-sections', () => {
    localStorage.setItem('gs-debug-sections', V1({ registers: false, memory: true, mmu: true }));
    loadPersistedState();
    expect(debug.sections.registers).toBe(false);
    expect(debug.sections.memory).toBe(true);
    expect(debug.sections.mmu).toBe(true);
  });

  it('restores the model the Debug layout belongs to (S1018-83)', () => {
    localStorage.setItem('gs-debug-sections-model', V1('plus'));
    loadPersistedState();
    expect(debug.sectionsModel).toBe('plus');
  });

  it('restores Memory addr + mode', () => {
    localStorage.setItem('gs-debug-memory', V1({ address: 0x00abcd00, mode: 'physical' }));
    loadPersistedState();
    expect(debug.memoryAddress).toBe(0x00abcd00);
    expect(debug.memoryMode).toBe('physical');
  });

  it('restores MMU subtab + supervisor', () => {
    localStorage.setItem('gs-debug-mmu', V1({ subtab: 'descriptors', supervisor: true }));
    loadPersistedState();
    expect(debug.mmuSubtab).toBe('descriptors');
    expect(debug.mmuSupervisor).toBe(true);
  });

  it('restores the Logs panel view', () => {
    localStorage.setItem('gs-logs-view', V1('timeline'));
    loadPersistedState();
    expect(logViews.view).toBe('timeline');
  });

  it('restores filesystem.expanded, dropping pre-U+001F space-joined keys', () => {
    const newKey = '/opfs\x1f/opfs/My Folder'; // current format; spaces in names are fine
    localStorage.setItem(
      'gs-fs-expanded',
      V1({ '/opfs': true, '/opfs /opfs/images': true, [newKey]: true }),
    );
    loadPersistedState();
    expect(filesystem.expanded['/opfs']).toBe(true);
    expect(filesystem.expanded[newKey]).toBe(true);
    // Old separator was ' '; such keys can never match again — migration
    // drops them instead of re-persisting them forever.
    expect(filesystem.expanded['/opfs /opfs/images']).toBeUndefined();
  });

  it('restores images.collapsed', () => {
    localStorage.setItem('gs-images-collapsed', V1({ rom: true, vrom: false }));
    loadPersistedState();
    expect(images.collapsed.rom).toBe(true);
    expect(images.collapsed.vrom).toBe(false);
  });

  it('restores checkpoints sort', () => {
    localStorage.setItem('gs-checkpoints-sort', V1({ column: 'machine', dir: 'asc' }));
    loadPersistedState();
    expect(checkpoints.sortColumn).toBe('machine');
    expect(checkpoints.sortDir).toBe('asc');
  });

  it('tolerates malformed JSON without throwing', () => {
    localStorage.setItem('gs-debug-sections', '{this is not json');
    expect(() => loadPersistedState()).not.toThrow();
  });

  it('rejects wrong-version envelopes (gracefully falls back)', () => {
    localStorage.setItem('gs-debug-mmu', JSON.stringify({ v: 99, data: { subtab: 'state' } }));
    debug.mmuSubtab = 'translate';
    loadPersistedState();
    // Wrong-version envelope is ignored — the existing state stays.
    expect(debug.mmuSubtab).toBe('translate');
  });

  it('still restores the original keys (panelPos + panelSize)', () => {
    localStorage.setItem('gs-panel-pos', 'left');
    localStorage.setItem('gs-panel-size', JSON.stringify({ left: 320 }));
    loadPersistedState();
    expect(layout.panelPos).toBe('left');
    expect(layout.panelSize.left).toBe(320);
  });

  it('restores a known skin and drops an unknown one', () => {
    localStorage.setItem('gs-skin', 'workbench');
    loadPersistedState();
    expect(appearance.skin).toBe('workbench');
    localStorage.setItem('gs-skin', 'no-such-skin');
    loadPersistedState();
    expect(appearance.skin).toBe('midnight');
  });
});

describe('loadPersistedState — retired keys', () => {
  it('removes the Shut down "Don\'t ask again" preference (it always asks now)', () => {
    localStorage.setItem('gs-confirm-power-off', '1');
    loadPersistedState();
    expect(localStorage.getItem('gs-confirm-power-off')).toBeNull();
  });
});
