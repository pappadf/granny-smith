// The Logs table's filters, shared with the exports (which save what the
// table shows) and kept across tab switches.

import type { Row, SiteInfo, SourceInfo, StoreMeta } from '@/logstore/types';

interface LogFilterState {
  cls: string; // '' all
  source: string; // an object path; '' all
  event: string; // '' all
  maxLevel: number | null;
  text: string;
  paused: boolean;
}

export const logFilter: LogFilterState = $state({
  cls: '',
  source: '',
  event: '',
  maxLevel: null,
  text: '',
  paused: false,
});

// A table row: the record and what it was resolved to
export interface TableRow {
  row: Row;
  site: SiteInfo | undefined;
  source: SourceInfo | undefined;
  text: string;
}

// The streams the class, source and event filters let through
export function filteredStreams(meta: StoreMeta): number[] {
  // A lookup built and dropped within the call, not reactive state
  // eslint-disable-next-line svelte/prefer-svelte-reactivity
  const sites = new Map(meta.sites.map((s) => [s.id, s]));
  // eslint-disable-next-line svelte/prefer-svelte-reactivity
  const sources = new Map(meta.sources.map((s) => [s.id, s]));
  const out: number[] = [];
  for (const st of meta.streams) {
    const site = sites.get(st.site);
    const src = sources.get(st.source);
    if (!site) continue;
    if (logFilter.cls && (src?.cls || site.cls) !== logFilter.cls && site.cls !== logFilter.cls)
      continue;
    if (logFilter.source && (src?.path ?? '') !== logFilter.source) continue;
    if (logFilter.event && site.event !== logFilter.event) continue;
    out.push(st.id);
  }
  return out;
}

// Clears every filter
export function resetLogFilter(): void {
  logFilter.cls = '';
  logFilter.source = '';
  logFilter.event = '';
  logFilter.maxLevel = null;
  logFilter.text = '';
  logFilter.paused = false;
}
