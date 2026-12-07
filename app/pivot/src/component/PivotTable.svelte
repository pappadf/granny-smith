<!--
  SPDX-License-Identifier: MIT
  Copyright (c) pappadf

  The pivot view: attribute list, rows and columns (drag and drop or
  pickers), aggregator and renderer pickers, value filters, sorting,
  derived attributes and export, over a table or a chart of the result.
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
  import FilterPopup from './FilterPopup.svelte';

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
  }

  let {
    source,
    config = $bindable(defaultConfig()),
    onchange,
    theme = 'light',
    title = '',
    filename = 'pivot',
  }: Props = $props();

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
</script>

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
        title="Delete derived attribute"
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
        class="pvt-sort"
        title="Sort order"
        aria-label={`Sort ${zone}`}
        onclick={() => cycleSort(zone)}
      >
        {SORT_LABELS[config.sort[zone]]}
      </button>
      <select
        class="pvt-add"
        aria-label={`Add attribute to ${zone}`}
        value=""
        onchange={(e) => {
          const v = e.currentTarget.value;
          e.currentTarget.value = '';
          if (v) place(v, zone);
        }}
      >
        <option value="">+ add</option>
        {#each unused as a (a.name)}<option value={a.name}>{a.name}</option>{/each}
      </select>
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

<div class="pvt" class:pvt-dark={theme === 'dark'}>
  <div class="pvt-toolbar">
    <label>
      Show
      <select
        aria-label="Renderer"
        value={config.renderer}
        onchange={(e) => update({ renderer: e.currentTarget.value as RendererName })}
      >
        {#each RENDERERS as r (r)}<option value={r}>{RENDERER_LABELS[r]}</option>{/each}
      </select>
    </label>
    <label>
      of
      <select
        aria-label="Aggregator"
        value={config.aggregator.name}
        onchange={(e) => setAggregator(e.currentTarget.value)}
      >
        {#each aggregators as a (a.name)}<option value={a.name}>{a.label}</option>{/each}
      </select>
    </label>
    {#if agg && agg.input !== 'none'}
      <select
        aria-label="Aggregated attribute"
        value={config.aggregator.attr ?? ''}
        onchange={(e) =>
          update({ aggregator: { name: config.aggregator.name, attr: e.currentTarget.value } })}
      >
        {#each aggAttrs as a (a.name)}<option value={a.name}>{a.name}</option>{/each}
      </select>
    {/if}
    <span class="pvt-spacer"></span>
    <button type="button" onclick={exportCsv} disabled={!outcome.result}>CSV</button>
    <button type="button" onclick={exportSvgFile} disabled={!outcome.result}>SVG</button>
    <button type="button" onclick={exportPngFile} disabled={!outcome.result}>PNG</button>
  </div>

  <div class="pvt-body">
    <div class="pvt-side">
      <div class="pvt-zone-head">
        <span>Attributes</span>
        <button type="button" class="pvt-sort" onclick={() => (deriveOpen = !deriveOpen)}>
          + derived
        </button>
      </div>
      {#if deriveOpen}
        <form
          class="pvt-derive"
          onsubmit={(e) => {
            e.preventDefault();
            addDerived();
          }}
        >
          <select aria-label="Derived function" bind:value={deriveFn}>
            {#each listDerived() as f (f)}<option value={f}>
                {getDerived(f)?.label ?? f}
              </option>{/each}
          </select>
          <select aria-label="Derived input" bind:value={deriveAttr}>
            {#each deriveInputs as a (a.name)}<option value={a.name}>{a.name}</option>{/each}
          </select>
          {#each deriveFnInfo?.params ?? [] as p (p.name)}
            <input
              aria-label={p.label ?? p.name}
              placeholder={`${p.label ?? p.name}${p.type === 'map' ? ' (JSON)' : ''}`}
              value={deriveParams[p.name] ?? (p.default !== undefined ? String(p.default) : '')}
              oninput={(e) => (deriveParams = { ...deriveParams, [p.name]: e.currentTarget.value })}
            />
          {/each}
          <button type="submit">Add</button>
        </form>
      {/if}
      <ul
        class="pvt-zone pvt-unused"
        class:pvt-over={dropZone === 'unused'}
        data-zone="unused"
        aria-label="Unused attributes"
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
      {@render axisZone('cols', 'Columns')}
      {@render axisZone('rows', 'Rows')}
      <div class="pvt-output">
        {#if outcome.error}
          <div class="pvt-error" role="alert">{outcome.error}</div>
        {:else if isChart}
          <div class="pvt-chart" bind:this={chartHost}>
            <canvas
              bind:this={canvas}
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
        {#if outcome.result}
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
  .pvt {
    --pvt-bg: #ffffff;
    --pvt-fg: #1f2328;
    --pvt-muted: #57606a;
    --pvt-border: #d0d7de;
    --pvt-head-bg: #f6f8fa;
    --pvt-chip: #eef2f6;
    --pvt-accent: #4e79a7;
    display: flex;
    flex-direction: column;
    gap: 6px;
    height: 100%;
    min-height: 320px;
    font:
      12px/1.4 system-ui,
      sans-serif;
    color: var(--pvt-fg);
    background: var(--pvt-bg);
  }
  .pvt.pvt-dark {
    --pvt-bg: #16191d;
    --pvt-fg: #e6edf3;
    --pvt-muted: #9da7b3;
    --pvt-border: #30363d;
    --pvt-head-bg: #1f242b;
    --pvt-chip: #262c34;
    --pvt-accent: #79b8ff;
  }
  .pvt-toolbar {
    display: flex;
    flex-wrap: wrap;
    gap: 8px;
    align-items: center;
  }
  .pvt-spacer {
    flex: 1;
  }
  .pvt-body {
    display: flex;
    gap: 8px;
    flex: 1;
    min-height: 0;
  }
  .pvt-side {
    width: 200px;
    flex: none;
    display: flex;
    flex-direction: column;
    gap: 4px;
  }
  .pvt-main {
    flex: 1;
    min-width: 0;
    display: flex;
    flex-direction: column;
    gap: 4px;
  }
  .pvt-zone-wrap {
    display: flex;
    gap: 6px;
    align-items: flex-start;
  }
  .pvt-zone-head {
    display: flex;
    gap: 4px;
    align-items: center;
    min-width: 150px;
    color: var(--pvt-muted);
  }
  .pvt-zone-head span {
    flex: 1;
  }
  .pvt-zone {
    list-style: none;
    margin: 0;
    padding: 4px;
    min-height: 28px;
    flex: 1;
    display: flex;
    flex-wrap: wrap;
    gap: 4px;
    border: 1px dashed var(--pvt-border);
    border-radius: 6px;
  }
  .pvt-unused {
    flex-direction: column;
    flex-wrap: nowrap;
    overflow: auto;
  }
  .pvt-zone.pvt-over {
    border-color: var(--pvt-accent);
    background: color-mix(in srgb, var(--pvt-accent) 10%, transparent);
  }
  .pvt-chip {
    position: relative;
    display: inline-flex;
    align-items: center;
    gap: 2px;
    padding: 2px 4px 2px 8px;
    border-radius: 12px;
    background: var(--pvt-chip);
    cursor: grab;
    user-select: none;
  }
  .pvt-chip.pvt-derived {
    font-style: italic;
  }
  .pvt-chip.pvt-filtered .pvt-chip-name {
    text-decoration: underline dotted;
    color: var(--pvt-accent);
  }
  .pvt-chip-name {
    overflow: hidden;
    text-overflow: ellipsis;
    white-space: nowrap;
    max-width: 160px;
  }
  .pvt-icon,
  .pvt-sort {
    border: 0;
    background: none;
    color: inherit;
    cursor: pointer;
    padding: 0 3px;
  }
  .pvt-sort {
    font-variant-numeric: tabular-nums;
    border: 1px solid var(--pvt-border);
    border-radius: 4px;
  }
  .pvt-add {
    max-width: 90px;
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
    border-radius: 6px;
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
    border-radius: 4px;
    background: var(--pvt-fg);
    color: var(--pvt-bg);
    white-space: nowrap;
  }
  .pvt-status {
    color: var(--pvt-muted);
    padding-top: 2px;
  }
  .pvt-error {
    color: #cf222e;
    padding: 12px;
  }
</style>
