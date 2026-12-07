<script lang="ts">
  // The Logs table: the store's records, newest last, filtered by class,
  // source, event, level and text.  With one event chosen its fields are
  // the columns; otherwise each record shows as its rendered text.  Rows
  // are drawn only where the list is scrolled to (fixed height), so a
  // query of many thousands of records stays cheap to show.
  //
  // Live, it holds the newest LIMIT records and follows them while it is
  // scrolled to the bottom; scrolled up, it holds still and offers to jump
  // to the newest.  When the Timeline has a window it holds that window's.
  // ↑/↓ (Home, End, Page Up/Down) move the selection.
  import { untrack } from 'svelte';
  import Hint from '@/components/ui/Hint.svelte';
  import Button from '@/components/ui/Button.svelte';
  import { logSettings, levelLabel } from '@/state/logSettings.svelte';
  import Select from '@/components/ui/Select.svelte';
  import TextInput from '@/components/ui/TextInput.svelte';
  import { logStore, logQuery } from '@/state/logStore.svelte';
  import { logViews, selectRecord } from '@/state/logViews.svelte';
  import {
    logFilter,
    filteredStreams,
    filterChoices,
    pruneLogFilter,
    followEpoch,
    rowFilter,
    formatCount,
    type TableRow,
  } from './logFilter.svelte';
  import { formatValue, renderText, formatTime } from '@/logstore/render';
  import { kindName, type Row, type SiteInfo, type SourceInfo } from '@/logstore/types';

  interface Props {
    // Opens the Storage dialog (the footer's "held" figure)
    onstorage?: () => void;
  }
  let { onstorage }: Props = $props();

  // The most records the table holds at once
  const LIMIT = 20000;
  const ROW_H = 18;

  const meta = $derived(logStore.meta);
  const siteById = $derived(new Map((meta?.sites ?? []).map((s) => [s.id, s])));
  const sourceById = $derived(new Map((meta?.sources ?? []).map((s) => [s.id, s])));

  // The choices of the pickers, from what the store holds; a record's class
  // is its site's (the event's)
  const choices = $derived(filterChoices(meta));
  const classes = $derived(choices.classes);
  const sources = $derived(choices.sources);
  const events = $derived(choices.events);

  // A new class drops a chosen source or event it does not offer, which
  // would otherwise filter on unseen (the picker showing it blank)
  let prevCls = logFilter.cls;
  $effect(() => {
    const cls = logFilter.cls;
    if (cls === prevCls) return;
    prevCls = cls;
    untrack(() => pruneLogFilter(meta));
  });
  // Another machine's records: the old filters go
  $effect(() => {
    void meta?.epoch;
    untrack(() => followEpoch(meta));
  });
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
  // Whether a query has answered since the filters or window last changed
  let answered = $state(false);
  let again = false;

  // The filters as one value, so an effect reruns only when one changes (a
  // new store generation rebuilds the streams array, not its contents)
  const streamKey = $derived(streams.join(','));

  // Re-queries when the filters or the window change: the table always
  // shows what they select, also when it first opens
  $effect(() => {
    void streamKey;
    void logFilter.text;
    void logFilter.maxLevel;
    void logViews.window;
    void logViews.live;
    // untracked: the query reads the store's meta, which must not make
    // every new record re-run this effect (the next one decides that)
    untrack(() => {
      answered = false;
      void refresh();
    });
  });

  // Follows new records while scrolled to the bottom; scrolled up, it holds
  // still and counts what arrived meanwhile.  One query at a time, the last
  // change winning
  let heldAt = $state<number | null>(null);
  $effect(() => {
    void meta?.generation;
    const following = untrack(() => (pinned && !holding) || !!logViews.window);
    if (!following) {
      if (heldAt === null) heldAt = untrack(() => meta?.records ?? 0);
      return;
    }
    heldAt = null;
    untrack(() => void refresh());
  });
  const newSince = $derived(heldAt === null ? 0 : Math.max(0, (meta?.records ?? 0) - heldAt));

  // Back to the bottom, and following again
  function jumpToNewest(): void {
    pinned = true;
    holding = false;
    heldAt = null;
    void refresh().then(() => {
      if (scrollEl) scrollEl.scrollTop = scrollEl.scrollHeight;
    });
  }

  // False once the table is gone: a query answered after a switch to another
  // view must not decorate rows for a destroyed component
  let alive = true;
  $effect(() => () => {
    alive = false;
  });

  // Queries the rows the filters and the window select (the last change wins)
  async function refresh(): Promise<void> {
    if (!alive) return;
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
          ...rowFilter(),
          limit: LIMIT,
          anchor: w ? 'start' : 'end',
        });
        if (!alive) return;
        rows = got.map((r) => decorate(r));
        truncated = got.length >= LIMIT;
      } while (again);
      answered = true;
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
  // A row chosen by key or click holds the table still while live, so the
  // selection stays in view (the jump button follows the newest again)
  let holding = $state(false);
  // The next scroll event is the selection's own (onKey), not the user's
  let keyScroll = false;
  const first = $derived(Math.max(0, Math.floor(scrollTop / ROW_H) - 10));
  const last = $derived(Math.min(rows.length, Math.ceil((scrollTop + viewH) / ROW_H) + 10));
  const visible = $derived(rows.slice(first, last));

  // Tracks the scroll position: at the bottom it follows the newest again,
  // and the header follows a sideways scroll
  function onScroll(): void {
    if (!scrollEl) return;
    scrollTop = scrollEl.scrollTop;
    if (headEl) headEl.scrollLeft = scrollEl.scrollLeft;
    const was = pinned;
    pinned = scrollEl.scrollTop + scrollEl.clientHeight >= scrollEl.scrollHeight - ROW_H;
    if (keyScroll) {
      keyScroll = false;
      return;
    }
    // Scrolled back down by hand: catch up
    if (pinned && !was && (heldAt !== null || holding)) jumpToNewest();
  }

  // Following the newest: kept at the bottom while live and pinned
  $effect(() => {
    void rows.length;
    if (!scrollEl || !logViews.live || !pinned || holding || logViews.window) return;
    queueMicrotask(() => {
      if (scrollEl) scrollEl.scrollTop = scrollEl.scrollHeight;
    });
  });

  // The list is as tall as a whole number of rows fits in its box, so no
  // row is cut at its top or bottom when scrolled to either end
  let boxEl = $state<HTMLDivElement | null>(null);
  let headEl = $state<HTMLDivElement | null>(null);
  $effect(() => {
    if (!scrollEl || !boxEl || typeof ResizeObserver === 'undefined') return;
    const el = scrollEl;
    const box = boxEl;
    const fit = () => {
      // A sideways scrollbar takes from the rows' height
      const chrome = el.offsetHeight - el.clientHeight;
      const n = Math.max(1, Math.floor((box.clientHeight - chrome) / ROW_H));
      el.style.height = `${n * ROW_H + chrome}px`;
      viewH = el.clientHeight;
    };
    const ro = new ResizeObserver(fit);
    ro.observe(box);
    ro.observe(el);
    return () => ro.disconnect();
  });

  // A row's i-th field as its column shows it
  function field(r: TableRow, i: number): string {
    const s = r.site;
    if (!s || !s.fields[i]) return '';
    return formatValue(s.fields[i], r.row.values[i]);
  }

  // Selects a row's record in every view
  function pick(r: TableRow): void {
    selectRecord(r.row.seq, r.row.stream, r.row.span || null);
  }

  const selectedSeq = $derived(logViews.selection.seq);

  // The columns the header and every row share: Time, Lvl and Event fixed,
  // Source and the Message (or the event's fields) taking the rest; and the
  // narrowest a row may be before the list scrolls sideways
  const grid = $derived.by(() => {
    const lead = '7.5em minmax(5em, 16em) 2.5em';
    const pad = 'var(--gs-space-2)';
    if (columnSite) {
      const n = Math.max(1, columnSite.fields.length);
      return {
        cols: `${lead} repeat(${n}, minmax(6em, 1fr))`,
        min: `calc(${15 + 6 * n}em + ${n + 4} * ${pad})`,
      };
    }
    return { cols: `${lead} 7em minmax(10em, 1fr)`, min: `calc(32em + 6 * ${pad})` };
  });

  // ↑/↓, Page Up/Down, Home and End move the selection, keeping it in view
  // (while live the table holds still on it: the newest go on collecting)
  function onKey(ev: KeyboardEvent): void {
    if (!rows.length || !scrollEl) return;
    const page = Math.max(1, Math.floor(viewH / ROW_H) - 1);
    const at = rows.findIndex((r) => r.row.seq === selectedSeq);
    const steps: Record<string, number> = {
      ArrowUp: -1,
      ArrowDown: 1,
      PageUp: -page,
      PageDown: page,
    };
    let to: number;
    if (ev.key in steps) to = at < 0 ? rows.length - 1 : at + steps[ev.key];
    else if (ev.key === 'Home') to = 0;
    else if (ev.key === 'End') to = rows.length - 1;
    else return;
    ev.preventDefault();
    to = Math.max(0, Math.min(rows.length - 1, to));
    hold();
    pick(rows[to]);
    const y = to * ROW_H;
    let top = scrollEl.scrollTop;
    if (y < top) top = y;
    else if (y + ROW_H > top + scrollEl.clientHeight) top = y + ROW_H - scrollEl.clientHeight;
    if (top !== scrollEl.scrollTop) {
      keyScroll = true;
      scrollEl.scrollTop = top;
    }
    // Drawn at once, not at the scroll event: the selected row is in view
    scrollTop = top;
  }

  // Holds the table still on a chosen row while live
  function hold(): void {
    if (!logViews.window) holding = true;
  }

  // Records the store holds now, over every stream: never fewer than the
  // table shows (the store's figures arrive after its query answers)
  const stored = $derived((meta?.streams ?? []).reduce((n, st) => n + st.stored, 0));
  const held = $derived(logViews.window ? stored : Math.max(stored, rows.length));

  // The classes of the running machine set above 0, for the waiting hint
  const raisedGates = $derived(
    logSettings.gates.filter((g) => g.present && g.level > 0 && g.from !== 'default'),
  );
