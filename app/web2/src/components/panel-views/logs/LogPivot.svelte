<script lang="ts">
  // The Logs panel's Pivot view: the records of the profile's streams (else
  // every stream) that the panel's filters let through -- class, source
  // and event by stream, level and text by record -- in the window every
  // view shows (live, the newest stretch the scope control follows), as a pivot table or
  // chart (@granny-smith/pivot), with the as-of joined states (the task
  // running) as attributes and a time bin whose width is picked here, shown
  // while the time bin is on the rows or columns.  Time-binned counts come
  // from the rollups where they can (not under a level or text filter,
  // which the rollups cannot apply), so they cover the whole run.
  // Re-queries as the store changes, throttled.  The time bin and the
  // export menu sit in the pivot's own toolbar row, the records read show
  // in the panel's status line, and the pivot's --pivot-* styling surface
  // is mapped to the skin's tokens and its controls carry the skin's part
  // classes (a button's bevel in Platinum and Aqua).
  import { onDestroy, untrack } from 'svelte';
  import { PivotTable, type PivotActions, type PivotParts } from '@granny-smith/pivot/svelte';
  import type { PivotConfig } from '@granny-smith/pivot';
  import Button from '@/components/ui/Button.svelte';
  import Hint from '@/components/ui/Hint.svelte';
  import LogEmpty from './LogEmpty.svelte';
  import { openContextMenu } from '@/components/common/ContextMenu.svelte';
  import SegmentedControl from '@/components/ui/SegmentedControl.svelte';
  import { logQuery, logStore } from '@/state/logStore.svelte';
  import { activeProfile, setInView, shownWindow } from '@/state/logViews.svelte';
  import { resolved } from '@/state/appearance.svelte';
  import {
    asOfSpecs,
    BIN_WIDTHS,
    initialConfig,
    logPivotSource,
    matchingStreams,
    pivotStreams,
    TIME_UNIT_NS,
    timeBinPlaced,
    timeBinWidth,
    withTimeBin,
    type AsOfInput,
    type LogPivotSource,
    type StreamBins,
  } from '@/logstore/pivotSource';
  import { filteredStreams, rowFilter } from './logFilter.svelte';

  // The shortest time between two queries, ms
  const MIN_INTERVAL = 500;

  let profile = $derived(activeProfile());
  let config = $state<PivotConfig>(initialConfig(activeProfile()));
  let source = $state.raw<LogPivotSource | null>(null);
  let error = $state<string | null>(null);
  let loading = $state(false);

  // A new profile brings its own configuration
  let profileName = activeProfile()?.name ?? null;
  $effect(() => {
    const p = profile;
    const name = p?.name ?? null;
    if (name === profileName) return;
    profileName = name;
    config = initialConfig($state.snapshot(p) as typeof p);
  });

  // The streams read: the profile's, else all, of them those the panel's
  // class, source and event filters let through
  let streams = $derived.by(() => {
    const meta = logStore.meta;
    if (!meta) return [];
    return pivotStreams(meta, profile, filteredStreams(meta));
  });
  // The level and text filters, applied to each record read
  let match = $derived(rowFilter());

  let width = $derived(timeBinWidth(config));

  // What a query depends on, as one key; a change asks for a new query
  let key = $derived(
    JSON.stringify([
      logStore.meta?.epoch,
      logStore.meta?.generation,
      streams,
      match,
      shownWindow(logStore.meta),
      width,
      profile?.name ?? null,
    ]),
  );

  let running = false;
  let again = false;
  let lastStart = 0;
  let lastCost = 0;
  let timer: ReturnType<typeof setTimeout> | null = null;

  // Asks for a query: at once when idle long enough, else later; never two at a time
  function schedule(): void {
    if (running) {
      again = true;
      return;
    }
    if (timer !== null) return;
    // Wait at least MIN_INTERVAL, longer when queries are slow
    const wait = Math.max(MIN_INTERVAL, 2 * lastCost) - (performance.now() - lastStart);
    if (wait <= 0) void load();
    else
      timer = setTimeout(() => {
        timer = null;
        void load();
      }, wait);
  }

  // Fetches the columns, the as-of states and the rollup bins, and builds the source
  async function load(): Promise<void> {
    const meta = logStore.meta;
    if (!meta) return;
    running = true;
    loading = true;
    lastStart = performance.now();
    const ids = streams;
    const f = match;
    // The window every view shows, live included
    const win = shownWindow(meta);
    const p = $state.snapshot(profile) as typeof profile;
    const w = width;
    try {
      const t0 = win ? win.t0 : meta.tmin;
      const t1 = win ? win.t1 : meta.tmax + 1;
      const columns = await logQuery.columns(
        win ? { streams: ids, t0: win.t0, t1: win.t1, ...f } : { streams: ids, ...f },
      );
      const asOf: AsOfInput[] = [];
      for (const spec of asOfSpecs(meta, p)) {
        const stateIds = matchingStreams(meta, [spec.match]);
        // The state held at the window's start was set before it: read from the beginning
        const states = await logQuery.columns(
          win ? { streams: stateIds, t1: win.t1 } : { streams: stateIds },
        );
        asOf.push({ name: spec.name, field: spec.field, states });
      }
      // The rollups count every record: under a level or text filter the
      // raw records answer alone
      const filtered = f.maxLevel !== undefined || !!f.text;
      let bins: StreamBins | null = null;
      if (w && !filtered && ids.length && Number.isFinite(t0) && Number.isFinite(t1)) {
        const wns = w * TIME_UNIT_NS;
        bins = {
          width: wns,
          streams: await Promise.all(ids.map((id) => logQuery.binned([id], t0, t1, wns))),
        };
      }
      source = logPivotSource({ columns, meta, profile: p, asOf, bins });
      error = null;
    } catch (e) {
      error = e instanceof Error ? e.message : String(e);
    } finally {
      lastCost = performance.now() - lastStart;
      running = false;
      loading = false;
      if (again) {
        again = false;
        schedule();
      }
    }
  }

  $effect(() => {
    void key;
    untrack(schedule);
  });

  // The status line: the records read, as each answer lands
  $effect(() => {
    if (source) setInView(source.length, source.length === 1 ? 'record' : 'records');
  });

  // The time bin's width matters only while the bin is on the rows or columns
  let binShown = $derived(timeBinPlaced(config));

  onDestroy(() => {
    if (timer !== null) clearTimeout(timer);
  });

  // The skin's scheme, for the charts
  let theme = $derived.by((): 'light' | 'dark' => {
    void resolved.version;
    if (typeof document === 'undefined') return 'dark';
    const s = getComputedStyle(document.documentElement).getPropertyValue('--gs-color-scheme');
    return s.trim() === 'light' ? 'light' : 'dark';
  });

  // The exports' title: what is counted, by what
  let title = $derived.by(() => {
    const a = config.aggregator;
    const what = a.attr ? `${a.name} of ${a.attr}` : a.name;
    const by = [...config.rows, ...config.cols];
    const head = profile ? `${profile.name}: ` : '';
    return `${head}${what}${by.length ? ' by ' + by.join(', ') : ''}`;
  });

  // The pivot's controls as the app's own: the skins' part classes
  const PARTS: PivotParts = {
    button: { class: 'gs-button', 'data-variant': 'secondary', 'data-size': 'sm' },
    select: { class: 'gs-select__control' },
    selectWrap: { class: 'gs-select', 'data-size': 'sm' },
    chevron: { class: 'gs-select__arrow' },
    input: { class: 'gs-input' },
  };

  // The profile's own selection of records, for the empty view: "profile
  // scsi-stack reads scsi_bus cmd only"
  let profileNote = $derived.by(() => {
    const rules = profile?.pivot?.streams;
    if (!profile || !rules?.length) return '';
    const what = rules.map((m) => [m.cls, m.event, m.source].filter(Boolean).join(' ')).join(', ');
    return `Profile ${profile.name} reads ${what} only.`;
  });

  // The bin widths as segmented-control options
  const WIDTHS = BIN_WIDTHS.map((b) => ({ value: String(b.ms), label: b.label }));

  // The export menu: the table as CSV, the chart (a heatmap for tables) as an image
  function exportMenu(ev: MouseEvent, a: PivotActions): void {
    const r = (ev.currentTarget as HTMLElement).getBoundingClientRect();
    openContextMenu(
      [
        { label: 'CSV', icon: 'download', action: a.exportCsv },
        { sep: true },
        { label: 'SVG', icon: 'download', action: a.exportSvg },
        { label: 'PNG', icon: 'download', action: () => void a.exportPng() },
      ],
      r.left,
      r.bottom,
      { returnFocus: ev.currentTarget as HTMLElement },
    );
  }
