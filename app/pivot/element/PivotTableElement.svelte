<!--
  SPDX-License-Identifier: MIT
  Copyright (c) pappadf

  <pivot-table>: the pivot view as a custom element for hosts that do not
  use Svelte.  Set `source` and `config` as properties; listen for `change`
  (detail: the new configuration), which bubbles from inside the element.
  Rendered in light DOM so the page's fonts apply and the component's own
  styles reach it.  Compiled with `customElement: true` by vite.config.ts
  (svelte-check, which cannot know that, is told to ignore the warning).
-->
<svelte:options
  customElement={{
    tag: 'pivot-table',
    shadow: 'none',
    props: {
      source: { type: 'Object' },
      config: { type: 'Object' },
      theme: { type: 'String', reflect: true },
      title: { type: 'String' },
      filename: { type: 'String' },
    },
  }}
/>

<script lang="ts">
  import PivotTable from '../src/component/PivotTable.svelte';
  import { defaultConfig, type PivotConfig } from '../src/core/config.js';
  import type { PivotSource } from '../src/core/types.js';

  // Properties of the element.
  interface Props {
    source?: PivotSource;
    config?: PivotConfig;
    theme?: 'light' | 'dark';
    title?: string;
    filename?: string;
  }

  let {
    source,
    config = $bindable(defaultConfig()),
    theme = 'light',
    title = '',
    filename = 'pivot',
  }: Props = $props();

  // The element's content root; events dispatched here bubble to the element.
  let root = $state<HTMLDivElement>();

  // Re-dispatch configuration changes as a DOM event.
  function changed(next: PivotConfig) {
    root?.dispatchEvent(new CustomEvent('change', { detail: next, bubbles: true, composed: true }));
  }
</script>

<div class="pvt-element" bind:this={root}>
  {#if source}
    <PivotTable {source} bind:config {theme} {title} {filename} onchange={changed} />
  {/if}
</div>

<style>
  .pvt-element {
    height: 100%;
  }
</style>