</script>

<div class="log-table" style:--log-cols={grid.cols} style:--log-row-min={grid.min}>
  <div class="filters" role="toolbar" aria-label="Log filters">
    <Select size="inline" bind:value={logFilter.cls} aria-label="Class">
      <option value="">All classes</option>
      {#each classes as c (c)}<option value={c}>{c}</option>{/each}
    </Select>
    <Select size="inline" bind:value={logFilter.source} aria-label="Source">
      <option value="">All sources</option>
      {#each sources as s (s)}<option value={s}>{s}</option>{/each}
    </Select>
    <Select size="inline" bind:value={logFilter.event} aria-label="Event">
      <option value="">All events</option>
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
          {l === 'all' ? 'All levels' : `Up to ${levelLabel(Number(l))}`}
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

  <div class="head-box" bind:this={headEl}>
    <div class="head" role="row">
      <span class="c-time">Time (s)</span>
      <span class="c-src">Source</span>
      <span class="c-lvl" title="Level">Lvl</span>
      {#if columnSite}
        {#each columnSite.fields as f (f.name)}<span class="c-field">{f.name}</span>{/each}
      {:else}
        <span class="c-event">Event</span>
        <span class="c-text">Message</span>
      {/if}
    </div>
  </div>

  <div class="scroll-box" bind:this={boxEl}>
    <div
      class="scroll"
      bind:this={scrollEl}
      onscroll={onScroll}
      onkeydown={onKey}
      tabindex="0"
      role="grid"
      aria-label="Log records"
      aria-rowcount={rows.length}
    >
      {#if rows.length === 0}
        <Hint class="logs-empty" inset="view">
          {#if (!meta || meta.records === 0) && raisedGates.length}
            {raisedGates
              .slice(0, 3)
              .map((g) => `${g.classes[0] ?? g.gate} at level ${g.level}`)
              .join(', ')}{raisedGates.length > 3 ? ', …' : ''}: waiting for its first records.
          {:else if !meta || meta.records === 0}
            No records yet. Boot a machine and raise a part's level in <strong>Levels…</strong>, or
            type <code>log.set class=scsi_bus level=3</code> in the Terminal.
          {:else if !answered}
            Loading…
          {:else if logViews.window}
            No records match the filters in this stretch of time. Its records may have been dropped
            to stay within the store's budget; <strong>✕</strong> on the time range goes back to Live.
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
              aria-selected={selectedSeq === r.row.seq}
              aria-rowindex={first + i + 1}
              tabindex="-1"
              data-band={r.row.level === 0 ? 'error' : r.row.level === 1 ? 'warning' : 'normal'}
              class:selected={selectedSeq === r.row.seq}
              style="top: {(first + i) * ROW_H}px"
              onmousedown={(e) => e.preventDefault()}
              onclick={() => {
                hold();
                pick(r);
                // The list keeps the focus: a row is drawn only while in view
                scrollEl?.focus();
              }}
              onkeydown={(e) => e.key === 'Enter' && pick(r)}
              title={r.site
                ? `${r.site.cls} · ${kindName(r.site.kind)}${r.row.pc ? ` · pc 0x${r.row.pc.toString(16)}` : ''}`
                : ''}
            >
              <span class="c-time">{formatTime(r.row.time)}</span>
              <!-- cut at the start, so the distinguishing end (device[3]) shows -->
              <span class="c-src" title={r.source?.path || ''}>
                <bdi>{r.source?.path || r.site?.cls || ''}</bdi>
              </span>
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
  </div>

  {#if newSince > 0 || holding}
    <div class="jump">
      <Button size="sm" onclick={jumpToNewest}>
        <span aria-hidden="true">↓</span>
        {newSince > 0 ? `${formatCount(newSince)} new · ` : ''}Jump to newest
      </Button>
    </div>
  {/if}

  <Hint as="div" inset="statusline" class="logs-status">
    {formatCount(rows.length)}{truncated ? '+' : ''} shown{logViews.window ? ' in the window' : ''}
    of {formatCount(held)} held ·
    <button type="button" class="link" onclick={() => onstorage?.()} title="Storage…">
      {((meta?.rawBytes ?? 0) / 1048576).toFixed(1)} MB
    </button>
    {#if heldAt !== null || holding}· holding still{holding
        ? ' on the selected row'
        : ' while scrolled up'}{/if}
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
  /* The header and every row share one grid (--log-cols), so the columns
     line up in a narrow panel too; both are at least --log-row-min wide,
     scrolling sideways together below that */
  .head,
  .row {
    display: grid;
    grid-template-columns: var(--log-cols);
    column-gap: var(--gs-space-2);
    align-items: center;
    padding: 0 var(--gs-space-2);
    min-width: var(--log-row-min);
    font-family: var(--gs-font-mono);
    font-size: var(--gs-font-size-xs);
    white-space: nowrap;
    line-height: 18px;
  }
  .row {
    height: 18px;
  }
  .head > span,
  .row > span {
    min-width: 0;
    overflow: hidden;
    text-overflow: ellipsis;
  }
  .head-box {
    flex: 0 0 auto;
    overflow: hidden;
    scrollbar-gutter: stable;
    color: var(--gs-text-muted);
    border-bottom: var(--gs-border-width) solid var(--gs-border);
  }
  .scroll-box {
    flex: 1 1 auto;
    min-height: 0;
    background: var(--gs-surface-app);
  }
  .scroll {
    height: 100%;
    overflow: auto;
    scrollbar-gutter: stable;
    font-family: var(--gs-font-mono);
    font-size: var(--gs-font-size-xs);
  }
  .spacer {
    position: relative;
    min-width: var(--log-row-min);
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
    color: var(--gs-log-fg);
  }
  .c-src,
  .c-lvl {
    color: var(--gs-log-meta-fg);
  }
  .row[data-band='error'] .c-lvl,
  .row[data-band='error'] .c-text {
    color: var(--gs-log-high-fg);
  }
  .row[data-band='warning'] .c-lvl {
    color: var(--gs-log-mid-fg);
  }
  .row.selected,
  .row.selected .c-src,
  .row.selected .c-lvl,
  .row.selected .c-text {
    background: var(--gs-row-selected);
    color: var(--gs-row-selected-fg);
  }
  .scroll:focus-visible {
    outline: var(--gs-focus-width) solid var(--gs-focus-ring);
    outline-offset: -2px;
  }
  .log-table {
    position: relative;
  }
  .jump :global(button) {
    background: var(--gs-modal-bg);
  }
  .jump {
    position: absolute;
    left: 50%;
    bottom: calc(var(--gs-space-6) + var(--gs-space-2));
    transform: translateX(-50%);
    z-index: 1;
    box-shadow: var(--gs-shadow-modal);
    border-radius: var(--gs-radius-pill);
  }
  .link {
    background: none;
    border: none;
    padding: 0;
    color: inherit;
    font: inherit;
    text-decoration: underline;
    cursor: pointer;
  }
  .c-time,
  .c-lvl {
    text-align: right;
  }
  .row .c-src {
    direction: rtl;
    text-align: left;
  }
</style>
