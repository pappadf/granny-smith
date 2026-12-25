<script lang="ts">
  // The Logs table: the store's records, newest last, filtered by the
  // panel's filters (LogFilterBar: class, source, event, level and text).
  // With one event chosen its fields are the columns; otherwise each
  // record shows as its rendered text.  Rows are drawn only where the list is scrolled to (fixed height), so a
  // query of many thousands of records stays cheap to show.
  //
  // It covers the time every view shows (the scope: shownWindow).  Live, it
  // holds the newest LIMIT records of that stretch and follows them while
  // it is scrolled to the bottom; scrolled up, it holds still and offers to
  // jump to the newest.  With a window held it holds that window's.
  // ↑/↓ (Home, End, Page Up/Down) move the selection; Esc lets go of a
  // held table.  A grid for assistive technology: the header row inside
  // it (sticky), the selected row its active descendant.  A source path
  // too long for its column is cut at a dot ("…logpoints[0]"); a message
  // too long shows whole in its tooltip.
  import { untrack } from 'svelte';
  import Hint from '@/components/ui/Hint.svelte';
  import Button from '@/components/ui/Button.svelte';
  import { logStore, logQuery } from '@/state/logStore.svelte';
  import { logViews, scopeBounds, selectRecord, setInView } from '@/state/logViews.svelte';
  import {
    logFilter,
    filteredStreams,
    rowFilter,
    formatCount,
    type TableRow,
  } from './logFilter.svelte';
  import { logPanel } from './logPanel.svelte';
  import LogEmpty from './LogEmpty.svelte';
  import { formatValue, renderText, formatTime } from '@/logstore/render';
  import {
    isCategoryField,
    kindName,
    type Row,
    type SiteInfo,
    type SourceInfo,
  } from '@/logstore/types';

  // The most records the table holds at once
  const LIMIT = 20000;
  const ROW_H = 18;
  // The header row's height (px), sticky at the grid's top
  const HEAD_H = 22;
  // Room kept under the last row while the jump button shows (px)
  const JUMP_PAD = 34;
  // The ids of this table's rows (aria-activedescendant)
  const uid = `log-row-${Math.random().toString(36).slice(2, 8)}`;

  const meta = $derived(logStore.meta);
  const siteById = $derived(new Map((meta?.sites ?? []).map((s) => [s.id, s])));
  const sourceById = $derived(new Map((meta?.sources ?? []).map((s) => [s.id, s])));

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
  // Counts those changes: a query answers for the change it started after.
  // (The loop in refresh can go round for as long as records keep coming
  // in, so `answered` is set per round, not once the loop ends.)
  let changes = 0;

  // The filters as one value, so an effect reruns only when one changes (a
  // new store generation rebuilds the streams array, not its contents)
  const streamKey = $derived(streams.join(','));

  // Re-queries when the filters or the window change: the table always
  // shows what they select, also when it first opens
  $effect(() => {
    void streamKey;
    void logFilter.text;
    // A profile's display names change what the text filter matches
    void logViews.loaded;
    void logFilter.maxLevel;
    void logViews.window;
    void logViews.live;
    void logViews.liveFit;
    void logViews.liveSpan;
    // untracked: the query reads the store's meta, which must not make
    // every new record re-run this effect (the next one decides that)
    untrack(() => {
      answered = false;
      changes++;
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
      if (!scrollEl) return;
      scrollEl.scrollTop = scrollEl.scrollHeight;
      scrollTop = scrollEl.scrollTop;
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
        const asked = changes;
        if (!meta || streams.length === 0) {
          rows = [];
          truncated = false;
          if (asked === changes) answered = true;
          continue;
        }
        const got: Row[] = await logQuery.rows({
          streams,
          ...scopeBounds(meta),
          ...rowFilter(),
          limit: LIMIT,
          anchor: logViews.window ? 'start' : 'end',
        });
        if (!alive) return;
        rows = got.map((r) => decorate(r));
        truncated = got.length >= LIMIT;
        if (asked === changes) answered = true;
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
  // A row chosen by key or click holds the table still while live, so the
  // selection stays in view (the jump button follows the newest again)
  let holding = $state(false);
  // The next scroll event is the selection's own (onKey), not the user's
  let keyScroll = false;
  // The position the rows are drawn for, never past the list's end.  When
  // the list gets shorter (live, the oldest records leave the window; a
  // filter narrows it) the browser pulls the list's scroll position back,
  // but its scroll event comes a frame later: drawn for the old position
  // meanwhile, the table would show no row at all
  const drawTop = $derived(Math.min(scrollTop, Math.max(0, rows.length * ROW_H - viewH)));
  const first = $derived(Math.max(0, Math.floor(drawTop / ROW_H) - 10));
  const last = $derived(Math.min(rows.length, Math.ceil((drawTop + viewH) / ROW_H) + 10));
  const visible = $derived(rows.slice(first, last));

  // Tracks the scroll position: at the bottom it follows the newest again
  function onScroll(): void {
    if (!scrollEl) return;
    scrollTop = scrollEl.scrollTop;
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
      if (!scrollEl) return;
      scrollEl.scrollTop = scrollEl.scrollHeight;
      // Drawn at the bottom at once, not at the scroll event a frame later
      scrollTop = scrollEl.scrollTop;
    });
  });

  // The list is as tall as a whole number of rows fits in its box, so no
  // row is cut at its top or bottom when scrolled to either end
  let boxEl = $state<HTMLDivElement | null>(null);
  $effect(() => {
    if (!scrollEl || !boxEl || typeof ResizeObserver === 'undefined') return;
    const el = scrollEl;
    const box = boxEl;
    const fit = () => {
      // A sideways scrollbar takes from the rows' height
      const chrome = el.offsetHeight - el.clientHeight;
      const n = Math.max(1, Math.floor((box.clientHeight - chrome - HEAD_H) / ROW_H));
      el.style.height = `${HEAD_H + n * ROW_H + chrome}px`;
      // The rows' part of the view, under the sticky header
      viewH = el.clientHeight - HEAD_H;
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
    // Source no narrower than an object's last part ("…device[0]")
    const lead = '7.5em minmax(8em, 16em) 2.5em';
    const pad = 'var(--gs-space-2)';
    if (columnSite) {
      const n = Math.max(1, columnSite.fields.length);
      return {
        cols: `${lead} repeat(${n}, minmax(6em, 1fr))`,
        min: `calc(${18 + 6 * n}em + ${n + 4} * ${pad})`,
      };
    }
    return { cols: `${lead} 7em minmax(10em, 1fr)`, min: `calc(35em + 6 * ${pad})` };
  });

  // ↑/↓, Page Up/Down, Home and End move the selection, keeping it in view
  // (while live the table holds still on it: the newest go on collecting);
  // Esc lets go of a held table, following the newest again
  function onKey(ev: KeyboardEvent): void {
    if (ev.key === 'Escape' && (holding || heldAt !== null)) {
      ev.preventDefault();
      ev.stopPropagation();
      jumpToNewest();
      return;
    }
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
    // The rows' view, less what the jump button covers once it shows
    const room = viewH - JUMP_PAD;
    let top = scrollEl.scrollTop;
    if (y < top) top = y;
    else if (y + ROW_H > top + room) top = y + ROW_H - room;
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

  // The panel's status line: the rows shown, and why the table holds still
  $effect(() => {
    if (answered) setInView(rows.length, 'records', truncated);
  });
  $effect(() => {
    logPanel.note =
      heldAt !== null || holding
        ? `holding still ${holding ? 'on the selected row' : 'while scrolled up'}`
        : '';
  });
  $effect(() => () => {
    logPanel.note = '';
  });

  // The jump button shows: rows held still, or new ones waiting
  const jumpShown = $derived(newSince > 0 || holding);

  // A column's field holds numbers: right-aligned
  const numeric = $derived(columnSite ? columnSite.fields.map((f) => !isCategoryField(f)) : []);

  // --- The Source column: a long path cut at a dot -----------------------
  let srcHead = $state<HTMLElement | null>(null);
  let probe = $state<HTMLElement | null>(null);
  // Characters the Source column holds (the rows' font is monospace)
  let srcChars = $state(Infinity);
  $effect(() => {
    if (!srcHead || !probe || typeof ResizeObserver === 'undefined') return;
    const head = srcHead;
    const ch = probe;
    const measure = () => {
      const w = ch.getBoundingClientRect().width / 10;
      if (w > 0) srcChars = Math.max(4, Math.floor(head.getBoundingClientRect().width / w));
    };
    const ro = new ResizeObserver(measure);
    ro.observe(head);
    return () => ro.disconnect();
  });

  // A path in at most `n` characters: whole, else its last parts after a
  // "…", cut where a dot was ("…logpoints[0]")
  function shortPath(path: string, n: number): string {
    if (path.length <= n) return path;
    const parts = path.split('.');
    let out = parts[parts.length - 1];
    // Its last part alone: whole, the cell's own ellipsis cutting its end
    if (out.length + 1 > n) return '…' + out;
    for (let i = parts.length - 2; i >= 0; i--) {
      const next = `${parts[i]}.${out}`;
      if (next.length + 1 > n) break;
      out = next;
    }
    return '…' + out;
  }
</script>

<div
  class="log-table"
  style:--log-cols={grid.cols}
  style:--log-row-min={grid.min}
  style:--log-head-h="{HEAD_H}px"
  style:--log-row-h="{ROW_H}px"
>
  <div class="scroll-box" bind:this={boxEl}>
    <div
      class="scroll"
      bind:this={scrollEl}
      onscroll={onScroll}
      onkeydown={onKey}
      tabindex="0"
      role="grid"
      aria-label="Log records"
      aria-rowcount={rows.length + 1}
      aria-activedescendant={selectedSeq !== null && visible.some((r) => r.row.seq === selectedSeq)
        ? `${uid}-${selectedSeq}`
        : undefined}
    >
      <span class="probe" aria-hidden="true" bind:this={probe}>0000000000</span>
      <div class="head gs-table__head" role="row" aria-rowindex={1}>
        <span class="c-time gs-table__th" role="columnheader">Time (s)</span>
        <span class="c-src gs-table__th" role="columnheader" bind:this={srcHead}>Source</span>
        <span class="c-lvl gs-table__th" role="columnheader" title="Level">Lvl</span>
        {#if columnSite}
          {#each columnSite.fields as f, fi (f.name)}<span
              class="c-field gs-table__th"
              class:num={numeric[fi]}
              role="columnheader"
            >
              {f.name}
            </span>{/each}
        {:else}
          <span class="c-event gs-table__th" role="columnheader">Event</span>
          <span class="c-text gs-table__th" role="columnheader">Message</span>
        {/if}
      </div>
      {#if rows.length === 0}
        <div role="row" class="empty-row">
          <div role="gridcell">
            {#if meta && meta.records > 0 && !answered}
              <Hint class="logs-empty" inset="view">Loading…</Hint>
            {:else}
              <LogEmpty />
            {/if}
          </div>
        </div>
      {:else}
        <div
          class="spacer"
          role="rowgroup"
          style="height: {rows.length * ROW_H + (jumpShown ? JUMP_PAD : 0)}px"
        >
          {#each visible as r, i (r.row.stream + ':' + r.row.seq)}
            {@const path = r.source?.path || r.site?.cls || ''}
            <!-- The grid takes the keys and the focus (its active descendant
                 is the selected row); a row is clicked, not focused -->
            <!-- svelte-ignore a11y_interactive_supports_focus, a11y_click_events_have_key_events -->
            <div
              class="row"
              role="row"
              id="{uid}-{r.row.seq}"
              aria-selected={selectedSeq === r.row.seq}
              aria-rowindex={first + i + 2}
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
              title={r.site
                ? `${r.site.cls} · ${kindName(r.site.kind)}${r.row.pc ? ` · pc 0x${r.row.pc.toString(16)}` : ''}`
                : ''}
            >
              <span class="c-time" role="gridcell">{formatTime(r.row.time)}</span>
              <span class="c-src" role="gridcell" title={path}>{shortPath(path, srcChars)}</span>
              <span class="c-lvl" role="gridcell">{r.row.level}</span>
              {#if columnSite}
                {#each columnSite.fields as f, fi (f.name)}<span
                    class="c-field"
                    class:num={numeric[fi]}
                    role="gridcell"
                  >
                    {field(r, fi)}
                  </span>{/each}
              {:else}
                <span class="c-event" role="gridcell">{r.site?.event ?? ''}</span>
                <span class="c-text" role="gridcell" title={r.text}>{r.text}</span>
              {/if}
            </div>
          {/each}
        </div>
      {/if}
    </div>
  </div>

  {#if jumpShown}
    <div class="jump">
      <Button
        size="sm"
        icon="arrow-down"
        onclick={jumpToNewest}
        title="Follow the newest records (Esc)"
      >
        {newSince > 0 ? `${formatCount(newSince)} new · ` : ''}Jump to newest
      </Button>
    </div>
  {/if}
</div>

<style>
  .log-table {
    position: relative;
    display: flex;
    flex-direction: column;
    height: 100%;
    min-height: 0;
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
    white-space: nowrap;
  }
  .head > span,
  .row > span {
    min-width: 0;
    overflow: hidden;
    text-overflow: ellipsis;
  }
  /* The header: as the app's other tables draw theirs, a band of small
     headings in the UI font, sticky over the rows */
  .head {
    position: sticky;
    top: 0;
    z-index: 1;
    height: var(--log-head-h);
    box-sizing: border-box;
    border-bottom: var(--gs-border-width) solid var(--gs-border);
    /* Opaque over the rows scrolled under it, where the skin's band is
       clear */
    background:
      linear-gradient(var(--gs-table-header-bg), var(--gs-table-header-bg)), var(--gs-surface-app);
    font-family: var(--gs-font-ui);
  }
  .head > span {
    padding: 0;
    font-size: var(--gs-heading-font-size);
    font-weight: var(--gs-heading-weight);
    text-transform: var(--gs-heading-transform);
    letter-spacing: var(--gs-heading-tracking);
    color: var(--gs-heading-fg);
    border-right: none;
  }
  .scroll-box {
    flex: 1 1 auto;
    min-height: 0;
    background: var(--gs-surface-app);
  }
  /* The rows in the logs' size of the monospace font */
  .scroll {
    position: relative;
    height: 100%;
    overflow: auto;
    scrollbar-gutter: stable;
    font-family: var(--gs-font-mono);
    font-size: var(--gs-font-size-sm);
  }
  .probe {
    position: absolute;
    visibility: hidden;
    white-space: pre;
    pointer-events: none;
  }
  .spacer {
    position: relative;
    min-width: var(--log-row-min);
  }
  .row {
    position: absolute;
    left: 0;
    right: 0;
    height: var(--log-row-h);
    line-height: var(--log-row-h);
    color: var(--gs-log-fg);
    cursor: default;
  }
  .row:hover {
    background: var(--gs-row-alt);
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
  /* Every cell of the selected row in the selection's own colour, so none
     is dimmed against it */
  .row.selected {
    background: var(--gs-row-selected);
  }
  .row.selected,
  .row.selected > span,
  .row.selected[data-band] > span {
    color: var(--gs-row-selected-fg);
  }
  /* The grid's focus ring on its box, so the sticky header does not hide
     its top edge */
  .scroll:focus-visible {
    outline: none;
  }
  .scroll-box:has(.scroll:focus-visible) {
    outline: var(--gs-focus-width) solid var(--gs-focus-ring);
    outline-offset: -1px;
    position: relative;
    z-index: 1;
  }
  .empty-row {
    position: sticky;
    left: 0;
    width: fit-content;
    max-width: 100%;
  }
  /* Docked at the bottom right, over the room kept under the last row */
  .jump {
    position: absolute;
    right: calc(var(--gs-space-2) + 12px);
    bottom: var(--gs-space-1-5);
    z-index: 2;
    box-shadow: var(--gs-shadow-modal);
    border-radius: var(--gs-radius-pill);
  }
  .jump :global(button) {
    background: var(--gs-modal-bg);
  }
  .c-time,
  .c-lvl,
  .c-field.num {
    text-align: right;
  }
</style>
