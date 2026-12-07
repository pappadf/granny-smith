// The Logs panel's global actions in the panel's tab strip: the scope
// control (Live and what it follows, or the held window with a way back),
// Export and ⋯; and the same actions in the header's folded ⋯ menu.
import { describe, it, expect, beforeEach } from 'vitest';
import { render, waitFor } from '@testing-library/svelte';
import LogsHeaderActions from '@/components/panel-views/logs/LogsHeaderActions.svelte';
import {
  formatWindow,
  logsActionItems,
  scopeItems,
} from '@/components/panel-views/logs/logPanel.svelte';
import { logViews, setLiveScope, followLive } from '@/state/logViews.svelte';

beforeEach(() => followLive());

describe('LogsHeaderActions', () => {
  it('says Live and what it follows', async () => {
    const { getByRole } = render(LogsHeaderActions);
    const scope = getByRole('button', { name: 'Live, last 2 s' });
    expect(scope.textContent).toContain('Live · last 2 s');
    setLiveScope(null);
    await waitFor(() => expect(getByRole('button', { name: 'Live, everything' })).toBeTruthy());
  });

  it('shows a held window in seconds, with a way back to Live', async () => {
    const { getByRole, container } = render(LogsHeaderActions);
    logViews.window = { t0: 215.04e9, t1: 241.1e9 };
    logViews.live = false;
    await waitFor(() => expect(container.textContent).toContain('215.04 – 241.10 s (26.1 s)'));
    getByRole('button', { name: 'Back to live' }).click();
    await waitFor(() => expect(logViews.window).toBeNull());
  });

  it('offers Export and More', () => {
    const { getByRole } = render(LogsHeaderActions);
    expect(getByRole('button', { name: 'Export' })).toBeTruthy();
    expect(getByRole('button', { name: 'More log actions' })).toBeTruthy();
  });
});

describe('the scope and the folded menu', () => {
  it('formats a window to about three figures of its length', () => {
    expect(formatWindow(1e9, 1.0025e9)).toBe('1.000000 – 1.002500 s (0.00250 s)');
  });

  it('lists the live presets, the current one checked, and Back to live when held', () => {
    const items = scopeItems();
    const on = items.filter((i) => 'checked' in i && i.checked).map((i) => 'label' in i && i.label);
    expect(on).toEqual(['Last 2 s']);
    expect(items.some((i) => 'label' in i && i.label === 'Back to live')).toBe(false);
    logViews.window = { t0: 0, t1: 1e9 };
    expect(scopeItems().some((i) => 'label' in i && i.label === 'Back to live')).toBe(true);
  });

  it('holds every action for the panel header’s ⋯', () => {
    const labels = logsActionItems().flatMap((i) => ('label' in i ? [i.label] : []));
    expect(labels).toEqual(
      expect.arrayContaining(['Live: last 2 s', 'Export CSV', 'Storage…', 'Clear records…']),
    );
  });
});
