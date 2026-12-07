// State shared by the Logs panel's views (Table, Timeline, Sequence,
// Pivot): which one shows, the Timeline's visible window (the Sequence view
// shows the records of the same window), the linked selection, and the
// loaded profile, whose rules every view reads.

import type { LoadedProfile, Profile } from '@/logstore/profile';
import type { StoreMeta } from '@/logstore/types';

export type LogViewName = 'table' | 'timeline' | 'sequence' | 'pivot';

export interface LogSelection {
  span: number | null; // a span (bar, arrow pair)
  seq: number | null; // a record, by arrival number
  stream: number | null;
}

interface LogViewsState {
  view: LogViewName;
  // The Timeline's visible window in guest ns; null follows the newest
  // records (live)
  window: { t0: number; t1: number } | null;
  live: boolean;
  // Live, the Timeline shows every record held (Fit) rather than the newest
  // stretch, still following new ones; a zoom or pan, or followLive, ends it
  liveFit: boolean;
  // Live, the stretch of newest guest time shown (ns)
  liveSpan: number;
  // Whether Live showed every record held (Fit) when a zoom or pan left
  // it: going back to Live returns to that, not to the zoomed width
  resumeFit: boolean;
  selection: LogSelection;
  loaded: LoadedProfile | null;
  settingsOpen: boolean; // the Levels drawer
  // What the showing view holds, for the panel's status line: a count and
  // what it counts ("records", "arrows", "bars"); null while unknown.  Each
  // view sets it as its query answers.  `total`, when given, is how many
  // there were before the view cut them ("400 of 546 arrows").
  inView: { count: number; what: string; truncated?: boolean; total?: number } | null;
}

export const logViews: LogViewsState = $state({
  view: 'table',
  window: null,
  live: true,
  liveFit: false,
  liveSpan: 10e9,
  resumeFit: false,
  selection: { span: null, seq: null, stream: null },
  loaded: null,
  settingsOpen: false,
  inView: null,
});

// The stretches Live can follow, for the scope control's menu (ns; null:
// every record held)
export const LIVE_SCOPES: readonly { label: string; span: number | null }[] = [
  { label: 'Last 1 s', span: 1e9 },
  { label: 'Last 2 s', span: 2e9 },
  { label: 'Last 10 s', span: 10e9 },
  { label: 'Last minute', span: 60e9 },
  { label: 'Everything', span: null },
];

// Follows the newest records over `span` of guest time, or every record
// held (null)
export function setLiveScope(span: number | null): void {
  logViews.window = null;
  logViews.live = true;
  logViews.resumeFit = false;
  logViews.liveFit = span === null;
  if (span !== null) logViews.liveSpan = span;
}

// Sets what the showing view holds (the status line); `total`, when the
// view drew only some, is how many there were
export function setInView(count: number, what: string, truncated = false, total?: number): void {
  logViews.inView =
    total === undefined ? { count, what, truncated } : { count, what, truncated, total };
}

// The narrowest window (ns)
export const MIN_SPAN = 1e3;

// The stretch of newest guest time Live shows (ns): every view and the
// exports cover it (shownWindow)
export const DEFAULT_LIVE_SPAN = 10e9;

// The window every view shows: the shared one, else (live) every record
// held under Fit, or the newest liveSpan of records -- the Timeline's, so
// the Sequence view covers the same stretch while live too
export function shownWindow(
  meta: Pick<StoreMeta, 'tmin' | 'tmax'> | null,
): { t0: number; t1: number } | null {
  if (logViews.window) return logViews.window;
  if (!meta || !Number.isFinite(meta.tmax)) return null;
  if (logViews.liveFit && meta.tmax - meta.tmin >= MIN_SPAN)
    return { t0: meta.tmin, t1: meta.tmax };
  let t1 = meta.tmax;
  let t0 = t1 - logViews.liveSpan;
  // The store holds less than the span: show what it holds, not empty
  // guest time after its newest record
  if (t0 < meta.tmin) {
    t0 = meta.tmin;
    t1 = Math.max(meta.tmax, t0 + MIN_SPAN);
  }
  return { t0, t1 };
}

// The bounds a query of the shown window takes: both ends of a held
// window; live, its start only (so records newer than the meta count too),
// or none under Fit (every record held)
export function scopeBounds(meta: Pick<StoreMeta, 'tmin' | 'tmax'> | null): {
  t0?: number;
  t1?: number;
} {
  if (logViews.window) return { t0: logViews.window.t0, t1: logViews.window.t1 };
  if (logViews.liveFit) return {};
  const w = shownWindow(meta);
  return w ? { t0: w.t0 } : {};
}

// The Sequence view's own settings, kept across view switches until
// another profile loads (profile: the name they were set under; undefined
// before the view first shows)
export interface SequenceSettings {
  profile: string | null | undefined;
  depth: number;
  mode: 'scaled' | 'compressed';
  expanded: ReadonlySet<number>;
}

export const sequenceSettings: SequenceSettings = $state({
  profile: undefined,
  depth: 0,
  mode: 'compressed',
  // eslint-disable-next-line svelte/prefer-svelte-reactivity -- replaced whole, never mutated
  expanded: new Set<number>(),
});

// The loaded profile's rules, or null
export function activeProfile(): Profile | null {
  return logViews.loaded?.profile ?? null;
}

// Selects a span (a bar, an arrow pair) and, when known, its begin record,
// so the Table (which highlights records) shows it too
export function selectSpan(
  span: number | null,
  stream: number | null = null,
  seq: number | null = null,
): void {
  logViews.selection = { span, seq: seq !== null && seq >= 0 ? seq : null, stream };
}

// Selects a record (and the span it belongs to, if any)
export function selectRecord(
  seq: number | null,
  stream: number | null = null,
  span: number | null = null,
): void {
  logViews.selection = { span, seq, stream };
}

// Sets the shared window (the Timeline's zoom or pan): no longer live; the
// live span stays as it was, for the way back to Live
export function setLogWindow(t0: number, t1: number): void {
  if (!logViews.window) logViews.resumeFit = logViews.liveFit;
  logViews.window = { t0, t1 };
  logViews.live = false;
  logViews.liveFit = false;
}

// Follows the newest records again: the default live span, or every
// record held when Fit was on before the zoom
export function followLive(): void {
  logViews.window = null;
  logViews.live = true;
  logViews.liveFit = logViews.resumeFit;
  logViews.liveSpan = DEFAULT_LIVE_SPAN;
  logViews.resumeFit = false;
}

// The record count the views last saw, to notice a Clear
let lastRecords = 0;

// Notes the store's meta: when it holds fewer records than before (the
// panel's Clear, a new run) while a window is held, goes back to Live, so
// the views follow the records to come instead of an emptied stretch
export function noteStoreMeta(meta: Pick<StoreMeta, 'records'> | null): void {
  const n = meta?.records ?? 0;
  if (n < lastRecords && logViews.window) followLive();
  lastRecords = n;
}

// Live, shows every record held while still following new ones
export function fitLive(): void {
  logViews.window = null;
  logViews.live = true;
  logViews.liveFit = true;
  logViews.resumeFit = false;
}
