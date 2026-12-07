<script lang="ts">
  // The Logs panel's global actions, in the panel's tab strip while the
  // Logs tab shows: the scope control (Live and what it follows, or the
  // held window with a way back to Live), Export ▾ and ⋯ (Storage…, Clear
  // records…).  The scope never folds away, since every view covers it:
  // given less `room` (px, from PanelHeader) than they all take, Export
  // moves into ⋯ first, then the scope shortens ("● Live", "21.5–23.4 s").
  import Button from '@/components/ui/Button.svelte';
  import IconButton from '@/components/ui/IconButton.svelte';
  import { openContextMenu, type ContextMenuItem } from '@/components/common/ContextMenu.svelte';
  import { logViews, followLive } from '@/state/logViews.svelte';
  import { exportItems, moreItems, scopeItems, scopeText } from './logPanel.svelte';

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

  // Opens a menu under the button that was clicked
  function menuAt(ev: MouseEvent, items: ContextMenuItem[]): void {
    const r = (ev.currentTarget as HTMLElement).getBoundingClientRect();
    openContextMenu(items, r.left, r.bottom);
  }
</script>

<span class="logs-scope" data-live={logViews.window ? undefined : ''} bind:this={scopeEl}>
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
      : scope.text}<span class="caret" aria-hidden="true">▾</span>
  </Button>
  {#if logViews.window}
    <IconButton size="sm" tone="panel" icon="close" label="Back to live" onclick={followLive} />
  {/if}
</span>
{#if fold === 0}
  <span class="act" bind:this={exportEl}>
    <Button
      size="sm"
      onclick={(e: MouseEvent) => menuAt(e, exportItems())}
      aria-haspopup="menu"
      aria-label="Export"
      title="Save the records the filters select, over the time shown"
    >
      Export<span class="caret" aria-hidden="true">▾</span>
    </Button>
  </span>
{/if}
<span class="act" bind:this={moreEl}>
  <IconButton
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
  .logs-scope[data-live] :global(.scope-btn) {
    color: var(--gs-accent);
  }
  .dot {
    display: inline-block;
    width: 0.5em;
    height: 0.5em;
    margin-right: var(--gs-space-1);
    border-radius: var(--gs-radius-round);
    background: var(--gs-accent);
  }
  .caret {
    margin-left: var(--gs-space-1);
  }
</style>
