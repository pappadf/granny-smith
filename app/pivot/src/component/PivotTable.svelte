<!--
  SPDX-License-Identifier: MIT
  Copyright (c) pappadf

  The pivot view: a drawer of fields (the attributes, folded by default in
  a narrow view), rows and columns (drag and drop or pickers), aggregator
  and renderer pickers, value filters, sorting, derived fields and export,
  over a table or a chart of the result.  In a short view the fields,
  columns and rows fold behind a Layout disclosure in the toolbar.  A host
  can give its controls its own part classes and attributes (`parts`), so
  its skin styles them as its own.
-->
<script lang="ts">
  import {
    CanvasSurface,
    darkTheme,
    downloadBlob,
    exportPng,
    exportSvg,
    hitTest,
    lightTheme,
    svgBlob,
    type ChartLayout,
  } from '@granny-smith/draw';
  import { getAggregator, listAggregators } from '../core/aggregators.js';
  import {
    defaultConfig,
    RENDERERS,
    SORT_ORDERS,
    type PivotConfig,
    type RendererName,
    type SortOrder,
    type ValueFilter,
  } from '../core/config.js';
  import { applyDerived, getDerived, listDerived, type DerivedSpec } from '../core/derived.js';
  import { computePivot, type PivotResult } from '../core/engine.js';
  import { toCSV } from '../core/csv.js';
  import type { AttributeType, PivotSource } from '../core/types.js';
  import { renderTable, type TableHandle } from '../render/table.js';
  import {
    drawPivotChart,
    isChartRenderer,
    pivotDrawFn,
    type PivotChartKind,
    type PivotMark,
  } from '../render/chart.js';
  import type { Snippet } from 'svelte';
  import FilterPopup from './FilterPopup.svelte';
  import type { PivotActions, PivotParts, PivotToolbarSnippet } from './actions.js';

  // Props of the pivot view.
  interface Props {
    source: PivotSource;
    // The configuration; bindable, and reported through onchange.
    config?: PivotConfig;
    onchange?: (config: PivotConfig) => void;
    theme?: 'light' | 'dark';
    // Title used for chart exports.
    title?: string;
    // Base name of exported files.
    filename?: string;
    // Show the built-in CSV, SVG and PNG buttons (a host with its own export
    // menu hides them and calls the actions its toolbar snippets receive).
    exports?: boolean;
    // Extra toolbar content after the renderer and aggregator pickers.
    toolbar?: PivotToolbarSnippet;
    // Extra toolbar content at the toolbar's end.
    toolbarEnd?: PivotToolbarSnippet;
    // Show the line under the output counting the records (a host with a
    // status line of its own hides it).
    status?: boolean;
    // The host's classes and attributes for the controls (see PivotParts).
    parts?: PivotParts;
  }

  let {
    source,
    config = $bindable(defaultConfig()),
    onchange,
    theme = 'light',
    title = '',
    filename = 'pivot',
    exports = true,
    toolbar,
    toolbarEnd,
    status = true,
    parts = {},
  }: Props = $props();

  // A part's class names, and its other attributes
  function partClass(part: Record<string, string> | undefined): string {
    return part?.class ?? '';
  }
  function partAttrs(part: Record<string, string> | undefined): Record<string, string> {
    if (!part) return {};
    const { class: _cls, ...rest } = part;
    void _cls;
    return rest;
  }
  let btnClass = $derived(partClass(parts.button));
  let btnAttrs = $derived(partAttrs(parts.button));
  let selClass = $derived(partClass(parts.select));
  let selAttrs = $derived(partAttrs(parts.select));
  let wrapClass = $derived(partClass(parts.selectWrap));
  let wrapAttrs = $derived(partAttrs(parts.selectWrap));
  let inputClass = $derived(partClass(parts.input));
  let inputAttrs = $derived(partAttrs(parts.input));
  let chevronClass = $derived(partClass(parts.chevron));

  // Narrower than this, the fields drawer starts folded (px).
  const NARROW = 700;
  // Shorter than this, the fields, columns and rows fold behind Layout (px):
  // above the view's least height (320), with room for the table
  const SHORT = 360;
  let viewHeight = $state(0);
  let layoutChoice = $state<boolean | null>(null);
  let short = $derived(viewHeight > 0 && viewHeight < SHORT);
  let layoutOpen = $derived(layoutChoice ?? !short);
  // The view's width, and the drawer's state once chosen (null: by width).
  let viewWidth = $state(0);
  let fieldsChoice = $state<boolean | null>(null);
  let narrow = $derived(viewWidth > 0 && viewWidth < NARROW);
  let fieldsOpen = $derived(fieldsChoice ?? !narrow);
  let root = $state<HTMLDivElement>();

  // Crossing the narrow width forgets the drawer's choice: it folds as the
  // new width wants (a choice made in a wide view never leaves a narrow one
  // with the drawer open).
  let lastNarrow: boolean | null = null;
  $effect(() => {
    const n = narrow;
    if (lastNarrow !== null && n !== lastNarrow) fieldsChoice = null;
    lastNarrow = n;
  });
  // Likewise crossing the short height forgets the layout's choice.
  let lastShort: boolean | null = null;
  $effect(() => {
    const sh = short;
    if (lastShort !== null && sh !== lastShort) layoutChoice = null;
    lastShort = sh;
  });

  // What the folded layout places: "op × target".
  let layoutSummary = $derived(
    [config.rows.join(', '), config.cols.join(', ')].filter(Boolean).join(' × '),
  );

  // Track the view's width (where it can be observed).
  $effect(() => {
    if (!root || typeof ResizeObserver === 'undefined') return;
    const ro = new ResizeObserver(([entry]) => (viewWidth = entry.contentRect.width));
    ro.observe(root);
    // The height is the room the host gives (the view's own is at least
    // its minimum height, unless short)
    const host = root.parentElement;
    const rh = host ? new ResizeObserver(() => (viewHeight = host.clientHeight)) : null;
    if (host) rh?.observe(host);
    return () => {
      ro.disconnect();
      rh?.disconnect();
    };
  });

  // Labels of renderers and sort orders.
  const RENDERER_LABELS: Record<RendererName, string> = {
    table: 'Table',
    'table-heatmap': 'Table with heatmap',
    'bars-stacked': 'Stacked bars',
    'bars-grouped': 'Grouped bars',
    line: 'Line',
    heatmap: 'Heatmap',
  };
  const SORT_LABELS: Record<SortOrder, string> = {
    'key-asc': 'A→Z',
    'key-desc': 'Z→A',
    'value-asc': '1→9',
    'value-desc': '9→1',
  };
  // The sort orders in words, for titles.
  const SORT_WORDS: Record<SortOrder, string> = {
    'key-asc': 'by name, A to Z',
    'key-desc': 'by name, Z to A',
    'value-asc': 'by value, smallest first',
    'value-desc': 'by value, largest first',
  };

  // An attribute as the UI lists it.
  interface AttrInfo {
    name: string;
    type: AttributeType;
    derived: boolean;
  }

  // Base and derived attributes; derived ones are categories.
  let attrs = $derived<AttrInfo[]>([
    ...source.attributes.map((a) => ({ name: a.name, type: a.type, derived: false })),
    ...config.derived.map((d) => ({ name: d.name, type: 'category' as const, derived: true })),
  ]);
  let used = $derived(new Set([...config.rows, ...config.cols]));
  let unused = $derived(attrs.filter((a) => !used.has(a.name)));
  let aggregators = listAggregators();
  let agg = $derived(getAggregator(config.aggregator.name));
  let aggAttrs = $derived(
    attrs.filter((a) => (agg?.input === 'number' ? a.type !== 'category' : true)),
  );

  // The result, or the error that stopped it.
  let outcome = $derived.by((): { result?: PivotResult; error?: string } => {
    try {
      return { result: computePivot(source, config) };
    } catch (e) {
      return { error: e instanceof Error ? e.message : String(e) };
    }
  });

  // Replace the configuration and report it.
  function update(patch: Partial<PivotConfig>) {
    config = { ...config, ...patch };
    onchange?.(config);
  }

  // Place an attribute in a zone at an index (removing it from wherever it was).
  function place(name: string, zone: 'rows' | 'cols' | 'unused', index?: number) {
    const rows = config.rows.filter((a) => a !== name);
    const cols = config.cols.filter((a) => a !== name);
    if (zone !== 'unused') {
      const list = zone === 'rows' ? rows : cols;
      list.splice(index ?? list.length, 0, name);
    }
    update({ rows, cols });
  }

  // Drag-and-drop: the attribute being dragged.
  let dragging = $state<string | null>(null);
  let dropZone = $state<string | null>(null);

  // Start dragging an attribute chip.
  function dragStart(e: DragEvent, name: string) {
    dragging = name;
    e.dataTransfer?.setData('text/plain', name);
    if (e.dataTransfer) e.dataTransfer.effectAllowed = 'move';
  }

  // Allow dropping on a zone.
  function dragOver(e: DragEvent, zone: string) {
    e.preventDefault();
    dropZone = zone;
    if (e.dataTransfer) e.dataTransfer.dropEffect = 'move';
  }

  // Drop onto a zone, before the chip at `index` when given.
  function drop(e: DragEvent, zone: 'rows' | 'cols' | 'unused', index?: number) {
    e.preventDefault();
    e.stopPropagation();
    const name = e.dataTransfer?.getData('text/plain') || dragging;
    dragging = null;
    dropZone = null;
    if (name) place(name, zone, index);
  }

  // The open filter popup's attribute.
  let filterAttr = $state<string | null>(null);
  // Category values of the filtered attribute (derived ones computed on demand).
  let filterValues = $derived.by((): string[] | undefined => {
    if (!filterAttr) return undefined;
    const a = attrs.find((x) => x.name === filterAttr);
    if (!a || a.type !== 'category') return undefined;
    try {
      const src = a.derived ? applyDerived(source, config.derived) : source;
      return src.dictionary(a.name);
    } catch {
      return [];
    }
  });

  // Set or clear an attribute's filter.
  function setFilter(name: string, f: ValueFilter | undefined) {
    const filters = { ...config.filters };
    if (f) filters[name] = f;
    else delete filters[name];
    update({ filters });
    filterAttr = null;
  }

  // Cycle a sort order.
  function cycleSort(axis: 'rows' | 'cols') {
    const i = SORT_ORDERS.indexOf(config.sort[axis]);
    update({ sort: { ...config.sort, [axis]: SORT_ORDERS[(i + 1) % SORT_ORDERS.length] } });
  }

  // Change the aggregator, keeping a compatible attribute.
  function setAggregator(name: string) {
    const next = getAggregator(name);
    let attr = config.aggregator.attr;
    if (next?.input === 'none') attr = undefined;
    else if (next?.input === 'number' && attrs.find((a) => a.name === attr)?.type === 'category')
      attr = undefined;
    if (next && next.input !== 'none' && !attr) {
      attr = attrs.find((a) => (next.input === 'number' ? a.type !== 'category' : true))?.name;
    }
    update({ aggregator: attr ? { name, attr } : { name } });
  }

  // The derived-attribute form.
  let deriveOpen = $state(false);
  let deriveFn = $state('timeBin');
  let deriveAttr = $state('');
  let deriveParams = $state<Record<string, string>>({});
  let deriveFnInfo = $derived(getDerived(deriveFn));
  let deriveInputs = $derived(attrs.filter((a) => deriveFnInfo?.accepts.includes(a.type)));

  // Add the derived attribute described by the form.
  function addDerived() {
    const fn = deriveFnInfo;
    const attr = deriveAttr || deriveInputs[0]?.name;
    if (!fn || !attr) return;
    const spec: DerivedSpec = { name: '', fn: deriveFn, attr };
    const shown: string[] = [];
    for (const p of fn.params) {
      const raw = deriveParams[p.name] ?? (p.default !== undefined ? String(p.default) : '');
      if (raw === '') continue;
      if (p.type === 'number') spec[p.name] = Number(raw);
      else if (p.type === 'map') {
        try {
          spec[p.name] = JSON.parse(raw);
        } catch {
          return;
        }
      } else spec[p.name] = raw;
      if (p.type !== 'map') shown.push(raw);
    }
    // A readable unique name: "t (timeBin 100)".
    let name = `${attr} (${deriveFn}${shown.length ? ' ' + shown[0] : ''})`;
    while (attrs.some((a) => a.name === name)) name += "'";
    spec.name = name;
    update({ derived: [...config.derived, spec] });
    deriveOpen = false;
    deriveParams = {};
  }

  // Remove a derived attribute and every use of it.
  function removeDerived(name: string) {
    const filters = { ...config.filters };
    delete filters[name];
    update({
      derived: config.derived.filter((d) => d.name !== name),
      rows: config.rows.filter((a) => a !== name),
      cols: config.cols.filter((a) => a !== name),
      filters,
      aggregator:
        config.aggregator.attr === name ? { name: config.aggregator.name } : config.aggregator,
    });
  }

  // The output: table container, chart canvas and the chart's layout for hover.
  let tableHost = $state<HTMLDivElement>();
  let canvas = $state<HTMLCanvasElement>();
  let chartHost = $state<HTMLDivElement>();
  let chartWidth = $state(640);
  let chartHeight = $state(360);
  let layout: ChartLayout<PivotMark> | null = null;
  let tip = $state<{ x: number; y: number; text: string } | null>(null);
  let isChart = $derived(isChartRenderer(config.renderer));
  let drawTheme = $derived(theme === 'dark' ? darkTheme : lightTheme);

  // Keep the table renderer in step with the result.
  $effect(() => {
    if (!tableHost || isChart || !outcome.result) return;
    const handle: TableHandle = renderTable(tableHost, outcome.result, {
      heatmap: config.renderer === 'table-heatmap' ? 'all' : 'none',
      heatColor: drawTheme.series[0],
    });
    return () => handle.destroy();
  });

  // Track the chart area's size.
  $effect(() => {
    if (!chartHost || typeof ResizeObserver === 'undefined') return;
    const ro = new ResizeObserver(([entry]) => {
      chartWidth = Math.max(200, Math.floor(entry.contentRect.width));
      chartHeight = Math.max(200, Math.floor(entry.contentRect.height));
    });
    ro.observe(chartHost);
    return () => ro.disconnect();
  });

  // Draw the chart onto the canvas.
  $effect(() => {
    if (!canvas || !isChart || !outcome.result) return;
    const ctx = canvas.getContext('2d');
    if (!ctx) return;
    const dpr = globalThis.devicePixelRatio ?? 1;
    canvas.width = Math.round(chartWidth * dpr);
    canvas.height = Math.round(chartHeight * dpr);
    const s = new CanvasSurface(ctx, { width: chartWidth, height: chartHeight, pixelRatio: dpr });
    s.clear(drawTheme.background);
    layout = drawPivotChart(s, outcome.result, config.renderer as PivotChartKind, {
      theme: drawTheme,
    });
  });

  // Tooltip from the drawn layout.
  function onChartMove(e: MouseEvent) {
    const r = outcome.result;
    if (!layout || !r || !canvas) return;
    const box = canvas.getBoundingClientRect();
    const x = e.clientX - box.left;
    const y = e.clientY - box.top;
    const m = hitTest(layout.marks, x, y);
    if (!m) {
      tip = null;
      return;
    }
    const row = r.rowKeys[m.datum.row]?.join(' / ') || 'All';
    const col = r.colKeys[m.datum.col]?.join(' / ');
    const fmt = agg?.format ?? ((v: number) => v.toLocaleString('en-US'));
    tip = { x, y, text: `${row}${col ? ' · ' + col : ''}: ${fmt(m.datum.value)}` };
  }

  // The chart kind used for image export (tables export as a heatmap).
  let exportKind = $derived<PivotChartKind>(
    isChart ? (config.renderer as PivotChartKind) : 'heatmap',
  );

  // Export the result as CSV.
  function exportCsv() {
    if (!outcome.result) return;
    downloadBlob(new Blob([toCSV(outcome.result)], { type: 'text/csv' }), `${filename}.csv`);
  }

  // Export the chart as SVG.
  function exportSvgFile() {
    if (!outcome.result) return;
    const svg = exportSvg(pivotDrawFn(outcome.result, exportKind), {
      width: chartWidth,
      height: chartHeight,
      theme,
      title: title || undefined,
    });
    downloadBlob(svgBlob(svg), `${filename}.svg`);
  }

  // Export the chart as PNG at twice the size.
  async function exportPngFile() {
    if (!outcome.result) return;
    const blob = await exportPng(
      pivotDrawFn(outcome.result, exportKind),
      { width: chartWidth, height: chartHeight, theme, title: title || undefined },
      2,
    );
    downloadBlob(blob, `${filename}.png`);
  }

  // The toolbar snippets, as the Snippets they are.
  let toolbarStart = $derived(toolbar as Snippet<[PivotActions]> | undefined);
  let toolbarTail = $derived(toolbarEnd as Snippet<[PivotActions]> | undefined);

  // The export actions handed to the toolbar snippets.
  let actions = $derived<PivotActions>({
    canExport: !!outcome.result,
    exportCsv,
    exportSvg: exportSvgFile,
    exportPng: exportPngFile,
  });
