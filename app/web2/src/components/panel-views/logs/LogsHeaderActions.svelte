<script lang="ts">
  // The Logs panel's global actions, in the panel's tab strip while the
  // Logs tab shows: the scope control (Live and what it follows, or the
  // held window with a way back to Live), Export (an icon button with a
  // menu) and ⋯ (Storage…, Clear records…).  The scope never folds away,
  // since every view covers it: given less `room` (px, from PanelHeader)
  // than they all take, Export moves into ⋯ first, then the scope
  // shortens ("● Live", "21.5–23.4 s").  The scope's text stays in the
  // text colour: Live is a green dot while the machine runs, hollow
  // otherwise (and "Paused · last 10 s" while it is paused).  Each menu gives the focus back to its button.
  import Button from '@/components/ui/Button.svelte';
  import IconButton from '@/components/ui/IconButton.svelte';
  import Icon from '@/components/common/Icon.svelte';
  import { logViews } from '@/state/logViews.svelte';
  import { machine } from '@/state/machine.svelte';
  import {
    backToLive,
    exportItems,
    menuAt,
    moreItems,
    scopeItems,
    scopeText,
  } from './logPanel.svelte';

  interface Props {
    // The width the actions may take (Infinity: as much as they like)
    room?: number;
  }
  let { room = Infinity }: Props = $props();

  const scope = $derived(scopeText());

  let scopeEl = $state<HTMLElement | null>(null);
  let exportEl = $state<HTMLElement | null>(null);
  let moreEl = $state<HTMLElement | null>(null);
  // Widths learnt while each showed in full: the scope's for Live and for
  // a held window apart (their texts differ in length), Export's, ⋯'s and
  // the gap between them
  let widths = $state({ live: 0, window: 0, export: 0, more: 0, gap: 0 });
  const kind = $derived(logViews.window ? 'window' : 'live');

  // 0: all in full; 1: Export inside ⋯; 2: the scope shortened too
  const fold = $derived.by(() => {
    const full = widths[kind];
    if (!Number.isFinite(room) || !full || !widths.more) return 0;
    const g = widths.gap;
    if (widths.export && full + widths.export + widths.more + 2 * g <= room) return 0;
    if (full + widths.more + g <= room) return 1;
    return 2;
  });

  // Learns the widths of what shows in full
  $effect(() => {
    if (typeof ResizeObserver === 'undefined') return;
    const els = [scopeEl, exportEl, moreEl].filter((e): e is HTMLElement => !!e);
    const measure = () => {
      if (scopeEl?.offsetWidth && fold < 2)
        widths[logViews.window ? 'window' : 'live'] = scopeEl.offsetWidth;
      if (exportEl?.offsetWidth) widths.export = exportEl.offsetWidth;
      if (moreEl?.offsetWidth) widths.more = moreEl.offsetWidth;
      const parent = scopeEl?.parentElement;
      if (parent) widths.gap = parseFloat(getComputedStyle(parent).columnGap) || 0;
    };
    const ro = new ResizeObserver(measure);
    for (const e of els) ro.observe(e);
    return () => ro.disconnect();
  });
</script>

<span
  class="logs-scope"
  data-live={logViews.window ? undefined : machine.status === 'running' ? 'on' : 'idle'}
  bind:this={scopeEl}
>
  <Button
    size="sm"
    class="scope-btn"
    onclick={(e: MouseEvent) => menuAt(e, scopeItems())}
    aria-haspopup="menu"
    aria-label={scope.label}
    title={scope.title}
  >
    {#if !logViews.window}<span class="dot" aria-hidden="true"></span>{/if}{fold === 2
      ? scope.short
      : scope.text}<Icon name="chevron" size="xs" class="caret" />
  </Button>
  {#if logViews.window}
    <IconButton size="sm" tone="panel" icon="close" label="Back to live" onclick={backToLive} />
  {/if}
</span>
{#if fold === 0}
  <span class="act" bind:this={exportEl}>
    <IconButton
      size="sm"
      tone="panel"
      icon="download"
      label="Export"
      title="Export the records the filters select, over the time shown"
      aria-haspopup="menu"
      onclick={(e: MouseEvent) => menuAt(e, exportItems())}
    />
  </span>
{/if}
<span class="act" bind:this={moreEl}>
  <IconButton
    class="logs-more"
    size="sm"
    tone="panel"
    icon="ellipsis"
    label="More log actions"
    aria-haspopup="menu"
    onclick={(e: MouseEvent) => menuAt(e, moreItems(fold > 0))}
  />
</span>

<style>
  .logs-scope {
    display: inline-flex;
    align-items: center;
    flex: none;
    gap: var(--gs-space-0-5);
    font-variant-numeric: tabular-nums;
    white-space: nowrap;
  }
  .act {
    display: inline-flex;
    flex: none;
  }
  /* Live: a green dot before the text, which keeps the text colour; a
     hollow one while nothing runs (paused, or no machine) */
  .dot {
    display: inline-block;
    flex: none;
    width: 0.5rem;
    height: 0.5rem;
    margin-right: var(--gs-space-1);
    border-radius: var(--gs-radius-round);
    background: var(--gs-success-fg);
  }
  .logs-scope[data-live='idle'] .dot {
    background: transparent;
    box-shadow: inset 0 0 0 calc(1.5 * var(--gs-border-width)) var(--gs-text-muted);
  }
  .logs-scope :global(.caret) {
    margin-left: var(--gs-space-1);
  }
</style>
