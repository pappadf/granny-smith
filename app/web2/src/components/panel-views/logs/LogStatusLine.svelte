<script lang="ts">
  // The Logs panel's status line, under every view: what the showing view
  // holds (logViews.inView, set by the view), how many records the store
  // holds and their memory, a Storage link, and the view's own note (the
  // Table holding still).
  import Hint from '@/components/ui/Hint.svelte';
  import Link from '@/components/ui/Link.svelte';
  import { logStore } from '@/state/logStore.svelte';
  import { logViews } from '@/state/logViews.svelte';
  import { formatCount } from './logFilter.svelte';
  import { logPanel } from './logPanel.svelte';

  const meta = $derived(logStore.meta);
  // Records the store holds now, over every stream
  const held = $derived((meta?.streams ?? []).reduce((n, st) => n + st.stored, 0));
  const mb = $derived(((meta?.rawBytes ?? 0) / 1048576).toFixed(1));
  // The line's figures: "117 records in window · 11,876 held · 0.8 MB"
  const text = $derived.by(() => {
    const v = logViews.inView;
    const parts: string[] = [];
    if (v)
      parts.push(
        `${formatCount(v.count)}${v.truncated ? '+' : ''} ${v.what} ${logViews.window ? 'in window' : 'shown'}`,
      );
    parts.push(`${formatCount(held)} held`, `${mb} MB`);
    if (logPanel.note) parts.push(logPanel.note);
    return parts.join(' · ');
  });

  // Opens the Storage dialog (the Link's own href is not followed)
  function storage(ev: MouseEvent): void {
    ev.preventDefault();
    logPanel.storageOpen = true;
  }
</script>

<Hint as="div" inset="statusline" class="logs-status">
  <span class="figures">{text}</span>
  <Link class="storage" onclick={storage} title="How much is kept, and what is dropped">
    Storage
  </Link>
</Hint>

<style>
  :global(.logs-status) {
    display: flex;
    align-items: center;
    gap: var(--gs-space-2);
    font-variant-numeric: tabular-nums;
  }
  .figures {
    flex: 1 1 auto;
    min-width: 0;
    overflow: hidden;
    text-overflow: ellipsis;
    white-space: nowrap;
  }
</style>