</script>

{#snippet timeBin()}
  <span class="pivot-bin">
    <span class="pivot-label" aria-hidden="true">Time bin</span>
    <SegmentedControl
      options={WIDTHS}
      value={String(width ?? '')}
      onChange={(v: string) => (config = withTimeBin(config, Number(v)))}
      label="Time bin"
      size="sm"
    />
  </span>
{/snippet}

{#snippet exportsMenu(a: PivotActions)}
  {#if loading}<span class="pivot-label" role="status">Updating…</span>{/if}
  <Button
    size="sm"
    onclick={(e: MouseEvent) => exportMenu(e, a)}
    disabled={!a.canExport}
    aria-haspopup="menu"
    aria-label="Save table"
    title="Save the pivot table as CSV, or as an SVG or PNG image"
  >
    Save table ▾
  </Button>
{/snippet}

<div class="log-pivot">
  <div class="pivot-body">
    {#if !logStore.meta || logStore.meta.records === 0}
      <LogEmpty />
    {:else if source && source.length === 0 && !error}
      <LogEmpty note={profileNote} />
    {:else if error}
      <Hint inset="view" tone="error">{error}</Hint>
    {:else if !source}
      <Hint inset="view">Loading…</Hint>
    {:else}
      <PivotTable
        {source}
        bind:config
        {theme}
        {title}
        filename="log-pivot"
        exports={false}
        toolbar={binShown ? timeBin : undefined}
        toolbarEnd={exportsMenu}
        status={false}
        parts={PARTS}
      />
    {/if}
  </div>
</div>

<style>
  /* The pivot's styling surface on the skin's tokens */
  .log-pivot {
    width: 100%;
    height: 100%;
    display: flex;
    flex-direction: column;
    min-height: 0;
    --pivot-bg: var(--gs-surface-app);
    --pivot-fg: var(--gs-text);
    --pivot-muted: var(--gs-text-muted);
    --pivot-border: var(--gs-border);
    --pivot-head-bg: var(--gs-table-header-bg);
    --pivot-chip-bg: var(--gs-surface-raised);
    --pivot-accent: var(--gs-accent);
    --pivot-accent-fg: var(--gs-text-on-accent);
    --pivot-hover: var(--gs-control-hover);
    --pivot-focus: var(--gs-focus-ring);
    --pivot-danger: var(--gs-danger-fg);
    --pivot-popup-bg: var(--gs-menu-bg);
    --pivot-shadow: var(--gs-shadow-popup);
    --pivot-control-bg: var(--gs-input-bg);
    --pivot-control-fg: var(--gs-input-fg);
    --pivot-control-border: var(--gs-input-border);
    --pivot-control-hover: var(--gs-button-secondary-bg-hover);
    --pivot-control-height: var(--gs-input-height);
    --pivot-control-radius: var(--gs-input-radius);
    --pivot-select-arrow-size: var(--gs-select-arrow-size);
    --pivot-control-font-size: var(--gs-input-font-size);
    --pivot-radius: var(--gs-radius-sm);
    --pivot-font: var(--gs-font-ui);
    --pivot-font-size: var(--gs-font-size-xs);
    --pivot-gap: var(--gs-space-2);
    --pivot-padding: var(--gs-space-2);
  }
  /* The pivot's text buttons are shaped as the skin's buttons (a pill in
     Aqua), its selects as its fields */
  .log-pivot :global(.pvt-btn.gs-button) {
    border-radius: var(--gs-button-radius);
  }
  .pivot-bin {
    display: inline-flex;
    align-items: center;
    gap: var(--gs-space-1-5);
  }
  .pivot-label {
    color: var(--gs-text-muted);
    white-space: nowrap;
  }
  .pivot-body {
    flex: 1 1 auto;
    min-height: 0;
    overflow: auto;
    position: relative;
    background: var(--gs-surface-app);
  }
</style>
