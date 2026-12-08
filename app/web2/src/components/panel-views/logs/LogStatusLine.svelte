<script lang="ts">
  // The Logs panel's status line, under every view: what the showing view
  // holds over the time it covers (logViews.inView, set by the view: "1,234
  // records in the last 10 s", "400 of 546 arrows in window"), how many
  // records the store holds and their memory, the view's own note (the
  // Table holding still), and Back to live while a window is held and
  // Storage, as small buttons.  The figures are a polite status region.
  import Button from '@/components/ui/Button.svelte';
  import Hint from '@/components/ui/Hint.svelte';
  import { logStore } from '@/state/logStore.svelte';
  import { logViews } from '@/state/logViews.svelte';
  import { formatCount } from './logFilter.svelte';
  import { backToLive, heldRecords, logPanel, scopePhrase } from './logPanel.svelte';

  const meta = $derived(logStore.meta);
  // Records the store holds now, over every stream
  const held = $derived(meta ? heldRecords() : 0);
  const mb = $derived(((meta?.rawBytes ?? 0) / 1048576).toFixed(1));
  // The line's figures: "117 records in window · 11,876 held · 0.8 MB"
  const text = $derived.by(() => {
    const v = logViews.inView;
    const parts: string[] = [];
    if (v) {
      const n =
        v.total !== undefined && v.total > v.count
          ? `${formatCount(v.count)} of ${formatCount(v.total)}`
          : `${formatCount(v.count)}${v.truncated ? '+' : ''}`;
      parts.push(`${n} ${v.what} ${scopePhrase()}`);
    }
    parts.push(`${formatCount(held)} held`, `${mb} MB`);
    if (logPanel.note) parts.push(logPanel.note);
    return parts.join(' · ');
  });
</script>

<Hint as="div" inset="statusline" class="logs-status">
  <span class="figures" role="status" aria-live="polite">{text}</span>
  {#if logViews.window}
    <Button
      size="sm"
      variant="ghost"
      class="back-live"
      onclick={backToLive}
      title="Follow the newest records again"
    >
      Back to live
    </Button>
  {/if}
  <Button
    size="sm"
    variant="ghost"
    class="storage"
    onclick={() => (logPanel.storageOpen = true)}
    title="How much is kept, and what is dropped"
  >
    Storage…
  </Button>
</Hint>

<style>
  :global(.logs-status) {
    display: flex;
    align-items: center;
    gap: var(--gs-space-2);
    font-variant-numeric: tabular-nums;
  }
  /* Small buttons that keep the line its height */
  :global(.logs-status .gs-button) {
    flex: none;
    height: auto;
    min-height: 0;
    padding-block: 0;
    line-height: inherit;
    font-size: inherit;
  }
  .figures {
    flex: 1 1 auto;
    min-width: 0;
    overflow: hidden;
    text-overflow: ellipsis;
    white-space: nowrap;
  }
</style>
