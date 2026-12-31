<!--
  SPDX-License-Identifier: MIT
  Copyright (c) pappadf

  The value filter of one attribute: checkboxes over its values (category)
  or a min/max range (number, time).
-->
<script lang="ts">
  import { onMount, untrack } from 'svelte';
  import { SvelteSet } from 'svelte/reactivity';
  import type { ValueFilter } from '../core/config.js';

  // Props: the attribute, its values or type, the current filter and callbacks.
  interface Props {
    attr: string;
    // Category values; undefined for a number or time attribute.
    values?: string[];
    filter: ValueFilter | undefined;
    onapply: (filter: ValueFilter | undefined) => void;
    onclose: () => void;
  }

  let { attr, values, filter, onapply, onclose }: Props = $props();

  // Most values listed at once.
  const LIMIT = 500;
  // The least distance from the window's edges, in pixels.
  const MARGIN = 8;

  let search = $state('');
  // Labels currently unchecked (initialised from the filter).
  const excluded = new SvelteSet<string>();
  let min = $state('');
  let max = $state('');

  // Initialise the editable state from the incoming filter.
  $effect.pre(() => {
    const all = values ?? [];
    const f = filter;
    // Only the props are dependencies, not the state written here.
    untrack(() => {
      excluded.clear();
      if (f?.include) {
        const inc = new Set(f.include);
        for (const v of all) if (!inc.has(v)) excluded.add(v);
      } else for (const v of f?.exclude ?? []) excluded.add(v);
      min = f?.min !== undefined ? String(f.min) : '';
      max = f?.max !== undefined ? String(f.max) : '';
    });
  });

  // Values matching the search box.
  let shown = $derived(
    (values ?? []).filter((v) => v.toLowerCase().includes(search.toLowerCase())).slice(0, LIMIT),
  );

  // Toggle one value.
  function toggle(v: string) {
    if (excluded.has(v)) excluded.delete(v);
    else excluded.add(v);
  }

  // Check or uncheck every value shown.
  function setAll(on: boolean) {
    for (const v of shown) {
      if (on) excluded.delete(v);
      else excluded.add(v);
    }
  }

  // Hand the edited filter back (undefined when nothing is filtered).
  function apply() {
    if (values) {
      onapply(excluded.size ? { exclude: [...excluded] } : undefined);
    } else {
      const f: ValueFilter = {};
      if (min.trim() !== '' && Number.isFinite(Number(min))) f.min = Number(min);
      if (max.trim() !== '' && Number.isFinite(Number(max))) f.max = Number(max);
      onapply(f.min !== undefined || f.max !== undefined ? f : undefined);
    }
  }

  // While it is open: Escape, or a press outside it and the chip it belongs
  // to, closes it.  Caught at the window, before the host page's own keys.
  function onkeydown(e: KeyboardEvent) {
    if (e.key !== 'Escape') return;
    e.stopPropagation();
    e.preventDefault();
    onclose();
  }
  function onpointerdown(e: PointerEvent) {
    const chip = popup?.parentElement;
    if (chip && !e.composedPath().includes(chip)) onclose();
  }

  let popup = $state<HTMLElement | null>(null);

  // Put the popup in the top layer, where no scrolling ancestor clips it,
  // under its chip and wholly inside the window; and give it the keyboard.
  onMount(() => {
    const el = popup;
    if (!el) return;
    if (typeof el.showPopover === 'function') {
      el.popover = 'manual';
      el.showPopover();
      const chip = el.parentElement!.getBoundingClientRect();
      const inside = (at: number, size: number, room: number) =>
        Math.max(MARGIN, Math.min(at, room - size - MARGIN));
      el.style.left = `${inside(chip.left, el.offsetWidth, window.innerWidth)}px`;
      el.style.top = `${inside(chip.bottom, el.offsetHeight, window.innerHeight)}px`;
    }
    const root = el.getRootNode() as Document | ShadowRoot;
    const before = root.activeElement as HTMLElement | null;
    el.focus();
    return () => {
      if (before?.isConnected) before.focus();
    };
  });
</script>

<svelte:window onkeydowncapture={onkeydown} onpointerdowncapture={onpointerdown} />

