<script lang="ts">
  // The Logs panel's global actions, in the panel's tab strip while the
  // Logs tab shows: the scope control (Live and what it follows, or the
  // held window with a way back to Live), Export ▾ and ⋯ (Storage…, Clear
  // records…).  PanelHeader folds them into its own ⋯ menu when narrow
  // (logsActionItems).
  import Button from '@/components/ui/Button.svelte';
  import IconButton from '@/components/ui/IconButton.svelte';
  import { openContextMenu, type ContextMenuItem } from '@/components/common/ContextMenu.svelte';
  import { logViews, followLive } from '@/state/logViews.svelte';
  import { exportItems, moreItems, scopeItems, scopeText } from './logPanel.svelte';

  const scope = $derived(scopeText());

  // Opens a menu under the button that was clicked
  function menuAt(ev: MouseEvent, items: ContextMenuItem[]): void {
    const r = (ev.currentTarget as HTMLElement).getBoundingClientRect();
    openContextMenu(items, r.left, r.bottom);
  }
</script>

<span class="logs-scope" data-live={logViews.window ? undefined : ''}>
  <Button
    size="sm"
    class="scope-btn"
    onclick={(e: MouseEvent) => menuAt(e, scopeItems())}
    aria-haspopup="menu"
    aria-label={scope.label}
    title={scope.title}
  >
    {#if !logViews.window}<span class="dot" aria-hidden="true"></span>{/if}{scope.text}<span
      class="caret"
      aria-hidden="true"
    >
      ▾
    </span>
  </Button>
  {#if logViews.window}
    <IconButton size="sm" tone="panel" icon="close" label="Back to live" onclick={followLive} />
  {/if}
</span>
<Button
  size="sm"
  onclick={(e: MouseEvent) => menuAt(e, exportItems())}
  aria-haspopup="menu"
  aria-label="Export"
  title="Save the records the filters select, over the time shown"
>
  Export<span class="caret" aria-hidden="true">▾</span>
</Button>
<IconButton
  size="sm"
  tone="panel"
  icon="ellipsis"
  label="More log actions"
  aria-haspopup="menu"
  onclick={(e: MouseEvent) => menuAt(e, moreItems())}
/>

<style>
  .logs-scope {
    display: inline-flex;
    align-items: center;
    gap: var(--gs-space-0-5);
    font-variant-numeric: tabular-nums;
    white-space: nowrap;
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
