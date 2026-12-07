<script lang="ts">
  // The Logs table: the store's records, newest last, filtered by class,
  // source, event, level and text.  With one event chosen its fields are
  // the columns; otherwise each record shows as its rendered text.  Rows
  // are drawn only where the list is scrolled to (fixed height), so a
  // query of many thousands of records stays cheap to show.
  //
  // Live, it holds the newest LIMIT records and follows them; paused, or
  // when the Timeline has a window, it holds that window's.
  import { untrack } from 'svelte';
  import Hint from '@/components/ui/Hint.svelte';
  import Select from '@/components/ui/Select.svelte';
  import TextInput from '@/components/ui/TextInput.svelte';
  import { logStore, logQuery } from '@/state/logStore.svelte';
  import { logViews, selectRecord } from '@/state/logViews.svelte';
  import { logFilter, filteredStreams, type TableRow } from './logFilter.svelte';
  import { formatValue, renderText, formatTime } from '@/logstore/render';
  import { kindName, type Row, type SiteInfo, type SourceInfo } from '@/logstore/types';

  // The most records the table holds at once
  const LIMIT = 20000;
  const ROW_H = 18;

  const meta = $derived(logStore.meta);
  const siteById = $derived(new Map((meta?.sites ?? []).map((s) => [s.id, s])));
  const sourceById = $derived(new Map((meta?.sources ?? []).map((s) => [s.id, s])));

  // The choices of the pickers, from what the store holds
  const classes = $derived(
    [
      ...new Set(
        (meta?.sources ?? []).map((s) => s.cls).concat((meta?.sites ?? []).map((s) => s.cls)),
      ),
    ]
      .filter(Boolean)
      .sort(),
  );
  const sources = $derived(
    (meta?.sources ?? [])
      .filter((s) => s.path && (!logFilter.cls || s.cls === logFilter.cls))
      .map((s) => s.path)
      .sort(),
  );
  const events = $derived(
    [
      ...new Set(
        (meta?.sites ?? [])
          .filter((s) => s.event && (!logFilter.cls || s.cls === logFilter.cls))
          .map((s) => s.event),
      ),
    ].sort(),
  );
  const LEVELS = ['all', ...Array.from({ length: 10 }, (_, i) => String(i))];

  const streams = $derived(meta ? filteredStreams(meta) : []);

  // The site whose fields are the columns (one event chosen)
  const columnSite = $derived.by((): SiteInfo | null => {
    if (!meta || !logFilter.event) return null;
    const ss = meta.sites.filter(
      (s) => s.event === logFilter.event && (!logFilter.cls || s.cls === logFilter.cls),
    );
    return ss.length ? ss[0] : null;
  });

  let rows = $state<TableRow[]>([]);
  let truncated = $state(false);
  let querying = false;
  let again = false;

  // The filters as one value, so an effect reruns only when one changes (a
  // new store generation rebuilds the streams array, not its contents)
  const streamKey = $derived(streams.join(','));

  // Re-queries when the filters or the window change, paused or not: the
  // table always shows what they select, also when it first opens
  $effect(() => {
    void streamKey;
    void logFilter.text;
    void logFilter.maxLevel;
    void logViews.window;
    void logViews.live;
    void logFilter.paused;
    void refresh();
  });

  // Follows new records unless paused; one query at a time, the last
  // change winning
  $effect(() => {
    void meta?.generation;
    if (untrack(() => logFilter.paused)) return;
    void refresh();
  });

  async function refresh(): Promise<void> {
    if (querying) {
      again = true;
      return;
    }
    querying = true;
    try {
      do {
        again = false;
        if (!meta || streams.length === 0) {
          rows = [];
          truncated = false;
          continue;
        }
        const w = logViews.window;
        const got: Row[] = await logQuery.rows({
          streams,
          t0: w?.t0,
          t1: w?.t1,
          maxLevel: logFilter.maxLevel ?? undefined,
          text: logFilter.text || undefined,
          limit: LIMIT,
          anchor: w ? 'start' : 'end',
        });
        rows = got.map((r) => decorate(r));
        truncated = got.length >= LIMIT;
      } while (again);
    } finally {
      querying = false;
    }
  }

  // A row with its site, source and text resolved once
  function decorate(r: Row): TableRow {
    const st = meta!.streams[r.stream];
    const site = st ? siteById.get(st.site) : undefined;
    const source: SourceInfo | undefined = st ? sourceById.get(st.source) : undefined;
    return { row: r, site, source, text: site ? renderText(site, r.values) : '' };
  }

  // --- Scrolling: only the visible rows are drawn --------------------------

  let scrollEl = $state<HTMLDivElement | null>(null);
  let scrollTop = $state(0);
  let viewH = $state(400);
  let pinned = $state(true);
  const first = $derived(Math.max(0, Math.floor(scrollTop / ROW_H) - 10));
  const last = $derived(Math.min(rows.length, Math.ceil((scrollTop + viewH) / ROW_H) + 10));
  const visible = $derived(rows.slice(first, last));

  function onScroll(): void {
    if (!scrollEl) return;
    scrollTop = scrollEl.scrollTop;
    pinned = scrollEl.scrollTop + scrollEl.clientHeight >= scrollEl.scrollHeight - ROW_H;
  }

  // Following the newest: kept at the bottom while live and pinned
  $effect(() => {
    void rows.length;
    if (!scrollEl || !logViews.live || !pinned || logViews.window) return;
    queueMicrotask(() => {
      if (scrollEl) scrollEl.scrollTop = scrollEl.scrollHeight;
    });
  });

  $effect(() => {
    if (!scrollEl || typeof ResizeObserver === 'undefined') return;
    const el = scrollEl;
    const ro = new ResizeObserver(() => (viewH = el.clientHeight));
    ro.observe(el);
    return () => ro.disconnect();
  });

  function field(r: TableRow, i: number): string {
    const s = r.site;
    if (!s || !s.fields[i]) return '';
    return formatValue(s.fields[i], r.row.values[i]);
  }

  function pick(r: TableRow): void {
    selectRecord(r.row.seq, r.row.stream, r.row.span || null);
  }

  const selectedSeq = $derived(logViews.selection.seq);