<div class="pvt-popup" role="dialog" aria-label={`Filter ${attr}`} tabindex="-1" bind:this={popup}>
  <div class="pvt-popup-head">
    <strong>{attr}</strong>
    <button type="button" class="pvt-x" aria-label="Close" onclick={onclose}>
      <span aria-hidden="true">×</span>
    </button>
  </div>
  {#if values}
    <input
      class="pvt-search pvt-field"
      type="search"
      placeholder="Search values"
      aria-label="Search values"
      bind:value={search}
    />
    <div class="pvt-popup-actions">
      <button type="button" class="pvt-pbtn" onclick={() => setAll(true)}>All</button>
      <button type="button" class="pvt-pbtn" onclick={() => setAll(false)}>None</button>
      <span class="pvt-count">{values.length - excluded.size} of {values.length}</span>
    </div>
    <ul class="pvt-values">
      {#each shown as v (v)}
        <li>
          <label>
            <input type="checkbox" checked={!excluded.has(v)} onchange={() => toggle(v)} />
            {v}
          </label>
        </li>
      {/each}
      {#if (values?.length ?? 0) > shown.length && search === ''}
        <li class="pvt-more">… {values.length - shown.length} more; search to narrow</li>
      {/if}
    </ul>
  {:else}
    <label class="pvt-range">Min <input class="pvt-field" type="number" bind:value={min} /></label>
    <label class="pvt-range">Max <input class="pvt-field" type="number" bind:value={max} /></label>
  {/if}
  <div class="pvt-popup-foot">
    <button type="button" class="pvt-pbtn" onclick={() => onapply(undefined)}>Clear</button>
    <button type="button" class="pvt-pbtn pvt-primary" onclick={apply}>Apply</button>
  </div>
</div>

<style>
  .pvt-popup {
    position: absolute;
    z-index: 20;
    min-width: 220px;
    max-width: 320px;
    background: var(--pvt-popup-bg, var(--pvt-bg, #ffffff));
    color: var(--pvt-fg, #1f2328);
    border: 1px solid var(--pvt-border, #d0d7de);
    border-radius: var(--pvt-radius, 6px);
    box-shadow: var(--pvt-shadow, 0 6px 20px rgba(0, 0, 0, 0.18));
    padding: 8px;
    font-size: inherit;
    font-style: normal;
    cursor: default;
  }
  .pvt-popup:popover-open {
    position: fixed;
    inset: auto;
    margin: 0;
    max-height: calc(100vh - 16px);
    overflow: auto;
  }
  .pvt-popup:focus {
    outline: none;
  }
  .pvt-field,
  .pvt-pbtn {
    box-sizing: border-box;
    height: var(--pvt-control-height, 24px);
    padding: 0 8px;
    border: 1px solid var(--pvt-control-border, #d0d7de);
    border-radius: var(--pvt-control-radius, 4px);
    background: var(--pvt-control-bg, #ffffff);
    color: var(--pvt-control-fg, inherit);
    font: inherit;
  }
  .pvt-pbtn {
    background: transparent;
    cursor: pointer;
  }
  .pvt-pbtn:hover {
    background: var(--pvt-control-hover, rgba(31, 35, 40, 0.06));
  }
  .pvt-field:focus-visible,
  .pvt-pbtn:focus-visible,
  .pvt-x:focus-visible {
    outline: 2px solid var(--pvt-focus, #0969da);
    outline-offset: 1px;
  }
  .pvt-values input[type='checkbox'] {
    accent-color: var(--pvt-accent, #0969da);
  }
  .pvt-popup-head,
  .pvt-popup-actions,
  .pvt-popup-foot {
    display: flex;
    gap: 6px;
    align-items: center;
    margin-bottom: 6px;
  }
  .pvt-popup-head strong {
    flex: 1;
  }
  .pvt-popup-foot {
    justify-content: flex-end;
    margin: 6px 0 0;
  }
  .pvt-count {
    margin-left: auto;
    color: var(--pvt-muted);
  }
  .pvt-search {
    width: 100%;
    box-sizing: border-box;
    margin-bottom: 6px;
  }
  .pvt-values {
    list-style: none;
    margin: 0;
    padding: 0;
    max-height: 240px;
    overflow: auto;
  }
  .pvt-values label {
    display: flex;
    gap: 6px;
    align-items: center;
    white-space: nowrap;
  }
  .pvt-more {
    color: var(--pvt-muted);
    padding-top: 4px;
  }
  .pvt-range {
    display: flex;
    justify-content: space-between;
    align-items: center;
    gap: 8px;
    margin-bottom: 6px;
  }
  .pvt-x {
    border: 0;
    background: none;
    color: inherit;
    cursor: pointer;
    font-size: 14px;
  }
  .pvt-primary {
    font-weight: 600;
    border-color: transparent;
    background: var(--pvt-accent, #0969da);
    color: var(--pvt-accent-fg, #ffffff);
  }
  .pvt-primary:hover {
    background: color-mix(in srgb, var(--pvt-accent, #0969da), #000000 10%);
  }
</style>
