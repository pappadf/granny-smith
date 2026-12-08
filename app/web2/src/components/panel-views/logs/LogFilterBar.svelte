<script lang="ts">
  // The Logs panel's filters, above every view: text, class, source, event
  // and a highest level, with Clear while any is set.  Every view follows
  // them, and so do the exports.  `compact` (a narrow panel) keeps the text
  // field and puts the pickers behind a Filter ▾ button, in a popover.
  // Every control is one size (sm).  A control that narrows the records
  // keeps its text colour and carries an accent dot at its corner, apart
  // from the focus ring.
  import { untrack } from 'svelte';
  import Modal from '@/components/common/Modal.svelte';
  import Icon from '@/components/common/Icon.svelte';
  import Button from '@/components/ui/Button.svelte';
  import Badge from '@/components/ui/Badge.svelte';
  import Select from '@/components/ui/Select.svelte';
  import TextInput from '@/components/ui/TextInput.svelte';
  import { logStore } from '@/state/logStore.svelte';
  import { levelLabel } from '@/state/logSettings.svelte';
  import {
    logFilter,
    filterChoices,
    filterParts,
    followEpoch,
    pruneLogFilter,
  } from './logFilter.svelte';
  import { clearFilters } from './logPanel.svelte';

  interface Props {
    compact?: boolean;
  }
  let { compact = false }: Props = $props();

  const meta = $derived(logStore.meta);
  // The pickers' choices, from what the store holds
  const choices = $derived(filterChoices(meta));
  const LEVELS = ['all', ...Array.from({ length: 10 }, (_, i) => String(i))];
  // The pickers set (the text field shows its own)
  const pickersSet = $derived(
    [logFilter.cls, logFilter.source, logFilter.event].filter(Boolean).length +
      (logFilter.maxLevel !== null ? 1 : 0),
  );
  const anySet = $derived(filterParts().length > 0);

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

  let popOpen = $state(false);
  let filterBtn = $state<HTMLElement | null>(null);
</script>

{#snippet pickers()}
  <Select
    size="sm"
    class={logFilter.cls ? 'active' : ''}
    bind:value={logFilter.cls}
    aria-label="Class"
  >
    <option value="">All classes</option>
    {#each choices.classes as c (c)}<option value={c}>{c}</option>{/each}
  </Select>
  <Select
    size="sm"
    class="pick-source{logFilter.source ? ' active' : ''}"
    bind:value={logFilter.source}
    aria-label="Source"
  >
    <option value="">All sources</option>
    {#each choices.sources as s (s)}<option value={s}>{s}</option>{/each}
  </Select>
  <Select
    size="sm"
    class={logFilter.event ? 'active' : ''}
    bind:value={logFilter.event}
    aria-label="Event"
  >
    <option value="">All events</option>
    {#each choices.events as e (e)}<option value={e}>{e}</option>{/each}
  </Select>
  <Select
    size="sm"
    class={logFilter.maxLevel !== null ? 'active' : ''}
    value={logFilter.maxLevel === null ? 'all' : String(logFilter.maxLevel)}
    onchange={(e) => {
      const v = (e.currentTarget as HTMLSelectElement).value;
      logFilter.maxLevel = v === 'all' ? null : Number(v);
    }}
    aria-label="Show levels up to"
  >
    {#each LEVELS as l (l)}<option value={l}>
        {l === 'all' ? 'Any level' : `≤ ${levelLabel(Number(l))}`}
      </option>{/each}
  </Select>
{/snippet}

<div class="log-filters" class:compact role="toolbar" aria-label="Log filters">
  <span class="text-wrap" class:active={!!logFilter.text}>
    <TextInput
      size="sm"
      class="text-filter"
      placeholder="Filter…"
      aria-label="Filter by text"
      bind:value={logFilter.text}
    />
  </span>
  {#if compact}
    <span class="anchor" class:active={pickersSet > 0} bind:this={filterBtn}>
      <Button
        size="sm"
        onclick={() => (popOpen = !popOpen)}
        aria-haspopup="dialog"
        aria-expanded={popOpen}
        aria-label={pickersSet ? `Filter, ${pickersSet} set` : 'Filter'}
      >
        Filter{#if pickersSet}<Badge variant="count" intent="info">{pickersSet}</Badge>{/if}<Icon
          name="chevron"
          size="xs"
          class="caret"
        />
      </Button>
    </span>
  {:else}
    {@render pickers()}
  {/if}
  {#if anySet}
    <Button
      size="sm"
      variant="ghost"
      class="clear"
      onclick={clearFilters}
      title="Clear every filter"
    >
      Clear
    </Button>
  {/if}
</div>

{#if compact}
  <Modal
    open={popOpen}
    anchor={filterBtn}
    variant="popover"
    title="Filter"
    closeButton
    onClose={() => (popOpen = false)}
  >
    <div class="pop-pickers">{@render pickers()}</div>
  </Modal>
{/if}

<style>
  /* One row: the controls shrink rather than wrap one of them onto a line
     of its own (below COMPACT_BELOW the pickers go behind Filter ▾) */
  .log-filters {
    display: flex;
    flex-wrap: nowrap;
    align-items: center;
    gap: var(--gs-space-1-5);
    padding: var(--gs-space-1) var(--gs-space-2);
    border-bottom: var(--gs-border-width) solid var(--gs-border);
    font-size: var(--gs-font-size-xs);
  }
  .text-wrap {
    position: relative;
    display: inline-flex;
    flex: 0 1 16em;
    min-width: 8em;
  }
  .text-wrap :global(.text-filter) {
    flex: 1 1 auto;
    min-width: 0;
    width: 100%;
  }
  /* The pickers give way first (a long source path is cut) and take no
     more than their text needs; Source up to 16em */
  .log-filters > :global(.gs-select) {
    flex: 0 1 auto;
    min-width: 5em;
  }
  .log-filters > :global(.gs-select.pick-source) {
    max-width: 16em;
  }
  .log-filters :global(.clear) {
    flex: none;
  }
  .log-filters.compact .text-wrap {
    flex: 1 1 auto;
  }
  /* A control that narrows the records: an accent dot on its corner (its
     text stays in the text colour; focus keeps its own ring) */
  .log-filters :global(.gs-select.active),
  .pop-pickers :global(.gs-select.active),
  .text-wrap.active,
  .anchor.active {
    position: relative;
  }
  .log-filters :global(.gs-select.active)::after,
  .pop-pickers :global(.gs-select.active)::after,
  .text-wrap.active::after,
  .anchor.active::after {
    content: '';
    position: absolute;
    top: -3px;
    right: -3px;
    width: 8px;
    height: 8px;
    border-radius: var(--gs-radius-round);
    background: var(--gs-link-fg);
    box-shadow: 0 0 0 calc(1.5 * var(--gs-border-width)) var(--gs-surface-app);
    pointer-events: none;
    z-index: 1;
  }
  .anchor {
    display: inline-flex;
  }
  .anchor :global(.gs-badge) {
    margin-left: var(--gs-space-1);
  }
  .anchor :global(.caret) {
    margin-left: var(--gs-space-1);
  }
  .pop-pickers {
    display: flex;
    flex-direction: column;
    align-items: stretch;
    gap: var(--gs-space-1-5);
  }
</style>