</script>

<div class="log-table">
  <div class="filters" role="toolbar" aria-label="Log filters">
    <Select size="inline" bind:value={logFilter.cls} aria-label="Class">
      <option value="">all classes</option>
      {#each classes as c (c)}<option value={c}>{c}</option>{/each}
    </Select>
    <Select size="inline" bind:value={logFilter.source} aria-label="Source">
      <option value="">all sources</option>
      {#each sources as s (s)}<option value={s}>{s}</option>{/each}
    </Select>
    <Select size="inline" bind:value={logFilter.event} aria-label="Event">
      <option value="">all events</option>
      {#each events as e (e)}<option value={e}>{e}</option>{/each}
    </Select>
    <Select
      size="inline"
      value={logFilter.maxLevel === null ? 'all' : String(logFilter.maxLevel)}
      onchange={(e) => {
        const v = (e.currentTarget as HTMLSelectElement).value;
        logFilter.maxLevel = v === 'all' ? null : Number(v);
      }}
      aria-label="Show levels up to"
    >
      {#each LEVELS as l (l)}<option value={l}>
          {l === 'all' ? 'all levels' : `≤ ${l}`}
        </option>{/each}
    </Select>
    <TextInput
      size="sm"
      class="text-filter"
      placeholder="Filter text"
      aria-label="Filter by text"
      bind:value={logFilter.text}
    />
  </div>

  <div class="head" role="row">
    <span class="c-time">time (s)</span>
    <span class="c-src">source</span>
    <span class="c-lvl">lvl</span>
    {#if columnSite}
      {#each columnSite.fields as f (f.name)}<span class="c-field">{f.name}</span>{/each}
    {:else}
      <span class="c-event">event</span>
      <span class="c-text">message</span>
    {/if}
  </div>

  <div
    class="scroll"
    bind:this={scrollEl}
    onscroll={onScroll}
    role="table"
    aria-label="Log records"
  >
    {#if rows.length === 0}
      <Hint class="logs-empty" inset="view">
        {#if !meta || meta.records === 0}
          No records yet. Boot a machine and raise a class's or a role's level in
          <strong>Levels</strong>, or type <code>log.set(class="scsi_bus", level=3)</code> in the terminal.
        {:else}
          No records match the filters.
        {/if}
      </Hint>
    {:else}
      <div class="spacer" style="height: {rows.length * ROW_H}px">
        {#each visible as r, i (r.row.stream + ':' + r.row.seq)}
          <div
            class="row"
            role="row"
            tabindex="-1"
            data-band={r.row.level <= 1 ? 'high' : r.row.level <= 3 ? 'mid' : 'low'}
            class:selected={selectedSeq === r.row.seq}
            style="top: {(first + i) * ROW_H}px"
            onclick={() => pick(r)}
            onkeydown={(e) => e.key === 'Enter' && pick(r)}
            title={r.site
              ? `${r.site.cls} · ${kindName(r.site.kind)}${r.row.pc ? ` · pc 0x${r.row.pc.toString(16)}` : ''}`
              : ''}
          >
            <span class="c-time">{formatTime(r.row.time)}</span>
            <span class="c-src">{r.source?.path || r.source?.cls || r.site?.cls || ''}</span>
            <span class="c-lvl">{r.row.level}</span>
            {#if columnSite}
              {#each columnSite.fields as f, fi (f.name)}<span class="c-field">
                  {field(r, fi)}
                </span>{/each}
            {:else}
              <span class="c-event">{r.site?.event ?? ''}</span>
              <span class="c-text">{r.text}</span>
            {/if}
          </div>
        {/each}
      </div>
    {/if}
  </div>

  <Hint as="div" inset="statusline" class="logs-status">
    {rows.length}{truncated ? '+' : ''} shown · {meta?.records ?? 0} received · {(
      (meta?.rawBytes ?? 0) / 1048576
    ).toFixed(1)} MB held{logViews.window ? ' · timeline window' : ''}{logFilter.paused
      ? ' · paused'
      : ''}
  </Hint>
</div>

<style>
  .log-table {
    display: flex;
    flex-direction: column;
    height: 100%;
    min-height: 0;
  }
  .filters {
    display: flex;
    flex-wrap: wrap;
    align-items: center;
    gap: var(--gs-space-1-5);
    padding: var(--gs-space-1) var(--gs-space-2);
    border-bottom: var(--gs-border-width) solid var(--gs-border);
    font-size: var(--gs-font-size-xs);
  }
  .filters :global(.text-filter) {
    flex: 1 1 8em;
    min-width: 6em;
  }
  .head,
  .row {
    display: flex;
    gap: var(--gs-space-2);
    padding: 0 var(--gs-space-2);
    font-family: var(--gs-font-mono);
    font-size: var(--gs-font-size-xs);
    white-space: nowrap;
    line-height: 18px;
    height: 18px;
  }
  .head {
    color: var(--gs-text-muted);
    border-bottom: var(--gs-border-width) solid var(--gs-border);
  }
  .scroll {
    flex: 1 1 auto;
    min-height: 0;
    overflow: auto;
    background: var(--gs-surface-app);
  }
  .spacer {
    position: relative;
  }
  .row {
    position: absolute;
    left: 0;
    right: 0;
    cursor: default;
  }
  .row:hover {
    background: var(--gs-row-alt);
  }
  .row {
    color: var(--gs-log-low-fg);
  }
  .row[data-band='high'] {
    color: var(--gs-log-high-fg);
  }
  .row[data-band='mid'] {
    color: var(--gs-log-mid-fg);
  }
  .row.selected {
    background: var(--gs-row-selected);
    color: var(--gs-row-selected-fg);
  }
  .c-src,
  .c-lvl {
    color: var(--gs-log-meta-fg);
  }
  .c-time {
    flex: 0 0 7.5em;
    text-align: right;
  }
  .c-src {
    flex: 0 0 14em;
    overflow: hidden;
    text-overflow: ellipsis;
  }
  .c-lvl {
    flex: 0 0 2em;
    text-align: right;
  }
  .c-event {
    flex: 0 0 9em;
    overflow: hidden;
    text-overflow: ellipsis;
  }
  .c-text {
    flex: 1 1 auto;
    overflow: hidden;
    text-overflow: ellipsis;
  }
  .c-field {
    flex: 1 1 6em;
    overflow: hidden;
    text-overflow: ellipsis;
  }
</style>
