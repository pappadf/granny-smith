// The Logs views' shared window: back to Live restores the live span (or
// Fit) rather than the last zoom's width, and a Clear while a window is
// held goes back to Live.

import { beforeEach, describe, expect, it } from 'vitest';
import {
  DEFAULT_LIVE_SPAN,
  fitLive,
  followLive,
  logViews,
  noteStoreMeta,
  scopeBounds,
  setLiveScope,
  setLogWindow,
  shownWindow,
} from '@/state/logViews.svelte';

beforeEach(() => {
  followLive();
  noteStoreMeta({ records: 0 });
});

describe('log views window', () => {
  it('goes back to the default live span after a zoom', () => {
    setLogWindow(10e9, 10.008e9); // an 8 ms zoom
    expect(logViews.live).toBe(false);
    followLive();
    expect(logViews.window).toBeNull();
    expect(logViews.liveSpan).toBe(DEFAULT_LIVE_SPAN);
    const w = shownWindow({ tmin: 0, tmax: 20e9 })!;
    expect(w.t1 - w.t0).toBe(DEFAULT_LIVE_SPAN);
  });

  it('shows what the store holds when it holds less than the live span', () => {
    followLive();
    // 2 s of records under a 10 s span: no empty guest time after the newest
    expect(shownWindow({ tmin: 0, tmax: 2e9 })).toEqual({ t0: 0, t1: 2e9 });
  });

  it('goes back to Fit when Fit was on before the zoom', () => {
    fitLive();
    setLogWindow(1e9, 2e9);
    setLogWindow(1.5e9, 1.6e9); // a second zoom keeps what Live was
    followLive();
    expect(logViews.liveFit).toBe(true);
    expect(shownWindow({ tmin: 0, tmax: 20e9 })).toEqual({ t0: 0, t1: 20e9 });
    // ... and once back, a later zoom from plain Live returns to plain Live
    followLive();
    setLogWindow(1e9, 2e9);
    followLive();
    expect(logViews.liveFit).toBe(false);
  });

  it('goes back to Live when the store is cleared under a held window', () => {
    noteStoreMeta({ records: 5000 });
    setLogWindow(1e9, 2e9);
    noteStoreMeta({ records: 6000 }); // more records: the window stays
    expect(logViews.window).not.toBeNull();
    noteStoreMeta({ records: 0 }); // Clear
    expect(logViews.window).toBeNull();
    expect(logViews.live).toBe(true);
  });

  it('gives queries the bounds of the time shown: live from its start, held both ends', () => {
    const meta = { tmin: 0, tmax: 30e9 };
    expect(scopeBounds(meta)).toEqual({ t0: 30e9 - DEFAULT_LIVE_SPAN });
    setLiveScope(null);
    expect(scopeBounds(meta)).toEqual({});
    setLogWindow(1e9, 2e9);
    expect(scopeBounds(meta)).toEqual({ t0: 1e9, t1: 2e9 });
  });
});