</script>

{#snippet chevron()}
  <svg class="pvt-chevron {chevronClass}" viewBox="0 0 16 16" aria-hidden="true">
    <path
      d="M3.15 5.85l4.5 4.5a.5.5 0 0 0 .7 0l4.5-4.5a.5.5 0 0 0-.7-.7L8 9.29 3.85 5.15a.5.5 0 0 0-.7.7z"
    />
  </svg>
{/snippet}

{#snippet chip(a: AttrInfo, zone: 'rows' | 'cols' | 'unused', index: number)}
  <li
    class="pvt-chip"
    class:pvt-derived={a.derived}
    class:pvt-filtered={!!config.filters[a.name]}
    draggable="true"
    data-attr={a.name}
    ondragstart={(e) => dragStart(e, a.name)}
    ondragend={() => ((dragging = null), (dropZone = null))}
    ondragover={(e) => dragOver(e, zone)}
    ondrop={(e) => drop(e, zone, zone === 'unused' ? undefined : index)}
  >
    <span class="pvt-chip-name" title={`${a.name} (${a.type})`}>{a.name}</span>
    <button
      type="button"
      class="pvt-icon"
      title="Filter values"
      aria-label={`Filter ${a.name}`}
      onclick={() => (filterAttr = filterAttr === a.name ? null : a.name)}
    >
      ▾
    </button>
    {#if zone !== 'unused'}
      <button
        type="button"
        class="pvt-icon"
        title="Remove"
        aria-label={`Remove ${a.name}`}
        onclick={() => place(a.name, 'unused')}
      >
        ×
      </button>
    {:else if a.derived}
      <button
        type="button"
        class="pvt-icon"
        title="Delete this field"
        aria-label={`Delete ${a.name}`}
        onclick={() => removeDerived(a.name)}
      >
        ×
      </button>
    {/if}
    {#if filterAttr === a.name}
      <FilterPopup
        attr={a.name}
        values={filterValues}
        filter={config.filters[a.name]}
        onapply={(f) => setFilter(a.name, f)}
        onclose={() => (filterAttr = null)}
      />
    {/if}
  </li>
{/snippet}

{#snippet axisZone(zone: 'rows' | 'cols', label: string)}
  <div class="pvt-zone-wrap">
    <div class="pvt-zone-head">
      <span>{label}</span>
      <button
        type="button"
        class="pvt-btn pvt-sort {btnClass}"
        {...btnAttrs}
        title={`Sort ${SORT_WORDS[config.sort[zone]]}; click to change`}
        aria-label={`Sort ${zone}`}
        onclick={() => cycleSort(zone)}
      >
        {SORT_LABELS[config.sort[zone]]}
      </button>
      <span class="pvt-select {wrapClass}" {...wrapAttrs}>
        <select
          class="pvt-add {selClass}"
          {...selAttrs}
          aria-label={`Add attribute to ${zone}`}
          value=""
          onchange={(e) => {
            const v = e.currentTarget.value;
            e.currentTarget.value = '';
            if (v) place(v, zone);
          }}
        >
          <option value="">Add…</option>
          {#each unused as a (a.name)}<option value={a.name}>{a.name}</option>{/each}
        </select>{@render chevron()}
      </span>
    </div>
    <ul
      class="pvt-zone"
      class:pvt-over={dropZone === zone}
      data-zone={zone}
      aria-label={label}
      ondragover={(e) => dragOver(e, zone)}
      ondragleave={() => (dropZone = null)}
      ondrop={(e) => drop(e, zone)}
    >
      {#each config[zone] as name, i (name)}
        {@const a = attrs.find((x) => x.name === name) ?? {
          name,
          type: 'category' as const,
          derived: false,
        }}
        {@render chip(a, zone, i)}
      {/each}
    </ul>
  </div>
{/snippet}

<div
  class="pvt"
  class:pvt-dark={theme === 'dark'}
  class:pvt-narrow={narrow}
  class:pvt-short={short}
  bind:this={root}
>
  <div class="pvt-toolbar" role="toolbar" aria-label="Pivot">
    <label>
      Show
      <span class="pvt-select {wrapClass}" {...wrapAttrs}>
        <select
          class={selClass}
          {...selAttrs}
          aria-label="Renderer"
          value={config.renderer}
          onchange={(e) => update({ renderer: e.currentTarget.value as RendererName })}
        >
          {#each RENDERERS as r (r)}<option value={r}>{RENDERER_LABELS[r]}</option>{/each}
        </select>{@render chevron()}
      </span>
    </label>
    <label>
      of
      <span class="pvt-select {wrapClass}" {...wrapAttrs}>
        <select
          class={selClass}
          {...selAttrs}
          aria-label="Aggregator"
          value={config.aggregator.name}
          onchange={(e) => setAggregator(e.currentTarget.value)}
        >
          {#each aggregators as a (a.name)}<option value={a.name}>{a.label}</option>{/each}
        </select>{@render chevron()}
      </span>
    </label>
    {#if agg && agg.input !== 'none'}
      <span class="pvt-select {wrapClass}" {...wrapAttrs}>
        <select
          class={selClass}
          {...selAttrs}
          aria-label="Aggregated attribute"
          value={config.aggregator.attr ?? ''}
          onchange={(e) =>
            update({ aggregator: { name: config.aggregator.name, attr: e.currentTarget.value } })}
        >
          {#each aggAttrs as a (a.name)}<option value={a.name}>{a.name}</option>{/each}
        </select>{@render chevron()}
      </span>
    {/if}
    {@render toolbarStart?.(actions)}
    {#if short}
      <button
        type="button"
        class="pvt-btn pvt-layout {btnClass}"
        {...btnAttrs}
        aria-expanded={layoutOpen}
        aria-controls="pvt-layout"
        title={layoutOpen
          ? 'Hide the fields, columns and rows'
          : 'Show the fields, columns and rows to rearrange the table'}
        onclick={() => (layoutChoice = !layoutOpen)}
      >
        <span class="pvt-layout-sum">
          {layoutSummary && !layoutOpen ? `Layout: ${layoutSummary}` : 'Layout'}
        </span>
        <span aria-hidden="true">{layoutOpen ? '▴' : '▾'}</span>
      </button>
    {/if}
    <span class="pvt-spacer"></span>
    {#if exports}
      <button
        type="button"
        class="pvt-btn {btnClass}"
        {...btnAttrs}
        onclick={exportCsv}
        disabled={!outcome.result}
      >
        CSV
      </button>
      <button
        type="button"
        class="pvt-btn {btnClass}"
        {...btnAttrs}
        onclick={exportSvgFile}
        disabled={!outcome.result}
      >
        SVG
      </button>
      <button
        type="button"
        class="pvt-btn {btnClass}"
        {...btnAttrs}
        onclick={exportPngFile}
        disabled={!outcome.result}
      >
        PNG
      </button>
    {/if}
    {@render toolbarTail?.(actions)}
  </div>

  <div class="pvt-body" class:pvt-layout-closed={!layoutOpen}>
    <div class="pvt-side" class:pvt-folded={!fieldsOpen} id="pvt-layout">
      <div class="pvt-zone-head">
        <button
          type="button"
          class="pvt-btn pvt-drawer {btnClass}"
          {...btnAttrs}
          aria-label="Fields"
          aria-expanded={fieldsOpen}
          aria-controls="pvt-fields"
          title={fieldsOpen ? 'Hide the fields' : 'Show the fields to place on rows and columns'}
          onclick={() => (fieldsChoice = !fieldsOpen)}
        >
          Fields <span aria-hidden="true">{fieldsOpen ? '▾' : '▸'}</span>
        </button>
        {#if fieldsOpen}
          <button
            type="button"
            class="pvt-btn {btnClass}"
            {...btnAttrs}
            aria-expanded={deriveOpen}
            title="Add a field computed from another (a time bin, a mapping of values)"
            onclick={() => (deriveOpen = !deriveOpen)}
          >
            Add field…
          </button>
        {/if}
      </div>
      {#if fieldsOpen && deriveOpen}
        <form
          class="pvt-derive"
          onsubmit={(e) => {
            e.preventDefault();
            addDerived();
          }}
        >
          <span class="pvt-select {wrapClass}" {...wrapAttrs}>
            <select
              class={selClass}
              {...selAttrs}
              aria-label="Derived function"
              bind:value={deriveFn}
            >
              {#each listDerived() as f (f)}<option value={f}>
                  {getDerived(f)?.label ?? f}
                </option>{/each}
            </select>{@render chevron()}
          </span>
          <span class="pvt-select {wrapClass}" {...wrapAttrs}>
            <select
              class={selClass}
              {...selAttrs}
              aria-label="Derived input"
              bind:value={deriveAttr}
            >
              {#each deriveInputs as a (a.name)}<option value={a.name}>{a.name}</option>{/each}
            </select>{@render chevron()}
          </span>
          {#each deriveFnInfo?.params ?? [] as p (p.name)}
            <input
              class={inputClass}
              {...inputAttrs}
              aria-label={p.label ?? p.name}
              placeholder={`${p.label ?? p.name}${p.type === 'map' ? ' (JSON)' : ''}`}
              value={deriveParams[p.name] ?? (p.default !== undefined ? String(p.default) : '')}
              oninput={(e) => (deriveParams = { ...deriveParams, [p.name]: e.currentTarget.value })}
            />
          {/each}
          <button
            type="submit"
            class="pvt-btn pvt-primary {btnClass}"
            {...btnAttrs}
            data-variant="primary"
          >
            Add
          </button>
        </form>
      {/if}
      <ul
        id="pvt-fields"
        class="pvt-zone pvt-unused"
        class:pvt-over={dropZone === 'unused'}
        hidden={!fieldsOpen}
        data-zone="unused"
        aria-label="Unused fields"
        ondragover={(e) => dragOver(e, 'unused')}
        ondragleave={() => (dropZone = null)}
        ondrop={(e) => drop(e, 'unused')}
      >
        {#each unused as a, i (a.name)}
          {@render chip(a, 'unused', i)}
        {/each}
      </ul>
    </div>

    <div class="pvt-main">
      {#if layoutOpen}
        {@render axisZone('cols', 'Columns')}
        {@render axisZone('rows', 'Rows')}
      {/if}
      <div class="pvt-output">
        {#if outcome.error}
          <div class="pvt-error" role="alert">{outcome.error}</div>
        {:else if isChart}
          <div class="pvt-chart" bind:this={chartHost}>
            <canvas
              bind:this={canvas}
              aria-label={title || 'Pivot chart'}
              style:width={`${chartWidth}px`}
              style:height={`${chartHeight}px`}
              onmousemove={onChartMove}
              onmouseleave={() => (tip = null)}
            ></canvas>
            {#if tip}
              <div class="pvt-tip" style:left={`${tip.x + 12}px`} style:top={`${tip.y + 12}px`}>
                {tip.text}
              </div>
            {/if}
          </div>
        {:else}
          <div class="pvt-table-host" bind:this={tableHost}></div>
        {/if}
        {#if outcome.result && status}
          <div class="pvt-status">
            {outcome.result.records.toLocaleString('en-US')} records
            {#if outcome.result.binned}· pre-binned{/if}
          </div>
        {/if}
      </div>
    </div>
  </div>
</div>

<style>
  /* Theming: the host sets the public --pivot-* custom properties (see the
     README); each falls back to a neutral light or dark default.  The
     private --pvt-* names carry the resolved values to the table renderer
     and the filter popup. */
  .pvt {
    --pvt-bg: var(--pivot-bg, #ffffff);
    --pvt-fg: var(--pivot-fg, #1f2328);
    --pvt-muted: var(--pivot-muted, #57606a);
    --pvt-border: var(--pivot-border, #d0d7de);
    --pvt-head-bg: var(--pivot-head-bg, #f6f8fa);
    --pvt-chip: var(--pivot-chip-bg, #eef2f6);
    --pvt-accent: var(--pivot-accent, #0969da);
    --pvt-accent-fg: var(--pivot-accent-fg, #ffffff);
    --pvt-hover: var(--pivot-hover, rgba(31, 35, 40, 0.06));
    --pvt-focus: var(--pivot-focus, var(--pvt-accent));
    --pvt-danger: var(--pivot-danger, #cf222e);
    --pvt-shadow: var(--pivot-shadow, 0 6px 20px rgba(0, 0, 0, 0.18));
    --pvt-popup-bg: var(--pivot-popup-bg, var(--pvt-bg));
    --pvt-control-bg: var(--pivot-control-bg, #ffffff);
    --pvt-control-fg: var(--pivot-control-fg, var(--pvt-fg));
    --pvt-control-border: var(--pivot-control-border, var(--pvt-border));
    --pvt-control-hover: var(--pivot-control-hover, var(--pvt-hover));
    --pvt-control-height: var(--pivot-control-height, 24px);
    --pvt-control-radius: var(--pivot-control-radius, 4px);
    --pvt-control-font-size: var(--pivot-control-font-size, inherit);
    --pvt-radius: var(--pivot-radius, 6px);
    --pvt-gap: var(--pivot-gap, 8px);
    --pvt-arrow-size: var(--pivot-select-arrow-size, 12px);
    --pvt-font: var(--pivot-font, system-ui, sans-serif);
    color-scheme: light;
    box-sizing: border-box;
    display: flex;
    flex-direction: column;
    gap: var(--pvt-gap);
    height: 100%;
    min-height: 320px;
    padding: var(--pivot-padding, 8px);
    font-family: var(--pvt-font);
    font-size: var(--pivot-font-size, 12px);
    line-height: 1.4;
    color: var(--pvt-fg);
    background: var(--pvt-bg);
  }
  .pvt.pvt-dark {
    --pvt-bg: var(--pivot-bg, #16191d);
    --pvt-fg: var(--pivot-fg, #e6edf3);
    --pvt-muted: var(--pivot-muted, #9da7b3);
    --pvt-border: var(--pivot-border, #30363d);
    --pvt-head-bg: var(--pivot-head-bg, #1f242b);
    --pvt-chip: var(--pivot-chip-bg, #262c34);
    --pvt-accent: var(--pivot-accent, #4493f8);
    --pvt-accent-fg: var(--pivot-accent-fg, #ffffff);
    --pvt-hover: var(--pivot-hover, rgba(230, 237, 243, 0.08));
    --pvt-danger: var(--pivot-danger, #f85149);
    --pvt-control-bg: var(--pivot-control-bg, #0d1117);
    color-scheme: dark;
  }
  .pvt-toolbar {
    display: flex;
    flex-wrap: wrap;
    gap: var(--pvt-gap);
    align-items: center;
  }
  .pvt-toolbar label {
    display: inline-flex;
    align-items: center;
    gap: 4px;
    color: var(--pvt-muted);
  }
  .pvt-spacer {
    flex: 1;
  }
  /* Short: no room kept for what is folded, the layout drawn above the
     output when opened, the output taking what is left. */
  .pvt.pvt-short {
    min-height: 0;
  }
  .pvt-short .pvt-body {
    flex-direction: column;
    overflow-y: auto;
  }
  .pvt-short .pvt-side {
    width: auto;
  }
  .pvt-short .pvt-unused {
    flex-direction: row;
    flex-wrap: wrap;
  }
  .pvt-short .pvt-output {
    min-height: 0;
  }
  .pvt-short .pvt-body:not(.pvt-layout-closed) .pvt-output {
    min-height: 120px;
  }
  .pvt-layout-closed .pvt-side {
    display: none;
  }
  .pvt-layout-sum {
    max-width: 20em;
    overflow: hidden;
    text-overflow: ellipsis;
  }

  /* Controls: selects, inputs and buttons share one look. */
  .pvt select,
  .pvt input:not([type='checkbox']),
  .pvt-btn {
    box-sizing: border-box;
    height: var(--pvt-control-height);
    padding: 0 8px;
    border: 1px solid var(--pvt-control-border);
    border-radius: var(--pvt-control-radius);
    background-color: var(--pvt-control-bg);
    color: var(--pvt-control-fg);
    font: inherit;
    font-size: var(--pvt-control-font-size);
  }
  .pvt select {
    appearance: none;
    width: 100%;
    padding-right: calc(var(--pvt-arrow-size) + 12px);
    text-overflow: ellipsis;
    cursor: pointer;
  }
  /* A select with its chevron drawn over it, in the muted colour. */
  .pvt-select {
    position: relative;
    display: inline-flex;
    align-items: center;
    min-width: 0;
  }
  .pvt-chevron {
    position: absolute;
    right: 6px;
    width: var(--pvt-arrow-size);
    height: var(--pvt-arrow-size);
    fill: var(--pvt-muted);
    pointer-events: none;
  }
  .pvt-btn {
    display: inline-flex;
    align-items: center;
    justify-content: center;
    gap: 4px;
    background-color: transparent;
    white-space: nowrap;
    cursor: pointer;
  }
  .pvt-btn:hover:not(:disabled) {
    background-color: var(--pvt-control-hover);
  }
  .pvt select:hover:not(:disabled) {
    background-color: color-mix(in srgb, var(--pvt-control-bg), var(--pvt-fg) 6%);
  }
  .pvt-btn:disabled,
  .pvt select:disabled {
    opacity: 0.5;
    cursor: default;
  }
  .pvt-btn.pvt-primary {
    background-color: var(--pvt-accent);
    border-color: transparent;
    color: var(--pvt-accent-fg);
  }
  .pvt select:focus-visible,
  .pvt input:focus-visible,
  .pvt button:focus-visible {
    outline: 2px solid var(--pvt-focus);
    outline-offset: 1px;
  }

  .pvt-body {
    display: flex;
    gap: var(--pvt-gap);
    flex: 1;
    min-height: 0;
    /* Narrower than the table needs, the area scrolls sideways. */
    overflow-x: auto;
  }
  /* Narrow, the fields drawer sits above the table, not beside it. */
  .pvt-narrow .pvt-body {
    flex-direction: column;
  }
  .pvt-narrow .pvt-side {
    width: auto;
    max-height: 40%;
  }
  .pvt-narrow .pvt-unused {
    flex-direction: row;
    flex-wrap: wrap;
  }
  .pvt-side {
    width: 200px;
    flex: none;
    display: flex;
    flex-direction: column;
    gap: 4px;
    min-height: 0;
  }
  .pvt-main {
    flex: 1;
    min-width: 240px;
    display: flex;
    flex-direction: column;
    gap: 4px;
  }
  .pvt-zone-wrap {
    display: flex;
    flex-wrap: wrap;
    gap: 6px;
    align-items: flex-start;
  }
  .pvt-zone-head {
    display: flex;
    flex-wrap: wrap;
    gap: 4px;
    align-items: center;
    min-width: 150px;
    min-height: calc(var(--pvt-control-height) + 10px);
    color: var(--pvt-muted);
  }
  .pvt-zone-head > span:first-child {
    flex: 1;
  }
  .pvt-zone {
    box-sizing: border-box;
    list-style: none;
    margin: 0;
    padding: 4px;
    min-height: calc(var(--pvt-control-height) + 10px);
    flex: 1;
    display: flex;
    flex-wrap: wrap;
    align-content: flex-start;
    gap: 4px;
    border: 1px dashed var(--pvt-border);
    border-radius: var(--pvt-radius);
    /* Narrow, the shelf wraps under its heading. */
    min-width: 140px;
  }
  .pvt-unused {
    flex-direction: column;
    flex-wrap: nowrap;
    overflow: auto;
  }
  .pvt-zone.pvt-over {
    border-style: solid;
    border-color: var(--pvt-accent);
    background: color-mix(in srgb, var(--pvt-accent) 10%, transparent);
  }
  .pvt-chip {
    position: relative;
    box-sizing: border-box;
    display: inline-flex;
    align-items: center;
    gap: 2px;
    min-height: var(--pvt-control-height);
    padding: 0 4px 0 8px;
    border: 1px solid var(--pvt-border);
    border-radius: var(--pvt-control-radius);
    background: var(--pvt-chip);
    cursor: grab;
    user-select: none;
  }
  .pvt-chip:hover {
    border-color: var(--pvt-muted);
  }
  .pvt-chip.pvt-derived {
    font-style: italic;
  }
  .pvt-chip.pvt-filtered .pvt-chip-name {
    text-decoration: underline dotted;
    color: var(--pvt-accent);
  }
  .pvt-chip-name {
    flex: 1;
    overflow: hidden;
    text-overflow: ellipsis;
    white-space: nowrap;
    max-width: 160px;
  }
  .pvt-icon {
    border: 0;
    border-radius: var(--pvt-control-radius);
    background: none;
    color: var(--pvt-muted);
    cursor: pointer;
    padding: 0 4px;
    font: inherit;
    line-height: 1.4;
  }
  .pvt-icon:hover {
    background: var(--pvt-control-hover);
    color: var(--pvt-fg);
  }
  .pvt-sort {
    padding: 0 6px;
    font-variant-numeric: tabular-nums;
  }
  .pvt-zone-head .pvt-select {
    max-width: 96px;
  }
  .pvt-side.pvt-folded {
    width: auto;
  }
  .pvt-folded .pvt-zone-head {
    min-width: 0;
  }
  .pvt-drawer {
    margin-right: auto;
    border-color: transparent;
    padding: 0 4px;
    color: var(--pvt-muted);
  }
  .pvt-unused[hidden] {
    display: none;
  }
  .pvt-derive {
    display: flex;
    flex-direction: column;
    gap: 4px;
  }
  .pvt-output {
    position: relative;
    flex: 1;
    min-height: 200px;
    display: flex;
    flex-direction: column;
  }
  .pvt-table-host,
  .pvt-chart {
    position: relative;
    flex: 1;
    min-height: 0;
    overflow: hidden;
    border: 1px solid var(--pvt-border);
    border-radius: var(--pvt-radius);
  }
  .pvt-table-host {
    --pvt-font: inherit;
  }
  .pvt-chart canvas {
    /* Out of flow, so the canvas never sizes the area it is measured from. */
    position: absolute;
    left: 0;
    top: 0;
    display: block;
  }
  .pvt-tip {
    position: absolute;
    pointer-events: none;
    padding: 3px 6px;
    border-radius: var(--pvt-control-radius);
    background: var(--pvt-fg);
    color: var(--pvt-bg);
    white-space: nowrap;
  }
  .pvt-status {
    color: var(--pvt-muted);
    padding-top: 2px;
  }
  .pvt-error {
    color: var(--pvt-danger);
    padding: 12px;
  }
</style>
